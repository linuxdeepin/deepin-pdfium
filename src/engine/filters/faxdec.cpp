// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// CCITT Group 3 / Group 4（ITU-T T.4 / T.6）传真解码。
// 码表见 fax_tables.h（T.4 的标准码字，由 tools/gen_fax_tables.py 生成）。二维行按 T.6 图 1
// 的思路逐行还原：以参考行上的"变化元素"定位 b1、b2，模式码决定垂直平移、通过还是水平编码。

#include "faxdec.h"

#include <algorithm>
#include <cstdint>

#include "fax_tables.h"

namespace dpeng {

namespace {

constexpr int kLookBits = 13; // 游程码最长 13 位

// 一行像素（位图，高位在前，1 = 白）
struct Row {
    std::vector<uint8_t> bits;
    int columns;

    explicit Row(int cols) : bits((static_cast<size_t>(cols) + 7) / 8, 0), columns(cols) {}

    bool white(int x) const { return (bits[static_cast<size_t>(x >> 3)] >> (7 - (x & 7))) & 1; }

    void fill(int from, int to, bool isWhite)
    {
        from = std::max(from, 0);
        to = std::min(to, columns);
        for (int x = from; x < to; ++x) {
            uint8_t &b = bits[static_cast<size_t>(x >> 3)];
            const uint8_t mask = static_cast<uint8_t>(1 << (7 - (x & 7)));
            b = isWhite ? static_cast<uint8_t>(b | mask) : static_cast<uint8_t>(b & ~mask);
        }
    }

    void clear(bool isWhite) { std::fill(bits.begin(), bits.end(), isWhite ? 0xFF : 0); }
};

// 一行上的变化元素：位置，以及从该位置起的像素颜色。位置 0 恒为第一个变化元素。
// 末尾补三个 columns 作哨兵，颜色交替：参考行上没有符合条件的变化元素时 b1、b2 都落在哨兵上
struct Changes {
    std::vector<int> at;
    std::vector<uint8_t> isWhite; // 与 at 对应
};

void buildChanges(const Row &row, Changes *out)
{
    out->at.clear();
    out->isWhite.clear();
    out->at.push_back(0);
    out->isWhite.push_back(row.white(0) ? 1 : 0);
    for (int x = 1; x < row.columns; ++x) {
        const bool w = row.white(x);
        if (w != row.white(x - 1)) {
            out->at.push_back(x);
            out->isWhite.push_back(w ? 1 : 0);
        }
    }
    uint8_t color = out->isWhite.back();
    for (int k = 0; k < 3; ++k) {
        out->at.push_back(row.columns);
        out->isWhite.push_back(color = static_cast<uint8_t>(color ? 0 : 1));
    }
}

// 游程码解码表：以 13 位前瞻为索引直接得到码长与游程（码表是前缀码，一个前瞻窗口只对应一个码字）
struct RunEntry {
    int16_t run;
    int8_t len; // 0 = 不是任何码字的前缀
};

struct RunTable {
    RunEntry entries[1 << kLookBits] = {};

    RunTable(const FaxCode *term, size_t termCount, const FaxCode *makeup, size_t makeupCount)
    {
        auto add = [this](const FaxCode &c) {
            if (c.len <= 0 || c.len > kLookBits)
                return;
            const uint32_t base = c.code << (kLookBits - c.len);
            const uint32_t span = 1u << (kLookBits - c.len);
            for (uint32_t k = 0; k < span; ++k) {
                entries[base + k].run = static_cast<int16_t>(c.run);
                entries[base + k].len = static_cast<int8_t>(c.len);
            }
        };
        for (size_t i = 0; i < termCount; ++i)
            add(term[i]);
        for (size_t i = 0; i < makeupCount; ++i)
            add(makeup[i]);
    }
};

struct Tables {
    RunTable white, black;
    Tables()
        : white(kFaxWhiteTerm, kFaxWhiteTermCount, kFaxWhiteMakeup, kFaxWhiteMakeupCount),
          black(kFaxBlackTerm, kFaxBlackTermCount, kFaxBlackMakeup, kFaxBlackMakeupCount)
    {
    }
};

const Tables &tables()
{
    static const Tables t;
    return t;
}

// 位读取器：高位在前；前瞻时数据末尾补 0，可按字节对齐
struct BitFeeder {
    const uint8_t *src;
    size_t len;
    size_t bitPos = 0; // 已读位数

    BitFeeder(const uint8_t *s, size_t l) : src(s), len(l) {}

