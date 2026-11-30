// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_STDMETRICS_H
#define DPENG_STDMETRICS_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace dpeng {

// PDF 标准 14 号字体。规范为它们规定了固定的字形宽度，没嵌入字体程序、也没给 /Widths
// 的字必须按这些宽度排字——不能指望系统里恰好有度量一致的替代字体
enum class StdFont : uint8_t {
    Courier,
    CourierBold,
    CourierOblique,
    CourierBoldOblique,
    Helvetica,
    HelveticaBold,
    HelveticaOblique,
    HelveticaBoldOblique,
    TimesRoman,
    TimesBold,
    TimesItalic,
    TimesBoldItalic,
    Symbol,
    ZapfDingbats,
};
constexpr int kStdFontCount = 14;

// 简单字体的内置编码（码位 → 字形名）
enum class StdEncoding : uint8_t { Standard, WinAnsi, MacRoman, Symbol, Dingbats };

// 以下数据表由 tools/gen_std_metrics.py 生成（stdmetrics_data.cpp）
struct StdGlyphName {
    uint32_t offset; // 字形名在 kStdGlyphNameText 里的起点
};
struct StdFontAlias {
    const char *name; // 小写、不带子集前缀
    StdFont font;
};
struct StdFontMetric {
    int ascent, descent; // 千分之一 em；没有公开数值的为 0
};

extern const char kStdGlyphNameText[];
extern const uint32_t kStdGlyphNameCount;
extern const StdGlyphName kStdGlyphNames[];          // 按字形名排序
extern const uint16_t *const kStdWidthTables[];      // 各宽度表
extern const uint8_t kStdFontTable[];                // 标准字体 → 宽度表下标
extern const uint32_t kStdGlyphUnicode[];             // 字形名下标 → Unicode，0 = 没有
extern const uint16_t *const kStdEncodingTables[];   // 内置编码 → 码位表
extern const StdFontAlias kStdFontAliases[];         // 按名字排序
extern const size_t kStdFontAliasCount;
extern const StdFontMetric kStdFontMetrics[];

// /BaseFont 是标准 14 号字体之一（或其常见别名，如 Arial → Helvetica）时得到它；
// 子集前缀（ABCDEF+）忽略，不区分大小写。不是返回 false
bool stdFontByName(const std::string &baseFont, StdFont *font);

// 字形名的下标（进宽度表、编码表用）；表里没有这个名字返回 -1
int stdGlyphIndex(const std::string &glyphName);

// 某标准字体里这个字形的宽度（千分之一 em）；该字体没有这个字形返回 0
int stdGlyphWidth(StdFont font, int glyphIndex);

// 字形对应的 Unicode；没有返回 0
char32_t stdGlyphUnicode(int glyphIndex);

// 内置编码里某码位的字形名下标；该码位没有字形返回 -1
int stdEncodedGlyph(StdEncoding encoding, uint8_t code);

// 字体的内置编码：Symbol、ZapfDingbats 各有自己的，其余是 StandardEncoding
StdEncoding stdBuiltInEncoding(StdFont font);

} // namespace dpeng

#endif // DPENG_STDMETRICS_H
