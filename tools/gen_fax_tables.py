#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later
"""生成 CCITT G3/G4 传真压缩的游程码表 src/engine/filters/fax_tables_data.cpp。

码字本身是 ITU-T T.4 建议表 1（终止码）、表 2（加长码）的公开标准内容。这里不手抄码表：
码表抄错一位，解码只会在某个游程上悄悄出错。脚本用 libtiff（经 Pillow）把每个码字实测出来，
两条路径互为印证：

* 编码：对某个游程长度编一张单行图，只让紧随其后的那个游程变化，各份数据的公共前缀
  就是它的码字。黑 0 像素这个游程编码器从来不会输出，改由解码路径搜索得到。
* 解码：把实测码字放进一张已知结构的码流，让 libtiff 解回来，游程必须原样出现。

自检码流用到的 T.6 模式码也拿 libtiff 的编码器对一遍。

    tools/gen_fax_tables.py [输出文件]

依赖 Pillow（要带 libtiff 支持）。只在生成数据文件时用到，引擎运行时不依赖它们。
"""

import io
import os
import struct
import sys
import tempfile

from PIL import Image

# T.6 的模式码。check_mode_codes() 拿 libtiff 编出来的码流核对一遍
V0, VR1, VR2, VR3 = '1', '011', '000011', '0000011'
VL1, VL2, VL3 = '010', '000010', '0000010'
H_MODE, PASS = '001', '0001'
EOFB = '000000000001' * 2  # G4 数据末尾的返回控制码
LINE = 24  # 自检码流的行宽

white_zero = ''  # 白 0 像素的终止码
white_one = ''   # 白 1 像素的终止码


def bitsof(data):
    return ''.join('%d' % ((b >> (7 - i)) & 1) for b in data for i in range(8))


def pack_rows(rows):
    """行像素 0 = 白、1 = 黑，按字节高位在前打包。libtiff 的传真编码器正是按这个极性取数的"""
    w = len(rows[0])
    out = bytearray()
    for row in rows:
        line = bytearray((w + 7) // 8)
        for x, c in enumerate(row):
            if c == '1':
                line[x >> 3] |= 1 << (7 - (x & 7))
        out += line
    return bytes(out)


def single(value):
    return value[0] if isinstance(value, tuple) else value


def encode(rows):
    """libtiff 按 G4 编码，返回压缩数据本身。rows 每项是一行像素，0 = 白、1 = 黑"""
    w, h = len(rows[0]), len(rows)
    buf = io.BytesIO()
    Image.frombytes('1', (w, h), pack_rows(rows)).save(buf, 'TIFF', compression='group4')
    buf.seek(0)
    tiff = Image.open(buf)
    off, count = single(tiff.tag_v2[273]), single(tiff.tag_v2[279])
    return buf.getvalue()[off:off + count]


def wrap_g4(raw, w, h):
    """把 G4 数据按 TIFF 标准极性（位 0 = 白）包成一页的 TIFF"""
    tags = [(256, w), (257, h), (258, 1), (259, 4), (262, 0), (273, 0), (277, 1), (278, h), (279, len(raw)), (284, 1)]
    data_off = 8 + 2 + 12 * len(tags) + 4
    out = struct.pack('<2sHI', b'II', 42, 8)
    ifd = struct.pack('<H', len(tags))
    for tag, val in tags:
        ifd += struct.pack('<HHII', tag, 4, 1, data_off if tag == 273 else val)
    return out + ifd + struct.pack('<I', 0) + raw


def decode(rows_in, raw):
    """libtiff 按 G4 解回，行像素 0 = 白、1 = 黑；解不出来或者中途报错返回 None。
    libtiff 遇到坏码字不抛异常，只往标准错误打印一行就把那一行丢下继续，所以要把标准错误接住"""
    w, h = len(rows_in[0]), len(rows_in)
    saved = os.dup(2)
    with tempfile.TemporaryFile() as captured:
        os.dup2(captured.fileno(), 2)
        try:
            im = Image.open(io.BytesIO(wrap_g4(raw, w, h))).convert('1')
            rows = [''.join('1' if im.getpixel((x, y)) == 0 else '0' for x in range(w)) for y in range(h)]
        except Exception:
            rows = None
        finally:
            os.dup2(saved, 2)
            os.close(saved)
            captured.seek(0)
            complained = captured.read() != b''
    return None if rows is None or complained else rows


def decode_row(stream, width):
    """让 libtiff 解一行，返回行像素（0 = 白）；解不出来或者中途报错返回 None"""
    bits = stream + EOFB
    bits += '0' * (-len(bits) % 8)
    rows = decode(['0' * width], bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8)))
    return rows[0] if rows else None


def common_head(strs):
    """各码流的公共前缀。数据末尾的 EOFB 每份数据都一样，不算在公共前缀里"""
    a, b = min(strs), max(strs)
    i = 0
    while i < len(a) and i < len(b) and a[i] == b[i]:
        i += 1
    head = a[:i]
    return head[:head.index(EOFB)] if EOFB in head else head


