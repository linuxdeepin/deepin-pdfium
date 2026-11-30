// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "docctx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "filters/streamdec.h"
#include "lexio.h"

namespace dpeng {

namespace {

// 在文件头部区域定位 "%PDF-"；返回版本数字起始位置，失败 Npos
size_t findHeader(const ByteSource &src, int &major, int &minor)
{
    size_t scan = src.size() < 1024 ? src.size() : 1024;
    for (size_t i = 0; i + 5 <= scan; ++i) {
        if (std::memcmp(src.ptrAt(i), "%PDF-", 5) == 0) {
            int ma = 0, mi = 0;
            size_t p = i + 5;
            bool ok = false;
            while (p < src.size() && src.byteAt(p) >= '0' && src.byteAt(p) <= '9') {
                ma = ma * 10 + (src.byteAt(p) - '0');
                ok = true;
                ++p;
            }
            if (!ok)
                continue;
            if (p < src.size() && src.byteAt(p) == '.') {
                ++p;
                bool miOk = false;
                while (p < src.size() && src.byteAt(p) >= '0' && src.byteAt(p) <= '9') {
                    mi = mi * 10 + (src.byteAt(p) - '0');
                    miOk = true;
                    ++p;
                }
                if (!miOk)
                    mi = 0;
            }
            major = ma;
            minor = mi;
            return i;
        }
    }
    return static_cast<size_t>(-1);
}

// 是否线性化文件：文件头后的第一个对象是带 /Linearized 的字典，且 /L 等于文件长度。
// 只是残留着这个字典（文件后来被改写过）的不算
bool linearizedFile(const ByteSource &bytes, size_t headerAt)
{
    if (headerAt == static_cast<size_t>(-1) || headerAt + 9 > bytes.size())
        return false;
    LexReader r(bytes, headerAt + 8); // 跳过 "%PDF-x.y"
    const LexToken num = r.next(), gen = r.next(), kw = r.next();
    if (num.kind != LexToken::Kind::Integer || gen.kind != LexToken::Kind::Integer
        || kw.kind != LexToken::Kind::Keyword || kw.s != "obj") {
        return false;
    }
    PdfVar v = parseTopLevelObject(r);
    const PdfDict *d = varAsDict(v);
    if (!d || !dictGet(d, "Linearized"))
        return false;
    const PdfVar *length = dictGet(d, "L");
    return length && varNumber(*length, -1.0) == static_cast<double>(bytes.size());
}

bool containsBytes(const ByteSource &src, const char *needle, size_t limit)
{
    size_t n = src.size() < limit ? src.size() : limit;
    size_t nlen = std::strlen(needle);
    if (nlen > n)
        return false;
    return std::search(src.ptr(), src.ptr() + n, needle, needle + nlen,
                       [](uint8_t a, char b) { return a == static_cast<uint8_t>(b); })
           != src.ptr() + n;
}

std::string toHexLower(const std::string &bytes)
{
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t c : bytes) {
        out.push_back(digits[c >> 4]);
        out.push_back(digits[c & 0xf]);
    }
    return out;
}

// 页面框数组 [左 下 右 上] 是否合法：四个有限数、宽高为正。合法时摆正了写进 out（可为空）
bool pageBoxValue(const PdfVar &v, double out[4])
{
    const PdfArray *a = varAsArray(v);
    if (!a || a->items.size() != 4)
        return false;
    double b[4];
    for (int i = 0; i < 4; ++i) {
        b[i] = varNumber(a->items[i], 0);
        if (!std::isfinite(b[i]))
            return false;
    }
    if (b[2] < b[0])
        std::swap(b[0], b[2]);
    if (b[3] < b[1])
        std::swap(b[1], b[3]);
    if (!(b[2] - b[0] > 0) || !(b[3] - b[1] > 0))
        return false;
    if (out)
        std::copy(b, b + 4, out);
    return true;
}

// 页数上限（含占位的空白页）：/Count 被写成天文数字的坏文件不至于拖垮内存
constexpr size_t kMaxPageSlots = 65535;

// 页面框收尾：MediaBox 一路都不合法就用缺省的 US Letter；CropBox 取它与 MediaBox 的交集，
// 交集为空（整个落在页面之外）时弃用。页尺寸为 0 的页面在阅读器里是空白页，还处处有除零
void finishPageBoxes(PageSnapshot *attrs)
{
    double media[4], crop[4];
    if (!pageBoxValue(attrs->mediaBox, media)) {
        media[0] = media[1] = 0;
        media[2] = 612;
        media[3] = 792;
        attrs->mediaBox = arrayFromList({makeInt(0), makeInt(0), makeInt(612), makeInt(792)});
    }
    if (pageBoxValue(attrs->cropBox, crop)) {
        crop[0] = std::max(crop[0], media[0]);
        crop[1] = std::max(crop[1], media[1]);
        crop[2] = std::min(crop[2], media[2]);
        crop[3] = std::min(crop[3], media[3]);
        if (crop[2] - crop[0] > 0 && crop[3] - crop[1] > 0)
            attrs->cropBox = arrayFromList({makeReal(crop[0]), makeReal(crop[1]), makeReal(crop[2]),
                                            makeReal(crop[3])});
        else
            attrs->cropBox = PdfVar();
    }
}

} // namespace

