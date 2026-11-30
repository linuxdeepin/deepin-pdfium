// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_FAXDEC_H
#define DPENG_FAXDEC_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dpeng {

struct FaxParams {
    int k = -1;              // <0: G4（全是二维行）；0: G3 纯一维；>0: G3 混合（每 K 行二维之后来一行一维）
    int columns = 1728;
    int rows = 0;            // 0 = 行数未知，解到数据结束或 EOFB 为止
    bool blackIs1 = false;   // 码流里 1 表示黑
    bool byteAlign = false;  // 每行从字节边界开始（/EncodedByteAlign）
    bool endOfLine = false;  // G3 每行以 EOL 开头（/EndOfLine）。不论真假，行首的 EOL 都会被跳过
};

// CCITT G3/G4 解码（扫描件常用）。输出逐行位紧缩、高位在前，每行 columns 位，位 0 = 黑、
// 1 = 白（blackIs1 为真时已经翻好）。码表见 fax_tables.h。
//
// 行首有没有 EOL、末尾有没有 EOFB 都能解；数据损坏时解到坏处为止，那一行余下的部分和
// 后面的行补白，不涂黑。只有没有数据或参数无效才返回 false。
bool decodeFax(const uint8_t *src, size_t len, const FaxParams &p, std::vector<uint8_t> &out);

} // namespace dpeng

#endif // DPENG_FAXDEC_H
