// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "cmaptab.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <numeric>

#include "filters/streamdec.h"
#include "format/docctx.h"
#include "format/pdfvar.h"
#include "predefcmap_p.h"

namespace dpeng {

namespace {

// ---------- 词法 ----------

// 极简 PostScript 词法：按空白/括号分隔返回记号（不去注释——CMap 体量小，逐行扫描足够）
void splitTokens(const std::string &text, std::vector<std::string> &out)
{
    size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++i;
            continue;
        }
        if (c == '%') { // 注释
            while (i < text.size() && text[i] != '\n')
                ++i;
            continue;
        }
        if ((c == '<' || c == '>') && i + 1 < text.size() && text[i + 1] == c) {
            out.push_back(std::string(2, c)); // 字典的定界符 <<、>>
            i += 2;
            continue;
        }
        if (c == '[' || c == ']') { // 数组的方括号自成一个记号，不与相邻元素粘连
            out.push_back(std::string(1, c));
            ++i;
            continue;
        }
        size_t start = i;
        if (c == '<' || c == '(') { // <hex> 或 (lit)
            char close = (c == '<') ? '>' : ')';
            ++i;
            while (i < text.size() && text[i] != close) {
                if (text[i] == '\\' && close == ')')
                    ++i; // 转义跳过
                ++i;
            }
            if (i < text.size())
                ++i;
        } else {
            while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != '\r'
                   && text[i] != '\n')
                ++i;
        }
        out.push_back(text.substr(start, i - start));
    }
}

int hexDigit(char c)
{
    return (c >= '0' && c <= '9') ? c - '0'
           : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                                    : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
}

// "<0ABc>" → 整数；失败返回 false
bool hexTokenToInt(const std::string &tok, uint32_t *out)
{
    if (tok.size() < 3 || tok[0] != '<' || tok.back() != '>')
        return false;
    uint32_t v = 0;
    int digits = 0;
    for (size_t i = 1; i + 1 < tok.size(); ++i) {
        const int d = hexDigit(tok[i]);
        if (d < 0 || digits >= 8)
            return false;
        v = (v << 4) | static_cast<uint32_t>(d);
        ++digits;
    }
    *out = v;
    return true;
}

// "<0041...>" → UTF-32 串（UTF-16BE 解码）
bool hexTokenToUtf32(const std::string &tok, std::u32string &out)
{
    if (tok.size() < 3 || tok[0] != '<' || tok.back() != '>')
        return false;
    std::vector<uint8_t> bytes;
    int hi = -1;
    for (size_t i = 1; i + 1 < tok.size(); ++i) {
        const int d = hexDigit(tok[i]);
        if (d < 0)
            continue;
        if (hi < 0) {
            hi = d;
        } else {
            bytes.push_back(static_cast<uint8_t>((hi << 4) | d));
            hi = -1;
        }
    }
    if (hi >= 0)
        bytes.push_back(static_cast<uint8_t>(hi << 4));
    out.clear();
    for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
        uint32_t u = (static_cast<uint32_t>(bytes[i]) << 8) | bytes[i + 1];
        if (u >= 0xD800 && u <= 0xDBFF && i + 3 < bytes.size()) {
            uint32_t lo2 = (static_cast<uint32_t>(bytes[i + 2]) << 8) | bytes[i + 3];
            if (lo2 >= 0xDC00 && lo2 <= 0xDFFF) {
                u = 0x10000 + ((u - 0xD800) << 10) + (lo2 - 0xDC00);
                i += 2;
            }
        }
        out.push_back(static_cast<char32_t>(u));
    }
    return !out.empty() || !bytes.empty();
}

bool endsWith(const std::string &s, const char *tail)
{
    const size_t n = std::strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

// ---------- 预置数据 ----------

// 预置表的条目每 16 个一组，每组第一个条目在条目区里的位置有记录：查找时二分到组、组内顺序找
constexpr uint32_t kGroupSize = 16;

// 生成数据里的变长整数（LEB128）：7 位一组，最高位表示后面还有
struct Reader {
    const uint8_t *p;

    uint32_t var()
    {
        uint32_t v = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            const uint8_t b = *p++;
            v |= uint32_t(b & 0x7F) << shift;
            if (!(b & 0x80))
                break;
        }
        return v;
    }
    // 之字形编码的有符号数
    static int32_t expand(uint32_t zigzag) { return int32_t(zigzag >> 1) ^ -int32_t(zigzag & 1); }
};