    size_t totalBits() const { return len * 8; }
    bool atEnd() const { return bitPos >= totalBits(); }

    bool bit(int *out)
    {
        if (atEnd())
            return false;
        *out = (src[bitPos >> 3] >> (7 - (bitPos & 7))) & 1;
        ++bitPos;
        return true;
    }

    uint32_t peek() const
    {
        uint32_t v = 0;
        for (int n = 0; n < kLookBits; ++n) {
            const size_t pos = bitPos + static_cast<size_t>(n);
            const int b = pos < totalBits() ? (src[pos >> 3] >> (7 - (pos & 7))) & 1 : 0;
            v = (v << 1) | static_cast<uint32_t>(b);
        }
        return v;
    }

    void alignByte() { bitPos = (bitPos + 7) & ~size_t(7); }
};

// 读一个游程：若干加长码后跟一个终止码。数据不够或码字不认识返回 -1
int readRun(BitFeeder &f, bool white)
{
    const RunTable &t = white ? tables().white : tables().black;
    int total = 0;
    for (int guard = 0; guard < 64; ++guard) {
        const RunEntry e = t.entries[f.peek()];
        if (e.len == 0 || f.bitPos + static_cast<size_t>(e.len) > f.totalBits())
            return -1;
        f.bitPos += static_cast<size_t>(e.len);
        total += e.run;
        if (e.run < 64)
            return total; // 终止码的游程是 0–63
    }
    return -1;
}

enum Mode { V0, VR1, VR2, VR3, VL1, VL2, VL3, Pass, Horizontal, Eol, Bad };

// 读二维模式码。EOL（000000000001，前面允许有填充 0）也在这里识别；
// 0000001xxx 是扩展码（T.6 的未压缩模式等），PDF 里不该出现，按坏数据对待
Mode readMode(BitFeeder &f)
{
    int zeros = 0;
    int b = 0;
    while (true) {
        if (!f.bit(&b))
            return Bad;
        if (b == 0) {
            if (++zeros > 64)
                return Bad;
            continue;
        }
        switch (zeros) {
        case 0:
            return V0; // 1
        case 1:
            return f.bit(&b) && b ? VR1 : VL1; // 011 / 010
        case 2:
            return Horizontal; // 001
        case 3:
            return Pass; // 0001
        case 4:
            return f.bit(&b) && b ? VR2 : VL2; // 000011 / 000010
        case 5:
            return f.bit(&b) && b ? VR3 : VL3; // 0000011 / 0000010
        default:
            return zeros >= 11 ? Eol : Bad;
        }
    }
}

// 模式码对应的 a1 相对 b1 的偏移
int modeDelta(Mode mode)
{
    switch (mode) {
    case VR1:
        return 1;
    case VR2:
        return 2;
    case VR3:
        return 3;
    case VL1:
        return -1;
    case VL2:
        return -2;
    case VL3:
        return -3;
    default:
        return 0;
    }
}

} // namespace

bool decodeFax(const uint8_t *src, size_t len, const FaxParams &p, std::vector<uint8_t> &out)
{
    out.clear();
    if (!src || len == 0 || p.columns <= 0 || p.columns > 1 << 20)
        return false;

    const int columns = p.columns;
    const size_t rowBytes = (static_cast<size_t>(columns) + 7) / 8;
    BitFeeder f(src, len);
    Row ref(columns);
    ref.clear(true); // 首行的参考行是想象中的全白行
    Changes refChanges;
    buildChanges(ref, &refChanges);
    Row cur(columns);

    int rowsDone = 0;
    const bool group4 = p.k < 0;
    bool failed = false;

    // 行首的 EOL：返回 1 = 读到一个（已消费），0 = 没有，-1 = 数据完了。
    // 不论 /EndOfLine 是否为真都探测：很多编码器不理会这个开关，行首照样带 EOL
    auto readEol = [&]() -> int {
        for (size_t zeros = 0;; ++zeros) {
            const size_t pos = f.bitPos + zeros;
            if (pos >= f.totalBits())
                return -1;
            const int b = (f.src[pos >> 3] >> (7 - (pos & 7))) & 1;
            if (b != 0) {
                if (zeros < 11)
                    return 0;
                f.bitPos = pos + 1;
                return 1;
            }
            if (zeros >= 64)
                return 0;
        }
    };

    while (!(p.rows > 0 && rowsDone >= p.rows) && !failed && !f.atEnd()) {
        // 字节对齐的数据每行从字节边界开始。要先对齐再找 EOL：行尾的填充 0 会和下一行开头的 0
        // 连成一串，看着就像 EOL。对齐之后行首的码字最多 7 个前导 0，不会被误认
        if (p.byteAlign)
            f.alignByte();
        const int eol = readEol();
        if (eol < 0)
            break;
        if (eol == 1 && group4) {
            // G4 以 EOFB（连着的两个 EOL）收尾，个别编码器也会在数据开头放一个
            const int again = readEol();
            if (again < 0)
                break;
            if (again == 1 && rowsDone > 0)
                break;
        }
        bool oneD = p.k == 0; // MH：整幅都是一维行
        if (p.k > 0) {
            // MR：EOL 后一位是行类型，1 = 一维，0 = 二维
            int tag = 0;
            if (!f.bit(&tag))
                break;
            oneD = tag == 1;
        }

        cur.clear(false);
        int decodedTo = 0; // 已确定的像素数
        bool ok = false;

        if (oneD) {
            // 一维行：白、黑交替的游程
            int x = 0;
            bool white = true;
            ok = true;
            while (x < columns) {
                const int run = readRun(f, white);
                if (run < 0) {
                    ok = false;
                    break;
                }
                cur.fill(x, x + run, white);
                x += run;
                decodedTo = std::min(x, columns);
                white = !white;
            }
        } else {
            // 二维行
            int a0 = -1;      // 起始想象位置，在像素 0 之前
            bool white = true; // a0 处的颜色
            size_t cursor = 0; // 参考行变化元素的查找游标（a0 只增不减）
            const size_t n = refChanges.at.size();
            long guard = 0;
            while (a0 < columns) {
                if (guard++ > 4L * columns + 16) {
                    ok = false;
                    break;
                }
                // b1：参考行上 a0 右侧第一个与 a0 颜色相反的变化元素；b2：它后面的下一个变化元素
                size_t i = cursor;
                while (i < n && refChanges.at[i] <= a0)
                    ++i;
                cursor = i;
                while (i < n && (refChanges.isWhite[i] != 0) == white)
                    ++i;
                const int b1 = refChanges.at[i];
                const int b2 = refChanges.at[i + 1];
                const int from = a0 < 0 ? 0 : a0;

                const Mode mode = readMode(f);
                if (mode == Bad) {
                    ok = false;
                    break;
                }
                if (mode == Eol) {
                    // 这一行没编完就换了行：已解出的部分保留，其余补白
                    ok = a0 >= 0;
                    break;
                }
                if (mode == Horizontal) {
                    // 两个游程：先是 a0 颜色的，再是相反颜色的
                    const int r1 = readRun(f, white);
                    const int r2 = r1 < 0 ? -1 : readRun(f, !white);
                    if (r2 < 0) {
                        ok = false;
                        break;
                    }
                    cur.fill(from, from + r1, white);
                    cur.fill(from + r1, from + r1 + r2, !white);
                    a0 = from + r1 + r2;
                } else if (mode == Pass) {
                    // 通过模式：本行从 a0 到 b2 没有变化元素，这一段涂 a0 的颜色（不是照抄参考行），a0 移到 b2
                    cur.fill(from, b2, white);
                    a0 = b2;
                } else {
                    // 垂直模式：a1 = b1 ± n，a0 到 a1 涂 a0 的颜色
                    const int a1 = std::max(b1 + modeDelta(mode), from);
                    cur.fill(from, a1, white);
                    a0 = a1;
                    white = !white;
                }
                decodedTo = std::min(a0, columns);
            }
            ok = ok || a0 >= columns; // 解到了行尾
        }

        if (!ok) {
            // 解不下去：这一行留已解出的部分，其余补白，然后停止
            failed = true;
            cur.fill(decodedTo, columns, true);
            if (decodedTo <= 0)
                break;
        }
        out.insert(out.end(), cur.bits.begin(), cur.bits.end());
        buildChanges(cur, &refChanges);
        ++rowsDone;
    }

    // 行数已知而数据不够：余下的行补白
    if (p.rows > 0 && rowsDone < p.rows) {
        Row blank(columns);
        blank.clear(true);
        out.reserve(rowBytes * static_cast<size_t>(p.rows));
        while (rowsDone < p.rows) {
            out.insert(out.end(), blank.bits.begin(), blank.bits.end());
            ++rowsDone;
        }
    }

    if (p.blackIs1) {
        for (auto &b : out)
            b = static_cast<uint8_t>(~b);
    }
    return !out.empty();
}

} // namespace dpeng
