// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_ENCODING_H
#define DPENG_ENCODING_H

#include <cstdint>
#include <string>
#include <vector>

namespace dpeng {

struct PdfDict;
class DocumentCtx;

// 简单字体的字符编码 → Unicode 映射。
// 覆盖：内置编码（Standard / WinAnsi / MacRoman，以及 Symbol、ZapfDingbats 各自的）+ /Differences 覆盖
// + glyph 名解析。
class SimpleEncoding {
public:
    enum class Builtin { Standard, WinAnsi, MacRoman, Symbol, Dingbats };

    explicit SimpleEncoding(Builtin b);

    // 依字体字典构建：/Encoding 名称或差异字典。字体字典没写 /Encoding 时以 implied 为基础编码
    // （差异字典缺 /BaseEncoding 时同样）
    static SimpleEncoding fromFontDict(DocumentCtx *ctx, const PdfDict *fontDict,
                                       Builtin implied = Builtin::Standard);

    // 码位 → Unicode；映射失败返回 0xFFFD
    uint32_t toUnicode(uint8_t code) const;

    // 码位在 /Differences 里给出的字形名；没有为空串
    const std::string &glyphName(uint8_t code) const { return mNames[code]; }

    // 记下字体程序自带的编码里某码位的字形名（该码位没有 /Differences 名字时才记）
    void setBuiltinName(uint8_t code, const std::string &name);

    Builtin builtin() const { return mBuiltin; }

    // 字体字典里是否写了 /Encoding（预置名或差异字典）
    bool hasEncoding() const { return mHasEncoding; }

private:
    void applyDifferences(DocumentCtx *ctx, const PdfDict *diffDict);

    Builtin mBuiltin = Builtin::Standard;
    bool mHasEncoding = false;
    uint32_t mTable[256];
    std::string mNames[256]; // 码位的字形名（/Differences，或字体程序自带的编码）
};

// glyph 名 → Unicode（Adobe Glyph List；另有 uniXXXX / uXXXXXX 规则）；未知返回 0
uint32_t glyphNameToUnicode(const std::string &name);
// Unicode → AGL 里的字形名；没有返回空串
std::string unicodeToGlyphName(uint32_t unicode);
// Unicode → MacRomanEncoding 的码位（0x20–0xFF）；MacRoman 里没有这个字符返回 0
uint8_t macRomanCode(uint32_t unicode);

} // namespace dpeng

#endif // DPENG_ENCODING_H
