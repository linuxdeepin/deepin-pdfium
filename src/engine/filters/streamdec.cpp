// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "streamdec.h"

#include "flatedec.h"
#include "lzwdec.h"
#include "predict.h"
#include "format/docctx.h"
#include "format/pdfvar.h"

namespace dpeng {

namespace {

bool decodeAsciiHex(const uint8_t *src, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    int hi = -1;
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = src[i];
        if (c == '>')
            break;
        int v = -1;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'a' && c <= 'f')
            v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        if (v < 0)
            continue; // 空白等忽略
        if (hi < 0)
            hi = v;
        else {
            out.push_back(static_cast<uint8_t>((hi << 4) | v));
            hi = -1;
        }
    }
    if (hi >= 0)
        out.push_back(static_cast<uint8_t>(hi << 4));
    return !out.empty();
}

bool decodeAscii85(const uint8_t *src, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    uint32_t group = 0;
    int cnt = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = src[i];
        if (c == '~')
            break;
        if (c == 'z' && cnt == 0) {
            out.push_back(0);
            out.push_back(0);
            out.push_back(0);
            out.push_back(0);
            continue;
        }
        if (c < '!' || c > 'u')
            continue; // 空白
        group = group * 85 + static_cast<uint32_t>(c - '!');
        ++cnt;
        if (cnt == 5) {
            for (int k = 3; k >= 0; --k)
                out.push_back(static_cast<uint8_t>((group >> (8 * k)) & 0xff));
            group = 0;
            cnt = 0;
        }
    }
    // 末尾残组：n 字符表示 n-1 字节
    if (cnt > 0) {
        uint32_t pad = 1;
        for (int k = 0; k < 5 - cnt; ++k)
            pad *= 85;
        group *= pad;
        for (int k = cnt - 1; k >= 0; --k) {
            if (k < 4)
                out.push_back(static_cast<uint8_t>((group >> (8 * k)) & 0xff));
        }
    }
    return !out.empty();
}

bool decodeRunLength(const uint8_t *src, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    size_t i = 0;
    while (i < len) {
        int8_t n = static_cast<int8_t>(src[i++]);
        if (n == 128) // EOD
            break;
        if (n >= 0) {
            size_t cnt = static_cast<size_t>(n) + 1;
            if (i + cnt > len)
                cnt = len - i;
            out.insert(out.end(), src + i, src + i + cnt);
            i += cnt;
        } else {
            if (i >= len)
                break;
            out.insert(out.end(), static_cast<size_t>(1 - n), src[i]);
            ++i;
        }
    }
    return !out.empty();
}

// 应用 /DecodeParms 的 Predictor
void applyPredictor(const PdfDict *parms, std::vector<uint8_t> &data)
{
    if (!parms)
        return;
    int predictor = static_cast<int>(dictInteger(parms, "Predictor", 1));
    if (predictor <= 1)
        return;
    int colors = static_cast<int>(dictInteger(parms, "Colors", 1));
    int bpc = static_cast<int>(dictInteger(parms, "BitsPerComponent", 8));
    int columns = static_cast<int>(dictInteger(parms, "Columns", 1));

    if (predictor == 2) {
        applyTiffPredictor(data.data(), data.size(), colors, bpc);
        return;
    }
    if (predictor >= 10) {
        std::vector<uint8_t> un;
        if (applyPngPredictor(data, colors, bpc, columns, un))
            data.swap(un);
    }
}

} // namespace

bool isPixelFilter(const std::string &name)
{
    return name == "DCTDecode" || name == "JPXDecode" || name == "CCITTFaxDecode"
           || name == "JBIG2Decode";
}

