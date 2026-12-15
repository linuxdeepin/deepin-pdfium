// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "pdfvar.h"

#include <algorithm>
#include <cstring>
#include <functional>

#include "lexio.h"

namespace dpeng {

const PdfVar *PdfDict::find(const std::string &key) const
{
    for (auto &kv : entries) {
        if (kv.first == key)
            return &kv.second;
    }
    return nullptr;
}

PdfVar *PdfDict::find(const std::string &key)
{
    for (auto &kv : entries) {
        if (kv.first == key)
            return &kv.second;
    }
    return nullptr;
}

void PdfDict::set(const std::string &key, PdfVar v)
{
    for (auto &kv : entries) {
        if (kv.first == key) {
            kv.second = std::move(v);
            return;
        }
    }
    entries.emplace_back(key, std::move(v));
}

void PdfDict::remove(const std::string &key)
{
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (it->first == key) {
            entries.erase(it);
            return;
        }
    }
}

double varNumber(const PdfVar &v, double fallback)
{
    if (auto i = std::get_if<int64_t>(&v))
        return static_cast<double>(*i);
    if (auto d = std::get_if<double>(&v))
        return *d;
    if (auto b = std::get_if<bool>(&v))
        return *b ? 1.0 : 0.0;
    return fallback;
}

int64_t varInteger(const PdfVar &v, int64_t fallback)
{
    if (auto i = std::get_if<int64_t>(&v))
        return *i;
    if (auto d = std::get_if<double>(&v))
        return static_cast<int64_t>(*d);
    if (auto b = std::get_if<bool>(&v))
        return *b ? 1 : 0;
    return fallback;
}

PdfVar makeNull()
{
    return PdfVar();
}

const PdfVar *dictGet(const PdfDict *d, const char *key)
{
    return d ? d->find(key) : nullptr;
}

PdfVar *dictGetMut(PdfDict *d, const char *key)
{
    return d ? d->find(key) : nullptr;
}

double dictNumber(const PdfDict *d, const char *key, double fallback)
{
    const PdfVar *v = dictGet(d, key);
    return v ? varNumber(*v, fallback) : fallback;
}

int64_t dictInteger(const PdfDict *d, const char *key, int64_t fallback)
{
    const PdfVar *v = dictGet(d, key);
    return v ? varInteger(*v, fallback) : fallback;
}

const std::string *dictNameText(const PdfDict *d, const char *key)
{
    const PdfVar *v = dictGet(d, key);
    if (!v)
        return nullptr;
    const PdfName *n = varAsName(*v);
    return n ? &n->text : nullptr;
}

const std::string *dictStrBytes(const PdfDict *d, const char *key)
{
    const PdfVar *v = dictGet(d, key);
    if (!v)
        return nullptr;
    const ByteStr *s = varAsStr(*v);
    return s ? &s->bytes : nullptr;
}

