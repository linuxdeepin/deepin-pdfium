#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later
"""生成 PDF 标准 14 号字体的内置度量表 src/engine/fonts/stdmetrics_data.cpp。

数据来源是 pdf.js（Mozilla 基金会，Apache-2.0）随源码公开的三份数据文件：

    metrics.js           各标准字体"字形名 → 宽度"（千分之一 em）与上下伸缩部
    encodings.js         StandardEncoding / WinAnsiEncoding / MacRomanEncoding /
                         Symbol / ZapfDingbats 五张"码位 → 字形名"表
    standard_fonts.js    常见字体名到标准字体名的对照（Arial → Helvetica 等）
    glyphlist.js         字形名 → Unicode（Adobe 字形名表；另含 ZapfDingbats 的 a1、a2 …… 一组）

这些数值是 Adobe 核心字体的公开度量（PDF 规范附录 D 同样给出）。脚本只读取公开数据并
产出本引擎自有的表；运行时不依赖 pdf.js。

    tools/gen_std_metrics.py <含上述四个 .js 的目录> [输出文件]

取数：
    curl -O https://raw.githubusercontent.com/mozilla/pdf.js/master/src/core/{metrics,encodings,standard_fonts,glyphlist}.js
"""

import os
import re
import sys

STD_FONTS = [
    'Courier', 'Courier-Bold', 'Courier-Oblique', 'Courier-BoldOblique',
    'Helvetica', 'Helvetica-Bold', 'Helvetica-Oblique', 'Helvetica-BoldOblique',
    'Times-Roman', 'Times-Bold', 'Times-Italic', 'Times-BoldItalic',
    'Symbol', 'ZapfDingbats',
]
ENCODINGS = ['Standard', 'WinAnsi', 'MacRoman', 'SymbolSet', 'ZapfDingbats']
ENTRY = r'\bt(?:\.([A-Za-z_$][\w$]*)|\[\s*"([^"]+)"\s*\])\s*=\s*'


def strip_comments(text):
    return re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)


def block(text, open_at):
    """从 open_at 处的 "{" 起取到配对的 "}"，返回其中的正文"""
    depth = 0
    for i in range(open_at, len(text)):
        if text[i] == '{':
            depth += 1
        elif text[i] == '}':
            depth -= 1
            if depth == 0:
                return text[open_at + 1:i]
    raise SystemExit('大括号不配对')


def entries(body):
    """t.key = value; 或 t["key"] = value; → [(键, 值)]"""
    return [(m.group(1) or m.group(2), m.group(3).strip())
            for m in re.finditer(ENTRY + r'([^;]+);', body)]


def c_string(s):
    return '"' + ''.join('\\%03o' % b if (b < 0x20 or b > 0x7E or chr(b) in '\\"') else chr(b)
                         for b in s.encode('utf-8')) + '"'


def emit_array(values, per_line, fmt):
    return '\n'.join('    ' + ', '.join(fmt(v) for v in values[i:i + per_line]) + ','
                     for i in range(0, len(values), per_line))


