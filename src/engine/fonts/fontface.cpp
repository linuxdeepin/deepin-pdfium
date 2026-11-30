// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "fontface.h"

#include <cmath>
#include <cctype>
#include <cstring>
#include <utility>

#include <algorithm>
#include <array>
#include <initializer_list>

#include <fontconfig/fontconfig.h>
#include <freetype/tttables.h>

#include "base/bytesrc.h"
#include "filters/streamdec.h"
#include "fonts/gsubvert.h"
#include "format/lexio.h"
#include "format/docctx.h"
#include "format/pdfvar.h"
#include "text/bidi.h"

namespace dpeng {

FT_Library FontFace::ftLibrary()
{
    static FT_Library lib = nullptr;
    if (!lib) {
        if (FT_Init_FreeType(&lib) != 0)
            lib = nullptr;
    }
    return lib;
}

FontFace::~FontFace()
{
    if (mFace)
        FT_Done_Face(mFace);
}

namespace {

// 读取嵌入字体流（按流字典的过滤器解码）
bool loadFontStream(DocumentCtx *ctx, const PdfVar &fileVar, std::vector<uint8_t> &out)
{
    PdfVar v = ctx->resolve(fileVar);
    StreamPayload *sp = varAsStream(v);
    if (!sp)
        return false;
    return decodeStreamBytes(ctx, *sp, out) && !out.empty();
}

// 未嵌入字体的系统回退：由字体名推断 fontconfig 的匹配条件
struct SystemFontSpec {
    std::vector<std::string> families; // 匹配的族，按优先级：原字体名、常见替代族、泛型族
    std::string lang;                  // 语言偏好：zh-cn / ja / ko（空 = 不限）
    bool bold = false, italic = false, mono = false;
};

// 各类字体在 Linux 上的常见替代，度量兼容者优先（泛型族由系统配置决定，
// 未必合适——例如 serif 可能被配成一款无衬线字体，且族的优先级高于字重/倾斜）
const char *const kSansLatin[] = {"Nimbus Sans", "Liberation Sans", "Arimo", "DejaVu Sans",
                                  "Noto Sans", nullptr};
const char *const kSerifLatin[] = {"Nimbus Roman", "Liberation Serif", "Tinos", "DejaVu Serif",
                                   "Noto Serif", nullptr};
const char *const kMonoLatin[] = {"Nimbus Mono PS", "Liberation Mono", "Cousine",
                                  "DejaVu Sans Mono", "Noto Sans Mono", nullptr};
const char *const kSansCjk[] = {"Source Han Sans SC", "Noto Sans CJK SC", "Noto Sans SC",
                                "WenQuanYi Micro Hei", "WenQuanYi Zen Hei", nullptr};
const char *const kSerifCjk[] = {"Source Han Serif SC", "Noto Serif CJK SC", "Noto Serif SC",
                                 "AR PL UMing CN", nullptr};

std::string lowerAscii(std::string s)
{
    for (char &c : s)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool containsAny(const std::string &hay, std::initializer_list<const char *> needles)
{
    for (const char *n : needles) {
        if (hay.find(n) != std::string::npos)
            return true;
    }
    return false;
}

void appendAll(std::vector<std::string> *out, const char *const *list)
{
    for (int i = 0; list[i]; ++i)
        out->push_back(list[i]);
}

// 字体名 → 匹配条件。中/日/韩的字体名带上语言偏好，使 fontconfig 选用对应地区的字形；
// 衬线/等宽/粗体/斜体按名字里的常见词推断。
SystemFontSpec specForFontName(const std::string &raw)
{
    SystemFontSpec spec;
    std::string name = raw;
    const size_t plus = name.find('+');
    if (plus != std::string::npos && plus <= 7)
        name = name.substr(plus + 1); // 子集前缀 ABCDEF+Name
    const std::string low = lowerAscii(name);

    const bool japanese = containsAny(low, {"gothic", "mincho", "meiryo", "hiragino", "osaka",
                                            "msgothic", "msmincho", "yugothic", "yumincho",
                                            "notosansjp", "notoserifjp"});
    const bool korean = containsAny(low, {"gulim", "dotum", "batang", "myeongjo", "hangul", "gungsuh",
                                          "gungseo", "malgun", "nanum", "notosanskr", "notoserifkr"});
    const bool chinese = containsAny(low, {"simsun", "song", "sung", "ming", "hei", "kai", "fangsong",
                                           "yahei", "msyh", "pingfang", "source han", "noto sans cjk",
                                           "noto serif cjk", "noto sans sc", "noto serif sc", "wqy",
                                           "wenquanyi", "dengxian", "zhongsong", "liti", "xingkai",
                                           "caiyun", "stsong", "stfang", "stkai", "stxihei", "stzhong",
                                           "fzsong", "fzhei", "fzkai", "fzfangsong", "fzshu",
                                           "\xe5\xae\x8b", "\xe9\xbb\x91", "\xe6\xa5\xb7",
                                           "\xe4\xbb\xbf\xe5\xae\x8b", "\xe6\x80\x9d\xe6\xba\x90",
                                           "\xe6\x96\xb9\xe6\xad\xa3", "\xe5\x8d\x8e\xe6\x96\x87"});
    if (japanese)
        spec.lang = "ja";
    else if (korean)
        spec.lang = "ko";
    else if (chinese)
        spec.lang = "zh-cn";

    const bool serif = containsAny(low, {"times", "serif", "roman", "song", "sung", "ming", "kai",
                                         "fang", "mincho", "myeongjo", "batang", "gungsuh", "gungseo",
                                         "georgia", "garamond", "palatino", "book",
                                         "\xe5\xae\x8b", "\xe6\xa5\xb7", "\xe4\xbb\xbf\xe5\xae\x8b"});
    spec.mono = containsAny(low, {"courier", "mono", "consolas", "menlo", "typewriter"});
    spec.bold = containsAny(low, {"bold", "black", "heavy", "semibold", "demibold", "demi", "ultra"});
    spec.italic = containsAny(low, {"italic", "oblique", "slanted"});

    const char *const *latin = spec.mono ? kMonoLatin : (serif ? kSerifLatin : kSansLatin);
    const char *const *cjk = serif ? kSerifCjk : kSansCjk;
    if (!name.empty())
        spec.families.push_back(name);
    // 中/日/韩字体优先用同类的中/日/韩字体（它们也含西文字形）；西文字体则先西文替代族
    if (!spec.lang.empty()) {
        appendAll(&spec.families, cjk);
        appendAll(&spec.families, latin);
    } else {
        appendAll(&spec.families, latin);
        appendAll(&spec.families, cjk);
    }
    spec.families.push_back(spec.mono ? "monospace" : (serif ? "serif" : "sans-serif"));
    return spec;
}

// fontconfig 按族名匹配：返回字体文件路径；找不到返回空
std::string matchSystemFont(const SystemFontSpec &spec)
{
    FcInit();
    FcPattern *pat = FcPatternCreate();
    if (!pat)
        return std::string();
    for (const std::string &fam : spec.families)
        FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8 *>(fam.c_str()));
    if (!spec.lang.empty())
        FcPatternAddString(pat, FC_LANG, reinterpret_cast<const FcChar8 *>(spec.lang.c_str()));
    FcPatternAddInteger(pat, FC_WEIGHT, spec.bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
    FcPatternAddInteger(pat, FC_SLANT, spec.italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
    // 等宽由族名决定：加上 spacing 条件反而会让 fontconfig 改选别的字体
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern *hit = FcFontMatch(nullptr, pat, &res);
    std::string path;
    if (hit && res == FcResultMatch) {
        FcChar8 *file = nullptr;
        if (FcPatternGetString(hit, FC_FILE, 0, &file) == FcResultMatch)
            path = reinterpret_cast<const char *>(file);
    }
    if (hit)
        FcPatternDestroy(hit);
    FcPatternDestroy(pat);
    return path;
}

// 覆盖指定字符的系统字体（逐字符回退用）：条件只给"含该字符 + 语言偏好"，不给族名——
// 族的匹配优先级高于字符覆盖，一旦给了族名，会选到不含该字符的字体。
// 按匹配质量排序后取第一个确实含该字符的字体。
std::string findFontCovering(char32_t uni, const std::string &lang)
{
    FcInit();
    FcPattern *pat = FcPatternCreate();
    FcCharSet *cs = FcCharSetCreate();
    if (!pat || !cs) {
        if (pat)
            FcPatternDestroy(pat);
        if (cs)
            FcCharSetDestroy(cs);
        return std::string();
    }
    FcCharSetAddChar(cs, uni);
    FcPatternAddCharSet(pat, FC_CHARSET, cs);
    if (!lang.empty())
        FcPatternAddString(pat, FC_LANG, reinterpret_cast<const FcChar8 *>(lang.c_str()));
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);

    std::string path;
    FcResult res = FcResultNoMatch;
    FcFontSet *set = FcFontSort(nullptr, pat, FcTrue, nullptr, &res);
    if (set) {
        for (int i = 0; i < set->nfont && path.empty(); ++i) {
            FcCharSet *fontCs = nullptr;
            if (FcPatternGetCharSet(set->fonts[i], FC_CHARSET, 0, &fontCs) == FcResultMatch
                && fontCs && !FcCharSetHasChar(fontCs, uni)) {
                continue;
            }
            FcChar8 *file = nullptr;
            if (FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) == FcResultMatch)
                path = reinterpret_cast<const char *>(file);
        }
        FcFontSetDestroy(set);
    }
    FcPatternDestroy(pat);
    FcCharSetDestroy(cs);
    return path;
}

// 各文字体系的回退语言
std::string langForScript(int script)
{
    switch (script) {
    case 1: return "zh-cn";
    case 2: return "ja";
    case 3: return "ko";
    case 4: return "ar";
    case 5: return "he";
    case 6: return "th";
    case 7: return "hi";
    default: return "";
    }
}

// 带语言提示的回退字体在缓存里另占的一档（scriptOf 的取值之外）
constexpr int kHintedFallbackSlot = 100;

// 屏幕用小字的覆盖率 → 合成强度（0..255）。
// 低覆盖到中等覆盖被加深（最多 +9），接近实心时不再加深：细笔画不显虚淡，
// 粗笔画的边缘位置不变。增益 g(v) = 9·min(√(v/64), (255−v)/128)，上限 9。
const uint8_t *textGammaLut()
{
    static const std::array<uint8_t, 256> lut = [] {
        std::array<uint8_t, 256> t{};
        for (int i = 0; i < 256; ++i) {
            const float gain = 9.f * std::min(1.f, std::min(std::sqrt(i / 64.f), (255.f - i) / 128.f));
            t[static_cast<size_t>(i)] =
                static_cast<uint8_t>(std::clamp(i + static_cast<int>(std::lround(gain)), 0, 255));
        }
        return t;
    }();
    return lut.data();
}

} // namespace

std::shared_ptr<FontFace> FontFace::fromFontDict(DocumentCtx *ctx, const PdfDict *fontDict,
                                                 const PdfVar *source)
{
    if (!fontDict)
        return nullptr;
    if (ctx && source) {
        if (const std::shared_ptr<void> *hit = ctx->derivedFind(DocumentCtx::DerivedFont, *source))
            return std::static_pointer_cast<FontFace>(*hit);
    }
    std::shared_ptr<FontFace> face = loadFromDict(ctx, fontDict);
    if (ctx && source)
        ctx->derivedStore(DocumentCtx::DerivedFont, *source, face);
    return face;
}

static std::vector<std::pair<uint32_t, std::string>>
type1BuiltinEncoding(const std::vector<uint8_t> &data, size_t clearLength);

std::shared_ptr<FontFace> FontFace::loadFromDict(DocumentCtx *ctx, const PdfDict *fontDict)
{
    auto face = std::shared_ptr<FontFace>(new FontFace());
    const std::string *subtype = dictNameText(fontDict, "Subtype");
    const std::string *baseFont = dictNameText(fontDict, "BaseFont");

    if (subtype && *subtype == "Type3") {
        face->loadType3(ctx, fontDict);
        return face;
    }

    const bool isType0 = subtype && *subtype == "Type0";
    const PdfDict *cidDict = nullptr;
    PdfVar descendantHolder;
    if (isType0) {
        face->mCid = true;
        if (const PdfVar *kids = dictGet(fontDict, "DescendantFonts")) {
            PdfVar arr = ctx->resolve(*kids);
            if (const PdfArray *a = varAsArray(arr)) {
                if (!a->items.empty()) {
                    descendantHolder = ctx->resolve(a->items[0]);
                    cidDict = varAsDict(descendantHolder);
                }
            }
        }
    }

    // 编码：预置名（Identity-H、GBK-EUC-H ……）或嵌入的 CMap 流。不认识的名字按
    // 双字节恒等处理
    if (face->mCid) {
        const std::string *encName = dictNameText(fontDict, "Encoding");
        if (encName) {
            if (!CidMap::predefined(*encName, &face->mCidMap))
                face->mCidMap = CidMap::identity(false);
        } else if (const PdfVar *ev = dictGet(fontDict, "Encoding")) {
            PdfVar v = ctx->resolve(*ev);
            StreamPayload *sp = varAsStream(v);
            std::vector<uint8_t> data;
            if (sp && decodeStreamBytes(ctx, *sp, data) && !data.empty()) {
                std::string text(reinterpret_cast<const char *>(data.data()), data.size());
                if (!CidMap::parse(text, &face->mCidMap))
                    face->mCidMap = CidMap::identity(false);
                // 没有 /WMode 的竖排 CMap：名字通常带 -V
                if (!face->mCidMap.vertical()
                    && (text.find("-V") != std::string::npos || text.find("Vert") != std::string::npos))
                    face->mCidMap.setVertical(true);
            }
        }
        if (!face->mCidMap.valid())
            face->mCidMap = CidMap::identity(false);
        face->mVertical = face->mCidMap.vertical();
    } else {
        face->mEncoding = SimpleEncoding::fromFontDict(ctx, fontDict);
    }

    // ToUnicode
    if (const PdfVar *tu = dictGet(fontDict, "ToUnicode"))
        loadToUnicodeMap(ctx, *tu, face->mToUnicode);

    // 嵌入字体文件（优先 CID 描述符）
    const PdfDict *fd = nullptr;
    PdfVar fdHolder;
    if (face->mCid && cidDict) {
        if (const PdfVar *d = dictGet(cidDict, "FontDescriptor")) {
            fdHolder = ctx->resolve(*d);
            fd = varAsDict(fdHolder);
        }
        // 编码没说明字符集的（嵌入 CMap 不带 /Ordering）：取后代字体的 CIDSystemInfo，
        // 没有 ToUnicode 时按它查 CID → Unicode
        if (face->mCidMap.collection() == CidCollection::None) {
            if (const PdfVar *ci = dictGet(cidDict, "CIDSystemInfo")) {
                PdfVar info = ctx->resolve(*ci);
                if (const std::string *ordering = dictStrBytes(varAsDict(info), "Ordering"))
                    face->mCidMap.setCollection(cidCollectionFromOrdering(*ordering));
            }
        }
        // CIDToGIDMap
        if (const PdfVar *cm = dictGet(cidDict, "CIDToGIDMap")) {
            PdfVar resolved = ctx->resolve(*cm);
            StreamPayload *sp = varAsStream(resolved);
            if (sp) {
                std::vector<uint8_t> data;
                if (decodeStreamBytes(ctx, *sp, data)) {
                    size_t count = data.size() / 2;
                    face->mCidToGid.resize(count);
                    for (size_t i = 0; i < count; ++i) {
                        face->mCidToGid[i] =
                            static_cast<uint16_t>((data[2 * i] << 8) | data[2 * i + 1]);
                    }
                }
            }
        }
    } else {
        if (const PdfVar *d = dictGet(fontDict, "FontDescriptor")) {
            fdHolder = ctx->resolve(*d);
            fd = varAsDict(fdHolder);
        }
    }

    if (fd) {
        face->mSymbolic = (dictInteger(fd, "Flags", 0) & 4) != 0;
        // FontFile3 = CFF/OTF（按 /Subtype）；FontFile2 = TTF；FontFile = PFB/PFA
        const char *keys[] = {"FontFile3", "FontFile2", "FontFile"};
        for (const char *k : keys) {
            const PdfVar *fv = dictGet(fd, k);
            if (!fv)
                continue;
            if (!loadFontStream(ctx, *fv, face->mOwnData))
                continue;
            FT_Library lib = FontFace::ftLibrary();
            if (!lib)
                return nullptr;
            if (FT_New_Memory_Face(lib, face->mOwnData.data(),
                                   static_cast<FT_Long>(face->mOwnData.size()), 0,
                                   &face->mFace)
                == 0) {
                face->mEmbedded = true;
                face->pickCharmap();
                // Type1（/FontFile）：明文长度 /Length1；字体字典没给 /Encoding 的码位，
                // 按字体程序自带的编码取字形名
                if (std::strcmp(k, "FontFile") == 0 && !face->mCid) {
                    // 明文长度取字体文件流字典的 /Length1；没有时到 eexec 为止
                    PdfVar fontVar = ctx->resolve(*fv);
                    StreamPayload *fontStream = varAsStream(fontVar);
                    const int64_t len1 = fontStream
                                            ? dictInteger(&fontStream->dict, "Length1", -1)
                                            : -1;
                    size_t clear = len1 > 0 && static_cast<size_t>(len1) <= face->mOwnData.size()
                                       ? static_cast<size_t>(len1)
                                       : face->mOwnData.size();
                    if (len1 <= 0) {
                        const void *ee = std::memchr(face->mOwnData.data(), 'e', clear);
                        while (ee) {
                            const size_t off = static_cast<const uint8_t *>(ee) - face->mOwnData.data();
                            if (off + 5 <= clear && std::memcmp(ee, "eexec", 5) == 0) {
                                clear = off + 5;
                                break;
                            }
                            ee = off + 1 < clear ? std::memchr(static_cast<const uint8_t *>(ee) + 1, 'e', clear - off - 1) : nullptr;
                        }
                    }
                    for (const auto &pair : type1BuiltinEncoding(face->mOwnData, clear))
                        face->mEncoding.setBuiltinName(static_cast<uint8_t>(pair.first), pair.second);
                }
                break;
            }
            face->mFace = nullptr;
        }
    }

    // 系统回退：按字体名（族 / 语言 / 字重 / 倾斜）匹配系统字体；字体缺字形时再逐字符
    // 回退（fallbackForUnicode）。没有字体名时按泛型无衬线族兜底，文字仍可显示。
    // 标准 14 号字体没嵌入字体程序：字宽以规范为准，不随系统里替代字体的度量变
    if (baseFont && !face->mCid && !face->mEmbedded)
        face->mStandard = stdFontByName(*baseFont, &face->mStdFont);
    // 没嵌入、又没写 /Encoding 的西文字体：规范说缺省是 StandardEncoding，但制作工具和
    // Acrobat 都按 WinAnsiEncoding 理解（否则 0x80 起的欧元符、引号、省略号全认不出）。
    // 嵌入了字体程序的不在此列：按它自己的编码取字形
    if (!face->mCid && !face->mEmbedded && !face->mEncoding.hasEncoding())
        face->mEncoding = SimpleEncoding::fromFontDict(
                ctx, fontDict, SimpleEncoding::Builtin::WinAnsi);

    const SystemFontSpec spec = baseFont ? specForFontName(*baseFont) : SystemFontSpec();
    face->mFallbackLang = spec.lang; // 字体名暗示的语言，决定汉字等回退到哪个地区的字形
    if (!face->mFace)
        face->loadSystemFile(matchSystemFont(spec));

    // 宽度表：简单字体取 /Widths（自 /FirstChar 起）；CID 字体取 /W（缺省 /DW）
    auto isNum = [](const PdfVar &v) {
        return std::holds_alternative<int64_t>(v) || std::holds_alternative<double>(v);
    };
    if (face->mCid && cidDict) {
        face->mDefaultWidthEm = static_cast<float>(dictNumber(cidDict, "DW", 1000)) / 1000.f;
        if (!(face->mDefaultWidthEm > 0.f))
            face->mDefaultWidthEm = 1.f;
        if (const PdfVar *wv = dictGet(cidDict, "W")) {
            PdfVar w = ctx->resolve(*wv);
            if (auto arr = varAsArray(w)) {
                const auto &it = arr->items;
                size_t i = 0;
                while (i < it.size()) {
                    if (!isNum(it[i])) {
                        ++i;
                        continue;
                    }
                    uint32_t c = static_cast<uint32_t>(varInteger(it[i], 0));
                    if (i + 1 < it.size()) {
                        // c [w1 w2 ...]：自 c 起逐 CID
                        if (auto sub = varAsArray(it[i + 1])) {
                            for (size_t k = 0; k < sub->items.size(); ++k) {
                                face->mWidthRanges.push_back(
                                    WidthRange{c + static_cast<uint32_t>(k),
                                               c + static_cast<uint32_t>(k),
                                               static_cast<float>(varNumber(sub->items[k], 1000))
                                                   / 1000.f});
                            }
                            i += 2;
                            continue;
                        }
                        // cfirst clast w：闭区间同宽
                    if (i + 2 < it.size() && isNum(it[i + 1]) && isNum(it[i + 2])) {
                        face->mWidthRanges.push_back(
                            WidthRange{c, static_cast<uint32_t>(varInteger(it[i + 1], c)),
                                       static_cast<float>(varNumber(it[i + 2], 1000))
                                           / 1000.f});
                        i += 3;
                        continue;
                    }
                    ++i;
                }
            }
        }
        // 竖排度量：/DW2 [vy w1] 是缺省的竖排原点高度与推进量；/W2 给各 CID 的
        // c [w1y vx vy w0x …]（连续 CID 每 4 个数一组）或 cfirst clast w1y
        face->mVertVy = 0.88f;
        face->mVertW1 = -1.f;
        if (const PdfVar *dv = dictGet(cidDict, "DW2")) {
            PdfVar d = ctx->resolve(*dv);
            const PdfArray *da = varAsArray(d);
            const float vy = da && !da->items.empty() ? static_cast<float>(varNumber(da->items[0], 0.88)) / 1000.f
                                                      : 0.88f;
            const float w1 = da && da->items.size() > 1 ? static_cast<float>(varNumber(da->items[1], -1.0)) / 1000.f
                                                        : -1.f;
            if (std::isfinite(vy) && vy != 0.f)
                face->mVertVy = vy;
            if (std::isfinite(w1) && w1 != 0.f)
                face->mVertW1 = w1;
        }
        if (const PdfVar *wv = dictGet(cidDict, "W2")) {
            PdfVar w = ctx->resolve(*wv);
            if (auto arr = varAsArray(w)) {
                const auto &it = arr->items;
                size_t i = 0;
                auto metric = [&](const PdfVar &v, float fallback) -> float {
                    const float n = static_cast<float>(varNumber(v, static_cast<double>(fallback) * 1000.0))
                                    / 1000.f;
                    return std::isfinite(n) ? n : fallback;
                };
                while (i < it.size()) {
                    if (!isNum(it[i])) {
                        ++i;
                        continue;
                    }
                    uint32_t c = static_cast<uint32_t>(varInteger(it[i], 0));
                    if (i + 1 < it.size()) {
                        if (auto sub = varAsArray(it[i + 1])) {
                            for (size_t k = 0; k + 2 < sub->items.size(); k += 4, ++c) {
                                const float w1 = metric(sub->items[k], -1.f);
                                const float vx = metric(sub->items[k + 1], 0.f);
                                const float vy = metric(sub->items[k + 2], face->mVertVy);
                                face->mVertRanges.push_back(
                                    VertRange{c, c, w1 != 0.f ? w1 : face->mVertW1, vx, vy, true});
                            }
                            i += 2;
                            continue;
                        }
                        if (i + 2 < it.size() && isNum(it[i + 1]) && isNum(it[i + 2])) {
                            const float w1 = metric(it[i + 2], -1.f);
                            face->mVertRanges.push_back(VertRange{
                                c, static_cast<uint32_t>(varInteger(it[i + 1], c)),
                                w1 != 0.f ? w1 : face->mVertW1, 0.f, 0.f, false});
                            i += 3;
                            continue;
                        }
                    }
                    ++i;
                }
            }
        }
        }
    } else if (!face->mCid) {
        face->mFirstChar = static_cast<int>(dictInteger(fontDict, "FirstChar", 0));
        if (const PdfVar *wv = dictGet(fontDict, "Widths")) {
            PdfVar w = ctx->resolve(*wv);
            if (auto arr = varAsArray(w)) {
                face->mWidths.reserve(arr->items.size());
                for (auto &e : arr->items)
                    face->mWidths.push_back(static_cast<float>(varNumber(e, 0)) / 1000.f);
            }
        }
    }

    // 度量：缺省取字体程序；字体描述符给出 /Ascent /Descent 时以其为准（1000 单位制）
    if (face->mFace) {
        face->mUpem = face->mFace->units_per_EM ? static_cast<float>(face->mFace->units_per_EM)
                                                 : 1000;
        face->mAscender = static_cast<float>(face->mFace->ascender);
        face->mDescender = static_cast<float>(face->mFace->descender);
        if (fd) {
            if (const PdfVar *av = dictGet(fd, "Ascent"))
                face->mAscender = static_cast<float>(varNumber(*av, 0)) * face->mUpem / 1000.f;
            if (const PdfVar *dv = dictGet(fd, "Descent"))
                face->mDescender = static_cast<float>(varNumber(*dv, 0)) * face->mUpem / 1000.f;
        }
        if (!(face->mAscender > 0.f))
            face->mAscender = 0.8f * face->mUpem;
        if (!(face->mDescender < 0.f))
            face->mDescender = -0.2f * face->mUpem;
    }
    face->computeTextMetrics(fd);

    return face;
}

// 解析 Type1 字体程序明文部分自带的编码表（"/Encoding 256 array … dup 码位 /名字 put …
// readonly def" 或 "/Encoding [/名字 …] def"）。很多字体（如 LaTeX 的 Computer Modern）
// 的字体字典不带 /Encoding，码位只能靠这张表对应到字形。返回 码位 → 字形名
static std::vector<std::pair<uint32_t, std::string>> type1BuiltinEncoding(const std::vector<uint8_t> &data,
                                                                            size_t clearLength)
{
    std::vector<std::pair<uint32_t, std::string>> out;
    if (clearLength == 0 || clearLength > data.size())
        return out;
    const char *begin = reinterpret_cast<const char *>(data.data());
    const char *end = begin + clearLength;
    const char *p = begin;
    while ((p = static_cast<const char *>(std::memchr(p, '/', static_cast<size_t>(end - p))))
           && p != end) {
        const bool isKey = strncmp(p, "/Encoding", 9) == 0
                           && !(isalnum(static_cast<unsigned char>(p[9])) || p[9] == '_');
        if (isKey)
            break;
        ++p;
    }
    if (!p)
        return out;
    const char *cur = p + 9;
    auto skipWs = [&]() {
        while (cur < end && isspace(static_cast<unsigned char>(*cur)))
            ++cur;
        while (cur < end && *cur == '%') { // 注释
            while (cur < end && *cur != '\n' && *cur != '\r')
                ++cur;
            while (cur < end && isspace(static_cast<unsigned char>(*cur)))
                ++cur;
        }
    };
    skipWs();
    if (cur == end)
        return out;
    if (*cur == '[') { // 字面数组：按下标即码位
        ++cur;
        uint32_t code = 0;
        while (cur < end && *cur != ']' && code < 256) {
            skipWs();
            if (cur == end || *cur == ']')
                break;
            if (*cur == '/') {
                const char *name = ++cur;
                while (cur < end && !isspace(static_cast<unsigned char>(*cur)) && *cur != ']'
                       && *cur != '/')
                    ++cur;
                if (cur > name)
                    out.emplace_back(code, std::string(name, static_cast<size_t>(cur - name)));
                ++code;
            } else {
                ++cur;
            }
        }
        return out;
    }
    // "256 array … dup 码位 /名字 put …"：PFB 的段头（0x80 0x01 + 长度）出现在明文之前，
    // 这里只找 dup … put 对，不受它影响
    while (cur < end) {
        if (strncmp(cur, "dup", 3) == 0 && isspace(static_cast<unsigned char>(cur[3]))) {
            cur += 3;
            skipWs();
            bool neg = false;
            if (cur < end && *cur == '-') {
                neg = true;
                ++cur;
            }
            if (cur == end || !isdigit(static_cast<unsigned char>(*cur)))
                continue;
            long code = 0;
            while (cur < end && isdigit(static_cast<unsigned char>(*cur)))
                code = code * 10 + (*cur++ - '0');
            skipWs();
            if (cur < end && *cur == '/') {
                const char *name = ++cur;
                while (cur < end && !isspace(static_cast<unsigned char>(*cur)) && *cur != '/'
                       && *cur != ']' && *cur != '>')
                    ++cur;
                if (cur > name && code >= 0 && code < 256 && !neg)
                    out.emplace_back(static_cast<uint32_t>(code),
                                     std::string(name, static_cast<size_t>(cur - name)));
            }
            continue;
        }
        if (*cur == 'e' && strncmp(cur, "eexec", 5) == 0)
            break; // 明文到此为止
        ++cur;
    }
    return out;
}

// 标准编码里码位对应的字符名（Type3 字体用它查 /CharProcs）；没有返回空串
static std::string standardGlyphName(uint32_t code)
{
    static const char *const kNames[] = {
        "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand",
        "quoteright", "parenleft", "parenright", "asterisk", "plus", "comma", "hyphen",
        "period", "slash", "zero", "one", "two", "three", "four", "five", "six", "seven",
        "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question", "at",
        "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q",
        "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "bracketleft", "backslash",
        "bracketright", "asciicircum", "underscore", "quoteleft", "a", "b", "c", "d", "e", "f",
        "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "v", "w",
        "x", "y", "z", "braceleft", "bar", "braceright", "asciitilde"};
    if (code < 32 || code > 126)
        return std::string();
    return kNames[code - 32];
}

void FontFace::loadType3(DocumentCtx *ctx, const PdfDict *fontDict)
{
    mType3 = true;
    mUpem = 1000;
    mT3Metrics.resize(256);
    mT3Names.assign(256, std::string());

    if (const PdfVar *mv = dictGet(fontDict, "FontMatrix")) {
        PdfVar m = ctx->resolve(*mv);
        if (const PdfArray *ma = varAsArray(m)) {
            if (ma->items.size() == 6) {
                mT3Matrix = Map2D(static_cast<float>(varNumber(ma->items[0], 0)),
                                  static_cast<float>(varNumber(ma->items[1], 0)),
                                  static_cast<float>(varNumber(ma->items[2], 0)),
                                  static_cast<float>(varNumber(ma->items[3], 0)),
                                  static_cast<float>(varNumber(ma->items[4], 0)),
                                  static_cast<float>(varNumber(ma->items[5], 0)));
            }
        }
    }
    if (const PdfVar *rv = dictGet(fontDict, "Resources"))
        mT3Resources = ctx->resolve(*rv);
    if (const PdfVar *pv = dictGet(fontDict, "CharProcs")) {
        PdfVar p = ctx->resolve(*pv);
        if (auto holder = std::get_if<std::shared_ptr<PdfDict>>(&p))
            mT3Procs = *holder;
    }

    // 编码：/Differences 给出码位对应的字形过程名；其余码位按标准编码的字符名
    mEncoding = SimpleEncoding::fromFontDict(ctx, fontDict);
    if (const PdfVar *ev = dictGet(fontDict, "Encoding")) {
        PdfVar enc = ctx->resolve(*ev);
        if (const PdfVar *dv = dictGet(varAsDict(enc), "Differences")) {
            PdfVar diffs = ctx->resolve(*dv);
            if (const PdfArray *arr = varAsArray(diffs)) {
                // 数组形如 [首码位 /名字 /名字 … 首码位 /名字 …]
                uint32_t code = 0;
                for (const PdfVar &item : arr->items) {
                    PdfVar v = ctx->resolve(item);
                    if (std::holds_alternative<int64_t>(v) || std::holds_alternative<double>(v)) {
                        code = static_cast<uint32_t>(varInteger(v, 0));
                    } else if (auto n = varAsName(v)) {
                        if (code < 256)
                            mT3Names[code] = n->text;
                        ++code;
                    }
                }
            }
        }
    }
    for (uint32_t c = 0; c < 256; ++c) {
        if (mT3Names[c].empty())
            mT3Names[c] = standardGlyphName(c);
    }
    if (const PdfVar *tu = dictGet(fontDict, "ToUnicode"))
        loadToUnicodeMap(ctx, *tu, mToUnicode);

    // 宽度在字形空间里给出：乘字体矩阵的横轴比例得到文本空间的 em 比例
    const float xscale = std::sqrt(mT3Matrix.a * mT3Matrix.a + mT3Matrix.b * mT3Matrix.b);
    mFirstChar = static_cast<int>(dictInteger(fontDict, "FirstChar", 0));
    if (const PdfVar *wv = dictGet(fontDict, "Widths")) {
        PdfVar w = ctx->resolve(*wv);
        if (auto arr = varAsArray(w)) {
            mWidths.reserve(arr->items.size());
            for (const PdfVar &e : arr->items)
                mWidths.push_back(static_cast<float>(varNumber(e, 0)) * xscale);
        }
    }

    // 上下伸缩部（文本空间的千单位）：字体页框给出时取大写 A、小写 g 的字形上沿 / 下沿，
    // 否则取页框的上下沿
    int ascent = 0, descent = 0, fontBox[4] = {0, 0, 0, 0};
    bool haveFontBox = false;
    if (const PdfVar *bv = dictGet(fontDict, "FontBBox")) {
        PdfVar b = ctx->resolve(*bv);
        if (const PdfArray *ba = varAsArray(b)) {
            if (ba->items.size() == 4) {
                fontBox[0] = static_cast<int>(std::lround(varNumber(ba->items[0], 0) * mT3Matrix.a * 1000.f));
                fontBox[1] = static_cast<int>(std::lround(varNumber(ba->items[1], 0) * mT3Matrix.d * 1000.f));
                fontBox[2] = static_cast<int>(std::lround(varNumber(ba->items[2], 0) * mT3Matrix.a * 1000.f));
                fontBox[3] = static_cast<int>(std::lround(varNumber(ba->items[3], 0) * mT3Matrix.d * 1000.f));
                haveFontBox = fontBox[0] || fontBox[1] || fontBox[2] || fontBox[3];
            }
        }
    }
    if (!haveFontBox) {
        // 没有页框：各字形 d1 声明的包围盒的并集
        bool first = true;
        for (uint32_t c = 0; c < 256; ++c) {
            if (const Type3Metrics *m = type3Metrics(ctx, c)) {
                if (!m->hasBox)
                    continue;
                if (first) {
                    for (int k = 0; k < 4; ++k)
                        fontBox[k] = m->box[k];
                    first = false;
                } else {
                    fontBox[0] = std::min(fontBox[0], m->box[0]);
                    fontBox[1] = std::min(fontBox[1], m->box[1]);
                    fontBox[2] = std::max(fontBox[2], m->box[2]);
                    fontBox[3] = std::max(fontBox[3], m->box[3]);
                }
            }
        }
    }
    if (const Type3Metrics *a = type3Metrics(ctx, 'A')) {
        ascent = a->hasBox && a->box[3] != a->box[1] ? a->box[3] : fontBox[3];
    } else {
        ascent = fontBox[3];
    }
    if (const Type3Metrics *g = type3Metrics(ctx, 'g')) {
        descent = g->hasBox && g->box[3] != g->box[1] ? g->box[1] : fontBox[1];
    } else {
        descent = fontBox[1];
    }
    if (ascent == 0 && descent == 0) {
        ascent = 800;
        descent = -200;
    }
    mTextAscent = ascent;
    mTextDescent = descent;
}

const FontFace::Type3Metrics *FontFace::type3Metrics(DocumentCtx *ctx, uint32_t code) const
{
    if (!ctx || !mT3Procs || code >= 256)
        return nullptr;
    Type3Metrics &m = mT3Metrics[code];
    if (m.loaded)
        return m.usable ? &m : nullptr;
    m.loaded = true;
    const std::string &name = mT3Names[code];
    if (name.empty())
        return nullptr;
    const PdfVar *sv = dictGet(mT3Procs.get(), name.c_str());
    if (!sv)
        return nullptr;
    PdfVar s = ctx->resolve(*sv);
    StreamPayload *sp = varAsStream(s);
    if (!sp || !decodeStreamBytes(ctx, *sp, m.content) || m.content.empty())
        return nullptr;
    m.usable = true;

    // 过程开头的 d0（wx wy）或 d1（wx wy llx lly urx ury）
    const float xscale = std::sqrt(mT3Matrix.a * mT3Matrix.a + mT3Matrix.b * mT3Matrix.b);
    ByteSource src = ByteSource::wrap(m.content.data(), m.content.size());
    LexReader r(src);
    std::vector<double> nums;
    for (int guard = 0; guard < 64; ++guard) {
        LexToken t = r.next();
        if (t.kind == LexToken::Kind::End)
            break;
        if (t.kind == LexToken::Kind::Integer || t.kind == LexToken::Kind::Real) {
            nums.push_back(t.kind == LexToken::Kind::Integer ? static_cast<double>(t.i) : t.d);
            continue;
        }
        if (t.kind == LexToken::Kind::Keyword && (t.s == "d0" || t.s == "d1")) {
            if (!nums.empty())
                m.advanceEm = static_cast<float>(nums[0] * xscale);
            if (t.s == "d1" && nums.size() >= 6 && nums[4] > nums[2] && nums[5] > nums[3]) {
                Area g(static_cast<float>(nums[2] * 1000.0), static_cast<float>(nums[5] * 1000.0),
                       static_cast<float>(nums[4] * 1000.0), static_cast<float>(nums[3] * 1000.0));
                g.unset = false;
                Area t3 = mapArea(mT3Matrix, g);
                m.box[0] = static_cast<int>(std::lround(std::min(t3.l, t3.r)));
                m.box[1] = static_cast<int>(std::lround(t3.b));
                m.box[2] = static_cast<int>(std::lround(std::max(t3.l, t3.r)));
                m.box[3] = static_cast<int>(std::lround(t3.t));
                m.hasBox = true;
            }
        }
        break;
    }
    return &m;
}

bool FontFace::type3Box(uint32_t code, int box[4]) const
{
    if (!mType3 || code >= mT3Metrics.size())
        return false;
    const Type3Metrics &m = mT3Metrics[code];
    if (!m.loaded || !m.usable)
        return false;
    for (int k = 0; k < 4; ++k)
        box[k] = m.box[k];
    return true;
}

void FontFace::setType3Box(uint32_t code, const int box[4]) const
{
    if (!mType3 || code >= mT3Metrics.size())
        return;
    Type3Metrics &m = mT3Metrics[code];
    if (!m.loaded || !m.usable || m.hasBox)
        return;
    for (int k = 0; k < 4; ++k)
        m.box[k] = box[k];
    m.hasBox = true;
}

// 字体程序的度量值 → 千单位 em（四舍五入）
static int toPermille(long v, int upem)
{
    if (upem <= 0)
        return static_cast<int>(v);
    return static_cast<int>(std::clamp((v * 1000l + upem / 2) / upem, -(1l << 30), 1l << 30));
}

void FontFace::computeTextMetrics(const PdfDict *fd)
{
    int ascent = 0, descent = 0;
    bool haveFontBox = false;
    if (fd) {
        if (const PdfVar *av = dictGet(fd, "Ascent"))
            ascent = static_cast<int>(varNumber(*av, 0));
        if (const PdfVar *dv = dictGet(fd, "Descent")) {
            descent = static_cast<int>(varNumber(*dv, 0));
            if (descent > 10)
                descent = -descent; // 有的制作工具把下伸部写成正值
        }
        if (const PdfVar *bv = dictGet(fd, "FontBBox")) {
            if (const PdfArray *ba = varAsArray(*bv)) {
                if (ba->items.size() == 4)
                    haveFontBox = ba->items[0].index() != 0 || ba->items[1].index() != 0
                                  || ba->items[2].index() != 0 || ba->items[3].index() != 0;
            }
        }
    }
    const int upem = mFace && mFace->units_per_EM ? mFace->units_per_EM : 1000;
    // 描述符没有给出字体页框时，以字体程序自身的上下伸缩部为准
    if (mFace && !haveFontBox) {
        ascent = toPermille(mFace->ascender, upem);
        descent = toPermille(mFace->descender, upem);
    }
    // 两者皆无、而系统里也没找到可替代的字体：标准字体按规范给的上下伸缩部
    if (ascent == 0 && descent == 0 && mStandard) {
        const StdFontMetric &metric = kStdFontMetrics[static_cast<size_t>(mStdFont)];
        ascent = metric.ascent;
        descent = metric.descent;
    }
    // 两者皆无：取大写字母与小写 g 的字形上沿 / 下沿
    if (ascent == 0 && descent == 0 && mFace) {
        int box[4], adv = 0;
        if (glyphMetrics(glyphForCidOrCode('A'), box, &adv) && box[3] != box[1])
            ascent = box[3];
        if (glyphMetrics(glyphForCidOrCode('g'), box, &adv) && box[3] != box[1])
            descent = box[1];
    }
    if (ascent == 0 && descent == 0) {
        ascent = 800;
        descent = -200;
    }
    mTextAscent = ascent;
    mTextDescent = descent;
}

int FontFace::charWidthPermille(uint32_t code) const
{
    const uint32_t gid = glyphForCidOrCode(code);
    return static_cast<int>(std::lround(advanceEm(code, gid) * 1000.f));
}

bool FontFace::hasPdfWidth(uint32_t code) const
{
    if (mCid) {
        const uint32_t cid = mCidMap.cidOf(code);
        for (const WidthRange &r : mWidthRanges) {
            if (cid >= r.lo && cid <= r.hi)
                return true;
        }
        return false;
    }
    return code >= static_cast<uint32_t>(mFirstChar)
           && static_cast<size_t>(code - static_cast<uint32_t>(mFirstChar)) < mWidths.size();
}

bool FontFace::glyphMetrics(uint32_t gid, int box[4], int *advance) const
{
    if (!mFace || gid == 0 || gid >= static_cast<uint32_t>(mFace->num_glyphs))
        return false;
    if (FT_Load_Glyph(mFace, gid, FT_LOAD_NO_SCALE) != 0)
        return false;
    const FT_Glyph_Metrics &m = mFace->glyph->metrics;
    const int upem = mFace->units_per_EM ? mFace->units_per_EM : 1000;
    const int left = toPermille(m.horiBearingX, upem);
    const int bottom = toPermille(static_cast<long>(m.horiBearingY) - m.height, upem);
    const int top = toPermille(m.horiBearingY, upem);
    box[0] = left;
    box[1] = bottom;
    box[2] = left + toPermille(m.width, upem);
    box[3] = top;
    if (advance)
        *advance = toPermille(m.horiAdvance, upem);
    return true;
}

uint32_t FontFace::charmapIndex(uint32_t charCode) const
{
    const FT_UInt gid = FT_Get_Char_Index(mFace, charCode);
    return gid < static_cast<FT_UInt>(mFace->num_glyphs) ? gid : 0;
}

void FontFace::pickCharmap()
{
    mCharmap = Charmap::None;
    if (!mFace || mFace->num_charmaps <= 0)
        return;
    if (FT_Select_Charmap(mFace, FT_ENCODING_UNICODE) == 0) {
        mCharmap = Charmap::Unicode;
        return;
    }
    // 没有 Unicode 表：按编码标识挑 (1,0) 与 (3,0)（Type1 的合成字符表也顶着
    // 平台 3 的平台编号，按编号分不出它们，编码标识才分得清）；其余的表选第一张能用的
    const FT_Encoding wanted[] = {FT_ENCODING_APPLE_ROMAN, FT_ENCODING_MS_SYMBOL};
    const Charmap kind[] = {Charmap::MacRoman, Charmap::MsSymbol};
    for (int k = 0; k < 2; ++k) {
        if (FT_Select_Charmap(mFace, wanted[k]) == 0) {
            mCharmap = kind[k];
            return;
        }
    }
    for (int i = 0; i < mFace->num_charmaps; ++i) {
        if (FT_Set_Charmap(mFace, mFace->charmaps[i]) == 0) {
            mCharmap = Charmap::Other;
            return;
        }
    }
}

uint32_t FontFace::glyphForCode(uint32_t code) const
{
    if (mType3) {
        if (code < mT3Metrics.size() && mT3Metrics[code].loaded)
            return mT3Metrics[code].usable ? 1u : 0u;
        return mT3Procs && code < 256 && !mT3Names[code].empty()
                       && dictGet(mT3Procs.get(), mT3Names[code].c_str())
                   ? 1u
                   : 0u;
    }
    if (mCid)
        return glyphForCid(code);
    if (!mFace)
        return 0;
    // 嵌入字体：/Differences 给出字形名的码位，按名字在字体程序里查字形
    // （符号字体的字形名常常没有 Unicode 对应，经 Unicode 是查不到的）
    if (mEmbedded) {
        const std::string &name = mEncoding.glyphName(static_cast<uint8_t>(code));
        if (!name.empty()) {
            const FT_UInt byName =
                FT_Get_Name_Index(mFace, reinterpret_cast<const FT_String *>(name.c_str()));
            if (byName && byName < static_cast<FT_UInt>(mFace->num_glyphs))
                return byName;
        }
    }
    const uint32_t uni = mEncoding.toUnicode(static_cast<uint8_t>(code));
    const bool isUni = uni != 0 && uni != 0xFFFD;
    // 符号字体的码位就是字符表编号：直接查，不经编码
    // （没写 /Flags 也没写 /Encoding、而字体程序里只有非 Unicode 字符表的，同样处理）
    if (mEmbedded && (mSymbolic || (!mEncoding.hasEncoding() && mCharmap != Charmap::Unicode))) {
        switch (mCharmap) {
        case Charmap::MacRoman:
        case Charmap::Other:
            return charmapIndex(code);
        case Charmap::MsSymbol:
            return code < 0x100 ? charmapIndex(0xF000u | code) : 0;
        case Charmap::None:
            // 没有字符表的子集：字形号就是码位
            return code < static_cast<uint32_t>(mFace->num_glyphs) ? code : 0;
        case Charmap::Unicode:
            break;
        }
    }
    // 经编码表得 Unicode，再查字体的 Unicode cmap
    uint32_t gid = isUni ? charmapIndex(uni) : 0;
    if (gid == 0) {
        // 嵌入字体：按这个 Unicode 的标准字形名在字体程序里找（没有 Unicode cmap 的子集）。
        // 系统替代字体：按编码给出的字形名找。ZapfDingbats、Symbol 的兼容字体字形名齐全，
        // 但字符表是各自的码位而不是 Unicode，按 Unicode 查不到，否则会改用别的字体、
        // 形状和大小都不对。带变体后缀的名字（a.sc 之类）不找：系统字体里的变体字形
        // 未必是这份 PDF 要的
        std::string name;
        if (mEmbedded) {
            if (isUni)
                name = unicodeToGlyphName(uni);
        } else {
            const std::string &given = mEncoding.glyphName(static_cast<uint8_t>(code));
            if (given.find('.') == std::string::npos)
                name = given;
        }
        if (!name.empty()) {
            const FT_UInt byName =
                FT_Get_Name_Index(mFace, reinterpret_cast<const FT_String *>(name.c_str()));
            gid = byName < static_cast<FT_UInt>(mFace->num_glyphs) ? byName : 0;
        }
    }
    // 只有 (3,0) 字符表的符号型 TrueType：码位在 0xF000 段
    if (gid == 0 && mEmbedded && code < 0x100)
        gid = charmapIndex(0xF000u | code);
    // 只有 (1,0) 字符表的普通字体：把 Unicode 换算成 MacRomanEncoding 码位再查
    if (gid == 0 && mEmbedded && isUni && mCharmap == Charmap::MacRoman) {
        const uint8_t mc = macRomanCode(uni);
        if (mc)
            gid = charmapIndex(mc);
    }
    if (gid == 0)
        gid = charmapIndex(code);
    return gid;
}

bool FontFace::loadSystemFile(const std::string &path)
{
    FT_Library lib = ftLibrary();
    if (!lib || path.empty())
        return false;
    FT_Face face = nullptr;
    if (FT_New_Face(lib, path.c_str(), 0, &face) != 0 || !face)
        return false;
    mFace = face;
    mUpem = face->units_per_EM ? static_cast<float>(face->units_per_EM) : 1000.f;
    mAscender = static_cast<float>(face->ascender);
    mDescender = static_cast<float>(face->descender);
    if (!(mAscender > 0.f))
        mAscender = 0.8f * mUpem;
    if (!(mDescender < 0.f))
        mDescender = -0.2f * mUpem;
    return true;
}

uint32_t FontFace::glyphForUnicode(char32_t uni) const
{
    if (!mFace || uni == 0)
        return 0;
    FT_UInt gid = FT_Get_Char_Index(mFace, uni);
    if (gid >= static_cast<FT_UInt>(mFace->num_glyphs))
        gid = 0;
    return gid;
}

int FontFace::scriptOf(char32_t uni)
{
    // 汉字（含扩展区、部首、CJK 标点、全角形）
    if ((uni >= 0x4E00 && uni <= 0x9FFF) || (uni >= 0x3400 && uni <= 0x4DBF)
        || (uni >= 0x20000 && uni <= 0x3FFFF) || (uni >= 0x2E80 && uni <= 0x303F)
        || (uni >= 0xFF00 && uni <= 0xFFEF)) {
        return 1;
    }
    if (uni >= 0x3040 && uni <= 0x30FF)
        return 2; // 假名
    if ((uni >= 0xAC00 && uni <= 0xD7AF) || (uni >= 0x1100 && uni <= 0x11FF)
        || (uni >= 0x3130 && uni <= 0x318F)) {
        return 3; // 谚文
    }
    if (uni >= 0x0600 && uni <= 0x06FF)
        return 4;
    if (uni >= 0x0590 && uni <= 0x05FF)
        return 5;
    if (uni >= 0x0E00 && uni <= 0x0E7F)
        return 6;
    if (uni >= 0x0900 && uni <= 0x097F)
        return 7;
    return 0;
}

std::shared_ptr<FontFace> FontFace::fallbackForUnicode(char32_t uni, const std::string &langHint) const
{
    // 控制字符与替换符没有可回退的字形
    if (uni == 0 || uni == 0xFFFD || uni < 0x20 || (uni >= 0x7F && uni < 0xA0))
        return nullptr;
    if (mMissing.count(uni))
        return nullptr; // 已查过：系统里没有覆盖它的字体
    if (glyphForUnicode(uni) != 0)
        return nullptr; // 本字体已有该字形，无需回退

    // 汉字按字体名暗示的地区选字形（缺省简体中文），其余文字体系按语言匹配。
    // 带语言提示的另占一个缓存档，不与按体系选出的字体混用
    const int script = scriptOf(uni);
    const bool hinted = !langHint.empty();
    const int slot = hinted ? kHintedFallbackSlot : script;
    auto it = mFallbacks.find(slot);
    if (it != mFallbacks.end() && it->second && it->second->glyphForUnicode(uni) != 0)
        return it->second;

    const std::string lang =
        hinted ? langHint
               : (script == 1 && !mFallbackLang.empty() ? mFallbackLang : langForScript(script));
    const std::string path = findFontCovering(uni, lang);
    if (!path.empty()) {
        auto fb = std::shared_ptr<FontFace>(new FontFace());
        if (fb->loadSystemFile(path)) {
            // 同一体系共用：替换该体系的缓存条目
            fb->mFallbackLang = lang;
            mFallbacks[slot] = fb;
            return fb;
        }
    }
    if (mMissing.size() >= 4096)
        mMissing.clear();
    mMissing.insert(uni);
    return nullptr;
}

bool FontFace::prefersCjkVertical(char32_t uni)
{
    // scriptOf 已含汉字、假名、谚文、CJK 符号与全角形；再加上通用标点与竖排专用形
    return scriptOf(uni) != 0 && scriptOf(uni) <= 3 || (uni >= 0x2000 && uni <= 0x206F)
           || (uni >= 0xFE10 && uni <= 0xFE1F) || (uni >= 0xFE30 && uni <= 0xFE4F);
}

std::shared_ptr<FontFace> FontFace::fallbackForVertical(char32_t uni) const
{
    if (uni == 0 || uni == 0xFFFD || uni < 0x20 || (uni >= 0x7F && uni < 0xA0))
        return nullptr;
    if (mMissing.count(uni))
        return nullptr; // 已查过：系统里没有覆盖它的字体
    // 先定下汉字的回退字体（竖排文字里通常已经用过），再看假名、汉字、谚文三档里谁有这个字符
    if (mFallbacks.find(1) == mFallbacks.end())
        fallbackForUnicode(0x4E00);
    for (int script : {2, 1, 3}) {
        auto it = mFallbacks.find(script);
        if (it != mFallbacks.end() && it->second && it->second->glyphForUnicode(uni) != 0)
            return it->second;
    }
    return fallbackForUnicode(uni, verticalFallbackLang());
}

std::string FontFace::verticalFallbackLang() const
{
    // 竖排文字里的标点（「―」「…」这类通用标点不属汉字区）也要回退到同一地区的 CJK 字体，
    // 那里才有它们的竖排写法
    switch (mCidMap.collection()) {
    case CidCollection::Japan1:
    case CidCollection::Japan2:
        return "ja";
    case CidCollection::GB1:
        return "zh-cn";
    case CidCollection::CNS1:
        return "zh-tw";
    case CidCollection::Korea1:
        return "ko";
    case CidCollection::None:
        break;
    }
    return mFallbackLang;
}

namespace {

// 轮廓收集器：字体单位 → em，曲线按容差展平
using Outline = std::vector<Vec2>; // 一条闭合轮廓（与绘制列表的 PathContour 同型）

struct OutlineSink {
    std::vector<Outline> *out;
    float scale = 0.f; // 字体单位 → em
    float tol = 0.f;   // 展平容差（字体单位）

