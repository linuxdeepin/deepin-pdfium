// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_GROWBUF_H
#define DPENG_GROWBUF_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace dpeng {

// 可增长写缓冲：文档序列化（writer）与解码器的输出容器
class GrowBuffer {
public:
    GrowBuffer() = default;

    void reserve(size_t n) { m_buf.reserve(n); }

    void append(const void *data, size_t len)
    {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        m_buf.insert(m_buf.end(), p, p + len);
    }

    void appendByte(uint8_t b) { m_buf.push_back(b); }

    size_t size() const { return m_buf.size(); }
    bool empty() const { return m_buf.empty(); }
    const uint8_t *data() const { return m_buf.data(); }
    uint8_t *data() { return m_buf.data(); }

    std::vector<uint8_t> take()
    {
        std::vector<uint8_t> out;
        out.swap(m_buf);
        return out;
    }

    void clear() { m_buf.clear(); }

private:
    std::vector<uint8_t> m_buf;
};

} // namespace dpeng

#endif // DPENG_GROWBUF_H