struct PredefEntry {
    const char *name;
    uint8_t nameLength;
    int32_t parent; // 被引用的 CMap 在表里的序号；-1 = 无
    CidCollection collection;
    bool vertical;
    std::vector<uint32_t> spaces; // 每项三个数：字节数、lo、hi
    uint32_t entryCount;
    uint32_t groupCount;   // 有索引的组数（小表没有索引时为 0）
    const uint8_t *groups; // 每组一个 uint32：条目区起点到组首条目的距离
    const uint8_t *entries;
};

uint32_t bytesU32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// 预置 CMap 的个数；数据块不完整时为 0
uint32_t predefCount()
{
    const auto *base = reinterpret_cast<const uint8_t *>(kPredefCmapData);
    if (kPredefCmapDataSize < 6 || std::memcmp(base, "DCM\x02", 4) != 0)
        return 0;
    const uint32_t count = bytesU32(base + 4) & 0xFFFF;
    return 4 + 2 + 4 * (size_t(count) + 1) <= kPredefCmapDataSize ? count : 0;
}

const std::vector<PredefEntry> &predefinedTable()
{
    static const std::vector<PredefEntry> table = [] {
        std::vector<PredefEntry> out;
        const auto *base = reinterpret_cast<const uint8_t *>(kPredefCmapData);
        const uint32_t count = predefCount();
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t offset = bytesU32(base + 6 + 4 * i);
            if (offset >= kPredefCmapDataSize)
                break;
            Reader r{base + offset};
            PredefEntry e;
            e.nameLength = static_cast<uint8_t>(r.var());
            if (size_t(e.nameLength) > size_t(kPredefCmapDataSize - offset))
                break;
            e.name = reinterpret_cast<const char *>(r.p);
            r.p += e.nameLength;
            e.parent = static_cast<int32_t>(r.var()) - 1;
            e.collection = static_cast<CidCollection>(*r.p++);
            e.vertical = (*r.p++ & 1) != 0;
            const uint32_t spaceCount = r.var();
            e.spaces.resize(spaceCount * 3);
            for (uint32_t s = 0; s < spaceCount; ++s) {
                e.spaces[s * 3] = *r.p++;
                e.spaces[s * 3 + 1] = r.var();
                e.spaces[s * 3 + 2] = r.var();
            }
            e.entryCount = r.var();
            e.groupCount = r.var();
            e.groups = r.p;
            r.p += size_t(e.groupCount) * 4;
            e.entries = r.p;
            out.push_back(std::move(e));
        }
        return out;
    }();
    return table;
}

// 表按名字升序，二分查找
const PredefEntry *findPredef(const std::string &name)
{
    const auto &table = predefinedTable();
    const auto it = std::lower_bound(
        table.begin(), table.end(), name, [](const PredefEntry &e, const std::string &n) {
            const int c = std::memcmp(e.name, n.data(), std::min<size_t>(e.nameLength, n.size()));
            return c < 0 || (c == 0 && e.nameLength < n.size());
        });
    if (it == table.end() || it->nameLength != name.size()
        || std::memcmp(it->name, name.data(), name.size()) != 0)
        return nullptr;
    return &*it;
}

// 各字符集的 CID → Unicode 表（下标为 CidCollection 的值；值为 Unicode 标量，首次使用时解开）
const std::array<std::vector<uint32_t>, 6> &unicodeTables()
{
    static const std::array<std::vector<uint32_t>, 6> tables = [] {
        std::array<std::vector<uint32_t>, 6> out;
        const auto *base = reinterpret_cast<const uint8_t *>(kPredefCmapData);
        const auto *end = base + kPredefCmapDataSize;
        const uint32_t count = predefCount();
        // 头部依次是各 CMap 记录的偏移，其后是五个字符集的 CID → Unicode 数据的偏移
        for (uint32_t c = 1; c <= 5; ++c) {
            const size_t offset = bytesU32(base + 6 + 4 * (count + c - 1));
            if (offset + 4 > kPredefCmapDataSize)
                continue;
            std::vector<uint32_t> values(bytesU32(base + offset));
            Reader r{base + offset + 4};
            uint32_t first = 0;
            const uint32_t runs = r.var();
            for (uint32_t k = 0; k < runs && r.p < end; ++k) {
                first += r.var();
                const uint32_t n = r.var();
                int64_t value = 0;
                for (uint32_t j = 0; j < n && r.p < end; ++j) {
                    value += Reader::expand(r.var());
                    if (first + j < values.size())
                        values[first + j] = static_cast<uint32_t>(value);
                }
                first += n;
            }
            out[c] = std::move(values);
        }
        return out;
    }();
    return tables;
}

