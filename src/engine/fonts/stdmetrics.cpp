// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "stdmetrics.h"

#include <cstring>

namespace dpeng {

bool stdFontByName(const std::string &baseFont, StdFont *font)
{
    // 去掉子集前缀：取最后一个 "+" 之后的部分
    size_t start = baseFont.rfind('+');
    start = start == std::string::npos ? 0 : start + 1;
    std::string name = baseFont.substr(start);
    for (char &c : name)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    if (name.empty())
        return false;

    size_t lo = 0, hi = kStdFontAliasCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int cmp = std::strcmp(name.c_str(), kStdFontAliases[mid].name);
        if (cmp == 0) {
            if (font)
                *font = kStdFontAliases[mid].font;
            return true;
        }
        if (cmp < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return false;
}

int stdGlyphIndex(const std::string &glyphName)
{
    size_t lo = 0, hi = kStdGlyphNameCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int cmp = std::strcmp(glyphName.c_str(), kStdGlyphNameText + kStdGlyphNames[mid].offset);
        if (cmp == 0)
            return static_cast<int>(mid);
        if (cmp < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return -1;
}

int stdGlyphWidth(StdFont font, int glyphIndex)
{
    if (glyphIndex < 0 || glyphIndex >= static_cast<int>(kStdGlyphNameCount))
        return 0;
    return kStdWidthTables[kStdFontTable[static_cast<size_t>(font)]][static_cast<size_t>(glyphIndex)];
}

char32_t stdGlyphUnicode(int glyphIndex)
{
    if (glyphIndex < 0 || glyphIndex >= static_cast<int>(kStdGlyphNameCount))
        return 0;
    return static_cast<char32_t>(kStdGlyphUnicode[static_cast<size_t>(glyphIndex)]);
}

int stdEncodedGlyph(StdEncoding encoding, uint8_t code)
{
    const uint16_t index = kStdEncodingTables[static_cast<size_t>(encoding)][code];
    return index == 0xFFFF ? -1 : static_cast<int>(index);
}

StdEncoding stdBuiltInEncoding(StdFont font)
{
    switch (font) {
    case StdFont::Symbol:
        return StdEncoding::Symbol;
    case StdFont::ZapfDingbats:
        return StdEncoding::Dingbats;
    default:
        return StdEncoding::Standard;
    }
}

} // namespace dpeng