std::unique_ptr<DocumentCtx> DocumentCtx::loadFile(const std::string &path, OpenStatus &st,
                                                   std::string *note)
{
    return loadFile(path, std::string(), st, note);
}

std::unique_ptr<DocumentCtx> DocumentCtx::loadFile(const std::string &path,
                                                   const std::string &password, OpenStatus &st,
                                                   std::string *note)
{
    auto ctx = std::unique_ptr<DocumentCtx>(new DocumentCtx());
    if (!ByteSource::loadFile(path, ctx->m_bytes)) {
        st = OpenStatus::FileNotFound;
        if (note)
            *note = "cannot read file";
        return nullptr;
    }
    if (!ctx->afterLoad(password, st, note)) {
        return nullptr;
    }
    return ctx;
}

bool DocumentCtx::afterLoad(const std::string &password, OpenStatus &st, std::string *note)
{
    int ma = 0, mi = 0;
    const size_t headerAt = findHeader(m_bytes, ma, mi);
    if (headerAt == static_cast<size_t>(-1)) {
        st = OpenStatus::FormatError;
        if (note)
            *note = "missing %PDF- header";
        return false;
    }
    m_metrics.majorVer = ma;
    m_metrics.minorVer = mi;
    m_metrics.linearized = linearizedFile(m_bytes, headerAt);

    if (!m_xref.build(m_bytes)) {
        if (!m_xref.repair(m_bytes)) {
            st = OpenStatus::FormatError;
            if (note)
                *note = "xref unusable";
            return false;
        }
    }

    const PdfDict *tr = m_xref.trailer();
    if (!tr || !dictGet(tr, "Root")) {
        st = OpenStatus::FormatError;
        if (note)
            *note = "missing document catalog";
        return false;
    }

    // 加密：标准安全处理器校验口令，之后由它解密各对象里的字符串与流
    const PdfVar *enc = dictGet(tr, "Encrypt");
    if (enc && !varIsNull(*enc)) {
        m_encrypted = true;
        if (const RawRef *ref = varAsRef(*enc))
            m_encryptObject = ref->id;
        PdfVar encVar = resolve(*enc);
        const PdfDict *encDict = varAsDict(encVar);
        // 文件标识 /ID[0] 的原始字节参与 R2–R4 的密钥派生
        std::string fileId;
        if (const PdfVar *idv = dictGet(tr, "ID")) {
            PdfVar id = resolve(*idv);
            const PdfArray *ids = varAsArray(id);
            const ByteStr *first = ids && !ids->items.empty() ? varAsStr(ids->items[0]) : nullptr;
            if (first)
                fileId = first->bytes;
        }
        m_security = encDict ? SecurityHandler::open(*encDict, fileId) : nullptr;
        if (!m_security) {
            // 公钥证书之类不是标准安全处理器的另算；标准处理器读不懂（残缺、版本太新）
            // 一律按"需要口令"报，与阅读器只区分得出这两种情况相符
            const std::string *filter = encDict ? dictNameText(encDict, "Filter") : nullptr;
            const bool foreign = filter && *filter != "Standard";
            st = foreign ? OpenStatus::SecurityError : OpenStatus::NeedPassword;
            if (note)
                *note = foreign ? "non-standard security handler" : "unreadable encryption";
            return false;
        }
        if (!m_security->unlock(password)) {
            st = OpenStatus::NeedPassword;
            if (note)
                *note = "password required";
            return false;
        }
    }

    st = OpenStatus::Ok;
    return true;
}

