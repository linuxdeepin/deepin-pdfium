#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later
"""生成双向文字数据表 src/engine/text/bidi_data.cpp。

数据来源是 Unicode 字符数据库（Unicode Character Database，Unicode License；
这里经 Python 标准库的 unicodedata 模块读取）。脚本只读取公开数据并产出本引擎
自有的表；运行时不依赖 Python。

    tools/gen_bidi_data.py [输出文件]

产出两张表：

  表现形式  阿拉伯文、希伯来文的"表现形式"码位（U+FB1D–FB4F、U+FB50–FDFF、U+FE70–FEFF）
            到普通字母的展开，即这些码位的兼容分解（NFKC），1 到 3 个字符。
            字体的 ToUnicode 常把字形直接映射到这些带上下文形态的码位，复制、搜索
            都用不上，取文字时换成普通字母
  方向      按双向属性分的码位区间：字母里属性为 R 或 AL 的（希伯来文、阿拉伯文、
            叙利亚文、塔纳文等自右向左文字）、属性为 L 的（其余文字），以及数字（EN、AN）
"""

import os
import sys
import unicodedata


def ranges(points):
    """有序码位列表 → 闭区间列表"""
    out = []
    for cp in points:
        if out and out[-1][1] + 1 == cp:
            out[-1][1] = cp
        else:
            out.append([cp, cp])
    return out


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    default_out = os.path.join(here, '..', 'src', 'engine', 'text', 'bidi_data.cpp')
    out_path = sys.argv[1] if len(sys.argv) > 1 else default_out

    forms = []
    for lo, hi in ((0xFB1D, 0xFB4F), (0xFB50, 0xFDFF), (0xFE70, 0xFEFF)):
        for cp in range(lo, hi + 1):
            ch = chr(cp)
            plain = unicodedata.normalize('NFKC', ch)
            if plain != ch and 1 <= len(plain) <= 3:
                forms.append((cp, [ord(c) for c in plain]))

    rtl, ltr, numbers = [], [], []
    for cp in range(0x110000):
        ch = chr(cp)
        cat = unicodedata.category(ch)
        if cat[0] == 'C':
            continue
        bidi = unicodedata.bidirectional(ch)
        if bidi in ('R', 'AL') and cat[0] == 'L':
            rtl.append(cp)
        elif bidi == 'L' and cat[0] == 'L':
            ltr.append(cp)
        elif bidi in ('EN', 'AN') and cat[0] == 'N':
            numbers.append(cp)
    rtl_ranges, ltr_ranges, number_ranges = ranges(rtl), ranges(ltr), ranges(numbers)

    def emit_ranges(name, rs):
        rows = ['{%s, %s}' % ('0x%04X' % lo, '0x%04X' % hi) for lo, hi in rs]
        lines = []
        for i in range(0, len(rows), 4):
            lines.append('    ' + ', '.join(rows[i:i + 4]))
        return ('const BidiRange %s[] = {\n%s\n};\n' % (name, ',\n'.join(lines)))

    text = '''// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// 由 tools/gen_bidi_data.py 生成，勿手改。
// 数据来源：Unicode 字符数据库。Copyright © 1991-2026 Unicode, Inc.，
// 数据依 Unicode License v3 使用（全文见 debian/copyright）。

#include "bidi.h"

namespace dpeng {

// 表现形式码位 → 普通字母（不足 3 个的以 0 结尾）
const PresentationForm kPresentationForms[] = {
%s
};
const size_t kPresentationFormCount = sizeof(kPresentationForms) / sizeof(kPresentationForms[0]);

%s
const size_t kRightToLeftCount = sizeof(kRightToLeft) / sizeof(kRightToLeft[0]);

%s
const size_t kLeftToRightCount = sizeof(kLeftToRight) / sizeof(kLeftToRight[0]);

%s
const size_t kBidiNumberCount = sizeof(kBidiNumber) / sizeof(kBidiNumber[0]);

} // namespace dpeng
''' % (
        ',\n'.join('    {0x%04X, {0x%04X, 0x%04X, 0x%04X}}' % tuple([cp] + (seq + [0, 0])[:3])
                   for cp, seq in forms),
        emit_ranges('kRightToLeft', rtl_ranges),
        emit_ranges('kLeftToRight', ltr_ranges),
        emit_ranges('kBidiNumber', number_ranges))
    with open(out_path, 'w', encoding='utf-8') as f:
        f.write(text)
    print('%s: 表现形式 %d 项；从右向左区间 %d 个（%d 个码位）；自左向右区间 %d 个（%d 个码位）；数字区间 %d 个' % (
        os.path.relpath(out_path), len(forms), len(rtl_ranges), len(rtl), len(ltr_ranges), len(ltr),
        len(number_ranges)))


if __name__ == '__main__':
    main()
