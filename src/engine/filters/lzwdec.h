// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_LZWDEC_H
#define DPENG_LZWDEC_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dpeng {

// LZWDecode（PDF 方言：9..12 位码宽，256=ClearTable、257=EOD；
// earlyChange=1 时码表条目数提前 2 触发位宽切换）
bool decodeLzw(const uint8_t *src, size_t len, std::vector<uint8_t> &out,
               int earlyChange = 1);

} // namespace dpeng

#endif // DPENG_LZWDEC_H