const uint8_t *DocumentCtx::streamBytes(const StreamPayload &sp, size_t *len)
{
    const size_t rawLen = sp.rawEnd > sp.rawBegin ? sp.rawEnd - sp.rawBegin : 0;
    if (rawLen == 0) {
        *len = 0;
        return m_bytes.ptr();
    }
    if (!m_security || (!sp.plain && !m_security->streamEncrypted(sp))) {
        *len = rawLen;
        return m_bytes.ptrAt(sp.rawBegin);
    }
    if (!sp.plain) {
        std::vector<uint8_t> cipher(rawLen);
        m_bytes.copyTo(sp.rawBegin, rawLen, cipher.data());
        sp.plain = std::make_shared<std::vector<uint8_t>>(
            m_security->decryptStream(sp.objNum, sp.objGen, cipher.data(), cipher.size()));
    }
    *len = sp.plain->size();
    return sp.plain->data();
}

uint16_t DocumentCtx::objectGeneration(uint32_t num) const
{
    const XrefSlot *s = m_xref.slot(num);
    return s ? s->gen : 0;
}

PdfVar DocumentCtx::object(uint32_t num)
{
    // 缓存优先（新建对象无 xref slot）
    auto it = m_objCache.find(num);
    if (it != m_objCache.end())
        return *it->second;

    const XrefSlot *slot = m_xref.slot(num);
    if (!slot || slot->loc == XrefSlot::Loc::Free || slot->loc == XrefSlot::Loc::Missing) {
        // 表里没有这个对象：有的制作工具漏写条目，或增量更新的旧表链接断了。
        // 还没扫过就扫描一次，只给缺条目的对象补位置（已有的条目不动）
        if (!slot && !m_fillTried && !m_xref.repaired()) {
            m_fillTried = true;
            m_xref.fillMissing(m_bytes);
            slot = m_xref.slot(num);
        }
        if (!slot || slot->loc == XrefSlot::Loc::Free || slot->loc == XrefSlot::Loc::Missing)
            return makeNull();
    }

    if (slot->loc == XrefSlot::Loc::InStream) {
        if (!expandObjStm(slot->holder))
            return makeNull();
        auto again = m_objCache.find(num);
        return again != m_objCache.end() ? *again->second : makeNull();
    }

    // AtOffset：读取 "num gen obj" 头后的对象体。对象头上的编号要对得上——偏移错了会读到别的对象
    LexReader r(m_bytes, slot->offset);
    LexToken a = r.next();
    LexToken b = r.next();
    LexToken kw = r.next();
    const bool headerOk = kw.kind == LexToken::Kind::Keyword && kw.s == "obj"
                          && a.kind == LexToken::Kind::Integer && a.i == static_cast<int64_t>(num);
    if (!headerOk) {
        // 偏移对不上（表写错了、文件前面被塞了东西、修订被截断）：全文件扫描重建一次再读
        if (recoverObject(num))
            return object(num);
        m_objCache.emplace(num, std::make_shared<PdfVar>(makeNull()));
        m_failedObjects.push_back(num);
        return makeNull();
    }
    auto parsed = std::make_shared<PdfVar>(parseTopLevelObject(r));
    const uint16_t gen = b.kind == LexToken::Kind::Integer ? static_cast<uint16_t>(b.i & 0xFFFF)
                                                            : slot->gen;
    if (auto holder = std::get_if<std::shared_ptr<StreamPayload>>(parsed.get())) {
        (*holder)->objNum = num; // 流读到时按它的对象号解密
        (*holder)->objGen = gen;
    }
    // 字符串在这里解密。/Encrypt 字典自己、对象流里的对象（整条流解密后即是明文）不经这里
    if (m_security && m_security->unlocked() && num != m_encryptObject)
        m_security->decryptStrings(num, gen, parsed.get());
    m_objCache.emplace(num, parsed);
    return *parsed;
}

