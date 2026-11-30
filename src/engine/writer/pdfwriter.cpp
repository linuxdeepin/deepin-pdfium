// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "pdfwriter.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "format/docctx.h"
#include "format/lexio.h"
#include "format/xref.h"

namespace dpeng {

namespace {

void serializeName(std::string &out, const std::string &n)
{
    out.push_back('/');
    for (char c : n) {
        unsigned char u = static_cast<unsigned char>(c);
        if (c == '#' || c <= 0x20 || u > 0x7E) {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "#%02X", u);
            out += buf;
        } else {
            out.push_back(c);
        }
    }
}

void serializeString(std::string &out, const std::string &s)
{
    out.push_back('(');
    char buf[8];
    for (char ch : s) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u == '\\' || u == '(' || u == ')') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (u == '\n' || u == '\r') {
            // 换行必须转义：字面串里裸露的 CR 读回来会变成 LF（加密后的密文就被改了）
            out.push_back('\\');
            out.push_back(u == '\n' ? 'n' : 'r');
        } else if (u < 0x20 || u == 0x7F) {
            std::snprintf(buf, sizeof(buf), "\\%03o", unsigned(u));
            out += buf;
        } else {
            out.push_back(ch);
        }
    }
    out.push_back(')');
}

double realRound(double v)
{
    // 四位小数精度的紧凑实数（避免 0.30000000000000004 类输出）
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4f", v);
    double r = std::atof(buf);
    if (r == static_cast<double>(static_cast<long long>(r)))
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(r));
    return r;
}

void serializeReal(std::string &out, double v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", realRound(v));
    out += buf;
}

} // namespace

// 序列化对象号为 num、代号 gen 的对象。给出 security（加密文档）时，字符串与流数据按该对象的
// 密钥加密——缓存里的明文来自解密，写回密文；security 为空时原样写出（trailer 里的 /ID 不加密）
void serializeVar(std::string &out, DocumentCtx *ctx, const PdfVar &v, uint32_t num = 0,
                  uint16_t gen = 0, const SecurityHandler *security = nullptr)
{
    struct Visitor {
        std::string &out;
        DocumentCtx *ctx;
        uint32_t num;
        uint16_t gen;
        const SecurityHandler *security;
        void operator()(std::monostate) const { out += "null"; }
        void operator()(bool b) const { out += b ? "true" : "false"; }
        void operator()(int64_t i) const { out += std::to_string(i); }
        void operator()(double d) const { serializeReal(out, d); }
        void operator()(const ByteStr &s) const
        {
            std::string bytes = s.bytes;
            if (security && !bytes.empty())
                security->encryptString(num, gen, &bytes);
            serializeString(out, bytes);
        }
        void operator()(const PdfName &n) const { serializeName(out, n.text); }
        void operator()(const RawRef &r) const
        {
            out += std::to_string(r.id) + " " + std::to_string(r.gen) + " R";
        }
        void operator()(const std::shared_ptr<PdfArray> &a) const
        {
            out.push_back('[');
            bool first = true;
            for (const auto &e : a->items) {
                if (!first)
                    out.push_back(' ');
                first = false;
                std::visit(*this, e);
            }
            out.push_back(']');
        }
        void operator()(const std::shared_ptr<PdfDict> &d) const
        {
            out += "<< ";
            for (const auto &kv : d->entries) {
                serializeName(out, kv.first);
                out.push_back(' ');
                std::visit(*this, kv.second);
                out.push_back(' ');
            }
            out += ">>";
        }
        void operator()(const std::shared_ptr<StreamPayload> &sp) const
        {
            // 流：重序列化字典 + 原始（未解码）数据保真。
            // 加密文档里取到的是解密后的数据，再按这个对象的密钥加密回去
            PdfDict d = sp->dict;
            std::string body;
            if (ctx) {
                size_t len = 0;
                const uint8_t *raw = ctx->streamBytes(*sp, &len);
                if (len)
                    body.assign(reinterpret_cast<const char *>(raw), len);
                if (security && security->streamEncrypted(*sp)) {
                    const std::vector<uint8_t> cipher = security->encryptStream(
                        num, gen, reinterpret_cast<const uint8_t *>(body.data()), body.size());
                    body.assign(cipher.begin(), cipher.end());
                }
            }
            d.set("Length", makeInt(static_cast<int64_t>(body.size())));
            // 字典序列化（复用 dict 分支逻辑）
            out += "<< ";
            for (const auto &kv : d.entries) {
                serializeName(out, kv.first);
                out.push_back(' ');
                std::visit(*this, kv.second);
                out.push_back(' ');
            }
            out += ">>";
            out += "\nstream\n";
            out += body;
            out += "\nendstream";
        }
    };
    std::visit(Visitor{out, ctx, num, gen, security}, v);
}