def after(prefix, s):
    if not s.startswith(prefix):
        raise SystemExit('码流 %s 不以 %s 开头' % (s, prefix))
    return s[len(prefix):]


def measure_by_encoding(white, black):
    """编码路径：每个游程编 63 或 64 张单行图，只让紧随其后的那个游程变化。
    游程码是前缀码，后一个游程的码字取遍了各种开头，公共前缀就停在所测游程的末尾"""
    # 整行都是黑的行：白 0 像素后紧跟黑游程
    white[0] = after(H_MODE, common_head([bitsof(encode(['1' * t + '0' * 7 + '1'])) for t in range(1, 64)]))
    for run in range(1, 64):
        # 白 run 后面跟 1–63 像素的黑。行尾再补一段白，免得头一个游程离行尾太近，被编成垂直模式
        white[run] = after(H_MODE, common_head([bitsof(encode(['0' * run + '1' * b + '0' * 10])) for b in range(1, 64)]))
    for run in range(1, 64):
        # 黑 run 开头，后面跟不同长度的白直到行尾（行尾由一个 V0 收束，各种长度都一样）
        head = common_head([bitsof(encode(['1' * run + '0' * w])) for w in range(5, 68)])
        if not head.endswith(V0):
            raise SystemExit('黑游程 %d 的码流收尾不是 V0：%s' % (run, head))
        black[run] = after(H_MODE + white[0], head[:-len(V0)])
    for m in list(range(64, 1729, 64)) + list(range(1792, 2561, 64)):
        # 游程 = 加长码 + 终止码（0–63 都试一遍）；白色后面跟 2 像素黑，黑色后面跟 7 像素白
        white[m] = after(H_MODE, common_head([bitsof(encode(['0' * (m + r) + '11' + '0' * 10])) for r in range(64)]))
        black[m] = after(H_MODE + white[0], common_head([bitsof(encode(['1' * (m + r) + '0' * 7 + '1'])) for r in range(64)]))
        if m >= 1792 and white[m] != black[m]:
            raise SystemExit('扩展加长码 %d 应当两色通用，实测不同：%s / %s' % (m, white[m], black[m]))


def check_mode_codes(white, black):
    """模式码核对：按 T.6 的规则手写几行最简编码，libtiff 编出来的必须一字不差。
    模式码只有十个，自检码流和引擎解码器都用它，值得单独对一遍"""
    W, B = white, black
    cases = [
        # (参考行, 本行, 本行的码字)。首行的参考行是想象中的全白行，b1 落在行尾
        (None, '01', VL1 + V0),                         # 白到离行尾 1 像素，黑到行尾
        (None, '0010', VL2 + VL1 + V0),                 # 离行尾 2 像素
        (None, '00100', VL3 + VL2 + V0),                # 离行尾 3 像素
        (None, '1' * 40, H_MODE + W[0] + B[40]),        # 整行都是黑：白 0 像素、黑到行尾
        # 通过：参考行的黑岛 [1,3) 落在本行黑段 [4,6) 左边，a0 跳到 b2 = 3，再白 1、黑 2
        ('01100000', '0000110000', PASS + H_MODE + W[1] + B[2] + V0),
        ('01110000', '00110000', VR1 + V0 + V0),        # 比参考行右移 1，黑段短 1，行尾再一段白
        ('01110000', '00011000', VR2 + VR1 + V0),       # 右移 2，黑段长 1
        ('0111100000', '0000110000', VR3 + VR1 + V0),   # 右移 3（黑岛要够长，不然成了通过）
    ]
    for ref, cur, codes in cases:
        stream = bitsof(encode([ref, cur] if ref else [cur]))
        head = bitsof(encode([ref])) if ref else ''
        head = head[:head.index(EOFB)] if head else head
        got = after(head, stream)  # 两行图的头一段就是第一行单独编码的结果
        if not got.startswith(codes + EOFB):
            raise SystemExit('本行 %s 应编成 %s，libtiff 编成 %s' % (cur, codes, got))
    print('模式码核对通过（V0、VL1–3、VR1–3、水平、通过）')


def decoded_runs(stream, width):
    """解一行并返回 (白游程, 黑游程)；不是“白、黑、白到底”的结构返回 None"""
    row = decode_row(stream, width)
    if row is None:
        return None
    blacks = row.count('1')
    whites = row.find('1') if blacks else width
    if row != '0' * whites + '1' * blacks + '0' * (width - whites - blacks):
        return None
    return whites, blacks


def measure_black_zero(black):
    """黑 0 像素：编码器不会输出，就用解码器搜。码流编成：水平模式（白 1、黑 run）、垂直模式挪到
    离行尾 k 像素处、再一段 k 像素的黑。候选解出这个带黑像素的图样，它就是黑 0 像素的码字。

    不能只看“解出来是整行白”：libtiff 遇到中途的 EOL 会把这一行剩下部分填白算作解出，
    黑游程的加长码再接一串 0 恰好会被这样放过。垂直模式换成两种不同的距离各试一遍，
    真码字的前缀不可能被两种后文同时补全"""
    for length in range(1, 14):
        hits = []
        for value in range(1 << length):
            cand = format(value, '0%db' % length)
            ok = True
            for vl, k in ((VL1, 1), (VL2, 2)):
                if decode_row(H_MODE + white_one + cand + vl + H_MODE + black[k] + white_zero, LINE) != '0' * (LINE - k) + '1' * k:
                    ok = False
                    break
            if ok:
                hits.append(cand)
        if hits:
            if len(hits) != 1:
                raise SystemExit('黑游程 0 的候选不唯一：%s' % hits)
            return hits[0]
    raise SystemExit('没找到黑游程 0 的码字')