bool DocumentCtx::recoverObject(uint32_t num)
{
    (void)num;
    if (m_recoverTried || m_xref.repaired())
        return false;
    m_recoverTried = true;
    XrefTable scanned;
    if (!scanned.repair(m_bytes))
        return false;
    // 压缩在对象流里的对象扫描找不到，连同 trailer 从建成的表里接过来
    scanned.adoptCompressed(m_xref);
    m_xref = std::move(scanned);
    // 已解析的对象都是对象头核对过的，留着；读不出而记成空值的重读
    for (uint32_t failed : m_failedObjects)
        m_objCache.erase(failed);
    m_failedObjects.clear();
    return true;
}

bool DocumentCtx::expandObjStm(uint32_t holderNum)
{
    if (m_expandedStreams.count(holderNum))
        return true;
    m_expandedStreams.insert(holderNum);

    PdfVar holderVar = object(holderNum);
    StreamPayload *sp = varAsStream(holderVar);
    if (!sp)
        return false;

    // 解码对象流（按流字典的过滤器）
    std::vector<uint8_t> data;
    if (!decodeStreamBytes(this, *sp, data))
        return false;
    if (!sp->decoded)
        sp->decoded = std::make_shared<std::vector<uint8_t>>(data);

    int64_t count = dictInteger(&sp->dict, "N", -1);
    int64_t first = dictInteger(&sp->dict, "First", -1);
    if (count < 0 || first < 0 || static_cast<size_t>(first) > data.size())
        return false;

    // 流头数字对表：objNum relOffset
    ByteSource window = ByteSource::wrap(data.data(), data.size());
    LexReader head(window, 0);
    std::vector<std::pair<uint32_t, size_t>> pairs;
    for (int64_t i = 0; i < count; ++i) {
        LexToken n = head.next();
        LexToken off = head.next();
        if (n.kind != LexToken::Kind::Integer || off.kind != LexToken::Kind::Integer)
            break;
        pairs.emplace_back(static_cast<uint32_t>(n.i), static_cast<size_t>(first + off.i));
    }

    for (size_t i = 0; i < pairs.size(); ++i) {
        const XrefSlot *slot = m_xref.slot(pairs[i].first);
        // 增量更新过的对象，现行版本在别的对象流或文件偏移上；这里只收“本流里就是现行版本”的对象。
        // 旧对象流里的邻居如果照样入缓存，谁先被访问就决定读到哪一版
        if (slot && (slot->loc == XrefSlot::Loc::Free || slot->loc == XrefSlot::Loc::AtOffset
                     || (slot->loc == XrefSlot::Loc::InStream && slot->holder != holderNum)))
            continue;
        size_t begin = pairs[i].second;
        size_t end = (i + 1 < pairs.size()) ? pairs[i + 1].second : data.size();
        if (begin > end || end > data.size())
            continue;
        // 每个对象在其窗口内解析
        ByteSource seg = ByteSource::wrap(data.data(), end);
        LexReader or_(seg, begin);
        auto parsed = std::make_shared<PdfVar>(parseTopLevelObject(or_));
        m_objCache.emplace(pairs[i].first, parsed);
    }
    return true;
}

PdfVar DocumentCtx::resolve(const PdfVar &v)
{
    PdfVar cur = v;
    for (int hop = 0; hop < 16; ++hop) {
        const RawRef *r = varAsRef(cur);
        if (!r)
            break;
        cur = object(r->id);
    }
    return cur;
}

const PdfDict *DocumentCtx::catalog()
{
    if (m_catalog)
        return m_catalog.get();
    const PdfDict *tr = m_xref.trailer();
    const PdfVar *rootv = tr ? dictGet(tr, "Root") : nullptr;
    if (!rootv)
        return nullptr;
    PdfVar resolved = resolve(*rootv);
    if (auto *pd = std::get_if<std::shared_ptr<PdfDict>>(&resolved)) {
        m_catalog = *pd; // 共享所有权，与对象缓存同生命周期
        return m_catalog.get();
    }
    return nullptr;
}