    Vec2 point(const FT_Vector &v) const
    {
        return Vec2(static_cast<float>(v.x) * scale, static_cast<float>(v.y) * scale);
    }
};

float distanceToChord(Vec2 p, Vec2 a, Vec2 b)
{
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float len2 = dx * dx + dy * dy;
    if (len2 < 1e-12f)
        return std::hypot(p.x - a.x, p.y - a.y);
    const float t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len2, 0.f, 1.f);
    return std::hypot(p.x - (a.x + t * dx), p.y - (a.y + t * dy));
}

// 贝塞尔曲线（N = 3 二次，4 三次）展平：内部控制点离弦都不超过容差时用弦代替，
// 否则在 t = 1/2 处一分为二递归。终点追加到 c
template <size_t N>
void flattenCurve(const OutlineSink &s, const Vec2 (&p)[N], int depth, Outline &c)
{
    float dev = 0.f;
    for (size_t i = 1; i + 1 < N; ++i)
        dev = std::max(dev, distanceToChord(p[i], p[0], p[N - 1]));
    if (dev <= s.tol || depth >= 12) {
        c.push_back(p[N - 1]);
        return;
    }
    Vec2 l[N], r[N], cur[N];
    for (size_t i = 0; i < N; ++i)
        cur[i] = p[i];
    l[0] = p[0];
    r[N - 1] = p[N - 1];
    for (size_t level = 1; level < N; ++level) {
        for (size_t i = 0; i + level < N; ++i)
            cur[i] = (cur[i] + cur[i + 1]) * 0.5f;
        l[level] = cur[0];
        r[N - 1 - level] = cur[N - level];
    }
    flattenCurve(s, l, depth + 1, c);
    flattenCurve(s, r, depth + 1, c);
}

int outlineMoveTo(const FT_Vector *to, void *user)
{
    auto *s = static_cast<OutlineSink *>(user);
    s->out->emplace_back();
    s->out->back().push_back(s->point(*to));
    return 0;
}

int outlineLineTo(const FT_Vector *to, void *user)
{
    auto *s = static_cast<OutlineSink *>(user);
    s->out->back().push_back(s->point(*to));
    return 0;
}

int outlineConicTo(const FT_Vector *ctl, const FT_Vector *to, void *user)
{
    auto *s = static_cast<OutlineSink *>(user);
    Outline &c = s->out->back();
    Vec2 p[3] = {c.back(), s->point(*ctl), s->point(*to)};
    flattenCurve(*s, p, 0, c);
    return 0;
}

int outlineCubicTo(const FT_Vector *c1, const FT_Vector *c2, const FT_Vector *to, void *user)
{
    auto *s = static_cast<OutlineSink *>(user);
    Outline &c = s->out->back();
    Vec2 p[4] = {c.back(), s->point(*c1), s->point(*c2), s->point(*to)};
    flattenCurve(*s, p, 0, c);
    return 0;
}

} // namespace

