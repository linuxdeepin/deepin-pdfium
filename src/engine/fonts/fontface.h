// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_FONTFACE_H
#define DPENG_FONTFACE_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_IMAGE_H
#include FT_LCD_FILTER_H
#include FT_OUTLINE_H

#include "base/geom.h"
#include "cmaptab.h"
#include "encoding.h"
#include "stdmetrics.h"
#include "format/pdfvar.h"

namespace dpeng {

class DocumentCtx;
struct PdfDict;
class VertSubstitutions;

// 字体封装：嵌入字体（FreeType 加载）或系统回退（fontconfig 匹配）。
// 支持简单字体（Type1/TrueType，单字节编码）与 CID 字体（Identity/嵌入 CMap）。
// Type3 字体 M1 降级（空块占位）。
class FontFace {
public:
    // 设备空间的字形位图：与目标像素网格一一对应，贴图时不需要重采样。
    // 位图按"字形 × 变换 × 相位"缓存，与字形画在哪个整数像素无关。
    struct GlyphBitmap {
        int width = 0, height = 0;
        // 位图左上角相对参考原点的偏移，单位为设备像素：左上角 = (orgX + left, orgY - top)。
        // 参考原点由 glyphBitmap 按本次调用的字形原点给出。
        int left = 0, top = 0;
        float emPx = 0;            // 一个 em 的设备像素高度（纵轴缩放）
        std::vector<uint8_t> gray; // 8bit 灰度（合成强度，已含加深）
    };

    ~FontFace();

    // 加载字体字典对应的字体；失败返回 nullptr。
    // source：该字体在文档中的对象（与 fontDict 对应）。给出时按文档缓存——内容流里
    // 每个 Tf 都会请求字体，同一字体只加载一次，字形位图缓存也得以在各文字对象间复用。
    // 构建失败同样被缓存。
    static std::shared_ptr<FontFace> fromFontDict(DocumentCtx *ctx, const PdfDict *fontDict,
                                                  const PdfVar *source = nullptr);

    // ---- 度量 ----
    float unitsPerEm() const { return mUpem; }

    // ---- 文本层度量（选取框、复制、搜索；PDF 习惯：每 em 一千单位的整数） ----
    // 上下伸缩部：优先字体描述符的 /Ascent /Descent；描述符没有给出字体页框时取字体程序
    // 自身的；都没有时取 'A'、'g' 两个字形包围盒的上下沿。descent 为负值或 0
    int ascentPermille() const { return mTextAscent; }
    int descentPermille() const { return mTextDescent; }
    // 字符宽度（千单位）：/Widths、/W 优先，缺省取字体程序的推进量；取不到为 0
    int charWidthPermille(uint32_t code) const;
    // 字形在字体程序里的包围盒 [左 下 右 上] 与推进量（千单位，已折算到 1000 单位 em）。
    // 字体程序里没有这个字形、或字形没有可见范围（空格等）时返回 false
    bool glyphMetrics(uint32_t gid, int box[4], int *advance) const;
    // 本字体（内容流指定的那个）里码位对应的字形号：简单字体按编码，CID 字体经 CMap。
    // 与绘制用的回退字体无关
    uint32_t glyphForCidOrCode(uint32_t code) const
    {
        return mCid ? glyphForCid(code) : glyphForCode(code);
    }
    // PDF 是否给出了这个码位的宽度（/Widths、/W）
    bool hasPdfWidth(uint32_t code) const;
    // 字体程序是否来自文档内嵌（否则是按字体名找到的系统字体）
    bool embedded() const { return mEmbedded; }

    // ---- Type3 字体：每个字形是一段绘图过程（/CharProcs），在字形空间里作图，
    // 经字体矩阵变换到文本空间。没有字体程序，度量来自 /Widths 与过程开头的 d0 / d1 ----
    struct Type3Metrics {
        float advanceEm = 0;        // 推进量（em 比例）：/Widths 或 d0 / d1 声明的宽度
        int box[4] = {0, 0, 0, 0};  // 字形包围盒 [左 下 右 上]（千单位，文本空间）
        bool hasBox = false;        // 包围盒有效（d1 给出，或取自实际画出的范围）
        bool loaded = false;        // 已处理过这个码位
        bool usable = false;        // 有可用的字形过程
        std::vector<uint8_t> content; // 字形过程的解码内容
    };
    // 字体矩阵（字形空间 → 文本空间）；非 Type3 为单位矩阵
    const Map2D &type3Matrix() const { return mT3Matrix; }
    // 字形过程用的资源（字体字典 /Resources；没有时为 null，沿用页面资源）
    const PdfVar &type3Resources() const { return mT3Resources; }
    // 解析某码位的字形过程头部（d0 / d1）并缓存其度量与内容；该码位没有字形过程返回 nullptr
    const Type3Metrics *type3Metrics(DocumentCtx *ctx, uint32_t code) const;
    // 已缓存的字形包围盒（千单位）；该码位没有处理过返回 false
    bool type3Box(uint32_t code, int box[4]) const;
    // 记录字形过程实际画出的范围（千单位）：d0 没有给出包围盒的字形用它
    void setType3Box(uint32_t code, const int box[4]) const;

