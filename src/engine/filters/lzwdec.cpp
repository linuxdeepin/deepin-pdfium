// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "lzwdec.h"

namespace dpeng {

bool decodeLzw(const uint8_t *src, size_t len, std::vector<uint8_t> &out, int earlyChange)
{
    if (!src || len == 0)
        return false;
    out.clear();
    if (earlyChange < 0)
        earlyChange = 1;

    struct Entry {
        uint16_t prev;
        uint8_t ch;
    };
    std::vector<Entry> table(4096);
    auto resetTable = [&table]() {
        for (int i = 0; i < 256; ++i) {
            table[i].prev = 0xFFFF;
            table[i].ch = static_cast<uint8_t>(i);
        }
    };
    resetTable();
    int next = 258;
    int codeBits = 9;

    uint32_t bitBuf = 0;
    int bitCnt = 0;
    size_t pos = 0;

    uint16_t prev = 0xFFFF;
    std::vector<uint8_t> stack;

    auto nextCode = [&](uint16_t *code) -> bool {
        while (bitCnt < codeBits) {
            if (pos >= len)
                return false;
            bitBuf = (bitBuf << 8) | src[pos++];
            bitCnt += 8;
        }
        *code = static_cast<uint16_t>((bitBuf >> (bitCnt - codeBits)) & ((1u << codeBits) - 1));
        bitCnt -= codeBits;
        return true;
    };

    auto emitEntry = [&](uint16_t c) {
        stack.clear();
        uint16_t cur = c;
        int guard = 0;
        while (cur != 0xFFFF && guard++ < 65536) {
            stack.push_back(table[cur].ch);
            cur = table[cur].prev;
        }
        for (auto it = stack.rbegin(); it != stack.rend(); ++it)
            out.push_back(*it);
    };

    uint16_t code = 0;
    while (nextCode(&code)) {
        if (code == 256) { // Clear
            resetTable();
            next = 258;
            codeBits = 9;
            prev = 0xFFFF;
            continue;
        }
        if (code == 257) // EOD
            break;

        if (code < 256) {
            emitEntry(code);
            if (prev != 0xFFFF && next < 4096) {
                table[next].prev = prev;
                table[next].ch = static_cast<uint8_t>(code);
                ++next;
            }
            prev = code;
        } else if (code >= 258 && code < next) {
            emitEntry(code);
            if (prev != 0xFFFF && next < 4096) {
                table[next].prev = prev;
                // 新表项的首字符 = 当前串的第一个字符（栈底）
                table[next].ch = stack.back();
                ++next;
            }
            prev = code;
        } else if (code == next && prev != 0xFFFF) {
            // KwKwK 情形：prev 串 + prev 串首字符
            emitEntry(prev);
            uint8_t first = stack.back();
            out.push_back(first);
            if (next < 4096) {
                table[next].prev = prev;
                table[next].ch = first;
                ++next;
            }
            prev = code;
        } else {
            break; // 非法码：停止
        }

        // 码宽切换（earlyChange 提前量）
        int bump = next + earlyChange;
        if (bump >= 4096)
            codeBits = 12;
        else if (bump >= 2048)
            codeBits = 12;
        else if (bump >= 1024)
            codeBits = 11;
        else if (bump >= 512)
            codeBits = 10;
        else
            codeBits = 9;
    }
    return !out.empty();
}

} // namespace dpeng