def main():
    src = sys.argv[1]
    here = os.path.dirname(os.path.abspath(__file__))
    out_path = sys.argv[2] if len(sys.argv) > 2 else os.path.join(
        here, '..', 'src', 'engine', 'fonts', 'stdmetrics_data.cpp')
    read = lambda name: strip_comments(open(os.path.join(src, name), encoding='utf-8').read())
    metrics, encodings = read('metrics.js'), read('encodings.js')
    stdfonts, glyphlist = read('standard_fonts.js'), read('glyphlist.js')

    # 字形名 → 宽度
    widths = {}
    for m in re.finditer(ENTRY + r'getLookupTableFactory\(function\s*\(\s*\w*\s*\)\s*\{', metrics):
        body = block(metrics, m.end() - 1)
        widths[m.group(1) or m.group(2)] = {k: int(v) for k, v in entries(body) if re.fullmatch(r'\d+', v)}

    # 上下伸缩部（Courier 一族、Helvetica、Times 有；Symbol 与 ZapfDingbats 为空）
    basic = {}
    start = metrics.index('getFontBasicMetrics = getLookupTableFactory(function')
    for m in re.finditer(ENTRY + r'\{([^}]*)\}', block(metrics, metrics.index('{', start + 10))):
        fields = dict(re.findall(r'(\w+)\s*:\s*(-?\d+)', m.group(3)))
        if 'ascent' in fields:
            basic[m.group(1) or m.group(2)] = fields

    # 码位 → 字形名
    enc_tables = {}
    for enc in ENCODINGS:
        m = re.search(r'const\s+' + enc + r'Encoding\s*=\s*\[', encodings)
        if not m:
            raise SystemExit('encodings.js 里找不到 ' + enc + 'Encoding')
        names = re.findall(r'"([^"]*)"', block(encodings, encodings.index('[', m.start())))
        enc_tables[enc] = (names + [''] * 256)[:256]

    # 字体名对照
    start = stdfonts.index('getStdFontMap = getLookupTableFactory(function')
    aliases = []
    for key, value in entries(block(stdfonts, stdfonts.index('{', start + 10))):
        value = value.strip()
        if re.fullmatch(r'"[^"]+"', value) and value[1:-1] in STD_FONTS:
            aliases.append((key.lower(), value[1:-1]))
    for std in STD_FONTS:
        if (std.lower(), std) not in aliases:
            aliases.append((std.lower(), std))

    # 字形名 → Unicode：先查 ZapfDingbats 那组（a1、a2 ……），再查 Adobe 字形名表
    glyph_unicode = {}
    for block_name in ('getGlyphsUnicode', 'getDingbatsGlyphsUnicode'):
        start = glyphlist.index(block_name + ' = getLookupTableFactory(function')
        for m in re.finditer(ENTRY + r'0x([0-9A-Fa-f]+)', block(glyphlist, glyphlist.index('{', start + 10))):
            glyph_unicode.setdefault(m.group(1) or m.group(2), int(m.group(3), 16))

    # 字形名全集：宽度表与编码表里出现过的，按字典序
    ordered = sorted({n for table in widths.values() for n in table}
                     | {n for table in enc_tables.values() for n in table if n})
    index = {n: i for i, n in enumerate(ordered)}

    # Courier 一族等宽，四个名字共用一张全 600 的表；其余各用 pdf.js 里对应的表
    # （Helvetica-Oblique 与 Helvetica 同宽，Times-BoldItalic 等各自成表）
    tables = [('Courier', None)]
    table_of = []
    for std in STD_FONTS:
        if std.startswith('Courier'):
            table_of.append(0)
            continue
        data = widths.get(std)
        same = next((i for i, (name, d) in enumerate(tables) if d == data), None)
        if same is None:
            same = len(tables)
            tables.append((std, data))
        table_of.append(same)

    offsets, pos = [], 1
    for n in ordered:
        offsets.append(pos)
        pos += len(n.encode('utf-8')) + 1

    out = ['''// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// 由 tools/gen_std_metrics.py 生成，勿手改。
// 数据来源：pdf.js（Mozilla 基金会，Apache-2.0）的 metrics.js / encodings.js /
// standard_fonts.js，内容是 Adobe 核心字体的公开度量。

#include "stdmetrics.h"

namespace dpeng {

// 全部字形名，依次相连、各以 0 结尾；kStdGlyphNames 记的是各自的起点
const char kStdGlyphNameText[] =
    "\\0"''']
    for n in ordered:
        out.append('    ' + c_string(n)[:-1] + '\\0"') # 相邻的字面量自动拼接
    out.append('''    ;
const uint32_t kStdGlyphNameCount = %d;

// 字形名在 kStdGlyphNameText 里的起点，按字典序
const StdGlyphName kStdGlyphNames[] = {
%s
};
''' % (len(ordered), emit_array(offsets, 10, lambda v: '{%du}' % v)))

    for name, data in tables:
        values = [600] * len(ordered) if data is None else [data.get(n, 0) for n in ordered]
        out.append('// %s 们各字形的宽度（千分之一 em）；0 = 这个字体没有该字形\n'
                   'const uint16_t kStdWidths_%s[] = {\n%s\n};\n' % (
                       name, name.replace('-', '_'), emit_array(values, 16, str)))
    out.append('const uint16_t *const kStdWidthTables[] = {\n    %s\n};\n' % ', '.join(
        'kStdWidths_%s' % name.replace('-', '_') for name, _ in tables))
    out.append('// 各字形对应的 Unicode；0 = 没有对应的字符\nconst uint32_t kStdGlyphUnicode[] = {\n%s\n};\n' % emit_array(
        [glyph_unicode.get(n, 0) for n in ordered], 10, lambda v: '0x%04X' % v))
    out.append('// 各标准字体用第几张宽度表（下标同 StdFont）\nconst uint8_t kStdFontTable[] = {\n    %s\n};\n'
               % ', '.join(str(t) for t in table_of))
    for enc in ENCODINGS:
        out.append('// %sEncoding：码位 → 字形名下标；0xFFFF = 该码位没有字形\n'
                   'const uint16_t kStdEncoding_%s[] = {\n%s\n};\n' % (
                       enc, enc, emit_array([index[n] if n else 0xFFFF for n in enc_tables[enc]], 16, str)))
    out.append('const uint16_t *const kStdEncodingTables[] = {\n    %s\n};\n' % ', '.join(
        'kStdEncoding_%s' % enc for enc in ENCODINGS))
    aliases.sort()
    out.append('// 字体名（小写，不带子集前缀）→ 标准字体，按名字排序\nconst StdFontAlias kStdFontAliases[] = {\n%s\n};\n'
               'const size_t kStdFontAliasCount = sizeof(kStdFontAliases) / sizeof(kStdFontAliases[0]);\n'
               % emit_array(aliases, 3, lambda kv: '{%s, StdFont::%s}' % (c_string(kv[0]), kv[1].replace('-', ''))))
    out.append('// 上下伸缩部（千分之一 em）；Symbol 与 ZapfDingbats 没有公开数值，记 0\n'
               'const StdFontMetric kStdFontMetrics[] = {\n%s\n};\n' % emit_array(
                   STD_FONTS, 2, lambda std: '{%s, %s}' % (
                       basic.get(std, {}).get('ascent', '0'), basic.get(std, {}).get('descent', '0'))))
    out.append('} // namespace dpeng\n')

    with open(out_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(out))
    print('%s: 字形名 %d 个，宽度表 %d 张，字体名对照 %d 条' % (
        os.path.relpath(out_path), len(ordered), len(tables), len(aliases)))


if __name__ == '__main__':
    main()