def verify_by_decoding(white, black):
    """解码路径：把每个实测码字放进已知结构的码流让 libtiff 解回来，游程必须原样出现。
    白 run 后接黑 2 像素；白 0 像素后接黑 run。行尾由一个 V0 收束"""
    width = max(white) + 63 + 8  # 最长的“加长码 + 终止码”再接 2 像素黑也放得下
    for codes, is_white in ((white, True), (black, False)):
        for run, code in sorted(codes.items()):
            body = code + codes[0] if run >= 64 else code  # 加长码后面还得跟一个终止码
            stream = H_MODE + body + black[2] + V0 if is_white else H_MODE + white_zero + body + V0
            got = decoded_runs(stream, width)
            want = (run, 2) if is_white else (0, run)
            if not is_white and run == 0:
                want = (width, 0)  # 整行白
            if got != want:
                raise SystemExit('%s游程 %d 的码字 %s 解回来是 %s' % ('白' if is_white else '黑', run, code, got))
    print('解码器复核通过：白、黑各 %d 个码字' % len(white))


def check_prefix_free(codes, name):
    items = sorted((code, run) for run, code in codes.items())
    for (a, ra), (b, rb) in zip(items, items[1:]):
        if b.startswith(a):
            raise SystemExit('%s码表不是前缀码：%d 的 %s 是 %d 的 %s 的前缀' % (name, ra, a, rb, b))
    lengths = sorted(set(len(c) for c in codes.values()))
    print('%s码长：%s' % (name, lengths))


def emit(name, runs, codes):
    rows = ['{%d, 0x%X, %d}' % (run, int(codes[run], 2), len(codes[run])) for run in runs]
    return ('const FaxCode %s[] = {\n' % name
            + '\n'.join('    ' + ', '.join(rows[i:i + 5]) + ',' for i in range(0, len(rows), 5))
            + '\n};\nconst size_t %sCount = sizeof(%s) / sizeof(%s[0]);\n' % (name, name, name))


def main():
    global white_zero, white_one
    here = os.path.dirname(os.path.abspath(__file__))
    out_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        here, '..', 'src', 'engine', 'filters', 'fax_tables_data.cpp')

    # 极性自检：编一张已知的小图再解回来，必须原样
    sample = ['00111000000000000', '10000000000000000']
    if decode(sample, encode(sample)) != sample:
        raise SystemExit('极性不对：libtiff 的编码器和解码器对“哪一位是白”的约定不一致，测出来的码表不可信')

    white, black = {}, {}
    measure_by_encoding(white, black)
    white_zero = white[0]
    white_one = white[1]
    check_mode_codes(white, black)
    black[0] = measure_black_zero(black)
    print('白 0 像素：%s；黑 0 像素：%s（由解码器搜出）' % (white_zero, black[0]))
    for codes in (white, black):
        if sorted(r for r in codes if r < 64) != list(range(64)):
            raise SystemExit('终止码不完整：%s' % sorted(codes))
        if sorted(r for r in codes if r >= 64) != list(range(64, 1729, 64)) + list(range(1792, 2561, 64)):
            raise SystemExit('加长码不完整：%s' % sorted(codes))
    check_prefix_free(white, '白色')
    check_prefix_free(black, '黑色')
    verify_by_decoding(white, black)

    term = list(range(64))
    makeup = list(range(64, 1729, 64)) + list(range(1792, 2561, 64))
    out = ['''// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// 由 tools/gen_fax_tables.py 生成，勿手改。
// 内容是 ITU-T T.4 建议表 1（终止码）、表 2（加长码）的公开标准码字，
// 由脚本用 libtiff 的传真编解码器逐个实测得到。

#include "fax_tables.h"

namespace dpeng {

''']
    out.append('// 白色游程 0–63 的终止码\n' + emit('kFaxWhiteTerm', term, white))
    out.append('// 白色加长码（64 的倍数，以及 1792–2560 的扩展码）\n' + emit('kFaxWhiteMakeup', makeup, white))
    out.append('// 黑色游程 0–63 的终止码\n' + emit('kFaxBlackTerm', term, black))
    out.append('// 黑色加长码（64 的倍数，以及 1792–2560 的扩展码）\n' + emit('kFaxBlackMakeup', makeup, black))
    out.append('} // namespace dpeng\n')
    with open(out_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(out))
    print('已生成 %s：白、黑各 %d 个终止码、%d 个加长码' % (os.path.relpath(out_path), len(term), len(makeup)))


if __name__ == '__main__':
    main()
