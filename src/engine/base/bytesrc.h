// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_BYTESRC_H
#define DPENG_BYTESRC_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dpeng {

// 只读字节源：文档整体读入内存后提供安全的窗口读取。
// 保存（writer）依赖原始字节区间做未修改对象的保真拷贝，因此文件内容在文档
// 生命周期内常驻。
class ByteSource {
public:
    ByteSource() = default;

    // 从文件整体读入；失败返回 false（不存在 / IO 错误）
    static bool loadFile(const std::string &path, ByteSource &out);

    // 包装已有内存（不拥有）
    static ByteSource wrap(const uint8_t *data, size_t size);

    const uint8_t *ptr() const { return m_data.data(); }
    size_t size() const { return m_data.size(); }
    bool empty() const { return m_data.empty(); }

    // 越界安全访问
    uint8_t byteAt(size_t off, uint8_t fallback = 0) const
    {
        return off < m_data.size() ? m_data[off] : fallback;
    }

    const uint8_t *ptrAt(size_t off) const
    {
        return off < m_data.size() ? m_data.data() + off : nullptr;
    }

    // 拷贝 [off, off+len) 到 dst；越界部分不写入，返回实际拷贝长度
    size_t copyTo(size_t off, size_t len, void *dst) const;

    // 在 [from, to) 内反向查找 "\nstartxref" 的起始位置；未找到返回 npos
    size_t findStartxrefBackward(size_t from, size_t to) const;

    // 从 from 起跳过空白；返回新偏移（可能 == size）
    size_t skipSpace(size_t from) const;

    const std::vector<uint8_t> &raw() const { return m_data; }

private:
    std::vector<uint8_t> m_data;
    const uint8_t *m_alias = nullptr; // wrap 模式下的外部内存
    size_t m_aliasSize = 0;
};

} // namespace dpeng

#endif // DPENG_BYTESRC_H
