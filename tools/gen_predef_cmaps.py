#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later
"""生成预置 CMap 数据表 src/engine/fonts/predef_cmap_data.cpp。

数据来源是 Adobe 公开发布的 CMap 资源（Copyright 1990-2019 Adobe，BSD-3 条款），
即 poppler-data 软件包里的 cMap/ 目录。脚本只读取这些资源并产出本引擎自有格式的
紧凑数据；运行时不依赖 poppler-data。

    tools/gen_predef_cmaps.py [资源根目录=/usr/share/poppler] [输出文件]

取用的 CMap：Adobe-GB1 / CNS1 / Japan1 / Japan2 / Korea1 五个字符集里带"码位→CID"
映射的编码（GBK-EUC-H、UniGB-UCS2-H、90ms-RKSJ-H、UniKS-UCS2-H ……），以及它们经
usecmap 引用的 CMap。Adobe-xx1-n、Adobe-xx1-H-CID 这类只用于 PostScript 的 ROS 转换、
不会在 PDF 里当编码用的不收。各字符集的 UniX-UTF8-H 与 UniX-UTF32-H 的映射按
Unicode 标量完全相同，只留 UTF32，UTF8 的名字在查表时折算过去。

数据格式（小端；varint 为 7 位一组、最高位表示还有后续字节的 LEB128；
zigzag 是 (v << 1) ^ (v >> 63) 的 varint）

  头      "DCM\\x02"、uint16 CMap 个数、(CMap 个数 + 5) 个 uint32 偏移：
          依次为各 CMap 记录（按名字升序）与 GB1 / CNS1 / Japan1 / Japan2 / Korea1 的
          CID→Unicode 数据（取自 Adobe-xx1-UCS2），相对数据块起点的字节偏移
  CMap    varint 名字长度、名字（ASCII）
          varint 继承的 CMap 序号加一（0 = 无；即资源里的 usecmap）
          uint8 字符集（1=GB1 2=CNS1 3=Japan1 4=Japan2 5=Korea1，0 = 同被继承者）
          uint8 标志：bit0 竖排
          varint 码空间区间数（0 = 同被继承者）；每个区间 uint8 字节数、varint lo、varint hi
          varint 映射条目数。条目每 16 个一组，按 lo 升序、互不重叠：
              组内第一个 varint lo、varint 起始 CID（绝对值），其余
              varint(lo - 前一条 hi - 1)、zigzag varint(cid - 前一条 cid)；
              每个条目再跟一个 varint(hi - lo)。映射到 CID 0 的条目取消继承来的映射。
              按 Unicode 取 CID 的 CMap（名字带 UCS2 / UTF16 / UTF32 / UTF8）以 Unicode
              标量为键，其余以码位为键
          varint 索引项数（条目少于 32 个时为 0）：uint32 条目区起点到各组第一个条目的距离
  CID→Unicode  uint32 CID 总数（含没有对应的）、varint 段数；每段 varint 起始 CID 与
          上一段末尾的距离、varint 值的个数，其后每个值 zigzag varint(与上一个值的差)。
          值为 Unicode 标量，0 = 没有对应的
"""

import os
import re
import sys

CID_COLLECTIONS = ('Adobe-GB1', 'Adobe-CNS1', 'Adobe-Japan1', 'Adobe-Japan2', 'Adobe-Korea1')
COLLECTION_IDS = {'GB1': 1, 'CNS1': 2, 'Japan1': 3, 'Japan2': 4, 'Korea1': 5}
INDEX_STRIDE = 16
INDEXED_MIN = 32      # 条目少于这个数的 CMap 不建索引（查找时顺序扫描）
LITERAL_BYTES = 48    # 源文件里每个字符串字面量的字节数