CidMap::Scheme schemeOfName(const std::string &name)
{
    if (name.find("UTF8") != std::string::npos)
        return CidMap::Scheme::Utf8;
    if (name.find("UTF16") != std::string::npos)
        return CidMap::Scheme::Utf16;
    if (name.find("UTF32") != std::string::npos)
        return CidMap::Scheme::Utf32;
    if (name.find("UCS2") != std::string::npos)
        return CidMap::Scheme::Ucs2;
    return CidMap::Scheme::Plain;
}

// 组首条目的起点（组内第一个条目存的是绝对值）
uint32_t groupLo(const PredefEntry &e, uint32_t group)
{
    Reader r{e.entries + bytesU32(e.groups + 4 * group)};
    return r.var();
}

// 大端取 k 个字节；不足的按 0 补
uint32_t pick(const uint8_t *p, size_t n, size_t k)
{
    uint32_t v = 0;
    for (size_t i = 0; i < k; ++i)
        v = (v << 8) | (i < n ? p[i] : 0);
    return v;
}

// 嵌入 CMap 流里收集到的一条映射
struct Entry {
    uint32_t lo, hi, cid;
};

// 把按出现顺序收集的映射整理成升序、互不重叠的区段表（每项三个数：lo、hi、起始 CID）：
// 后出现的覆盖先出现的
std::vector<uint32_t> resolveOverrides(const std::vector<Entry> &in)
{
    const size_t n = in.size();
    std::vector<uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(),
                     [&](uint32_t a, uint32_t b) { return in[a].lo < in[b].lo; });

    std::vector<uint64_t> bounds; // 各段端点（hi + 1，避免 32 位回绕）
    bounds.reserve(2 * n);
    for (const Entry &e : in) {
        bounds.push_back(e.lo);
        bounds.push_back(uint64_t(e.hi) + 1);
    }
    std::sort(bounds.begin(), bounds.end());
    bounds.erase(std::unique(bounds.begin(), bounds.end()), bounds.end());

    std::vector<uint32_t> out;
    std::vector<uint32_t> active; // 覆盖着当前这一段的映射（出现序号，升序）
    size_t next = 0;
    for (size_t b = 0; b + 1 < bounds.size(); ++b) {
        const uint64_t lo = bounds[b], hi = bounds[b + 1] - 1;
        while (next < n && in[order[next]].lo <= lo) {
            const uint32_t id = order[next++];
            active.insert(std::upper_bound(active.begin(), active.end(), id), id);
        }
        active.erase(std::remove_if(active.begin(), active.end(),
                                    [&](uint32_t id) { return in[id].hi < lo; }),
                     active.end());
        if (active.empty())
            continue;
        const Entry &win = in[active.back()];
        const uint32_t cid = win.cid + static_cast<uint32_t>(lo - win.lo);
        // 与上一段首尾相接、CID 也连续：并成一段
        if (!out.empty()) {
            const size_t k = out.size() - 3;
            const uint64_t join = uint64_t(out[k + 1]) + 1;
            if (join == lo && uint64_t(out[k + 2]) + (lo - out[k]) == cid) {
                out[k + 1] = static_cast<uint32_t>(hi);
                continue;
            }
        }
        out.push_back(static_cast<uint32_t>(lo));
        out.push_back(static_cast<uint32_t>(hi));
        out.push_back(cid);
    }
    return out;
}

} // namespace