bool FontFace::glyphOutline(uint32_t gid, float tolerance, std::vector<std::vector<Vec2>> &out) const
{
    if (!mFace || gid == 0 || gid >= static_cast<uint32_t>(mFace->num_glyphs))
        return false;
    if (FT_Load_Glyph(mFace, gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP) != 0)
        return false;
    FT_Outline &o = mFace->glyph->outline;
    if (!o.points || o.n_points <= 0 || o.n_contours <= 0)
        return false;

    OutlineSink sink;
    sink.out = &out;
    sink.scale = 1.f / mUpem;
    // 容差与轮廓点同为单位 em（曾误乘字体单位数：容差成了 0.2 em，曲线被三五条长弦代替，
    // 描边、剪裁、图案填充的文字里 C 画成了 "<"）
    sink.tol = std::max(1e-6f, tolerance);
    const FT_Outline_Funcs funcs = {outlineMoveTo, outlineLineTo, outlineConicTo, outlineCubicTo, 0,
                                    0};
    const size_t first = out.size();
    if (FT_Outline_Decompose(&o, &funcs, &sink) != 0)
        return false;
    // 去掉空壳（不足 3 点的轮廓）
    for (size_t i = first; i < out.size();) {
        if (out[i].size() < 3)
            out.erase(out.begin() + static_cast<std::ptrdiff_t>(i));
        else
            ++i;
    }
    return out.size() > first;
}