const PdfDict *DocumentCtx::infoDict()
{
    if (m_info)
        return m_info.get();
    const PdfDict *tr = m_xref.trailer();
    const PdfVar *iv = tr ? dictGet(tr, "Info") : nullptr;
    if (!iv)
        return nullptr;
    PdfVar resolved = resolve(*iv);
    if (auto *holder = std::get_if<std::shared_ptr<PdfDict>>(&resolved)) {
        m_info = *holder;
        return m_info.get();
    }
    // /Info 指向的对象可以同时是别的流：Qt 导出的 PDF 把信息字典和 XMP 元数据流合成一个
    // 对象，Title、Producer 等条目就在流的字典里。这里只读条目，拷贝一份即可
    if (auto *stream = std::get_if<std::shared_ptr<StreamPayload>>(&resolved)) {
        m_info = std::make_shared<PdfDict>((*stream)->dict);
        return m_info.get();
    }
    return nullptr;
}

bool DocumentCtx::expandPages(const std::shared_ptr<PdfDict> &node, const PageSnapshot &inherited,
                              std::unordered_set<const PdfDict *> &visited, int depth)
{
    if (!node || depth > 64 || visited.count(node.get()))
        return true;
    visited.insert(node.get());

    // 继承属性：节点出现即覆盖（/Rotate/MediaBox/CropBox/Resources 可继承）。
    // 页面框按规范可以是间接引用：这里一次穿透，取用方拿到的总是数组本身。
    // 写坏了的框（宽或高为 0、为负、不是四个数）当没写，沿用继承下来的
    PageSnapshot attrs = inherited;
    if (const PdfVar *v = dictGet(node.get(), "MediaBox")) {
        PdfVar box = resolve(*v);
        if (pageBoxValue(box, nullptr))
            attrs.mediaBox = box;
    }
    if (const PdfVar *v = dictGet(node.get(), "CropBox")) {
        PdfVar box = resolve(*v);
        if (pageBoxValue(box, nullptr))
            attrs.cropBox = box;
    }
    if (const PdfVar *v = dictGet(node.get(), "Resources"))
        attrs.resources = *v;
    if (const PdfVar *v = dictGet(node.get(), "Rotate"))
        attrs.rotate = static_cast<int>(varInteger(*v, attrs.rotate));

    // 页树节点是不是页：/Type /Page 是页；此外没有 /Kids 数组的节点也当作页——损坏的文件里
    // /Type 常被改坏（fuzz 样本、老的制作工具），Acrobat、poppler、PDFium 都照页处理。
    // 只有树根例外：根上找不到 /Kids 就是根本没有页
    const std::string *type = dictNameText(node.get(), "Type");
    const PdfVar *kidsv = dictGet(node.get(), "Kids");
    const PdfArray *kids = kidsv ? varAsArray(*kidsv) : nullptr;
    if ((type && *type == "Page") || (!kids && depth > 0)) {
        attrs.dict = node;
        finishPageBoxes(&attrs);
        m_pages.push_back(attrs);
        return true;
    }

    if (!kids)
        return true;
    for (auto &k : kids->items) {
        PdfVar resolved = resolve(k);
        const auto *pd = std::get_if<std::shared_ptr<PdfDict>>(&resolved);
        // 这个引用展开后恰好是一页时，记下 ref 形式的页索引（用于书签/Dest 跳转）
        const size_t before = m_pages.size();
        const bool expanded = pd && expandPages(*pd, attrs, visited, depth + 1);
        if (expanded && m_pages.size() == before + 1) {
            if (const RawRef *r = varAsRef(k))
                m_refToPageIndex[r->id] = static_cast<int>(before);
            continue;
        }
        // 展开不出页的一项：引用坏了、不是字典、子树的 /Kids 坏了。这一项占一个页位，
        // 页数和后面各页的页码仍与文件声明的一致（与 PDFium、Acrobat 相同），显示为空白页。
        // /Kids 为空数组的节点本来就没有页，不占位
        PdfVar kidKids = pd && dictGet((*pd).get(), "Kids") ? resolve(*dictGet((*pd).get(), "Kids"))
                                                            : PdfVar();
        const bool brokenNode = pd && dictGet((*pd).get(), "Kids") && !varAsArray(kidKids);
        if (!pd || (brokenNode && m_pages.size() == before)) {
            PageSnapshot hole = attrs; // 用副本：attrs 还要留给后面的兄弟节点继承
            hole.dict.reset();
            hole.unresolved = true;
            finishPageBoxes(&hole);
            m_pages.push_back(std::move(hole));
        }
    }
    return true;
}