FilterChain streamFilterChain(DocumentCtx *ctx, const PdfDict &dict)
{
    // 缩写（内联图像专用）归一化为全称
    auto normalize = [](const std::string &n) -> std::string {
        if (n == "AHx") return "ASCIIHexDecode";
        if (n == "A85") return "ASCII85Decode";
        if (n == "LZW") return "LZWDecode";
        if (n == "Fl") return "FlateDecode";
        if (n == "RL") return "RunLengthDecode";
        if (n == "CCF") return "CCITTFaxDecode";
        if (n == "DCT") return "DCTDecode";
        return n;
    };

    FilterChain chain;
    const PdfVar *fv = dictGet(&dict, "Filter");
    if (fv) {
        if (auto n = varAsName(*fv)) {
            chain.names.push_back(normalize(n->text));
        } else if (auto arr = varAsArray(*fv)) {
            for (auto &e : arr->items) {
                if (auto n = varAsName(e))
                    chain.names.push_back(normalize(n->text));
            }
        }
    }

    // 参数字典可能为间接引用：解析后缓存于文档对象表，指针在文档生命周期内稳定
    auto addParm = [&](const PdfVar &item) {
        PdfVar r = ctx ? ctx->resolve(item) : item;
        chain.parms.push_back(varAsDict(r));
    };
    const PdfVar *pv = dictGet(&dict, "DecodeParms");
    if (!pv)
        pv = dictGet(&dict, "DP");
    if (pv) {
        PdfVar pr = ctx ? ctx->resolve(*pv) : *pv;
        if (varAsDict(pr)) {
            if (!chain.names.empty())
                addParm(pr); // 单过滤器共用一个参数字典
        } else if (auto arr = varAsArray(pr)) {
            for (auto &e : arr->items)
                addParm(e);
        }
    }
    chain.parms.resize(chain.names.size(), nullptr);
    return chain;
}

bool applyOneFilter(const std::string &name, const uint8_t *src, size_t len,
                    const PdfDict *parms, DocumentCtx *ctx, std::vector<uint8_t> &out)
{
    if (name == "FlateDecode" || name == "Fl") {
        if (!inflateZlib(src, len, out))
            return false;
    } else if (name == "LZWDecode" || name == "LZW") {
        int early = static_cast<int>(dictInteger(parms, "EarlyChange", 1));
        if (!decodeLzw(src, len, out, early))
            return false;
    } else if (name == "ASCIIHexDecode" || name == "AHx") {
        if (!decodeAsciiHex(src, len, out))
            return false;
    } else if (name == "ASCII85Decode" || name == "A85") {
        if (!decodeAscii85(src, len, out))
            return false;
    } else if (name == "RunLengthDecode" || name == "RL") {
        if (!decodeRunLength(src, len, out))
            return false;
    } else {
        return false; // 像素型过滤器或未支持
    }
    (void)ctx;
    applyPredictor(parms, out);
    return true;
}

bool decodeStreamBytes(DocumentCtx *ctx, const StreamPayload &sp, std::vector<uint8_t> &out,
                       std::string *unsupported)
{
    FilterChain chain = streamFilterChain(ctx, sp.dict);

    // 原始字节（加密文档里是解密之后、过滤器之前的字节）；无过滤器 = 原样
    out.clear();
    if (!ctx)
        return false;
    size_t rawLen = 0;
    const uint8_t *raw = ctx->streamBytes(sp, &rawLen);
    if (rawLen)
        out.assign(raw, raw + rawLen);

    std::vector<uint8_t> next;
    for (size_t i = 0; i < chain.names.size(); ++i) {
        const std::string &name = chain.names[i];
        if (isPixelFilter(name)) {
            if (unsupported)
                *unsupported = name;
            return false; // 保留已解出的前级字节，由图像路径接手
        }
        if (!applyOneFilter(name, out.data(), out.size(), chain.parms[i], ctx, next)) {
            if (unsupported)
                *unsupported = name;
            if (!next.empty())
                out.swap(next); // 截断容错：采用已解出的部分
            return false;
        }
        out.swap(next);
        next.clear();
    }
    return true;
}

} // namespace dpeng