uint32_t FontFace::glyphForCid(uint32_t code) const
{
    const uint32_t cid = mCidMap.cidOf(code);
    if (!mEmbedded) {
        // 未嵌入的 CID 字体：字符码、CID 都是原字体里的，对替代字体没有意义——
        // 经 Unicode（ToUnicode，或编码给出的）查替代字体；不知道对应哪个字符就不画
        if (const std::u32string *u = mToUnicode.lookup(code)) {
            if (!u->empty())
                return glyphForUnicode(u->front());
        }
        const char32_t uni = mappedUnicode(code, cid);
        return uni ? glyphForUnicode(uni) : 0;
    }
    if (!mCidToGid.empty())
        return cid < mCidToGid.size() ? mCidToGid[cid] : 0;
    // Identity 映射：TrueType 的 CID 即 gid；CID-keyed CFF 以 CID 作字形索引（FreeType 内部换算）
    return cid;
}

// CID 字体的码位在 ToUnicode 之外的 Unicode 来源：按 Unicode 取 CID 的编码（UniGB-UCS2-H 等）
// 码位就是字符；其余经所属字符集的 CID → Unicode 表。取不到返回 0
char32_t FontFace::mappedUnicode(uint32_t code, uint32_t cid) const
{
    if (mCidMap.scheme() != CidMap::Scheme::Plain)
        return code <= 0x10FFFF && !(code >= 0xD800 && code <= 0xDFFF) ? static_cast<char32_t>(code)
                                                                      : 0;
    return static_cast<char32_t>(cidToUnicode(mCidMap.collection(), cid));
}