int DocumentCtx::pageCount()
{
    if (!m_pagesExpanded) {
        const PdfDict *cat = catalog();
        const PdfVar *pagesv = cat ? dictGet(cat, "Pages") : nullptr;
        if (pagesv) {
            PdfVar resolved = resolve(*pagesv);
            if (auto *pd = std::get_if<std::shared_ptr<PdfDict>>(&resolved)) {
                std::unordered_set<const PdfDict *> visited;
                expandPages(*pd, PageSnapshot(), visited, 0);
                // 树里走出来的页数少于根节点声明的 /Count（/Kids 整个坏了、缺页）：缺的页占住
                // 页号，页数仍以声明的为准——书签、页标签、打开到第几页都按这个页码。
                // 这些占位页的页面对象读不出，是无效页；只有树根根本没有 /Kids 这一种例外：
                // 树根自己算那一页（与 PDFium 相同），是没有页面框的缺省尺寸空白页
                const int64_t declared = dictInteger((*pd).get(), "Count", 0);
                const PdfVar *kidsv = dictGet((*pd).get(), "Kids");
                const bool noKids = !kidsv || !varAsArray(resolve(*kidsv));
                if (noKids && declared > 0 && m_pages.empty()) {
                    PageSnapshot root;
                    root.dict = *pd;
                    finishPageBoxes(&root);
                    m_pages.push_back(std::move(root));
                }
                if (declared > 0 && static_cast<size_t>(declared) > m_pages.size()
                    && static_cast<size_t>(declared) <= kMaxPageSlots) {
                    PageSnapshot hole;
                    hole.unresolved = true;
                    finishPageBoxes(&hole);
                    m_pages.resize(static_cast<size_t>(declared), std::move(hole));
                }
            }
        }
        m_pagesExpanded = true;
    }
    return static_cast<int>(m_pages.size());
}

const PdfDict *DocumentCtx::pageDictAt(int index)
{
    const PageSnapshot *snap = pageSnapshotAt(index);
    return snap ? snap->dict.get() : nullptr;
}

const PageSnapshot *DocumentCtx::pageSnapshotAt(int index)
{
    if (index < 0 || index >= pageCount())
        return nullptr;
    return &m_pages[static_cast<size_t>(index)];
}

int DocumentCtx::indexOfPage(const PdfVar &refOrDict)
{
    if (const RawRef *r = varAsRef(refOrDict)) {
        auto it = m_refToPageIndex.find(r->id);
        return it != m_refToPageIndex.end() ? it->second : -1;
    }
    if (auto holder = std::get_if<std::shared_ptr<PdfDict>>(&refOrDict)) {
        PdfDict *d = holder->get();
        for (size_t i = 0; i < m_pages.size(); ++i) {
            if (m_pages[i].dict.get() == d)
                return static_cast<int>(i);
        }
    }
    return -1;
}

std::string DocumentCtx::permanentFileId()
{
    const PdfDict *tr = m_xref.trailer();
    const PdfVar *idv = tr ? dictGet(tr, "ID") : nullptr;
    const PdfArray *arr = idv ? varAsArray(*idv) : nullptr;
    if (!arr || arr->items.empty())
        return std::string();
    const ByteStr *first = varAsStr(arr->items[0]);
    return first ? toHexLower(first->bytes) : std::string();
}

