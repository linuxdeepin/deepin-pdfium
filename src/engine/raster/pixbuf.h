// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_PIXBUF_H
#define DPENG_PIXBUF_H

#include <cstdint>
#include <cstddef>
#include <memory>

namespace dpeng {

// BGRA 像素缓冲：可包裹外部内存（QImage 缓冲直写），行距自定义。
// 像素为非预乘存储（与 QImage::Format_ARGB32 一致），合成时即时预乘。
class PixelBuffer {
public:
    PixelBuffer() = default;
    PixelBuffer(uint8_t *external, int w, int h, int stride)
        : m_data(external), m_w(w), m_h(h), m_stride(stride)
    {
    }

    // 分配自有缓冲并清零（透明画布）
    void allocate(int w, int h)
    {
        m_owned.reset(new uint8_t[static_cast<size_t>(w) * h * 4]());
        m_data = m_owned.get();
        m_w = w;
        m_h = h;
        m_stride = w * 4;
    }

    void fillWhite()
    {
        for (int y = 0; y < m_h; ++y) {
            uint8_t *row = m_data + static_cast<size_t>(y) * m_stride;
            for (int x = 0; x < m_w; ++x) {
                row[x * 4] = row[x * 4 + 1] = row[x * 4 + 2] = 0xFF;
                row[x * 4 + 3] = 0xFF;
            }
        }
    }

    int width() const { return m_w; }
    int height() const { return m_h; }
    int stride() const { return m_stride; }
    uint8_t *data() { return m_data; }
    const uint8_t *data() const { return m_data; }

    // 非预乘 BGRA 读写
    inline uint32_t pixel(int x, int y) const
    {
        const uint8_t *p = m_data + static_cast<size_t>(y) * m_stride + x * 4;
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8)
               | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }
    inline void setPixel(int x, int y, uint32_t bgra)
    {
        uint8_t *p = m_data + static_cast<size_t>(y) * m_stride + x * 4;
        p[0] = static_cast<uint8_t>(bgra);
        p[1] = static_cast<uint8_t>(bgra >> 8);
        p[2] = static_cast<uint8_t>(bgra >> 16);
        p[3] = static_cast<uint8_t>(bgra >> 24);
    }

private:
    uint8_t *m_data = nullptr;
    int m_w = 0, m_h = 0, m_stride = 0;
    std::unique_ptr<uint8_t[]> m_owned;
};

} // namespace dpeng

#endif // DPENG_PIXBUF_H
