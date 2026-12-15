// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "bytesrc.h"

#include <cstdio>
#include <cstring>

namespace dpeng {

bool ByteSource::loadFile(const std::string &path, ByteSource &out)
{
    std::FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp)
        return false;

    std::fseek(fp, 0, SEEK_END);
    long size = std::ftell(fp);
    if (size < 0) {
        std::fclose(fp);
        return false;
    }
    std::fseek(fp, 0, SEEK_SET);

    ByteSource tmp;
    tmp.m_data.resize(static_cast<size_t>(size));
    size_t got = size > 0 ? std::fread(tmp.m_data.data(), 1, static_cast<size_t>(size), fp) : 0;
    std::fclose(fp);
    if (got != static_cast<size_t>(size))
        return false;

    out = std::move(tmp);
    return true;
}

ByteSource ByteSource::wrap(const uint8_t *data, size_t size)
{
    ByteSource s;
    s.m_alias = data;
    s.m_aliasSize = size;
    // 统一通过 m_data 提供访问：wrap 模式下复用外部内存构建只读视图
    // （通过自定义实现避免拷贝开销超出本库需求，这里直接持有拷贝语义简单可靠）
    if (data && size)
        s.m_data.assign(data, data + size);
    return s;
}

size_t ByteSource::copyTo(size_t off, size_t len, void *dst) const
{
    if (!dst || off >= m_data.size() || len == 0)
        return 0;
    size_t avail = m_data.size() - off;
    if (len > avail)
        len = avail;
    std::memcpy(dst, m_data.data() + off, len);
    return len;
}

size_t ByteSource::findStartxrefBackward(size_t from, size_t to) const
{
    static const char needle[] = "startxref";
    const size_t nlen = sizeof(needle) - 1;
    if (to > m_data.size())
        to = m_data.size();
    if (from + nlen > to)
        return static_cast<size_t>(-1);

    size_t last = to - nlen;
    bool inComment = false;
    for (size_t i = last;; --i) {
        uint8_t ch = m_data[i];
        if (ch == '%')
            inComment = true;
        else if (ch == '\n' || ch == '\r')
            inComment = false;

        if (!inComment) {
            size_t j = 0;
            while (j < nlen && m_data[i + j] == static_cast<uint8_t>(needle[j]))
                ++j;
            if (j == nlen)
                return i;
        }
        if (i == from)
            break;
    }
    return static_cast<size_t>(-1);
}

size_t ByteSource::skipSpace(size_t from) const
{
    size_t p = from;
    while (p < m_data.size()) {
        uint8_t ch = m_data[p];
        if (ch == 0x00 || ch == 0x09 || ch == 0x0a || ch == 0x0c || ch == 0x0d || ch == 0x20)
            ++p;
        else
            break;
    }
    return p;
}

} // namespace dpeng