std::u32string FontFace::unicodeForCode(uint32_t code) const
{
    std::u32string out;
    if (const std::u32string *u = mToUnicode.lookup(code)) {
        out = *u;
    } else if (mCid) {
        const char32_t c = mappedUnicode(code, mCidMap.cidOf(code));
        if (c)
            out.assign(1, c);
    } else {
        out.assign(1, static_cast<char32_t>(mEncoding.toUnicode(static_cast<uint8_t>(code))));
    }
    // 映射到非字符（U+FFFE、U+FFFF）等于没映射：有的制作工具给所有字形统一写 <ffff>；
    // 编码表里查不到（码位指到 .notdef、字形名不认识）的 U+FFFD 占位同样算没映射
    if (out.size() == 1 && (out[0] == 0xFFFD || out[0] == 0xFFFE || out[0] == 0xFFFF))
        out.clear();
    if (out.empty() && mEmbedded) {
        const uint32_t gid = mCid ? glyphForCid(code) : glyphForCode(code);
        const char32_t fromGlyph = unicodeOfGlyph(gid);
        if (fromGlyph)
            out.assign(1, fromGlyph);
    }
    // 阿拉伯文、希伯来文的表现形式（词首、词中、词尾各有各的码位，还有两三个字母的
    // 连字）换成普通字母：用户敲出来、搜的是普通字母，复制出来也要能直接用
    std::u32string plain;
    char32_t expanded[3];
    for (char32_t c : out) {
        const int n = presentationFormExpand(c, expanded);
        if (!n) {
            plain += c;
            continue;
        }
        for (int k = 0; k < n; ++k)
            plain += expanded[k];
    }
    return plain;
}

