// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_FLATEDEC_H
#define DPENG_FLATEDEC_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dpeng {

// FlateDecode（zlib/deflate）解压：基于系统 zlib。
// rawOutput=true 时按裸 deflate 流处理（部分损坏文档无 zlib 头）。
bool inflateZlib(const uint8_t *src, size_t len, std::vector<uint8_t> &out,
                 bool tryRawFallback = true);

} // namespace dpeng

#endif // DPENG_FLATEDEC_H
