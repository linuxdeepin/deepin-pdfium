// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_STREAMDEC_H
#define DPENG_STREAMDEC_H

#include <cstdint>
#include <string>
#include <vector>

#include "format/pdfvar.h"

namespace dpeng {

class DocumentCtx;
struct PdfDict;
struct StreamPayload;

// 过滤器链：名称归一化为全称（内联图像缩写亦已展开），参数与名称按下标配对
struct FilterChain {
    std::vector<std::string> names;
    std::vector<const PdfDict *> parms; // 与 names 等长；无参数为 nullptr
};

FilterChain streamFilterChain(DocumentCtx *ctx, const PdfDict &dict);

// 像素型过滤器：需结合图像几何解释，不属于字节解码管线
bool isPixelFilter(const std::string &name);

// 字节到字节的流解码：按流字典 /Filter（+ /DecodeParms）依次应用。
// 覆盖：FlateDecode、LZWDecode、ASCIIHexDecode、ASCII85Decode、RunLengthDecode。
// 像素型过滤器（DCT/JPX/CCITT/JBIG2）不在此管线——由图像对象层处理；
// JBIG2 当前以占位处理（返回 false 由调用方填充白图）。
// 解密钩子（加密文档）在 M3 接入。
bool decodeStreamBytes(DocumentCtx *ctx, const StreamPayload &sp, std::vector<uint8_t> &out,
                       std::string *unsupported = nullptr);

// 单个过滤器应用（管线内部使用，亦供测试）
bool applyOneFilter(const std::string &name, const uint8_t *src, size_t len,
                    const PdfDict *parms, DocumentCtx *ctx, std::vector<uint8_t> &out);

} // namespace dpeng

#endif // DPENG_STREAMDEC_H