namespace {

// 收集页树链上的对象号（注释增删直接改缓存字典，须重序列化）
void collectPageTree(DocumentCtx *ctx, const PdfDict *node, std::set<uint32_t> &out,
                     int depth)
{
    if (!node || depth > 64)
        return;
    const std::string *type = dictNameText(node, "Type");
    if (type && *type == "Page")
        return;
    const PdfVar *kidsv = dictGet(node, "Kids");
    if (!kidsv)
        return;
    PdfVar resolved = ctx->resolve(*kidsv);
    if (const PdfArray *kids = varAsArray(resolved)) {
        for (const auto &k : kids->items) {
            if (const RawRef *r = varAsRef(k))
                out.insert(r->id);
            PdfVar kv = ctx->resolve(k);
            if (const PdfDict *kd = varAsDict(kv))
                collectPageTree(ctx, kd, out, depth + 1);
        }
    }
}

} // namespace

bool saveDocument(DocumentCtx *ctx, const std::string &outPath)
{
    if (!ctx || !ctx->xref().trailer())
        return false;

    // 需重序列化的对象：脏对象 + 页树链 + catalog
    std::set<uint32_t> rewrite(ctx->dirtyList().begin(), ctx->dirtyList().end());
    const PdfDict *tr = ctx->xref().trailer();
    const PdfVar *rootv = dictGet(tr, "Root");
    if (!rootv)
        return false;
    PdfVar catalogVar = ctx->resolve(*rootv);
    if (const RawRef *r = varAsRef(*rootv))
        rewrite.insert(r->id);
    if (const PdfDict *cat = varAsDict(catalogVar)) {
        if (const PdfVar *pv = dictGet(cat, "Pages")) {
            if (const RawRef *pr = varAsRef(*pv))
                rewrite.insert(pr->id);
            PdfVar pagesVar = ctx->resolve(*pv);
            collectPageTree(ctx, varAsDict(pagesVar), rewrite, 0);
        }
    }

    // AtOffset 对象的原始字节区间：默认到下一个对象的起点（排序求 next）
    uint32_t maxObj = ctx->xref().maxObject();
    std::vector<std::pair<size_t, uint32_t>> sortedOffsets;
    for (uint32_t num = 1; num <= maxObj; ++num) {
        const XrefSlot *s = ctx->xref().slot(num);
        if (s && s->loc == XrefSlot::Loc::AtOffset)
            sortedOffsets.emplace_back(s->offset, num);
    }
    std::sort(sortedOffsets.begin(), sortedOffsets.end());
    std::map<uint32_t, size_t> nextOf;
    for (size_t i = 0; i < sortedOffsets.size(); ++i) {
        size_t end = (i + 1 < sortedOffsets.size()) ? sortedOffsets[i + 1].first
                                                    : ctx->bytes().size();
        nextOf[sortedOffsets[i].second] = end;
    }

    // 压缩在对象流里的对象写出来都是独立对象，装它们的对象流自己不再写出
    std::set<uint32_t> objectStreams;
    for (uint32_t num = 1; num <= maxObj; ++num) {
        const XrefSlot *s = ctx->xref().slot(num);
        if (s && s->loc == XrefSlot::Loc::InStream)
            objectStreams.insert(s->holder);
    }

    // 原字节拷贝的真正终点：对象自己的 endobj。按文法走过一遍对象体来定位——字符串里的
    // endobj、流数据里的 endstream 都不会被误认。增量更新过的文件里，两个对象之间往往
    // 夹着旧的交叉引用表、trailer 和别的修订里的对象，一路抄到下一个对象会把它们一并
    // 带进新文件（同一个对象出现两份）。对象体读不出 endobj 时退回上面的缺省终点
    auto objectEnd = [&](const XrefSlot *slot, size_t fallbackEnd, bool *isXrefStream) {
        *isXrefStream = false;
        const ByteSource &bytes = ctx->bytes();
        LexReader r(bytes, slot->offset);
        const LexToken kw = r.next(), b = r.next(), obj = r.next();
        if (obj.kind != LexToken::Kind::Keyword || obj.s != "obj")
            return fallbackEnd;
        PdfVar v = parseTopLevelObject(r);
        if (const StreamPayload *sp = varAsStream(v)) {
            const std::string *type = dictNameText(&sp->dict, "Type");
            if (type && *type == "XRef")
                *isXrefStream = true; // 旧的交叉引用流：新文件用的是经典表，它没用了
        }
        const LexToken end = r.next();
        if (end.kind != LexToken::Kind::Keyword || end.s != "endobj")
            return fallbackEnd;
        size_t at = r.pos();
        if (at < bytes.size() && bytes.byteAt(at) == '\r')
            ++at;
        if (at < bytes.size() && bytes.byteAt(at) == '\n')
            ++at;
        return std::min(at, bytes.size());
    };

    // 组装
    std::string out = "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n";
    std::map<uint32_t, size_t> newOffsets;
    std::map<uint32_t, uint16_t> newGens;

    for (uint32_t num = 1; num <= maxObj; ++num) {
        const XrefSlot *slot = ctx->xref().slot(num);
        bool isFree = slot && slot->loc == XrefSlot::Loc::Free;
        // 无 slot 的对象：新建（缓存有）→ 序列化；无缓存 → 跳过
        if (!slot) {
            PdfVar obj = ctx->object(num);
            if (varIsNull(obj))
                continue;
            newOffsets[num] = out.size();
            out += std::to_string(num) + " 0 obj\n";
            serializeVar(out, ctx, obj, num, 0, ctx->security());
            out += "\nendobj\n";
            continue;
        }
        bool serialize = rewrite.count(num) > 0;

        if (isFree && !serialize)
            continue; // free 对象不写出（xref 中标 free）

        if (objectStreams.count(num))
            continue;

        if (!isFree && !serialize && slot->loc == XrefSlot::Loc::AtOffset) {
            // 原字节保真拷贝
            auto it = nextOf.find(num);
            if (it == nextOf.end())
                continue;
            bool isXrefStream = false;
            const size_t end = objectEnd(slot, it->second, &isXrefStream);
            if (isXrefStream)
                continue;
            size_t begin = slot->offset;
            size_t len = end > begin ? end - begin : 0;
            newOffsets[num] = out.size();
            size_t oldSize = out.size();
            out.resize(oldSize + len);
            ctx->bytes().copyTo(begin, len, out.data() + oldSize);
            continue;
        }
        if (slot->loc == XrefSlot::Loc::InStream) {
            // 对象流内对象提级为独立对象（xref 重建后无 ObjStm 依赖）
            serialize = true;
        }

        // 序列化（dirty / 新建 / InStream）
        PdfVar obj = ctx->object(num);
        if (varIsNull(obj))
            continue;
        // 代号保持原样：加密文档的密钥由对象号与代号一起派生，改了代号原样拷贝的对象就解不开了
        const uint16_t gen = ctx->objectGeneration(num);
        newOffsets[num] = out.size();
        newGens[num] = gen;
        out += std::to_string(num) + " " + std::to_string(gen) + " obj\n";
        serializeVar(out, ctx, obj, num, gen, ctx->security());
        out += "\nendobj\n";
    }

    // xref
    size_t xrefPos = out.size();
    out += "xref\n0 " + std::to_string(maxObj + 1) + "\n";
    char row[32];
    std::snprintf(row, sizeof(row), "%010u 65535 f \n", 0u);
    out += row;
    for (uint32_t num = 1; num <= maxObj; ++num) {
        auto it = newOffsets.find(num);
        if (it != newOffsets.end()) {
            // 原样拷贝的对象保留原代号，其余为 0
            const XrefSlot *s = ctx->xref().slot(num);
            const uint16_t gen = newGens.count(num) ? newGens[num] : (s ? s->gen : 0);
            std::snprintf(row, sizeof(row), "%010zu %05u n \n", it->second, unsigned(gen));
            out += row;
        } else {
            std::snprintf(row, sizeof(row), "%010u 65535 f \n", 0u);
            out += row;
        }
    }

    // trailer（Root/Info/ID 保留）
    out += "trailer\n<< /Size " + std::to_string(maxObj + 1);
    if (const PdfVar *ev = dictGet(tr, "Encrypt")) {
        // 加密字典与 /ID 原样沿用：原样拷贝的对象仍是按它们加密的密文
        out += " /Encrypt ";
        serializeVar(out, nullptr, *ev);
    }
    if (const PdfVar *rv = dictGet(tr, "Root")) {
        out += " /Root ";
        serializeVar(out, ctx, *rv);
    }
    if (const PdfVar *iv = dictGet(tr, "Info")) {
        out += " /Info ";
        serializeVar(out, ctx, *iv);
    }
    if (const PdfVar *idv = dictGet(tr, "ID")) {
        out += " /ID ";
        serializeVar(out, ctx, *idv);
    }
    out += " >>\nstartxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";

    // 落盘
    std::FILE *fp = std::fopen(outPath.c_str(), "wb");
    if (!fp)
        return false;
    size_t wrote = std::fwrite(out.data(), 1, out.size(), fp);
    std::fflush(fp);
    std::fclose(fp);
    return wrote == out.size();
}

} // namespace dpeng