def varint(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def zigzag(v):
    return varint((v << 1) ^ -1 if v < 0 else v << 1)


def keyed_by_scalar(name):
    """按 Unicode 取 CID 的 CMap（名字带 UCS2 / UTF16 / UTF32 / UTF8）：映射以 Unicode 标量为键"""
    return bool(re.search(r'UCS2|UTF16|UTF32|UTF8', name))


def byte_length(code):
    return max(1, (code.bit_length() + 7) // 8)


def to_scalar(code, name):
    """多字节的码 → Unicode 标量：UTF-16BE 的代理对、UTF-8 的单字符序列；其余原样"""
    raw = code.to_bytes(byte_length(code), 'big')
    if 'UTF16' in name and len(raw) == 4:
        hi, lo = int.from_bytes(raw[:2], 'big'), int.from_bytes(raw[2:], 'big')
        if 0xD800 <= hi <= 0xDBFF and 0xDC00 <= lo <= 0xDFFF:
            return 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00)
    if 'UTF8' in name and len(raw) >= 2:
        try:
            text = raw.decode('utf-8')
            if len(text) == 1:
                return ord(text)
        except UnicodeDecodeError:
            pass
    return code


class Resource:
    """一个 Adobe CMap 资源文件的解析结果"""

    def __init__(self, path):
        text = open(path, encoding='latin-1').read().replace('\r', '')
        self.name = self._word(text, r'/CMapName\s*/(\S+)')
        self.vertical = self._word(text, r'/WMode\s+(\d+)') == '1'
        self.parent = self._word(text, r'/(\S+)\s+usecmap')
        self.ordering = (self._word(text, r'/Ordering\s*\(([^)]*)\)')
                         or self._word(text, r'/Ordering\s*/(\S+)'))
        self.spaces = []     # (字节数, lo, hi)
        self.mappings = []   # (lo, hi, 起始 CID)
        for body in self._sections(text, 'begincodespacerange', 'endcodespacerange'):
            for lo, hi in re.findall(r'<([0-9A-Fa-f]+)>\s*<([0-9A-Fa-f]+)>', body):
                self.spaces.append((len(lo) // 2, int(lo, 16), int(hi, 16)))
        for body in self._sections(text, 'begincidchar', 'endcidchar'):
            self.mappings += [(int(c, 16), int(c, 16), int(cid))
                              for c, cid in re.findall(r'<([0-9A-Fa-f]+)>\s+(\d+)', body)]
        for body in self._sections(text, 'begincidrange', 'endcidrange'):
            self.mappings += [(int(lo, 16), int(hi, 16), int(cid)) for lo, hi, cid in
                              re.findall(r'<([0-9A-Fa-f]+)>\s*<([0-9A-Fa-f]+)>\s+(\d+)', body)]

    @staticmethod
    def _word(text, pattern):
        m = re.search(pattern, text)
        return m.group(1).strip() if m else None

    @staticmethod
    def _sections(text, begin, end):
        for m in re.finditer(r'\b' + begin + r'\b(.*?)\b' + end + r'\b', text, re.S):
            yield m.group(1)


def own_table(res, by_scalar):
    """自有映射 {键: CID 或 None（CID 0）}：后出现的条目覆盖先出现的"""
    table = {}
    for lo, hi, cid in res.mappings:
        # 按标量取键时，三字节以上的序列在码位上连续不代表标量也连续：逐个码位展开
        if by_scalar and lo != hi and byte_length(hi) >= 3:
            for code in range(lo, hi + 1):
                table[to_scalar(code, res.name)] = cid + code - lo
            continue
        first = to_scalar(lo, res.name) if by_scalar else lo
        for key in range(first, first + hi - lo + 1):
            table[key] = cid + key - first
    return {k: (v if v else None) for k, v in table.items()}


def consolidate(table, keep_zero):
    """字典 → 升序的线性区段 [lo, hi, 起始 CID]"""
    out = []
    for key in sorted(table):
        cid = table[key]
        if cid is None and not keep_zero:
            continue
        cid = cid or 0
        if out and key == out[-1][1] + 1 and cid == out[-1][2] + (out[-1][1] - out[-1][0] + 1):
            out[-1][1] = key
        else:
            out.append([key, key, cid])
    return out


def emit_cmap(res, parent_index, entries):
    out = bytearray(varint(len(res.name))) + res.name.encode('ascii')
    out += varint(parent_index + 1)
    out.append(COLLECTION_IDS.get(res.ordering, 0))
    out.append(1 if res.vertical else 0)
    spaces = sorted(set(res.spaces))
    if not spaces and parent_index < 0:
        # 既没有 codespace 段也不继承：取一个覆盖全部键的等长空间
        nbytes = max(byte_length(e[1]) for e in entries) if entries else 2
        spaces = [(nbytes, 0, (1 << (8 * nbytes)) - 1)]
    out += varint(len(spaces))
    for nbytes, lo, hi in spaces:
        out.append(nbytes)
        out += varint(lo)
        out += varint(hi)
    out += varint(len(entries))
    stream = bytearray()
    marks = []
    prev_hi = prev_cid = 0
    for n, (lo, hi, cid) in enumerate(entries):
        if n % INDEX_STRIDE == 0:
            marks.append(len(stream))
            stream += varint(lo)
            stream += varint(cid)
        else:
            stream += varint(lo - prev_hi - 1)
            stream += zigzag(cid - prev_cid)
        stream += varint(hi - lo)
        prev_hi, prev_cid = hi, cid
    indexed = len(entries) >= INDEXED_MIN
    out += varint(len(marks) if indexed else 0)
    for m in marks if indexed else ():
        out += m.to_bytes(4, 'little')
    return bytes(out) + bytes(stream)


def normalize_space(unicode):
    return 0x20 if 0x2000 <= unicode <= 0x200A else unicode


def cid_to_unicode(root, collection):
    """一个字符集的 CID → Unicode：取自 Adobe-xx1-UCS2（CID → UCS-2 的 CMap）。
    返回列表，下标为 CID，0 = 没有对应的 Unicode"""
    path = os.path.join(root, 'cMap', collection, collection + '-UCS2')
    if not os.path.exists(path): # Japan2（方正书版字体）没有这样的 CMap
        return []
    text = open(path, encoding='latin-1').read().replace('\r', '')
    table = {}

    def scalar(hexcode):
        raw = bytes.fromhex(hexcode)
        units = [int.from_bytes(raw[i:i + 2], 'big') for i in range(0, len(raw) - 1, 2)]
        if len(units) == 2 and 0xD800 <= units[0] <= 0xDBFF and 0xDC00 <= units[1] <= 0xDFFF:
            return 0x10000 + ((units[0] - 0xD800) << 10) + units[1] - 0xDC00
        return units[0] if units else 0

    for body in Resource._sections(text, 'beginbfchar', 'endbfchar'):
        for cid, unicode in re.findall(r'<([0-9A-Fa-f]+)>\s*<([0-9A-Fa-f]+)>', body):
            table[int(cid, 16)] = scalar(unicode)
    for body in Resource._sections(text, 'beginbfrange', 'endbfrange'):
        body = re.sub(r'\[\s', ' [ ', body)   # 数组形式的左括号独立成记号
        for lo, hi, dst in re.findall(
                r'<([0-9A-Fa-f]+)>\s*<([0-9A-Fa-f]+)>\s*(\[[^\]]*\]|<[0-9A-Fa-f]+>)', body):
            lo, hi = int(lo, 16), int(hi, 16)
            if dst.startswith('['):
                for n, item in enumerate(re.findall(r'<([0-9A-Fa-f]+)>', dst)):
                    table[lo + n] = scalar(item)
            else:
                base = scalar(dst[1:-1])
                for cid in range(lo, hi + 1):
                    table[cid] = base + cid - lo
    # Adobe 把几个空白字形记成排版空格（U+2000–U+200A）。按普通空格处理，取词与搜索
    # 才会把它们当词的分隔
    return [normalize_space(table.get(cid, 0)) for cid in range(max(table) + 1)] if table else []


def emit_cid_to_unicode(root, collection):
    """一个字符集的 CID → Unicode（Unicode 标量；0 = 没有对应的）"""
    values = cid_to_unicode(root, collection)
    out = bytearray(len(values).to_bytes(4, 'little'))
    runs = []
    i = 0
    while i < len(values):
        if values[i] == 0:
            i += 1
            continue
        start = i
        while i < len(values) and values[i] != 0:
            i += 1
        runs.append((start, values[start:i]))
    out += varint(len(runs))
    base = 0
    for start, chunk in runs:
        out += varint(start - base)
        base = start + len(chunk)
        out += varint(len(chunk))
        prev = 0
        for v in chunk:
            out += zigzag(v - prev)
            prev = v
    return bytes(out)


def build(root):
    """读入全部资源，返回（名字列表（升序），逐个 CMap 的记录，CID→Unicode 数据）"""
    resources = {}
    for col in CID_COLLECTIONS:
        d = os.path.join(root, 'cMap', col)
        for f in sorted(os.listdir(d)):
            res = Resource(os.path.join(d, f))
            resources[res.name] = res

    def utf32_twin(name):     # X-UTF8-H → X-UTF32-H
        return name[:-len('-UTF8-H')] + '-UTF32-H' if name.endswith('-UTF8-H') else None

    # 带映射条目的编码（不含只用于 PostScript 的 Adobe-xx1-*；UTF8 版用 UTF32 版代替）
    parent_of = {}
    for name, res in resources.items():
        if not res.mappings or name.startswith('Adobe-') or utf32_twin(name) in resources:
            continue
        parent = res.parent
        if parent in resources and utf32_twin(parent) in resources:
            parent = utf32_twin(parent)
        parent_of[name] = parent
    # 被引用的 CMap（连同它自己引用的）一并收进来
    for name in list(parent_of):
        parent = parent_of[name]
        while parent in resources and parent not in parent_of:
            parent_of[parent] = resources[parent].parent
            parent = parent_of[parent]
    selected = sorted(parent_of)
    index = {name: i for i, name in enumerate(selected)}
    records = []
    for name in selected:
        res = resources[name]
        inherits = parent_of[name] in index
        table = own_table(res, keyed_by_scalar(name))
        records.append(emit_cmap(res, index[parent_of[name]] if inherits else -1,
                                 consolidate(table, inherits)))
    tables = {col: emit_cid_to_unicode(root, col) for col in CID_COLLECTIONS}
    return selected, records, tables


def cxx_bytes(data):
    """字节数据 → 相邻的字符串字面量。每个字节都写成 \\xNN，其后紧跟的总是反斜杠，
    不会被当成更多位的十六进制转义"""
    return '\n'.join('    "%s"' % ''.join('\\x%02x' % b for b in data[i:i + LITERAL_BYTES])
                     for i in range(0, len(data), LITERAL_BYTES))


ADOBE_NOTICE = '''//
// 内容源自 Adobe 公开发布的 CMap 资源，版权声明如下：
//
//   Copyright 1990-2019 Adobe. All rights reserved.
//
//   Redistribution and use in source and binary forms, with or without
//   modification, are permitted provided that the following conditions are met:
//   Redistributions of source code must retain the above copyright notice, this
//   list of conditions and the following disclaimer. Redistributions in binary
//   form must reproduce the above copyright notice, this list of conditions and
//   the following disclaimer in the documentation and/or other materials
//   provided with the distribution. Neither the name of Adobe nor the names of
//   its contributors may be used to endorse or promote products derived from
//   this software without specific prior written permission. THIS SOFTWARE IS
//   PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS
//   OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
//   WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
//   DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
//   LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
//   CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
//   SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
//   INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
//   CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
//   ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
//   POSSIBILITY OF SUCH DAMAGE.
'''


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = sys.argv[1] if len(sys.argv) > 1 else '/usr/share/poppler'
    dest = sys.argv[2] if len(sys.argv) > 2 else os.path.join(
        here, '..', 'src', 'engine', 'fonts', 'predef_cmap_data.cpp')
    names, records, tables = build(root)

    parts = records + [tables[c] for c in CID_COLLECTIONS]
    offsets = [4 + 2 + 4 * len(parts)]
    for part in parts[:-1]:
        offsets.append(offsets[-1] + len(part))
    blob = bytearray(b'DCM\x02' + len(names).to_bytes(2, 'little'))
    blob += b''.join(o.to_bytes(4, 'little') for o in offsets)
    blob += b''.join(parts)

    text = '''// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later
%s
// 预置 CMap 数据（由 tools/gen_predef_cmaps.py 生成，不要手工修改；格式见该脚本）。

#include "predefcmap_p.h"

namespace dpeng {

const char kPredefCmapData[] =
%s
    ;
const size_t kPredefCmapDataSize = sizeof(kPredefCmapData) - 1;

} // namespace dpeng
''' % (ADOBE_NOTICE, cxx_bytes(bytes(blob)))
    with open(dest, 'w', encoding='utf-8') as f:
        f.write(text)
    print('预置 CMap %d 个：%.1f KB；CID→Unicode：%.1f KB；合计 %.1f KB → %s' % (
        len(names), sum(map(len, records)) / 1024.0, sum(map(len, tables.values())) / 1024.0,
        len(blob) / 1024.0, dest))


if __name__ == '__main__':
    main()