// 把预置表里的一项包成 CidMap（连同它引用的 CMap）；depth 防止坏数据里的循环引用
CidMap CidMap::wrapPredef(size_t tableIndex, int depth)
{
    const PredefEntry &e = predefinedTable()[tableIndex];
    CidMap m;
    m.mValid = true;
    m.mVertical = e.vertical;
    m.mCollection = e.collection;
    m.mStaticIndex = static_cast<int32_t>(tableIndex);
    m.mStaticCount = e.entryCount;
    m.mSpaces = e.spaces;
    if (e.parent >= 0 && size_t(e.parent) < predefinedTable().size() && depth < 16) {
        auto parent = std::make_shared<CidMap>(wrapPredef(size_t(e.parent), depth + 1));
        m.mParent = std::move(parent);
    }
    return m;
}

CidCollection cidCollectionFromOrdering(const std::string &ordering)
{
    static const struct {
        const char *name;
        CidCollection collection;
    } kKnown[] = {{"GB1", CidCollection::GB1},         {"CNS1", CidCollection::CNS1},
                  {"Japan1", CidCollection::Japan1},   {"Japan2", CidCollection::Japan2},
                  {"Korea1", CidCollection::Korea1}};
    for (const auto &k : kKnown) {
        if (endsWith(ordering, k.name))
            return k.collection;
    }
    return CidCollection::None;
}

uint32_t cidToUnicode(CidCollection collection, uint32_t cid)
{
    const size_t c = static_cast<size_t>(collection);
    if (c == 0 || c > 5)
        return 0;
    const std::vector<uint32_t> &values = unicodeTables()[c];
    return cid < values.size() ? values[cid] : 0;
}

// ---------- CidMap ----------

CidMap CidMap::identity(bool vertical)
{
    CidMap m;
    m.mValid = true;
    m.mVertical = vertical;
    m.mSpaces = {2, 0, 0xFFFF};
    m.mRanges = {0, 0xFFFFFFFFu, 0};
    return m;
}

bool CidMap::predefined(const std::string &name, CidMap *out)
{
    if (name == "Identity-H" || name == "Identity-V") {
        *out = identity(name == "Identity-V");
        return true;
    }
    const PredefEntry *e = findPredef(name);
    bool vertical = false;
    // 预置数据只收带映射的 X-H；竖排的 X-V 自身没有映射，只是引用 X-H 并声明竖排。
    // 查 X-V 时改查 X-H，再标成竖排
    const auto horizontalOf = [](const std::string &n) {
        return endsWith(n, "-V") ? n.substr(0, n.size() - 2) + "-H" : n;
    };
    if (!e && endsWith(name, "-V")) {
        const std::string horizontal = horizontalOf(name);
        e = findPredef(horizontal);
        if (!e && endsWith(horizontal, "-UTF8-H"))
            e = findPredef(horizontal.substr(0, horizontal.size() - 7) + "-UTF32-H");
        vertical = e != nullptr;
    }
    if (!e && endsWith(name, "-UTF8-H")) {
        // UniX-UTF8-H 与 UniX-UTF32-H 的映射相同，数据里只有后者
        e = findPredef(name.substr(0, name.size() - 7) + "-UTF32-H");
    }
    if (!e)
        return false;
    CidMap m = wrapPredef(size_t(e - predefinedTable().data()), 0);
    m.mScheme = schemeOfName(name);
    if (vertical)
        m.setVertical(true);
    *out = std::move(m);
    return true;
}