namespace {

// 能当文字用的码位：专用区、非字符、代理区、除空白外的控制字符都不算
bool usableAsText(char32_t c)
{
    if (c < 0x20 || (c >= 0x7F && c < 0xA0))
        return c == 0x09 || c == 0x0A || c == 0x0D;
    if (c >= 0xD800 && c <= 0xDFFF)
        return false;
    if (c >= 0xE000 && c <= 0xF8FF)
        return false;
    if ((c & 0xFFFE) == 0xFFFE)
        return false;
    if (c >= 0xF0000)
        return false; // 私人使用区（补充平面）与非字符
    return true;
}

} // namespace

char32_t FontFace::unicodeOfGlyph(uint32_t gid) const
{
    if (!mFace || gid == 0 || mCharmap != Charmap::Unicode)
        return 0;
    if (!mGlyphUnicodeBuilt) {
        mGlyphUnicodeBuilt = true;
        mGlyphUnicode.reserve(1024);
        // 字符表按码位升序遍历，同一字形先记下的就是最小的可用码位
        FT_UInt32 gindex = 0;
        FT_UInt32 charCode = FT_Get_First_Char(mFace, &gindex);
        while (gindex != 0) {
            if (charCode <= 0x10FFFF && usableAsText(static_cast<char32_t>(charCode))
                && mGlyphUnicode.find(gindex) == mGlyphUnicode.end())
                mGlyphUnicode.emplace(gindex, static_cast<char32_t>(charCode));
            charCode = FT_Get_Next_Char(mFace, charCode, &gindex);
        }
    }
    const auto it = mGlyphUnicode.find(gid);
    return it == mGlyphUnicode.end() ? 0 : it->second;
}