namespace {

// 名称树查找：叶节点 /Names 为 [键 值 键 值 …]，中间节点经 /Kids 下探
bool nameTreeLookup(DocumentCtx *ctx, const PdfVar &nodeVar, const std::string &name, PdfVar *out,
                    int depth)
{
    if (depth > 64)
        return false;
    PdfVar node = ctx->resolve(nodeVar);
    const PdfDict *d = varAsDict(node);
    if (!d)
        return false;
    if (const PdfVar *names = dictGet(d, "Names")) {
        PdfVar nv = ctx->resolve(*names);
        if (const PdfArray *arr = varAsArray(nv)) {
            for (size_t i = 0; i + 1 < arr->items.size(); i += 2) {
                PdfVar kv = ctx->resolve(arr->items[i]);
                const ByteStr *k = varAsStr(kv);
                if (k && k->bytes == name) {
                    *out = ctx->resolve(arr->items[i + 1]);
                    return true;
                }
            }
        }
    }
    if (const PdfVar *kids = dictGet(d, "Kids")) {
        PdfVar kv = ctx->resolve(*kids);
        if (const PdfArray *arr = varAsArray(kv)) {
            for (const PdfVar &kid : arr->items) {
                if (nameTreeLookup(ctx, kid, name, out, depth + 1))
                    return true;
            }
        }
    }
    return false;
}

} // namespace

PdfVar DocumentCtx::namedDestination(const std::string &name)
{
    const PdfDict *cat = catalog();
    if (!cat)
        return makeNull();
    if (const PdfVar *dv = dictGet(cat, "Dests")) {
        PdfVar d = resolve(*dv);
        if (const PdfDict *dd = varAsDict(d)) {
            if (const PdfVar *hit = dictGet(dd, name.c_str()))
                return resolve(*hit);
        }
    }
    if (const PdfVar *nv = dictGet(cat, "Names")) {
        PdfVar n = resolve(*nv);
        const PdfDict *nd = varAsDict(n);
        const PdfVar *dests = nd ? dictGet(nd, "Dests") : nullptr;
        PdfVar out;
        if (dests && nameTreeLookup(this, *dests, name, &out, 0))
            return out;
    }
    return makeNull();
}

void DocumentCtx::markDirty(uint32_t num)
{
    if (m_dirtySet.insert(num).second)
        m_dirty.push_back(num);
}

uint32_t DocumentCtx::addNewObject(PdfVar v)
{
    uint32_t num = m_xref.maxObject() + 1;
    m_xref.bumpMax(num);
    m_objCache.emplace(num, std::make_shared<PdfVar>(std::move(v)));
    markDirty(num);
    return num;
}

PdfDict *DocumentCtx::pageDictMut(int index)
{
    if (index < 0 || index >= pageCount())
        return nullptr;
    return m_pages[static_cast<size_t>(index)].dict.get();
}

// ---- 派生对象缓存 ----
namespace {

// 源对象（字典或数组）的地址 → 缓存键：最高位置 1，避开对象号形式的键
bool derivedKey(const PdfVar &source, uint64_t *key)
{
    const void *p = varAsDict(source);
    if (!p)
        p = varAsArray(source);
    if (!p)
        return false;
    *key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) >> 2) | (1ull << 63);
    return true;
}

} // namespace

const std::shared_ptr<void> *DocumentCtx::derivedFind(DerivedSlot slot,
                                                      const PdfVar &source) const
{
    uint64_t key = 0;
    if (!derivedKey(source, &key))
        return nullptr;
    auto it = m_derived[slot].find(key);
    if (it == m_derived[slot].end())
        return nullptr;
    // 哈希桶内的键冲突：源对象不同即视为未命中
    if (varAsDict(it->second.source) != varAsDict(source)
        || varAsArray(it->second.source) != varAsArray(source))
        return nullptr;
    return &it->second.obj;
}

void DocumentCtx::derivedStore(DerivedSlot slot, const PdfVar &source, std::shared_ptr<void> obj)
{
    uint64_t key = 0;
    if (!derivedKey(source, &key))
        return;
    m_derived[slot][key] = DerivedEntry{source, std::move(obj)};
}

} // namespace dpeng
