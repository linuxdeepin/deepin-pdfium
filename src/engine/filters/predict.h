// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_PREDICT_H
#define DPENG_PREDICT_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dpeng {

// PNG 预测器解码（Flate/LZW 常配 Predictor≥10）
// colors：颜色分量数；bpc：每分量位数；columns：每行像素数
bool applyPngPredictor(const std::vector<uint8_t> &src, int colors, int bpc, int columns,
                       std::vector<uint8_t> &out);

// TIFF 预测器解码（Predictor==2）：逐分量差分还原
void applyTiffPredictor(uint8_t *data, size_t len, int colors, int bpc);

} // namespace dpeng

#endif // DPENG_PREDICT_H
