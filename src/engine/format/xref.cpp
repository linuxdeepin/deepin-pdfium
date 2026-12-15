// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "xref.h"

#include <algorithm>
#include <cstring>

#include "base/bytesrc.h"
#include "filters/streamdec.h"
#include "lexio.h"

namespace dpeng {

namespace {

const size_t Npos = static_cast<size_t>(-1);

// 尾部搜索窗口：startxref 通常紧邻文件末尾
constexpr size_t kTailWindow = 2048;
constexpr int kMaxRevDepth = 32;

inline bool isWs(uint8_t c)
{
    return c == 0x00 || c == 0x09 || c == 0x0a || c == 0x0c || c == 0x0d || c == 0x20;
}

inline bool isDigit(uint8_t c) { return c >= '0' && c <= '9'; }

size_t findBytes(const ByteSource &src, const char *needle, size_t from)
{
    const size_t nlen = std::strlen(needle);
    if (from >= src.size() || nlen == 0)
        return Npos;
    const uint8_t *base = src.ptr();
    const uint8_t *hit = std::search(base + from, base + src.size(), needle, needle + nlen,
                                     [](uint8_t a, char b) { return a == static_cast<uint8_t>(b); });
    return hit == base + src.size() ? Npos : static_cast<size_t>(hit - base);
}

// 解码交叉引用流的字节（按流字典的过滤器与预测器参数）
bool decodeXrefStream(const ByteSource &src, const StreamPayload &sp,
                      std::vector<uint8_t> &out, DocumentCtx * /*ctx*/)
{
    std::vector<uint8_t> raw;
    raw.resize(sp.rawEnd > sp.rawBegin ? sp.rawEnd - sp.rawBegin : 0);
    src.copyTo(sp.rawBegin, raw.size(), raw.data());

    FilterChain chain = streamFilterChain(nullptr, sp.dict);
    std::vector<uint8_t> cur;
    cur.swap(raw);
    std::vector<uint8_t> next;
    for (size_t i = 0; i < chain.names.size(); ++i) {
        if (!applyOneFilter(chain.names[i], cur.data(), cur.size(), chain.parms[i], nullptr, next))
            return false;
        cur.swap(next);
        next.clear();
    }
    out.swap(cur);
    return true;
}

} // namespace

XrefTable::XrefTable() = default;

bool XrefTable::build(const ByteSource &src)
{
    if (src.size() < 8)
        return false;

    size_t winStart = src.size() > kTailWindow ? src.size() - kTailWindow : 0;
    size_t kw = src.findStartxrefBackward(winStart, src.size());
    if (kw == Npos)
        return false;

    LexReader r(src, kw);
    LexToken head = r.next(); // startxref
    LexToken num = r.next();
    if (head.kind != LexToken::Kind::Keyword || head.s != "startxref"
        || num.kind != LexToken::Kind::Integer || num.i < 0)
        return false;
    size_t xrefOff = static_cast<size_t>(num.i);
    if (xrefOff >= src.size())
        return false;

    return loadRevision(src, xrefOff, 0);
}

bool XrefTable::loadRevision(const ByteSource &src, size_t xrefOff, int depth)
{
    if (depth > kMaxRevDepth)
        return false;
    if (m_seenOffsets.count(xrefOff))
        return true; // /Prev 环：按已处理跳过
    m_seenOffsets.insert(xrefOff);
    ++m_revStamp;

    LexReader r(src, xrefOff);
    LexToken head = r.next();
    if (head.kind == LexToken::Kind::Keyword && head.s == "xref")
        return parseClassicTable(src, xrefOff, depth);
    if (head.kind == LexToken::Kind::Integer)
        return parseStreamXref(src, xrefOff, depth);
    return false;
}

bool XrefTable::parseClassicTable(const ByteSource &src, size_t off, int depth)
{
    LexReader r(src, off);
    LexToken kw = r.next(); // xref
    if (kw.kind != LexToken::Kind::Keyword || kw.s != "xref")
        return false;

    // 各段 "起始编号 条数" 与其后的条目。段首（或条目）位置上读到的不是编号，就是表
    // 结束了：多半是 trailer 关键字（个别制作工具漏写它，直接是字典）。记下这个记号，
    // 下面从它接着找 trailer
    LexToken stop;
    while (true) {
        LexToken first = r.next();
        if (first.kind != LexToken::Kind::Integer) {
            stop = first;
            break;
        }
        LexToken count = r.next();
        if (count.kind != LexToken::Kind::Integer || count.i < 0) {
            stop = count;
            break;
        }

        uint32_t num = static_cast<uint32_t>(first.i);
        const int64_t cnt = count.i;
        bool ended = false;
        for (int64_t i = 0; i < cnt; ++i) {
            // 条目 "nnnnnnnnnn ggggg n\r\n"：优先定长，失败回退词法
            size_t p = r.pos();
            const uint8_t *row = src.ptrAt(p);
            bool fixed = false;
            if (row && p + 20 <= src.size()) {
                bool ok = row[10] == ' ' && row[16] == ' '
                          && (row[17] == 'n' || row[17] == 'f')
                          && (row[18] == '\r' || row[18] == '\n');
                for (int k = 0; k < 10 && ok; ++k)
                    if (!isDigit(row[k]))
                        ok = false;
                for (int k = 11; k < 16 && ok; ++k)
                    if (!isDigit(row[k]))
                        ok = false;
                if (ok) {
                    size_t objOff = 0;
                    for (int k = 0; k < 10; ++k)
                        objOff = objOff * 10 + (row[k] - '0');
                    uint16_t gen = 0;
                    for (int k = 11; k < 16; ++k)
                        gen = static_cast<uint16_t>(gen * 10 + (row[k] - '0'));
                    XrefSlot s;
                    s.gen = gen;
                    if (row[17] == 'n') {
                        s.loc = XrefSlot::Loc::AtOffset;
                        s.offset = objOff;
                    } else {
                        s.loc = XrefSlot::Loc::Free;
                    }
                    putRevision(num, s);
                    // \r\n 为 20 字节；单 EOL 为 19 字节
                    r.setPos(p + ((row[18] == '\r' && row[19] == '\n') ? 20 : 19));
                    fixed = true;
                }
            }
            if (!fixed) {
                LexToken a = r.next();
                if (a.kind != LexToken::Kind::Integer) {
                    stop = a;
                    ended = true;
                    break;
                }
                LexToken g = r.next();
                LexToken t = r.next();
                XrefSlot s;
                if (g.kind == LexToken::Kind::Integer)
                    s.gen = static_cast<uint16_t>(g.i);
                if (t.kind == LexToken::Kind::Keyword && t.s == "n") {
                    s.loc = XrefSlot::Loc::AtOffset;
                    s.offset = static_cast<size_t>(a.i);
                } else {
                    s.loc = XrefSlot::Loc::Free;
                }
                putRevision(num, s);
            }
            ++num;
        }
        if (ended)
            break;
    }

    // trailer（本节自己的那一本：后续的 /XRefStm、/Prev 都从它取。
    // 不能用合并后的 m_trailer——那是最新修订的 trailer，它的 /Prev 每次都是同一个值）
    LexToken tk = stop;
    if (tk.kind == LexToken::Kind::Keyword && tk.s == "trailer")
        tk = r.next();
    std::shared_ptr<PdfDict> section;
    if (tk.kind == LexToken::Kind::DictOpen) {
        r.pushBack(tk);
        PdfVar tv = parseTopLevelObject(r);
        if (auto d = varAsDict(tv))
            section = std::make_shared<PdfDict>(*d); // 拷贝，脱离栈上 variant
    }
    if (!section)
        return false;
    mergeTrailer(section);

    // 混合修订：经典表引用的 XRefStm 交叉流（先于 /Prev 处理）
    const PdfVar *xrefStm = dictGet(section.get(), "XRefStm");
    int64_t stmOff = varInteger(xrefStm ? *xrefStm : PdfVar(), -1);
    if (stmOff >= 0 && static_cast<size_t>(stmOff) < src.size())
        parseStreamXref(src, static_cast<size_t>(stmOff), depth + 1);

    const PdfVar *prev = dictGet(section.get(), "Prev");
    int64_t prevOff = varInteger(prev ? *prev : PdfVar(), -1);
    if (prevOff >= 0 && static_cast<size_t>(prevOff) < src.size())
        loadRevision(src, static_cast<size_t>(prevOff), depth + 1);
    return true;
}

bool XrefTable::parseStreamXref(const ByteSource &src, size_t off, int depth)
{
    LexReader r(src, off);
    LexToken num = r.next();
    LexToken gen = r.next();
    LexToken kw = r.next();
    if (num.kind != LexToken::Kind::Integer || kw.kind != LexToken::Kind::Keyword || kw.s != "obj")
        return false;

    PdfVar obj = parseTopLevelObject(r);
    StreamPayload *sp = varAsStream(obj);
    if (!sp)
        return false;

    std::vector<uint8_t> data;
    if (!decodeXrefStream(src, *sp, data, nullptr)) // 对象表尚未建成，无文档上下文
        return false;

    const PdfVar *wv = dictGet(&sp->dict, "W");
    const PdfArray *wArr = wv ? varAsArray(*wv) : nullptr;
    if (!wArr || wArr->items.size() < 3)
        return false;
    size_t w[3] = {static_cast<size_t>(varInteger(wArr->items[0], 0)),
                   static_cast<size_t>(varInteger(wArr->items[1], 0)),
                   static_cast<size_t>(varInteger(wArr->items[2], 0))};
    size_t rowLen = w[0] + w[1] + w[2];
    if (rowLen == 0)
        return false;

    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    const PdfVar *iv = dictGet(&sp->dict, "Index");
    if (const PdfArray *ia = iv ? varAsArray(*iv) : nullptr) {
        for (size_t k = 0; k + 1 < ia->items.size(); k += 2)
            ranges.emplace_back(static_cast<uint32_t>(varInteger(ia->items[k], 0)),
                                static_cast<uint32_t>(varInteger(ia->items[k + 1], 0)));
    }
    if (ranges.empty())
        ranges.emplace_back(0, static_cast<uint32_t>(dictInteger(&sp->dict, "Size", 0)));

    auto readField = [&data](size_t &cursor, size_t width) -> uint64_t {
        uint64_t v = 0;
        for (size_t k = 0; k < width; ++k)
            v = (v << 8) | (cursor + k < data.size() ? data[cursor + k] : 0);
        cursor += width;
        return v;
    };

    size_t cursor = 0;
    for (auto &rg : ranges) {
        if (cursor + rowLen > data.size() && !ranges.empty())
            break; // 数据不足：截断容错
        for (uint32_t i = 0; i < rg.second; ++i) {
            if (cursor + rowLen > data.size())
                break;
            uint64_t type = w[0] ? readField(cursor, w[0]) : 1;
            uint64_t f2 = readField(cursor, w[1]);
            uint64_t f3 = readField(cursor, w[2]);
            XrefSlot s;
            if (type == 1) {
                s.loc = XrefSlot::Loc::AtOffset;
                s.offset = static_cast<size_t>(f2);
                s.gen = static_cast<uint16_t>(f3);
            } else if (type == 2) {
                s.loc = XrefSlot::Loc::InStream;
                s.holder = static_cast<uint32_t>(f2);
                s.slotIdx = static_cast<uint32_t>(f3);
            } else {
                s.loc = XrefSlot::Loc::Free;
            }
            putRevision(rg.first + i, s);
        }
    }

    // /Prev 取本节流字典里的（不是合并后的最新修订 trailer）
    auto section = std::make_shared<PdfDict>(sp->dict);
    mergeTrailer(section);
    const PdfVar *prev = dictGet(section.get(), "Prev");
    int64_t prevOff = varInteger(prev ? *prev : PdfVar(), -1);
    if (prevOff >= 0 && static_cast<size_t>(prevOff) < src.size())
        loadRevision(src, static_cast<size_t>(prevOff), depth + 1);
    return true;
}

void XrefTable::mergeTrailer(std::shared_ptr<PdfDict> candidate)
{
    if (!candidate)
        return;
    if (!m_trailer) {
        m_trailer = std::move(candidate);
        return;
    }
    // 最新修订缺失关键项时从旧修订回退补齐（/ID 在增量文档中常只出现一次）
    PdfDict *cur = m_trailer.get();
    for (const char *key : {"Root", "ID", "Info"}) {
        if (!dictGet(cur, key)) {
            if (const PdfVar *v = dictGet(candidate.get(), key))
                cur->set(key, *v);
        }
    }
}

bool XrefTable::repair(const ByteSource &src)
{
    // 全文件扫描 "N G obj"
    size_t pos = 0;
    while (true) {
        size_t hit = findBytes(src, "obj", pos);
        if (hit == Npos)
            break;
        pos = hit + 3;

        // "obj" 后应跟空白/分隔符（排除 "objJ" 类内容流误报）
        if (!isWs(src.byteAt(hit + 3)))
            continue;

        // 从 obj 向前回读 gen、num 两个整数；q 最终停在 num 数字串起点
        size_t q = hit;
        auto readBackInt = [&src, &q]() -> int64_t {
            while (q > 0 && isWs(src.byteAt(q - 1)))
                --q;
            size_t end = q;
            while (q > 0 && isDigit(src.byteAt(q - 1)))
                --q;
            if (q == end)
                return -1;
            int64_t v = 0, scale = 1;
            for (size_t k = end; k > q; --k) {
                v += (src.byteAt(k - 1) - '0') * scale;
                scale *= 10;
            }
            return v;
        };
        int64_t gen = readBackInt();
        if (gen < 0 || gen > 0xffff)
            continue;
        int64_t num = readBackInt();
        if (num <= 0 || num > 0x7ffffff)
            continue;

        XrefSlot s;
        s.loc = XrefSlot::Loc::AtOffset;
        s.offset = q;
        s.gen = static_cast<uint16_t>(gen);
        put(static_cast<uint32_t>(num), s);
    }

    if (m_slots.empty())
        return false;

    // trailer：优先 "trailer" 后的字典，否则找 /Type /Catalog 对象构造
    size_t tkw = findBytes(src, "trailer", 0);
    while (tkw != Npos && !m_trailer) {
        LexReader r(src, tkw);
        LexToken t = r.next();
        if (t.kind == LexToken::Kind::Keyword && t.s == "trailer") {
            PdfVar tv = parseTopLevelObject(r);
            if (auto d = varAsDict(tv))
                m_trailer = std::make_shared<PdfDict>(*d);
        }
        if (!m_trailer)
            tkw = findBytes(src, "trailer", tkw + 7);
    }

    if (!m_trailer) {
        auto t = std::make_shared<PdfDict>();
        for (auto &kv : m_slots) {
            LexReader r(src, kv.second.offset);
            if (r.next().kind != LexToken::Kind::Integer)
                continue;
            PdfVar obj = parseTopLevelObject(r); // 跳过 "N G" 后的 obj + 对象体
            const PdfDict *d = varAsDict(obj);
            const std::string *type = d ? dictNameText(d, "Type") : nullptr;
            if (type && *type == "Catalog") {
                t->set("Root", makeRef(kv.first));
                break;
            }
        }
        if (t->find("Root"))
            m_trailer = std::move(t);
    }

    m_repaired = true;
    return m_trailer != nullptr;
}

void XrefTable::adoptCompressed(const XrefTable &built)
{
    for (const auto &kv : built.m_slots)
        if (kv.second.loc == XrefSlot::Loc::InStream)
            put(kv.first, kv.second);
    if (built.m_trailer)
        m_trailer = built.m_trailer;
    m_repaired = true;
}

void XrefTable::fillMissing(const ByteSource &src)
{
    // 与 repair 同样的扫描，但只收表里没有的对象
    const size_t before = m_slots.size();
    size_t pos = 0;
    while (true) {
        size_t hit = findBytes(src, "obj", pos);
        if (hit == Npos)
            break;
        pos = hit + 3;
        if (!isWs(src.byteAt(hit + 3)))
            continue;
        size_t q = hit;
        auto readBackInt = [&src, &q]() -> int64_t {
            while (q > 0 && isWs(src.byteAt(q - 1)))
                --q;
            size_t end = q;
            while (q > 0 && isDigit(src.byteAt(q - 1)))
                --q;
            if (q == end)
                return -1;
            int64_t v = 0, scale = 1;
            for (size_t k = end; k > q; --k) {
                v += (src.byteAt(k - 1) - '0') * scale;
                scale *= 10;
            }
            return v;
        };
        int64_t gen = readBackInt();
        if (gen < 0 || gen > 0xffff)
            continue;
        int64_t num = readBackInt();
        if (num <= 0 || num > 0x7ffffff)
            continue;
        if (m_slots.count(static_cast<uint32_t>(num)))
            continue;
        XrefSlot s;
        s.loc = XrefSlot::Loc::AtOffset;
        s.offset = q;
        s.gen = static_cast<uint16_t>(gen);
        put(static_cast<uint32_t>(num), s);
    }
    m_filled = m_slots.size() != before;
}

const XrefSlot *XrefTable::slot(uint32_t num) const
{
    auto it = m_slots.find(num);
    return it == m_slots.end() ? nullptr : &it->second;
}

void XrefTable::putRevision(uint32_t num, const XrefSlot &s)
{
    auto it = m_slots.find(num);
    if (it != m_slots.end() && it->second.rev != m_revStamp)
        return; // 已有更新的修订给出该对象
    XrefSlot entry = s;
    entry.rev = m_revStamp;
    put(num, entry);
}

void XrefTable::put(uint32_t num, const XrefSlot &s)
{
    auto it = m_slots.find(num);
    if (it == m_slots.end())
        m_slots.emplace(num, s);
    else
        it->second = s;
    if (num > m_maxObj)
        m_maxObj = num;
}

} // namespace dpeng