bool CidMap::parse(const std::string &text, CidMap *out)
{
    std::vector<std::string> toks;
    splitTokens(text, toks);

    CidMap m;
    std::string parentName;
    std::vector<Entry> entries;
    auto decimal = [](const std::string &tok, uint32_t *v) {
        if (tok.empty())
            return false;
        uint64_t acc = 0;
        for (char c : tok) {
            if (c < '0' || c > '9')
                return false;
            acc = acc * 10 + unsigned(c - '0');
        }
        *v = static_cast<uint32_t>(std::min<uint64_t>(acc, 0xFFFFFFFFull));
        return true;
    };
    auto inside = [&](size_t i, const char *end) {
        return i < toks.size() && toks[i] != end;
    };

    for (size_t i = 0; i < toks.size(); ++i) {
        const std::string &t = toks[i];
        const bool isRange = t == "begincidrange", isChar = t == "begincidchar",
                   isSpace = t == "begincodespacerange";
        if (!isRange && !isChar && !isSpace) {
            if (t == "/WMode" && i + 1 < toks.size())
                m.mVertical = toks[i + 1] == "1";
            else if (t == "/Ordering" && i + 1 < toks.size()) {
                // (GB1) 或 /GB1
                std::string o = toks[i + 1];
                if (!o.empty() && (o.front() == '(' || o.front() == '/')) {
                    o.erase(0, 1);
                    if (!o.empty() && o.back() == ')')
                        o.pop_back();
                }
                m.mCollection = cidCollectionFromOrdering(o);
            } else if (t == "usecmap" && i > 0 && !toks[i - 1].empty()
                       && toks[i - 1][0] == '/') {
                parentName = toks[i - 1].substr(1);
            }
            continue;
        }
        const char *end = isRange ? "endcidrange" : isChar ? "endcidchar" : "endcodespacerange";
        const size_t width = isSpace ? 2 : isRange ? 3 : 2;
        size_t j = i + 1;
        if (j < toks.size() && (toks[j].empty() || toks[j][0] != '<'))
            ++j; // 开头的数量记号
        for (; inside(j, end) && j + width <= toks.size(); j += width) {
            uint32_t a, b, c;
            if (isSpace) {
                if (hexTokenToInt(toks[j], &a) && hexTokenToInt(toks[j + 1], &b)) {
                    const size_t bytes = (toks[j].size() - 2 + 1) / 2;
                    if (bytes >= 1 && bytes <= 4) {
                        m.mSpaces.push_back(static_cast<uint32_t>(bytes));
                        m.mSpaces.push_back(a);
                        m.mSpaces.push_back(b);
                    }
                }
            } else if (isChar) {
                if (hexTokenToInt(toks[j], &a) && decimal(toks[j + 1], &c))
                    entries.push_back(Entry{a, a, c});
            } else if (hexTokenToInt(toks[j], &a) && hexTokenToInt(toks[j + 1], &b)
                       && decimal(toks[j + 2], &c)) {
                entries.push_back(Entry{a, b, c});
            }
        }
        i = j > i ? j - 1 : i;
    }

    // usecmap 引用预置 CMap：自己没定义的码位问它
    if (!parentName.empty() && parentName != "Identity") {
        auto parent = std::make_shared<CidMap>();
        if (CidMap::predefined(parentName, parent.get()))
            m.mParent = std::move(parent);
    }
    m.mRanges = resolveOverrides(entries);
    if (m.mSpaces.empty() && !m.mParent) {
        // 没有 codespace 段：按映射到的最大码位取一种等长的码
        uint32_t bytes = 2;
        for (size_t k = 0; k + 1 < m.mRanges.size(); k += 3) {
            uint32_t need = 1;
            for (uint32_t v = m.mRanges[k + 1]; v > 0xFF; v >>= 8)
                ++need;
            bytes = std::max(bytes, std::min<uint32_t>(need, 4));
        }
        m.mSpaces = {bytes, 0, bytes >= 4 ? 0xFFFFFFFFu : (1u << (8 * bytes)) - 1};
    }
    if (m.mRanges.empty() && !m.mParent)
        return false;
    m.mValid = true;
    // 码空间按字节数升序（取码时从短到长试）
    for (size_t a = 0; a + 3 <= m.mSpaces.size(); a += 3) {
        for (size_t b = a + 3; b + 3 <= m.mSpaces.size(); b += 3) {
            if (m.mSpaces[b] < m.mSpaces[a]) {
                std::swap(m.mSpaces[a], m.mSpaces[b]);
                std::swap(m.mSpaces[a + 1], m.mSpaces[b + 1]);
                std::swap(m.mSpaces[a + 2], m.mSpaces[b + 2]);
            }
        }
    }
    *out = std::move(m);
    return true;
}

CidCollection CidMap::collection() const
{
    if (mCollection != CidCollection::None || !mParent)
        return mCollection;
    return mParent->collection();
}

const std::vector<uint32_t> *CidMap::spaces() const
{
    for (const CidMap *m = this;; m = m->mParent.get()) {
        if (!m->mSpaces.empty() || !m->mParent)
            return &m->mSpaces;
    }
}