namespace {

const size_t Npos = static_cast<size_t>(-1);

size_t findBytes(const ByteSource &src, const char *needle, size_t from)
{
    const size_t nlen = std::strlen(needle);
    if (from >= src.size() || nlen == 0)
        return Npos;
    const uint8_t *base = src.ptr();
    const uint8_t *hit = std::search(base + from, base + src.size(),
                                     needle, needle + nlen,
                                     [](uint8_t a, char b) { return a == static_cast<uint8_t>(b); });
    return hit == base + src.size() ? Npos : static_cast<size_t>(hit - base);
}

bool looksLikeEndstream(const ByteSource &src, size_t at)
{
    const char kw[] = "endstream";
    const size_t klen = sizeof(kw) - 1;
    if (at + klen > src.size())
        return false;
    return std::memcmp(src.ptrAt(at), kw, klen) == 0;
}

// 流原始数据定位：优先信任 /Length，失败则扫描 endstream 并回退行结束符
bool readStreamBody(LexReader &r, const PdfDict &dict, StreamPayload &sp)
{
    const ByteSource &src = r.source();
    size_t p = r.pos();

    // 跳过 stream 关键字后的行结束符（容忍多余空格）
    std::function<size_t(size_t)> skipEol = [&src, &skipEol](size_t q) -> size_t {
        uint8_t c = src.byteAt(q);
        if (c == '\r') {
            ++q;
            if (src.byteAt(q) == '\n')
                ++q;
        } else if (c == '\n') {
            ++q;
        } else if (c == ' ') {
            ++q;
            return skipEol(q);
        }
        return q;
    };
    p = skipEol(p);
    sp.rawBegin = p;

    const PdfVar *lenv = dict.find("Length");
    if (lenv && (std::holds_alternative<int64_t>(*lenv) || std::holds_alternative<double>(*lenv))) {
        int64_t len = varInteger(*lenv, -1);
        if (len >= 0 && sp.rawBegin + static_cast<size_t>(len) <= src.size()) {
            size_t end = sp.rawBegin + static_cast<size_t>(len);
            size_t verify = src.skipSpace(end);
            if (looksLikeEndstream(src, verify)) {
                sp.rawEnd = end;
                r.setPos(verify + 9);
                return true;
            }
        }
    }

    size_t found = findBytes(src, "endstream", sp.rawBegin);
    if (found == Npos) { // 病态：无 endstream，吃掉剩余
        sp.rawEnd = src.size();
        r.setPos(src.size());
        return true;
    }
    size_t dataEnd = found;
    if (dataEnd > sp.rawBegin) {
        uint8_t prev = src.byteAt(dataEnd - 1);
        if (prev == '\n' || prev == '\r') {
            --dataEnd;
            if (dataEnd > sp.rawBegin && src.byteAt(dataEnd - 1) == '\r'
                && prev == '\n')
                --dataEnd;
        }
    }
    sp.rawEnd = dataEnd;
    r.setPos(found + 9);
    return true;
}

bool parseArrayItems(LexReader &r, PdfArray &arr);
bool parseDictEntries(LexReader &r, PdfDict &dict);

// 字典或流之后追加流判定，返回 true 表示 value 已被替换为流对象
bool tryReadStreamAfter(LexReader &r, PdfVar &value)
{
    LexToken after = r.next();
    if (after.kind == LexToken::Kind::Keyword && after.s == "stream") {
        auto sp = std::make_shared<StreamPayload>();
        sp->dict = *std::get<std::shared_ptr<PdfDict>>(value);
        if (!readStreamBody(r, sp->dict, *sp))
            return false;
        value = PdfVar(std::move(sp));
        return true;
    }
    if (after.kind == LexToken::Kind::End)
        return true; // 结束不是错误，仅无流
    r.pushBack(after);
    return true;
}

bool parseDictEntries(LexReader &r, PdfDict &dict)
{
    while (true) {
        LexToken key = r.next();
        if (key.kind == LexToken::Kind::DictClose)
            return true;
        if (key.kind == LexToken::Kind::End)
            return false;

        if (key.kind != LexToken::Kind::Name)
            continue; // 病态键：跳过该记号

        LexToken vtok = r.next();
        if (vtok.kind == LexToken::Kind::End)
            return false;

        PdfVar value = makeNull();
        bool have = true;
        if (vtok.kind == LexToken::Kind::ArrayOpen) {
            auto arr = std::make_shared<PdfArray>();
            if (!parseArrayItems(r, *arr))
                return false;
            value = PdfVar(std::move(arr));
        } else if (vtok.kind == LexToken::Kind::DictOpen) {
            auto sub = std::make_shared<PdfDict>();
            if (!parseDictEntries(r, *sub))
                return false;
            value = PdfVar(std::move(sub));
            if (!tryReadStreamAfter(r, value))
                return false;
        } else if (vtok.kind == LexToken::Kind::Integer) {
            LexToken g = r.next();
            if (g.kind == LexToken::Kind::Integer) {
                LexToken kw = r.next();
                if (kw.kind == LexToken::Kind::Keyword && kw.s == "R") {
                    value = PdfVar(RawRef{static_cast<uint32_t>(vtok.i),
                                          static_cast<uint16_t>(g.i)});
                } else {
                    if (kw.kind != LexToken::Kind::End)
                        r.pushBack(kw);
                    r.pushBack(g);
                    value = PdfVar(vtok.i);
                }
            } else {
                if (g.kind != LexToken::Kind::End)
                    r.pushBack(g);
                value = PdfVar(vtok.i);
            }
        } else if (vtok.kind == LexToken::Kind::Real) {
            value = PdfVar(vtok.d);
        } else if (vtok.kind == LexToken::Kind::Str) {
            value = PdfVar(ByteStr{vtok.s});
        } else if (vtok.kind == LexToken::Kind::Name) {
            value = PdfVar(PdfName{vtok.s});
        } else if (vtok.kind == LexToken::Kind::Keyword) {
            if (vtok.s == "true")
                value = PdfVar(true);
            else if (vtok.s == "false")
                value = PdfVar(false);
            else if (vtok.s == "null")
                value = makeNull();
            else
                have = false; // 未知关键词：丢弃该键
        } else {
            have = false;
        }

        if (have)
            dict.entries.emplace_back(key.s, std::move(value));
    }
}

bool parseArrayItems(LexReader &r, PdfArray &arr)
{
    while (true) {
        LexToken t = r.next();
        if (t.kind == LexToken::Kind::ArrayClose)
            return true;
        if (t.kind == LexToken::Kind::DictClose) {
            // 数组里读到字典的结尾：数组自己少了 "]"，到这里为止，把 ">>" 留给外层的字典
            // （数组里合法嵌套的字典由下面递归解析，自己吃掉它的 ">>"，走不到这里）
            r.pushBack(t);
            return true;
        }
        if (t.kind == LexToken::Kind::End)
            return false;

        if (t.kind == LexToken::Kind::ArrayOpen) {
            auto sub = std::make_shared<PdfArray>();
            if (!parseArrayItems(r, *sub))
                return false;
            arr.items.emplace_back(std::move(sub));
        } else if (t.kind == LexToken::Kind::DictOpen) {
            auto sub = std::make_shared<PdfDict>();
            if (!parseDictEntries(r, *sub))
                return false;
            PdfVar v(std::move(sub));
            if (!tryReadStreamAfter(r, v))
                return false;
            arr.items.emplace_back(std::move(v));
        } else if (t.kind == LexToken::Kind::Integer) {
            LexToken g = r.next();
            if (g.kind == LexToken::Kind::Integer) {
                LexToken kw = r.next();
                if (kw.kind == LexToken::Kind::Keyword && kw.s == "R") {
                    arr.items.emplace_back(
                        RawRef{static_cast<uint32_t>(t.i), static_cast<uint16_t>(g.i)});
                } else {
                    if (kw.kind != LexToken::Kind::End)
                        r.pushBack(kw);
                    r.pushBack(g);
                    arr.items.emplace_back(t.i);
                }
            } else {
                if (g.kind != LexToken::Kind::End)
                    r.pushBack(g);
                arr.items.emplace_back(t.i);
            }
        } else if (t.kind == LexToken::Kind::Real) {
            arr.items.emplace_back(t.d);
        } else if (t.kind == LexToken::Kind::Str) {
            arr.items.emplace_back(ByteStr{t.s});
        } else if (t.kind == LexToken::Kind::Name) {
            arr.items.emplace_back(PdfName{t.s});
        } else if (t.kind == LexToken::Kind::Keyword) {
            if (t.s == "true")
                arr.items.emplace_back(true);
            else if (t.s == "false")
                arr.items.emplace_back(false);
            else if (t.s == "null")
                arr.items.emplace_back(makeNull());
        }
    }
}

} // namespace

