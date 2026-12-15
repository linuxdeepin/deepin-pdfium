// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_BIDI_H
#define DPENG_BIDI_H

#include <cstddef>
#include <cstdint>

namespace dpeng {

// 双向文字（从右向左的希伯来文、阿拉伯文等）用的两张表，数据见 bidi_data.cpp（生成自
// Unicode 字符数据库）
struct BidiRange {
    char32_t lo, hi; // 闭区间
};
// 阿拉伯文、希伯来文的表现形式码位（带上下文形态的字母、连字）到普通字母的展开
struct PresentationForm {
    char32_t code;
    char32_t plain[3]; // 以 0 结尾
};

extern const PresentationForm kPresentationForms[];
extern const size_t kPresentationFormCount;
extern const BidiRange kRightToLeft[];
extern const size_t kRightToLeftCount;
extern const BidiRange kLeftToRight[];
extern const size_t kLeftToRightCount;
extern const BidiRange kBidiNumber[];
extern const size_t kBidiNumberCount;

// 字符的双向类型（够排文字顺序用的粗分类）
enum class Dir {
    LeftToRight, // 自左向右文字的字母（拉丁文、希腊文、汉字等）
    RightToLeft, // 自右向左文字的字母
    Number,      // 数字（欧洲数字、阿拉伯-印度数字）
    Neutral,     // 空白、标点、符号、组合用记号、控制字符
};

inline bool inRanges(char32_t c, const BidiRange *table, size_t count)
{
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (c < table[mid].lo)
            hi = mid;
        else if (c > table[mid].hi)
            lo = mid + 1;
        else
            return true;
    }
    return false;
}

inline Dir directionOf(char32_t c)
{
    if (inRanges(c, kRightToLeft, kRightToLeftCount))
        return Dir::RightToLeft;
    if (inRanges(c, kLeftToRight, kLeftToRightCount))
        return Dir::LeftToRight;
    if (inRanges(c, kBidiNumber, kBidiNumberCount))
        return Dir::Number;
    return Dir::Neutral;
}

// 表现形式码位换成普通字母：展开后的字符依次写入 out（最多 3 个），返回个数；
// 不是表现形式返回 0
inline int presentationFormExpand(char32_t c, char32_t *out)
{
    size_t lo = 0, hi = kPresentationFormCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (c < kPresentationForms[mid].code)
            hi = mid;
        else if (c > kPresentationForms[mid].code)
            lo = mid + 1;
        else {
            const PresentationForm &f = kPresentationForms[mid];
            int n = 0;
            while (n < 3 && f.plain[n])
                out[n] = f.plain[n], ++n;
            return n;
        }
    }
    return 0;
}

} // namespace dpeng

#endif // DPENG_BIDI_H
