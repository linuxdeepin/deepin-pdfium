// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "predict.h"

#include <cstring>

namespace dpeng {

namespace {

inline uint8_t leftByte(const std::vector<uint8_t> &prevRow, size_t rowStart, size_t idx,
                        int bpp)
{
    return idx >= static_cast<size_t>(bpp) ? prevRow[idx - bpp] : 0;
}

// 按位的左邻取值（bpp 不是整字节时逐位对齐）
uint8_t leftBits(const std::vector<uint8_t> &row, size_t bitIdx, int bppBits)
{
    if (bitIdx < static_cast<size_t>(bppBits))
        return 0;
    size_t src = bitIdx - bppBits;
    size_t byte = src >> 3;
    int off = src & 7;
    int v = (row[byte] << off) & 0xff;
    if (off && byte + 1 < row.size())
        v |= row[byte + 1] >> (8 - off);
    return static_cast<uint8_t>(v);
}

} // namespace

bool applyPngPredictor(const std::vector<uint8_t> &src, int colors, int bpc, int columns,
                       std::vector<uint8_t> &out)
{
    if (colors <= 0 || bpc <= 0 || columns <= 0)
        return false;
    int bppBits = colors * bpc;
    size_t rowBytes = (static_cast<size_t>(bppBits) * columns + 7) / 8;
    size_t bpp = (bppBits + 7) / 8; // 每像素字节数（向上取整）
    if (bpp > rowBytes)
        bpp = rowBytes;

    out.clear();
    std::vector<uint8_t> row(rowBytes, 0);
    std::vector<uint8_t> up(rowBytes, 0); // 上一行（原始重建结果）
    size_t i = 0;
    while (i + 1 <= src.size()) {
        uint8_t ft = src[i++];
        if (i + rowBytes > src.size())
            break; // 截断容错

        std::memcpy(row.data(), src.data() + i, rowBytes);
        i += rowBytes;

        switch (ft) {
        case 0: // None
            break;
        case 1: // Sub：左邻
            for (size_t k = 0; k < rowBytes; ++k) {
                uint8_t left = k >= bpp ? row[k - bpp] : 0;
                row[k] = static_cast<uint8_t>(row[k] + left);
            }
            break;
        case 2: // Up：上方
            for (size_t k = 0; k < rowBytes; ++k)
                row[k] = static_cast<uint8_t>(row[k] + up[k]);
            break;
        case 3: // Average
            for (size_t k = 0; k < rowBytes; ++k) {
                uint8_t left = k >= bpp ? row[k - bpp] : 0;
                row[k] = static_cast<uint8_t>(row[k] + ((left + up[k]) >> 1));
            }
            break;
        case 4: { // Paeth
            for (size_t k = 0; k < rowBytes; ++k) {
                int a = k >= bpp ? row[k - bpp] : 0; // left
                int b = up[k];                        // up
                int c = k >= bpp ? up[k - bpp] : 0;   // up-left
                int p = a + b - c;
                int pa = p > a ? p - a : a - p;
                int pb = p > b ? p - b : b - p;
                int pc = p > c ? p - c : c - p;
                int pred = (pa <= pb && pa <= pc) ? a : ((pb <= pc) ? b : c);
                row[k] = static_cast<uint8_t>(row[k] + pred);
            }
            break;
        }
        default:
            return false; // 未知过滤器类型
        }
        out.insert(out.end(), row.begin(), row.end());
        up = row;
    }
    return !out.empty();
}

void applyTiffPredictor(uint8_t *data, size_t len, int colors, int bpc)
{
    if (!data || len == 0 || colors <= 0 || bpc <= 0)
        return;
    if (bpc == 8) {
        for (size_t i = static_cast<size_t>(colors); i < len; ++i)
            data[i] = static_cast<uint8_t>(data[i] + data[i - colors]);
        return;
    }
    if (bpc == 16) {
        for (size_t i = static_cast<size_t>(colors) * 2; i + 1 < len; i += 2) {
            size_t j = i - static_cast<size_t>(colors) * 2;
            int cur = (data[i] << 8) | data[i + 1];
            int prev = (data[j] << 8) | data[j + 1];
            int v = (cur + prev) & 0xffff;
            data[i] = static_cast<uint8_t>(v >> 8);
            data[i + 1] = static_cast<uint8_t>(v & 0xff);
        }
        return;
    }

    // 1/2/4 位：分量序列为 c0..c(n-1) c0..，同名分量的间隔为 colors*bpc 位
    size_t rowBits = len * 8;
    size_t stride = static_cast<size_t>(colors) * bpc;
    long mask = (1L << bpc) - 1;
    auto getBits = [&](size_t bitPos) -> long {
        long v = 0;
        for (int k = 0; k < bpc; ++k)
            v = (v << 1) | ((data[(bitPos + k) >> 3] >> (7 - ((bitPos + k) & 7))) & 1);
        return v;
    };
    auto setBits = [&](size_t bitPos, long v) {
        for (int k = 0; k < bpc; ++k) {
            size_t bit = bitPos + static_cast<size_t>(k);
            if ((v >> (bpc - 1 - k)) & 1)
                data[bit >> 3] |= static_cast<uint8_t>(1 << (7 - (bit & 7)));
            else
                data[bit >> 3] &= static_cast<uint8_t>(~(1 << (7 - (bit & 7))));
        }
    };
    for (size_t bit = stride; bit + static_cast<size_t>(bpc) <= rowBits;
         bit += static_cast<size_t>(bpc)) {
        setBits(bit, (getBits(bit) + getBits(bit - stride)) & mask);
    }
}

} // namespace dpeng