    // ---- 编码 ----
    bool isCid() const { return mCid; }
    // 从内容流的字节串里取下一个码（CID 字体按编码取，简单字体一字节一个）：返回取走的
    // 字节数（0 = 没有可取的），*code 得到码
    int nextCode(const uint8_t *p, size_t n, uint32_t *code) const
    {
        if (!mCid || n == 0)
            return 0;
        return mCidMap.nextCode(p, n, code);
    }
    bool isVertical() const { return mVertical; }

    // 字形映射
    uint32_t glyphForCode(uint32_t code) const; // 简单字体：charcode → gid
    uint32_t glyphForCid(uint32_t code) const;  // CID：字符码 →（CMap）→ CID → gid
    uint32_t glyphForUnicode(char32_t uni) const; // Unicode → gid（系统字体与回退用）
    // 标准字体里某码位的字宽（千分之一 em）：先看 /Differences 给的字形名，再看内置编码；
    // 这个字体没有该字形返回 0
    int standardWidthPermille(uint32_t code) const;

    // 本字体缺少该 Unicode 字形时用于绘制的字体：按字符所属文字体系查找覆盖它的系统字体
    // （结果按体系缓存）。本字体已有该字形，或找不到时返回 nullptr。
    // langHint 非空时以它为语言偏好（如竖排文字：标点也取同一地区的 CJK 字体），结果单独缓存
    std::shared_ptr<FontFace> fallbackForUnicode(char32_t uni,
                                                 const std::string &langHint = std::string()) const;
    // 竖排文字（CID 字体配竖排 CMap）的回退：CJK 各区的字符——汉字、假名、谚文、CJK 标点、
    // 全角形、通用标点——需要竖排写法，只有 CJK 字体里有。本字体的字形没有竖排变体时
    // （按字体名找到的替代字体多半如此）用它来找：先用这段文字已经在用的 CJK 回退字体
    // （假名、汉字那两档），都没有这个字符时再按语言去找。找不到时返回 nullptr
    static bool prefersCjkVertical(char32_t uni);
    std::shared_ptr<FontFace> fallbackForVertical(char32_t uni) const;
    // 竖排文字回退用的语言偏好：按字体的 CID 字符集（Japan1 → ja、GB1 → zh-cn ……），
    // 没有字符集时沿用字体名暗示的语言
    std::string verticalFallbackLang() const;

    // Unicode（提取/搜索用）：优先 ToUnicode；简单字体回退内置编码表，
    // CID 字体看编码（按 Unicode 取 CID 的码位即字符，其余经字符集的 CID → Unicode 表）。
    // 嵌入字体还有一条退路：按字形在字体程序的 Unicode 字符表里反查（ToUnicode 缺失、
    // 或把它映射到非字符 U+FFFE / U+FFFF 的制作工具并不少见）
    std::u32string unicodeForCode(uint32_t code) const;
    // 字形号对应的 Unicode（反查字体程序的 Unicode 字符表；没有、或只映到专用区、
    // 非字符这类没法当文字用的码位时返回 0）
    char32_t unicodeOfGlyph(uint32_t gid) const;

    // 推进量（em 比例）：/Widths 或 /W 优先，缺省取字体度量。没嵌入的标准 14 号字体
    // 在这两者都没有时用规范规定的字宽
    float advanceEm(uint32_t code, uint32_t gid) const;

    // 竖排度量（CID 字体配竖排 CMap 时用），都是 em 比例。字形的竖排原点相对其横排原点的
    // 位移是 (vx, vy)：竖排时竖排原点落在文本位置上。widthEm 是这个字形的横排宽度，
    // /W2 没给 vx 时竖排原点取它的中点
    float verticalAdvanceEm(uint32_t code) const;
    float verticalOriginX(uint32_t code, float widthEm) const;
    float verticalOriginY(uint32_t code) const;
    // 竖排用的字形变体（字体程序 GSUB 表的 vert / vrt2 特性：「ー」「、」等的竖排写法）。
    // 没有变体、或字体程序没有 GSUB 表时返回它本身
    uint32_t verticalGlyph(uint32_t gid) const;