int FontFace::standardWidthPermille(uint32_t code) const
{
    if (code > 0xFF)
        return 0;
    int glyph = -1;
    const std::string &named = mEncoding.glyphName(static_cast<uint8_t>(code));
    if (!named.empty())
        glyph = stdGlyphIndex(named);
    if (glyph < 0) {
        StdEncoding encoding = StdEncoding::Standard;
        switch (mEncoding.builtin()) {
        case SimpleEncoding::Builtin::WinAnsi:
            encoding = StdEncoding::WinAnsi;
            break;
        case SimpleEncoding::Builtin::MacRoman:
            encoding = StdEncoding::MacRoman;
            break;
        case SimpleEncoding::Builtin::Symbol:
            encoding = StdEncoding::Symbol;
            break;
        case SimpleEncoding::Builtin::Dingbats:
            encoding = StdEncoding::Dingbats;
            break;
        case SimpleEncoding::Builtin::Standard:
            break;
        }
        glyph = stdEncodedGlyph(encoding, static_cast<uint8_t>(code));
    }
    return glyph >= 0 ? stdGlyphWidth(mStdFont, glyph) : 0;
}

float FontFace::advanceEm(uint32_t code, uint32_t gid) const
{
    if (mCid) {
        const uint32_t cid = mCidMap.cidOf(code);
        for (const auto &r : mWidthRanges) {
            if (cid >= r.lo && cid <= r.hi)
                return r.em;
        }
        return mDefaultWidthEm;
    }
    if (code >= static_cast<uint32_t>(mFirstChar)
        && static_cast<size_t>(code - static_cast<uint32_t>(mFirstChar)) < mWidths.size()) {
        return mWidths[code - static_cast<uint32_t>(mFirstChar)];
    }
    if (mStandard) {
        const int standard = standardWidthPermille(code);
        if (standard > 0)
            return static_cast<float>(standard) / 1000.f;
    }
    // Type3：没有 /Widths 时取字形过程 d0 / d1 声明的宽度
    if (mType3) {
        if (code < mT3Metrics.size() && mT3Metrics[code].usable)
            return mT3Metrics[code].advanceEm;
        return 0.f;
    }

    // /Widths 未覆盖的码位（常见于未嵌入字体、PDF 未给出字宽表）：取字体程序的推进量。
    // FT_LOAD_NO_SCALE 下 advance 以字体单位给出（整数，非 16.16 定点）。
    if (mFace && mFace->units_per_EM
        && FT_Load_Glyph(mFace, gid, FT_LOAD_NO_SCALE | FT_LOAD_ADVANCE_ONLY) == 0) {
        return static_cast<float>(mFace->glyph->advance.x)
               / static_cast<float>(mFace->units_per_EM);
    }
    return 0.f;
}

float FontFace::verticalAdvanceEm(uint32_t code) const
{
    const uint32_t cid = mCidMap.cidOf(code);
    for (const auto &r : mVertRanges) {
        if (cid >= r.lo && cid <= r.hi)
            return r.w1;
    }
    return mVertW1;
}

float FontFace::verticalOriginX(uint32_t code, float widthEm) const
{
    const uint32_t cid = mCidMap.cidOf(code);
    for (const auto &r : mVertRanges) {
        if (cid >= r.lo && cid <= r.hi && r.hasOrigin)
            return r.vx;
    }
    return 0.5f * widthEm;
}

float FontFace::verticalOriginY(uint32_t code) const
{
    const uint32_t cid = mCidMap.cidOf(code);
    for (const auto &r : mVertRanges) {
        if (cid >= r.lo && cid <= r.hi && r.hasOrigin)
            return r.vy;
    }
    return mVertVy;
}

uint32_t FontFace::verticalGlyph(uint32_t gid) const
{
    if (!mVertSubsTried) {
        mVertSubsTried = true;
        // 只认 sfnt 封装（TrueType / OpenType）里的 GSUB 表；裸 CFF、Type1 没有
        constexpr FT_ULong kTagGsub = 0x47535542; // 'GSUB'
        FT_ULong size = 0;
        if (mFace && FT_Load_Sfnt_Table(mFace, kTagGsub, 0, nullptr, &size) == 0 && size > 0
            && size <= (16u << 20)) {
            std::vector<uint8_t> data(size);
            if (FT_Load_Sfnt_Table(mFace, kTagGsub, 0, data.data(), &size) == 0) {
                auto subs = std::make_shared<VertSubstitutions>();
                if (subs->load(data.data(), data.size()))
                    mVertSubs = std::move(subs);
            }
        }
    }
    return mVertSubs ? mVertSubs->substitute(gid) : gid;
}