PdfVar parseTopLevelObject(LexReader &r)
{
    LexToken t = r.next();
    if (t.kind == LexToken::Kind::ArrayOpen) {
        auto arr = std::make_shared<PdfArray>();
        if (!parseArrayItems(r, *arr))
            return makeNull();
        return PdfVar(std::move(arr));
    }
    if (t.kind == LexToken::Kind::DictOpen) {
        auto d = std::make_shared<PdfDict>();
        if (!parseDictEntries(r, *d))
            return makeNull();
        PdfVar v(std::move(d));
        if (!tryReadStreamAfter(r, v))
            return makeNull();
        return v;
    }
    if (t.kind == LexToken::Kind::Integer) {
        LexToken g = r.next();
        if (g.kind == LexToken::Kind::Integer) {
            LexToken kw = r.next();
            if (kw.kind == LexToken::Kind::Keyword && kw.s == "R")
                return PdfVar(RawRef{static_cast<uint32_t>(t.i), static_cast<uint16_t>(g.i)});
            if (kw.kind != LexToken::Kind::End)
                r.pushBack(kw);
            r.pushBack(g);
        } else if (g.kind != LexToken::Kind::End) {
            r.pushBack(g);
        }
        return PdfVar(t.i);
    }
    if (t.kind == LexToken::Kind::Real)
        return PdfVar(t.d);
    if (t.kind == LexToken::Kind::Str)
        return PdfVar(ByteStr{t.s});
    if (t.kind == LexToken::Kind::Name)
        return PdfVar(PdfName{t.s});
    if (t.kind == LexToken::Kind::Keyword) {
        if (t.s == "true")
            return PdfVar(true);
        if (t.s == "false")
            return PdfVar(false);
    }
    return makeNull();
}

} // namespace dpeng