    // ---- 光栅化 ----
    // dev：字形空间（1 单位 = 字号，即 em）→ 设备像素的线性部分，可含旋转、缩放、斜切；
    // origin：字形原点的设备坐标，其小数部分作为子像素相位（启用字体微调时不用）。
    // 位图直接在设备空间光栅化（变换交给 FreeType），与目标像素一一对应。
    // 一个 em 不足 50 像素的"屏幕用小字"：横向上按 1/3 像素取相位、基线纵向取整到
    // 像素行，覆盖率经 LCD 三子像素样本平均并做加深——细笔画饱满、不带彩色边缘，
    // 与原 pdfium 渲染的观感一致；更大的字按精确的灰度抗锯齿（横纵 1/4 像素相位）。
    bool renderGlyph(uint32_t gid, const Map2D &dev, const Vec2 &origin, GlyphBitmap &out) const;
    // 带缓存的字形位图（键：字形号 × 量化的变换 × 量化的子像素相位）；
    // 失败返回 nullptr（失败结果同样缓存）。
    // orgX / orgY：本次调用的参考原点（整数像素），位图的 left / top 相对它而言——
    // 它随字形位置变化，不进缓存
    const GlyphBitmap *glyphBitmap(uint32_t gid, const Map2D &dev, const Vec2 &origin, int *orgX,
                                   int *orgY) const;

    // 字形轮廓展平成折线（字形空间：1 单位 = em，原点在基线起点，y 向上），每条闭合轮廓
    // 追加到 out。tolerance 是曲线离折线的最大偏差（em 比例）。
    // 字体程序里没有这个字形、或字形没有轮廓时返回 false
    // （轮廓类型即绘制列表里的 PathContour；那里包含本头文件，这里只能写出展开的形式）
    bool glyphOutline(uint32_t gid, float tolerance,
                      std::vector<std::vector<Vec2>> &out) const;

    bool valid() const { return mFace != nullptr || mType3; }
    // 字体程序的 FreeType face（内嵌字体或系统字体）；Type3 与加载失败时为空
    FT_Face ftFace() const { return mFace; }
    bool isType3() const { return mType3; }

private:
    FontFace() = default;
    // 实际构建（fromFontDict 负责按文档缓存）
    static std::shared_ptr<FontFace> loadFromDict(DocumentCtx *ctx, const PdfDict *fontDict);
    // 把系统字体文件装进本对象（成功后 valid() 为真，度量为缺省值）
    bool loadSystemFile(const std::string &path);
    // 嵌入字体程序装入后选定字符表（FreeType 只自动选 Unicode 表，只有 Mac 表的字体得自己选）
    void pickCharmap();
    // 字体程序字符表里查字形号；越界或没有这个码位返回 0
    uint32_t charmapIndex(uint32_t charCode) const;
    // 文本层的上下伸缩部（千单位）
    void computeTextMetrics(const PdfDict *descriptor);
    // 装入 Type3 字体（字体矩阵、字形过程表、编码、宽度、上下伸缩部）
    void loadType3(DocumentCtx *ctx, const PdfDict *fontDict);
    // CID 字体的码位在 ToUnicode 之外的 Unicode（见 unicodeForCode）；取不到返回 0
    char32_t mappedUnicode(uint32_t code, uint32_t cid) const;
    // 回退查询的脚本键：0 = 通用（拉丁等），1 = 汉字，2 = 假名，3 = 谚文，4 = 阿拉伯，
    // 5 = 希伯来，6 = 泰文，7 = 天城文
    static int scriptOf(char32_t uni);
    // 字形原点的相位处理：给出整数参考原点 orgX / orgY、量化后用于缓存键的相位 px / py，
    // 以及折进位图的平移 delta（FreeType 像素坐标，y 向上）。
    //   屏幕用小字：横向取 1/3 像素，纵向基线取整到像素行；
    //   大字：横纵都取 1/4 像素。
    static void originPhase(const Vec2 &origin, bool largeText, int *orgX, int *orgY, uint32_t *px,
                            uint32_t *py, FT_Vector *delta);

    FT_Face mFace = nullptr;
    std::vector<uint8_t> mOwnData; // 嵌入字体字节（生命周期随 face）
    std::vector<uint16_t> mCidToGid; // CIDToGIDMap 流表（空 = identity）

    // 字体程序里选定的字符表
    enum class Charmap {
        None,      // 没有字符表
        Unicode,   // (3,1) / (3,10) / (0,x)
        MacRoman,  // (1,0)
        MsSymbol,  // (3,0)：码位在 0xF000 段
        Other,
    };

