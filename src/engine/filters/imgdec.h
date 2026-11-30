// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_IMGDEC_H
#define DPENG_IMGDEC_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dpeng {

// 解码后的位图：每像素 comps 个分量字节（1=灰 3=RGB 4=CMYK/RGBA）
struct DecodedImage {
    int width = 0;
    int height = 0;
    int comps = 0;
    std::vector<uint8_t> data;
};

// DCTDecode（JPEG，系统 libjpeg）；自动处理 YCbCr→RGB / YCCK→CMYK
bool decodeDct(const uint8_t *src, size_t len, DecodedImage &out);

// JPXDecode（JPEG2000，系统 libopenjp2）；输出 RGB(A) 分量
bool decodeJpx(const uint8_t *src, size_t len, DecodedImage &out);

} // namespace dpeng

#endif // DPENG_IMGDEC_H