bool FontFace::renderGlyph(uint32_t gid, const Map2D &dev, const Vec2 &origin,
                           GlyphBitmap &out) const
{
    if (!mFace || gid >= static_cast<uint32_t>(mFace->num_glyphs))
        return false;
    const float a = dev.a, b = dev.b, c = dev.c, d = dev.d;
    if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) || !std::isfinite(d))
        return false;
    const float emX = std::sqrt(a * a + b * b); // 一个 em 在设备上的横向尺寸
    const float emY = std::sqrt(c * c + d * d); // 纵向尺寸
    if (!(emX > 0.05f) || !(emY > 0.05f))
        return false; // 不足 0.05 像素：不画

    const bool largeText = emX >= 50.f;

    // 字号（26.6 定点）与变换矩阵。FreeType 的约定：x' = xx·x + xy·y，y' = yx·x + yy·y。
    // 坐标系统一为"设备方向、y 向上"，与位图 top / 行序的约定一致。
    FT_F26Dot6 charW, charH;
    FT_Matrix m = {};
    if (b == 0.f && c == 0.f) {
        // 轴对齐：横纵各自缩放（支持 Tz 横向压缩）；镜像由矩阵的符号承载
        charW = static_cast<FT_F26Dot6>(std::lround(emX * 64.f));
        charH = static_cast<FT_F26Dot6>(std::lround(emY * 64.f));
        m.xx = a >= 0.f ? 65536 : -65536;
        m.yy = d <= 0.f ? 65536 : -65536;
    } else {
        // 含旋转或斜切：字号取面积等效的等比缩放，其余部分交给矩阵。
        // 设备矩阵（列向量约定）把字形空间的 (x, y) 映射到 (a·x + c·y, b·x + d·y)；
        // 位图坐标 y 向上，与设备空间的 y 相反：x' = a·x + c·y，y' = −b·x − d·y
        const float s = std::sqrt(std::fabs(a * d - b * c));
        if (!(s > 1e-6f))
            return false;
        charW = charH = static_cast<FT_F26Dot6>(std::lround(s * 64.f));
        m.xx = static_cast<FT_Fixed>(std::lround(a / s * 65536.f));
        m.xy = static_cast<FT_Fixed>(std::lround(c / s * 65536.f));
        m.yx = static_cast<FT_Fixed>(std::lround(-b / s * 65536.f));
        m.yy = static_cast<FT_Fixed>(std::lround(-d / s * 65536.f));
    }
    if (charW <= 0 || charH <= 0 || FT_Set_Char_Size(mFace, charW, charH, 72, 72) != 0)
        return false;

    // 原点相位折进位图（变换之后平移），贴图时按整数像素的参考原点对位即可
    int orgX, orgY;
    uint32_t px, py;
    FT_Vector delta = {0, 0};
    originPhase(origin, largeText, &orgX, &orgY, &px, &py, &delta);
    FT_Set_Transform(mFace, &m, &delta);

    // FT_LOAD_NO_BITMAP：不用字体自带的点阵字形，任意缩放下形状一致；
    // 不做字体微调——轮廓按精确比例缩放，字形浓淡在缩放下稳定
    if (FT_Load_Glyph(mFace, gid, FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0)
        return false;
    FT_GlyphSlot slot = mFace->glyph;
    if (!largeText)
        FT_Library_SetLcdFilter(ftLibrary(), FT_LCD_FILTER_DEFAULT);
    if (FT_Render_Glyph(slot, largeText ? FT_RENDER_MODE_NORMAL : FT_RENDER_MODE_LCD) != 0)
        return false;
    const FT_Bitmap &bm = slot->bitmap;
    if (bm.width > 16384 || bm.rows > 16384)
        return false;

    out.left = slot->bitmap_left;
    out.top = slot->bitmap_top;
    out.emPx = emY;

    const size_t pitch = static_cast<size_t>(bm.pitch < 0 ? -bm.pitch : bm.pitch);
    if (largeText) {
        if (bm.pixel_mode != FT_PIXEL_MODE_GRAY)
            return false;
        out.width = static_cast<int>(bm.width);
        out.height = static_cast<int>(bm.rows);
        // 逐行紧凑存放（去掉行尾对齐填充）
        out.gray.assign(static_cast<size_t>(bm.width) * bm.rows, 0);
        if (out.gray.size() && bm.buffer) {
            for (unsigned y = 0; y < bm.rows; ++y)
                std::memcpy(out.gray.data() + static_cast<size_t>(y) * bm.width,
                            bm.buffer + static_cast<size_t>(y) * pitch, bm.width);
        }
        return true;
    }

    // 屏幕用小字：LCD 模式沿横向以 3 个子像素为单位计算覆盖率（并经低通滤波），
    // 合成时取同一像素内三个样本的平均值——得到不带彩色边缘的灰度覆盖率，
    // 但比逐像素灰度抗锯齿多出的横向样本让细笔画的边缘更饱满
    if (bm.pixel_mode != FT_PIXEL_MODE_LCD || bm.width % 3 != 0)
        return false;
    const int cols = static_cast<int>(bm.width / 3);
    out.width = cols;
    out.height = static_cast<int>(bm.rows);
    out.gray.assign(static_cast<size_t>(cols) * bm.rows, 0);
    if (out.gray.size() && bm.buffer) {
        const uint8_t *lut = textGammaLut();
        for (unsigned y = 0; y < bm.rows; ++y) {
            const uint8_t *src = bm.buffer + static_cast<size_t>(y) * pitch;
            uint8_t *dst = out.gray.data() + static_cast<size_t>(y) * static_cast<size_t>(cols);
            for (int x = 0; x < cols; ++x, src += 3)
                dst[x] = lut[(src[0] + src[1] + src[2]) / 3];
        }
    }
    return true;
}

void FontFace::originPhase(const Vec2 &origin, bool largeText, int *orgX, int *orgY,
                           uint32_t *px, uint32_t *py, FT_Vector *delta)
{
    const float fx = origin.x - std::floor(origin.x);
    const float fy = origin.y - std::floor(origin.y);
    *orgX = static_cast<int>(std::floor(origin.x));
    *orgY = static_cast<int>(std::floor(origin.y));
    *px = *py = 0;
    delta->x = delta->y = 0;
    if (!std::isfinite(fx) || !std::isfinite(fy))
        return;
    if (largeText) {
        *px = static_cast<uint32_t>(static_cast<int>(fx * 4.f + 0.5f) & 3);
        *py = static_cast<uint32_t>(static_cast<int>(fy * 4.f + 0.5f) & 3);
        delta->x = static_cast<FT_Pos>(*px * 16);
        delta->y = -static_cast<FT_Pos>(*py * 16);
        return;
    }
    // 基线取整到像素行：整后的原点与实际原点之差折进位图。
    // FreeType 像素坐标 y 向上，故纵向取负
    const float ry = std::round(origin.y);
    *px = static_cast<uint32_t>(static_cast<int>(fx * 3.f + 0.5f) % 3);
    *orgY = static_cast<int>(ry);
    delta->x = static_cast<FT_Pos>(std::lround(*px * 64.f / 3.f));
    delta->y = -static_cast<FT_Pos>(std::lround((ry - origin.y) * 64.f));
}

const FontFace::GlyphBitmap *FontFace::glyphBitmap(uint32_t gid, const Map2D &dev,
                                                    const Vec2 &origin, int *orgX,
                                                    int *orgY) const
{
    if (!mFace)
        return nullptr;
    const float emX = std::sqrt(dev.a * dev.a + dev.b * dev.b);
    const bool largeText = emX >= 50.f;
    const bool axisAligned = dev.b == 0.f && dev.c == 0.f;

    // 键：字形号 × 渲染方式 × 相位（小字：横向 0..2；大字：横纵 0..3）
    //     × 量化的线性变换（1/1024 像素每 em）。整数原点不进键——位图与它无关
    auto quant = [](float v) -> uint32_t {
        const long q = std::lround(v * 1024.f);
        return static_cast<uint32_t>(static_cast<int32_t>(std::clamp<long>(q, -2147483647L, 2147483647L)));
    };
    uint32_t px = 0, py = 0;
    FT_Vector phaseDelta = {0, 0};
    originPhase(origin, largeText, orgX, orgY, &px, &py, &phaseDelta);
    GlyphKey key;
    key.lo = static_cast<uint64_t>(gid) | (static_cast<uint64_t>(largeText ? 1 : 0) << 32)
             | (static_cast<uint64_t>(px) << 33) | (static_cast<uint64_t>(py) << 35);
    key.mi = (static_cast<uint64_t>(quant(dev.a)) << 32) | quant(dev.b);
    key.hi = (static_cast<uint64_t>(quant(dev.c)) << 32) | quant(dev.d);

    auto it = mGlyphCache.find(key);
    if (it != mGlyphCache.end())
        return it->second.get();

    // 占用封顶（约 32MB）：超出即整体清空。位图直接在设备空间生成，
    // 缩放变化后旧尺寸的位图不再有用，整体清空的代价只是重新光栅化当前页
    constexpr size_t kCacheBytes = 32u << 20;
    if (mGlyphCacheBytes > kCacheBytes) {
        mGlyphCache.clear();
        mGlyphCacheBytes = 0;
    }
    auto bm = std::make_shared<GlyphBitmap>();
    const GlyphBitmap *result = nullptr;
    if (renderGlyph(gid, dev, origin, *bm)) {
        result = bm.get();
        mGlyphCacheBytes += bm->gray.size() + sizeof(GlyphBitmap) + 64;
    } else {
        bm.reset(); // 失败同样缓存，避免重复尝试
    }
    mGlyphCache.emplace(key, std::move(bm));
    return result;
}

} // namespace dpeng