    bool mCid = false;
    bool mEmbedded = false; // 字体程序来自文档内嵌
    bool mSymbolic = false; // 描述符 /Flags 的符号字体位：码位是字符表编号，不是编码
    Charmap mCharmap = Charmap::None;
    // 是没嵌入字体程序的标准 14 号字体（或其常见别名）
    bool mStandard = false;
    StdFont mStdFont = StdFont::Helvetica;
    bool mVertical = false;
    bool mType3 = false;
    float mUpem = 1000;
    float mAscender = 800;
    float mDescender = -200;
    int mTextAscent = 800;   // 文本层用的上下伸缩部（千单位）
    int mTextDescent = -200;

    // Type3
    Map2D mT3Matrix = Map2D(0.001f, 0.f, 0.f, 0.001f, 0.f, 0.f);
    std::shared_ptr<PdfDict> mT3Procs;               // /CharProcs
    std::vector<std::string> mT3Names;               // 码位 → 字形过程名（空 = 没有）
    PdfVar mT3Resources;                             // /Resources（缺省为 null）
    mutable std::vector<Type3Metrics> mT3Metrics;    // 按码位缓存

    // 简单字体：/FirstChar 起的逐码位宽度（em 比例）
    std::vector<float> mWidths;
    int mFirstChar = 0;
    // CID 字体：/W 区间 [lo, hi] → 宽度（em 比例），缺省 mDefaultWidthEm（/DW）
    struct WidthRange {
        uint32_t lo, hi;
        float em;
    };
    std::vector<WidthRange> mWidthRanges;
    float mDefaultWidthEm = 1.f;
    // 竖排度量（/W2）：CID 区间 → 竖排推进量 w1 与竖排原点 (vx, vy)，都是 em 比例。
    // vx/vy 只在 /W2 给全了三个数时才有（hasOrigin），否则取缺省：vx = 横排宽度的一半、vy = mVertVy
    struct VertRange {
        uint32_t lo, hi;
        float w1, vx, vy;
        bool hasOrigin;
    };
    std::vector<VertRange> mVertRanges;
    float mVertVy = 0.88f; // /DW2[0]：缺省竖排原点的高度
    float mVertW1 = -1.f;  // /DW2[1]：缺省竖排推进量（文本空间的 y 方向，向下为负）
    // 字体程序的竖排字形变体（首次用到时读入；读不到为空）
    mutable std::shared_ptr<const VertSubstitutions> mVertSubs;
    mutable bool mVertSubsTried = false;

    SimpleEncoding mEncoding{SimpleEncoding::Builtin::Standard};
    CidMap mCidMap;
    Utf32Map mToUnicode;

    // 字形位图缓存键：字形号、渲染方式（小字 / 大字）、相位、量化的线性变换
    struct GlyphKey {
        uint64_t lo = 0, mi = 0, hi = 0;
        bool operator==(const GlyphKey &o) const { return lo == o.lo && mi == o.mi && hi == o.hi; }
    };
    struct GlyphKeyHash {
        size_t operator()(const GlyphKey &k) const
        {
            uint64_t h = k.lo * 0x9E3779B97F4A7C15ull ^ (k.mi + 0x517CC1B727220A95ull) * 0x9E3779B97F4A7C15ull;
            h ^= k.hi * 0xC2B2AE3D27D4EB4Full;
            h ^= h >> 29;
            return static_cast<size_t>(h) ^ static_cast<size_t>(h >> 32);
        }
    };
    // 字形位图缓存（绘制在引擎全局串行化下执行）。按占用字节数封顶：超出即整体清空
    mutable std::unordered_map<GlyphKey, std::shared_ptr<GlyphBitmap>, GlyphKeyHash> mGlyphCache;
    mutable size_t mGlyphCacheBytes = 0;

    // 逐字符回退：字体名暗示的语言（zh-cn / ja / ko，空 = 未指定），以及各文字体系
    // 已查到的回退字体（空指针 = 已知没有）
    std::string mFallbackLang;
    mutable std::unordered_map<int, std::shared_ptr<FontFace>> mFallbacks;
    mutable std::unordered_set<char32_t> mMissing; // 查过且系统里没有覆盖字体的字符

    // 字形号 → Unicode（按需由字体程序的 Unicode 字符表整体倒排一次）
    mutable std::unordered_map<uint32_t, char32_t> mGlyphUnicode;
    mutable bool mGlyphUnicodeBuilt = false;

    static FT_Library ftLibrary();
};

} // namespace dpeng

#endif // DPENG_FONTFACE_H
