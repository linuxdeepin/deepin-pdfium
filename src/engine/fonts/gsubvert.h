// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_GSUBVERT_H
#define DPENG_GSUBVERT_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dpeng {

// 一个单替换子表：字形号 inputs[i] 替换成 outputs[i]
struct VertSingle {
    std::vector<uint32_t> inputs;  // 按字形号升序
    std::vector<uint32_t> outputs; // 与 inputs 一一对应
};

// OpenType 字体 GSUB 表里的 vert / vrt2 特性：竖排时替换成的字形变体（「ー」「〜」「、」
// 「。」这些在竖排里要换个写法的字）。只取单替换子表（含包在扩展子表里的）；vrt2 的
// 查找表排在 vert 的前面，同一字形在多个子表里出现时，先列出的优先。
class VertSubstitutions {
public:
    // 读入 GSUB 表（大端）。表读不了、或没有这两个特性时为空表，substitute 原样返回
    bool load(const uint8_t *data, size_t size);

    // 这个字形号的竖排变体；没有变体时返回它本身
    uint32_t substitute(uint32_t gid) const;

    bool empty() const { return mTables.empty(); }

private:
    std::vector<VertSingle> mTables;
};

} // namespace dpeng

#endif // DPENG_GSUBVERT_H