int CidMap::nextCode(const uint8_t *p, size_t n, uint32_t *code) const
{
    if (!mValid || n == 0)
        return 0;
    switch (mScheme) {
    case Scheme::Ucs2:
        *code = pick(p, n, 2);
        return int(std::min<size_t>(n, 2));
    case Scheme::Utf32:
        *code = pick(p, n, 4);
        return int(std::min<size_t>(n, 4));
    case Scheme::Utf16: {
        const uint32_t hi = pick(p, n, 2);
        if (hi >= 0xD800 && hi <= 0xDBFF && n >= 4) {
            const uint32_t lo = pick(p + 2, n - 2, 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                *code = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
                return 4;
            }
        }
        *code = hi; // 落单的代理项：查不到映射
        return int(std::min<size_t>(n, 2));
    }
    case Scheme::Utf8: {
        const uint8_t b = p[0];
        *code = b;
        const int len = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3
                                    : (b & 0xF8) == 0xF0 ? 4 : 0;
        if (len == 0 || n < size_t(len))
            return 1;
        uint32_t v = b & (0xFFu >> len);
        for (int i = 1; i < len; ++i) {
            if ((p[i] & 0xC0) != 0x80)
                return 1;
            v = (v << 6) | (p[i] & 0x3F);
        }
        // 过长编码、代理区、超出 Unicode 范围的序列都按非法处理
        static const uint32_t kLeast[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (v < kLeast[len] || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF))
            return 1;
        *code = v;
        return len;
    }
    case Scheme::Plain:
        break;
    }

    // 按码空间：先看有没有正好落进的区间（字节数从短到长）
    const std::vector<uint32_t> &sp = *spaces();
    for (size_t k = 0; k + 2 < sp.size(); k += 3) {
        if (size_t(sp[k]) > n)
            break;
        const uint32_t v = pick(p, n, sp[k]);
        if (v >= sp[k + 1] && v <= sp[k + 2]) {
            *code = v;
            return int(sp[k]);
        }
    }
    // 没有：看能不能当某个更长码的前缀（末尾被截断的码，缺的字节按 0 补），从长到短
    for (size_t k = sp.size() >= 3 ? sp.size() - 3 : 0; k + 3 > 0; k -= 3) {
        const size_t have = std::min<size_t>(n, sp[k]);
        const uint32_t v = pick(p, n, have); // 只看已有的字节
        const unsigned drop = unsigned((sp[k] - have) * 8);
        const uint32_t lo = sp[k + 1] >> drop, hi = sp[k + 2] >> drop;
        if (v >= lo && v <= hi) {
            *code = pick(p, n, sp[k]); // 缺的字节按 0 补齐整个码
            return int(have);
        }
        if (k < 3)
            break;
    }
    *code = p[0]; // 码空间之外：只取这一个字节
    return 1;
}

uint32_t CidMap::lookup(uint32_t code) const
{
    if (mStaticIndex >= 0) {
        // 预置表：条目留在静态数据里，二分到组后在组内顺序找
        const PredefEntry &e = predefinedTable()[size_t(mStaticIndex)];
        uint32_t group = 0;
        if (e.groupCount > 1) {
            uint32_t lo = 0, hi = e.groupCount; // 组 [lo, hi) 里找
            while (hi - lo > 1) {
                const uint32_t mid = lo + (hi - lo) / 2;
                if (groupLo(e, mid) <= code)
                    lo = mid;
                else
                    hi = mid;
            }
            group = lo;
        }
        Reader r{e.entries + (e.groupCount ? bytesU32(e.groups + 4 * group) : 0)};
        // 没有索引的小表从头扫到尾
        const uint32_t begin = group * kGroupSize;
        const uint32_t end = e.groupCount ? std::min(e.entryCount, begin + kGroupSize) : e.entryCount;
        uint32_t prevHi = 0;
        int32_t prevCid = 0;
        for (uint32_t i = begin; i < end; ++i) {
            const bool head = i % kGroupSize == 0;
            const uint32_t lo = head ? r.var() : prevHi + 1 + r.var();
            const int32_t cid = head ? static_cast<int32_t>(r.var())
                                     : prevCid + Reader::expand(r.var());
            const uint32_t hi = lo + r.var();
            if (code < lo)
                break;
            if (code <= hi)
                return cid ? static_cast<uint32_t>(cid) + (code - lo) : 0;
            prevHi = hi;
            prevCid = cid;
        }
        return mParent ? mParent->lookup(code) : 0;
    }
    // 嵌入 / Identity：区段表二分
    const size_t count = mRanges.size() / 3;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (mRanges[mid * 3] <= code)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return mParent ? mParent->lookup(code) : 0;
    const size_t k = (lo - 1) * 3;
    if (code > mRanges[k + 1])
        return mParent ? mParent->lookup(code) : 0;
    // 映射到 CID 0 的条目只为取消被引用 CMap 的映射；没有引用者时 CID 0 是普通值
    // （Identity 的映射就从 0 起）
    const uint32_t cid = mRanges[k + 2];
    return cid == 0 && mParent ? 0 : cid + (code - mRanges[k]);
}

uint32_t CidMap::cidOf(uint32_t code) const
{
    return mValid ? lookup(code) : 0;
}

// ---------- Utf32Map ----------

const std::u32string *Utf32Map::lookup(uint32_t code) const
{
    auto it = mMap.find(code);
    return it == mMap.end() ? nullptr : &it->second;
}

void Utf32Map::put(uint32_t code, std::u32string text)
{
    mMap[code] = std::move(text);
}

void Utf32Map::putRising(uint32_t lo, uint32_t hi, char32_t base)
{
    for (uint32_t c = lo; c <= hi; ++c) {
        mMap[c] = std::u32string(1, static_cast<char32_t>(base + (c - lo)));
        if (c == 0xFFFFFFFF)
            break;
    }
}

bool Utf32Map::parse(const std::string &text, Utf32Map &out)
{
    std::vector<std::string> toks;
    splitTokens(text, toks);

    for (size_t i = 0; i < toks.size(); ++i) {
        if (toks[i] == "beginbfchar") {
            size_t j = i + 1;
            while (j + 1 < toks.size() && toks[j] != "endbfchar") {
                uint32_t src;
                std::u32string dst;
                if (hexTokenToInt(toks[j], &src) && hexTokenToUtf32(toks[j + 1], dst))
                    out.put(src, dst);
                j += 2;
            }
        } else if (toks[i] == "beginbfrange") {
            size_t j = i + 1;
            while (j + 2 < toks.size() && toks[j] != "endbfrange") {
                uint32_t lo, hi;
                std::u32string dst;
                if (!hexTokenToInt(toks[j], &lo) || !hexTokenToInt(toks[j + 1], &hi)) {
                    ++j; // 不认识的条目：跳过一个记号再试
                    continue;
                }
                const std::string &dest = toks[j + 2];
                if (!dest.empty() && dest[0] == '[') {
                    // 数组形式 [ <u1> <u2> … ]：第 i 项给码位 lo + i。方括号与相邻元素之间
                    // 常常没有空格（"[<0054>"、"<0049>]"），这里按字符处理边界
                    size_t k = j + 2;
                    uint32_t c = lo;
                    bool closed = false;
                    while (k < toks.size() && toks[k] != "endbfrange" && !closed) {
                        std::string item = toks[k];
                        if (k == j + 2)
                            item.erase(0, 1); // 去掉开头的 '['
                        if (!item.empty() && item.back() == ']') {
                            item.pop_back();
                            closed = true;
                        }
                        if (hexTokenToUtf32(item, dst)) {
                            if (c <= hi)
                                out.put(c, dst);
                            ++c;
                        }
                        ++k;
                    }
                    j = k;
                    continue;
                }
                if (hexTokenToUtf32(dest, dst)) {
                    if (dst.size() == 1)
                        out.putRising(lo, hi, dst[0]);
                    else if (lo == hi)
                        out.put(lo, dst);
                }
                j += 3;
            }
        }
    }
    return !out.mMap.empty();
}

bool loadToUnicodeMap(DocumentCtx *ctx, const PdfVar &toUnicodeVar, Utf32Map &out)
{
    PdfVar v = ctx->resolve(toUnicodeVar);
    StreamPayload *sp = varAsStream(v);
    if (!sp)
        return false;
    // 按流字典的过滤器解码（ToUnicode 流几乎总带 FlateDecode）
    std::vector<uint8_t> data;
    if (!decodeStreamBytes(ctx, *sp, data))
        return false;
    std::string text(reinterpret_cast<const char *>(data.data()), data.size());
    return Utf32Map::parse(text, out);
}

} // namespace dpeng
