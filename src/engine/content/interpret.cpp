// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// 页面内容流解释器：PDF 操作符 → DrawList。
// 覆盖：图形状态(q/Q/cm/gs)、路径(m/l/c/v/y/h/re + 绘制/剪裁)、文本
// (BT..ET 全集)、颜色(Device/CS 族)、XObject(Form 递归/Image)、内联图像、
// 基础 Shading(2/3)。标记内容与未覆盖操作符安全跳过。

#include "interpret.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_set>

#include "content/gstate.h"
#include "filters/faxdec.h"
#include "filters/flatedec.h"
#include "filters/imgdec.h"
#include "filters/streamdec.h"
#include "format/lexio.h"

namespace dpeng {

namespace {

inline bool isPdfWs(uint8_t c)
{
    return c == 0x00 || c == 0x09 || c == 0x0a || c == 0x0c || c == 0x0d || c == 0x20;
}

inline bool isPdfDelim(uint8_t c)
{
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{'
           || c == '}' || c == '/' || c == '%';
}

// 字节流 → 每分量 8 位样本。
// 输出字节表示分量在其缺省取值范围内的相对位置（见 ColorSpace::sampleRange）：
// 未给出 /Decode 时即原始样本按位深线性放大；给出 /Decode 时先把样本映射到
// decode 区间，再折回缺省范围。索引色输出字节为调色板下标（缺省 decode [0, 2^bpc−1]）。
// 数据不足的像素保持 0（截断容错）。
// space：样本所属色彩空间（可为空，按每分量 [0,1]）
void unpackSamples(const uint8_t *data, size_t len, int w, int h, int nc, int bpc,
                   const PdfDict *dict, DecodedImage &img, const ColorSpace *space = nullptr)
{
    img.width = w;
    img.height = h;
    img.comps = nc;
    img.data.assign(static_cast<size_t>(w) * h * (nc > 0 ? nc : 1), 0);
    if (!data || nc <= 0 || bpc <= 0 || bpc > 32)
        return;

    const size_t bitsPerPx = static_cast<size_t>(nc) * bpc;
    const double maxV = bpc >= 32 ? 4294967295.0 : static_cast<double>((1ull << bpc) - 1);
    const bool indexed = space && space->isIndexed();

    // 各分量的缺省范围 lo..hi，以及实际 decode 区间 dmin..dmax
    std::vector<float> lo(static_cast<size_t>(nc)), hi(static_cast<size_t>(nc));
    std::vector<double> dmin(static_cast<size_t>(nc)), dmax(static_cast<size_t>(nc));
    for (int c = 0; c < nc; ++c) {
        if (space)
            space->sampleRange(c, &lo[c], &hi[c]);
        else {
            lo[c] = 0.f;
            hi[c] = 1.f;
        }
        dmin[c] = indexed ? 0.0 : lo[c];
        dmax[c] = indexed ? maxV : hi[c];
    }
    if (const PdfVar *dv = dictGet(dict, "Decode")) {
        if (const PdfArray *dc = varAsArray(*dv)) {
            for (int c = 0; c < nc && 2 * c + 1 < static_cast<int>(dc->items.size()); ++c) {
                dmin[c] = varNumber(dc->items[2 * c], dmin[c]);
                dmax[c] = varNumber(dc->items[2 * c + 1], dmax[c]);
            }
        }
    }
    // 每行从字节边界开始：行尾不足一个字节的部分补齐（1/2/4 位图最常见，
    // 把整幅图当成连续位流读会让画面逐行错位）
    const size_t rowBytes = (static_cast<size_t>(w) * bitsPerPx + 7) / 8;
    const size_t rows = std::min<size_t>(h, len / std::max<size_t>(rowBytes, 1));
    size_t bitPos = 0;
    auto readBits = [&](int bits) -> uint32_t {
        uint32_t v = 0;
        for (int b = 0; b < bits; ++b, ++bitPos) {
            if (bitPos >= len * 8)
                continue; // 数据不足的像素按 0
            const uint32_t bit = (data[bitPos >> 3] >> (7 - (bitPos & 7))) & 1;
            v = (v << 1) | bit;
        }
        return v;
    };
    for (size_t px = 0; px < rows * static_cast<size_t>(w); ++px) {
        if (px && px % static_cast<size_t>(w) == 0)
            bitPos = (px / static_cast<size_t>(w)) * rowBytes * 8; // 下一行从字节边界起
        for (int c = 0; c < nc; ++c) {
            // 归一化样本 → 解码后的分量值
            const double t = readBits(bpc) / maxV;
            const double v = dmin[c] + t * (dmax[c] - dmin[c]);
            uint8_t byte;
            if (indexed) {
                byte = static_cast<uint8_t>(std::lround(std::clamp(v, 0.0, 255.0)));
            } else {
                const double span = static_cast<double>(hi[c]) - lo[c];
                const double pos = span != 0.0 ? (v - lo[c]) / span : 0.0;
                byte = static_cast<uint8_t>(std::lround(std::clamp(pos, 0.0, 1.0) * 255.0));
            }
            img.data[px * static_cast<size_t>(nc) + c] = byte;
        }
    }
}

// 定位内联图像的终止操作符 EI：'E''I' 前为空白、后为空白/分隔符/文件尾。
// 返回 'E' 的下标；未找到返回 src.size()。
size_t findInlineImageEnd(const ByteSource &src, size_t from)
{
    size_t i = from;
    while (i + 1 < src.size()) {
        bool startsOk = (i == from) || isPdfWs(src.byteAt(i - 1));
        if (startsOk && src.byteAt(i) == 'E' && src.byteAt(i + 1) == 'I') {
            if (i + 2 >= src.size())
                return i;
            uint8_t after = src.byteAt(i + 2);
            if (isPdfWs(after) || isPdfDelim(after))
                return i;
        }
        ++i;
    }
    return src.size();
}

// 描边 / 剪裁用的字形轮廓的展平容差（em 比例）：1000 像素的字上偏差不到 0.2 像素
constexpr float kOutlineTolerance = 0.0002f;

struct Runner {
    DocumentCtx *ctx;
    DrawList *list;
    PdfVar resources;
    int depth = 0;
    Map2D baseCtm = Map2D::identity(); // 本段内容起始时的 CTM：页面内容是单位阵，注释外观是外观流的基准矩阵
    bool inPattern = false; // 正在解释平铺图案的单元格（其中嵌套的表单、Type3 字形同此）
    bool uncolouredCell = false; // 无色平铺图案的单元格：颜色操作符只定分量个数，颜色取自选中它时的 scn
    bool inGlyph = false; // 正在解释 Type3 字形的过程：其中画的文字是字形的图画，不属于页面的文字

    std::vector<GraphicsState> gsStack;
    GraphicsState gs;
    std::vector<PathContour> curPath;
    std::vector<uint8_t> curClosed; // 与 curPath 对应：1 = 经 h / re 闭合
    bool curEvenOdd = false;

    // 文字对象（BT..ET）内以剪裁模式（4–7）显示的字形轮廓（用户空间），ET 时成为剪裁
    std::vector<PathContour> textClipPath;
    // Type3 字形过程的画法由所在文字的渲染模式决定（1 描边，2 填充并描边，3 不画）；
    // -1 = 不强制
    int forcedPaint = -1;

    // 新建子路径（closed：由 h / re / s / b 闭合）
    PathContour &openContour(bool closed)
    {
        curPath.emplace_back();
        curClosed.push_back(closed ? 1 : 0);
        return curPath.back();
    }

    // 资源字典辅助
    const PdfVar *resEntry(const char *kind, const char *name)
    {
        if (name == nullptr)
            return nullptr;
        PdfVar res = ctx->resolve(resources);
        const PdfDict *rd = varAsDict(res);
        if (!rd)
            return nullptr;
        const PdfVar *bucket = dictGet(rd, kind);
        if (!bucket)
            return nullptr;
        PdfVar bv = ctx->resolve(*bucket);
        const PdfDict *bd = varAsDict(bv);
        if (!bd)
            return nullptr;
        return dictGet(bd, name);
    }

    Rgb8 currentFillColor()
    {
        return gs.fillSpace->toRgb(gs.fillComps);
    }

    bool hasFillPattern() const
    {
        return gs.fillPattern.index() != 0;
    }
    bool hasStrokePattern() const
    {
        return gs.strokePattern.index() != 0;
    }

    // 图案色彩空间：名字 /Pattern，或数组 [/Pattern 底色空间]。base 接收底色空间（缺省 DeviceGray）
    bool patternColourSpace(const PdfVar &raw, std::shared_ptr<ColorSpace> *base)
    {
        PdfVar v = ctx->resolve(raw);
        if (const PdfName *n = varAsName(v)) {
            if (n->text != "Pattern")
                return false;
            *base = ColorSpace::deviceGray();
            return true;
        }
        const PdfArray *a = varAsArray(v);
        if (!a || a->items.empty())
            return false;
        const PdfName *n = varAsName(a->items[0]);
        if (!n || n->text != "Pattern")
            return false;
        *base = a->items.size() > 1 ? ColorSpace::resolve(ctx, a->items[1]) : ColorSpace::deviceGray();
        return *base != nullptr;
    }

    // 色彩空间取值解析：值为"非设备色彩空间"的名称时，是对当前资源 /ColorSpace 的引用
    std::shared_ptr<ColorSpace> resolveColorSpace(const PdfVar &v)
    {
        if (auto n = varAsName(v)) {
            static const char *device[] = {"DeviceGray", "DeviceRGB", "DeviceCMYK", "G", "RGB",
                                           "CMYK", "Pattern"};
            bool isDevice = false;
            for (const char *d : device) {
                if (n->text == d)
                    isDevice = true;
            }
            if (!isDevice) {
                if (const PdfVar *rv = resEntry("ColorSpace", n->text.c_str()))
                    return ColorSpace::resolve(ctx, *rv);
            }
        }
        return ColorSpace::resolve(ctx, v);
    }

    // ---- 字符串 → 码位序列 ----
    void decodeString(const std::string &s, std::vector<uint32_t> &codes)
    {
        codes.clear();
        if (!gs.font)
            return;
        const auto *p = reinterpret_cast<const uint8_t *>(s.data());
        const size_t n = s.size();
        if (!gs.font->isCid()) {
            codes.assign(p, p + n);
            return;
        }
        for (size_t i = 0; i < n;) {
            uint32_t code = 0;
            const int used = gs.font->nextCode(p + i, n - i, &code);
            if (used <= 0)
                break;
            codes.push_back(code);
            i += static_cast<size_t>(used);
        }
    }

    // ---- Type3 字形 ----
    // 执行某码位的字形过程：内容在字形空间里，CTM = 字形渲染矩阵 × 字体矩阵。
    // 继承当前的填充色、线型等图形状态；文字状态重新开始（过程里可以有自己的 BT）。
    // 过程没有用 d1 给出包围盒时，把实际画出的范围记为字形包围盒（文本层的紧框用）
    void runType3Glyph(const FontFace &font, uint32_t code, const Map2D &trm, int paint = -1)
    {
        if (depth >= 16)
            return;
        const FontFace::Type3Metrics *m = font.type3Metrics(ctx, code);
        if (!m || m->content.empty())
            return;
        PdfVar res = font.type3Resources();
        if (res.index() == 0)
            res = resources; // 字体没有声明资源时沿用所在页面的
        const Map2D glyphMatrix = trm * font.type3Matrix();
        Map2D toGlyph;
        const bool measurable = !m->hasBox && trm.invertible()
                                && (toGlyph = trm.inverted(), true);
        const size_t first = list->items.size();

        Runner sub{ctx, list, res, depth + 1};
        sub.baseCtm = baseCtm;
        sub.inPattern = inPattern;
        sub.uncolouredCell = uncolouredCell;
        sub.inGlyph = true;
        sub.gs = gs;
        sub.gsStack.clear();
        sub.forcedPaint = paint;
        sub.gs.ctm = glyphMatrix;
        if (paint == 0) {
            // 文字是填充模式：字形过程里的描边也用文字的填充色（Acrobat、poppler、旧 PDFium 均如此），
            // 字形过程里自己另设了 RG 的，以它为准
            sub.gs.strokeSpace = sub.gs.fillSpace;
            sub.gs.strokePattern = sub.gs.fillPattern;
            for (int k = 0; k < 4; ++k)
                sub.gs.strokeComps[k] = sub.gs.fillComps[k];
            sub.gs.strokeN = sub.gs.fillN;
            sub.gs.strokeAlpha = sub.gs.fillAlpha;
        }
        sub.gs.activeClips = 0;
        sub.gs.softMaskDepth = 0;
        sub.gs.font.reset();
        sub.gs.textMat = Map2D::identity();
        std::vector<std::string> content(1, std::string(reinterpret_cast<const char *>(m->content.data()),
                                                         m->content.size()));
        sub.run(content);
        while (sub.gs.activeClips > 0) {
            list->append(ClipPopCmd{});
            sub.gs.activeClips--;
        }
        while (sub.gs.softMaskDepth > 0) {
            list->append(SoftMaskPopCmd{});
            sub.gs.softMaskDepth--;
        }

        if (!measurable)
            return;
        Area box = Area::invalid();
        auto addPoint = [&](const Map2D &cmdCtm, Vec2 p) { box.expandTo(toGlyph.apply(cmdCtm.apply(p))); };
        auto addBox = [&](const Map2D &cmdCtm, const Area &a) {
            addPoint(cmdCtm, Vec2(a.l, a.b));
            addPoint(cmdCtm, Vec2(a.r, a.b));
            addPoint(cmdCtm, Vec2(a.l, a.t));
            addPoint(cmdCtm, Vec2(a.r, a.t));
        };
        for (size_t i = first; i < list->items.size(); ++i) {
            const DrawCmd &c = *list->items[i];
            if (auto *fill = dynamic_cast<const FillCmd *>(&c)) {
                for (const PathContour &k : fill->path)
                    for (Vec2 p : k)
                        addPoint(fill->ctm, p);
            } else if (auto *stroke = dynamic_cast<const StrokeCmd *>(&c)) {
                for (const PathContour &k : stroke->path)
                    for (Vec2 p : k)
                        addPoint(stroke->ctm, p);
            } else if (dynamic_cast<const ImageCmd *>(&c)) {
                addBox(c.ctm, Area(0.f, 1.f, 1.f, 0.f));
            } else if (auto *text = dynamic_cast<const TextCmd *>(&c)) {
                // 过程里画的文字：取各字形在字体里的包围盒（字形空间按字形矩阵到用户空间）；
                // 没有度量可用时按字宽和上下伸部估
                for (const GlyphItem &g : text->glyphs) {
                    int gb[4], adv = 0;
                    if (g.font && g.font->glyphMetrics(g.gid, gb, &adv)) {
                        const float k = 0.001f;
                        addBox(g.trm, Area(gb[0] * k, gb[3] * k, gb[2] * k, gb[1] * k));
                    } else {
                        addBox(g.trm, Area(0.f, 0.8f, g.advanceEm, -0.2f));
                    }
                }
            }
        }
        if (box.unset || !box.isFinite())
            return;
        // 文本空间的 em → 千单位
        const int ib[4] = {static_cast<int>(std::lround(box.l * 1000.f)),
                           static_cast<int>(std::lround(box.b * 1000.f)),
                           static_cast<int>(std::lround(box.r * 1000.f)),
                           static_cast<int>(std::lround(box.t * 1000.f))};
        font.setType3Box(code, ib);
    }

    // ---- 文本绘制 ----
    // 一次显示文字操作（Tj / TJ / ' / "）对应一条命令。shifts、starts 与 codes 等长：
    // 各字形之前 TJ 调整累积的位移（em 比例，正值向后）、是否一个新字符串段的开头，
    // 文本层据此推断词间空格
    void emitText(const std::vector<uint32_t> &codes, const std::vector<float> &shifts,
                      const std::vector<uint8_t> &starts)
    {
        std::shared_ptr<FontFace> font = gs.font;
        if (!font || codes.empty())
            return;
        TextCmd cmd;
        cmd.ctm = gs.ctm;
        cmd.color = currentFillColor();
        cmd.alpha = gs.fillAlpha;
        cmd.blend = gs.blend;
        cmd.decorative = inPattern || inGlyph;
        cmd.textMatrix = gs.ctm * gs.textMat;
        cmd.fontSize = gs.fontSize;
        cmd.hScale = gs.horScale / 100.f;
        cmd.charSpace = gs.charSpacing;
        cmd.wordSpace = gs.wordSpacing;
        // 渲染模式：0 填充，1 描边，2 填充并描边，3 不画；4–7 另加文字剪裁
        const int mode = gs.textRender;
        cmd.render = mode & 3;
        const bool type3 = font->isType3();
        // 图案填充的文字：字形轮廓作剪裁，图案画在其中。文字命令自己不再填色（Type3 的字形过程
        // 自带画法，不在此列）
        const bool patternFill = hasFillPattern() && !type3 && (cmd.render == 0 || cmd.render == 2);
        std::vector<PathContour> patternOutline;
        std::shared_ptr<StrokeCmd> stroke;
        if (cmd.render == 1 || cmd.render == 2) {
            stroke = std::make_shared<StrokeCmd>();
            stroke->ctm = Map2D::identity(); // 轮廓直接存成用户空间坐标
            stroke->color = gs.strokeSpace->toRgb(gs.strokeComps);
            stroke->alpha = gs.strokeAlpha;
            stroke->blend = gs.blend;
            stroke->width = gs.lineWidth;
            stroke->cap = gs.lineCap;
            stroke->join = gs.lineJoin;
            stroke->miterLimit = gs.miterLimit;
        }
        for (uint8_t st : starts)
            cmd.segments += st != 0 ? 1 : 0;

        for (size_t index = 0; index < codes.size(); ++index) {
            const uint32_t code = codes[index];
            uint32_t gid = font->isCid() ? font->glyphForCid(code) : font->glyphForCode(code);
            std::u32string uni = font->unicodeForCode(code);
            std::shared_ptr<FontFace> drawFont = font;
            const bool vertical = font->isVertical();
            // 竖排文字：CJK 各区的字符要有竖排写法。本字体的字形带竖排变体（嵌入的 CJK 字体、
            // 按字体名找到的 CJK 替代字体）就用它；否则——按字体名找的替代字体多半是西文字体，
            // 即使有这个字符也是横排写法——改取 CJK 字体
            if (vertical && !uni.empty() && !font->isType3() && FontFace::prefersCjkVertical(uni[0])) {
                const bool keep = gid && (font->embedded() || font->verticalGlyph(gid) != gid);
                if (!keep) {
                    if (auto fb = font->fallbackForVertical(uni[0])) {
                        const uint32_t fbGid = fb->glyphForUnicode(uni[0]);
                        // 回退字体要有竖排变体才值得换；本字体根本没有这个字形时有就行
                        if (fbGid && (fb->verticalGlyph(fbGid) != fbGid || !gid)) {
                            drawFont = fb;
                            gid = fbGid;
                        }
                    }
                }
            }
            // 原字体缺该字形：改用覆盖该字符的系统字体绘制（如嵌入的西文字体里夹了
            // 汉字、指定的字体在系统上不存在）。推进量仍按 PDF 给的宽度，排版不变
            if (gid == 0 && !uni.empty() && !font->isType3()) {
                if (auto fb = vertical ? font->fallbackForVertical(uni[0]) : font->fallbackForUnicode(uni[0])) {
                    const uint32_t fbGid = fb->glyphForUnicode(uni[0]);
                    if (fbGid) {
                        drawFont = fb;
                        gid = fbGid;
                    }
                }
            }
            const float fs = gs.fontSize;
            const float th = gs.horScale / 100.f;
            // 竖排用的字形变体（「ー」「、」等换成竖排写法）
            if (vertical && gid)
                gid = drawFont->verticalGlyph(gid);

            // 本字形之前的 TJ 位移：tx = −Ty × Tfs × Th（竖排作用在 y 上，不乘 Th）
            const float shift = index < shifts.size() ? shifts[index] : 0.f;
            if (shift != 0.f) {
                gs.textMat = gs.textMat * (vertical ? Map2D::translating(0, shift * fs)
                                                    : Map2D::translating(shift * fs * th, 0));
            }

            // 推进量（em 比例）：/Widths 或 /W 优先，缺省取字体度量。简单字体没给宽度、字形又
            // 改由回退字体绘制时，度量取回退字体的（原字体的字形表里没有这个字形号）；
            // CID 字体总有 /W 或 /DW，以 PDF 为准
            bool declared = font->hasPdfWidth(code);
            if (!declared && !font->isCid() && !font->isType3() && font->standardWidthPermille(code) > 0)
                declared = true;
            int glyphBox[4], fontWidth = 0; // 实际绘制的字体里该字形的宽度（千单位）
            const bool haveFontWidth =
                drawFont->glyphMetrics(gid, glyphBox, &fontWidth) && fontWidth > 0;
            const float widthEm = (declared || font->isCid() || drawFont == font || !haveFontWidth)
                                      ? font->advanceEm(code, gid)
                                      : static_cast<float>(fontWidth) / 1000.f;
            const float advEm = vertical ? font->verticalAdvanceEm(code) : widthEm;

            // 字形渲染矩阵（列向量，自内向外）：Tfs(Tz, Ts) → Tm → CTM，
            // 把字形空间（1 单位 = 字号）映射到用户空间
            Map2D glyphSpace = Map2D(fs * th, 0, 0, fs, 0, gs.rise);
            if (vertical) {
                // 竖排（CID 字体配竖排 CMap）：字形的竖排原点 (vx, vy)（相对横排原点）落在
                // 文本位置上；字距、TJ 位移都作用在 y 上，不乘横向缩放，rise 不适用
                const Vec2 origin(-font->verticalOriginX(code, widthEm) * fs * th,
                                  -font->verticalOriginY(code) * fs);
                glyphSpace = Map2D::translating(origin.x, origin.y) * Map2D(fs * th, 0, 0, fs, 0, 0);
            }

            // 未嵌入的简单字体：字形来自替代字体，宽度未必与 PDF 声明的一致。PDF 的字宽比字形
            // 窄时把字形横向压到这个宽度，比字形宽时在步进里居中（与 PDFium 相同）：文字占的
            // 位置仍按 PDF 的排法，不重叠、不出格
            float glyphScale = 1.f, glyphShift = 0.f;
            if (declared && !font->embedded() && !font->isCid() && !vertical && haveFontWidth) {
                const int pdfWidth = font->charWidthPermille(code);
                if (pdfWidth > fontWidth + 1)
                    glyphShift = static_cast<float>(pdfWidth - fontWidth) / 2000.f;
                else if (pdfWidth > 0 && pdfWidth < fontWidth)
                    glyphScale = static_cast<float>(pdfWidth) / static_cast<float>(fontWidth);
            }
            if (glyphScale != 1.f || glyphShift != 0.f)
                glyphSpace = Map2D::translating(glyphShift * fs, 0)
                             * Map2D(fs * th * glyphScale, 0, 0, fs, 0, gs.rise);
            const Map2D trm = gs.ctm * gs.textMat * glyphSpace;

            GlyphItem gi;
            gi.font = drawFont;
            gi.source = font;
            gi.unicode = uni.empty() ? 0 : uni[0];
            if (uni.size() > 1)
                gi.moreUnicode = uni.substr(1); // 连字等：一个字形对应多个字符
            gi.fontSizePt = fs;
            gi.gid = gid;
            gi.code = code;
            gi.advanceEm = advEm;
            gi.trm = trm;
            gi.shiftEm = shift;
            gi.segmentStart = index < starts.size() && starts[index] != 0;
            // Type3 的字形过程在下面按渲染模式执行（文字命令只供文本层使用，不参与绘制）
            // tx = (w0 + Tc + Tw) × Th：字距/词距为未缩放的文本空间单位
            const bool wordSpaced = !font->isCid() && code == ' ' && gs.wordSpacing != 0.f;
            gi.wordSpaced = wordSpaced;
            cmd.glyphs.push_back(std::move(gi));

            // 描边 / 文字剪裁要字形轮廓。Type3 没有轮廓：描边改在字形过程里处理，
            // 剪裁取字形包围盒
            if (type3) {
                if (gid)
                    runType3Glyph(*font, code, trm, cmd.render);
                int box[4];
                if (mode >= 4 && gid && font->type3Box(code, box) && box[2] > box[0]
                    && box[3] > box[1]) {
                    const float k = 0.001f;
                    PathContour rect;
                    for (Vec2 p : {Vec2(box[0] * k, box[1] * k), Vec2(box[2] * k, box[1] * k),
                                   Vec2(box[2] * k, box[3] * k), Vec2(box[0] * k, box[3] * k)})
                        rect.push_back(trm.apply(p));
                    textClipPath.push_back(std::move(rect));
                }
            } else if (gid && (stroke || mode >= 4 || patternFill)) {
                std::vector<PathContour> outline;
                drawFont->glyphOutline(gid, kOutlineTolerance, outline);
                for (PathContour &contour : outline) {
                    for (Vec2 &p : contour)
                        p = trm.apply(p);
                    if (stroke) {
                        stroke->path.push_back(contour);
                        stroke->closed.push_back(1);
                    }
                    if (mode >= 4)
                        textClipPath.push_back(contour);
                    if (patternFill)
                        patternOutline.push_back(std::move(contour));
                }
            }

            // 字距/词距为未缩放的文本空间单位（竖排作用在 y 上，不乘 Th）
            float adv = advEm * fs;
            if (gs.charSpacing != 0.f)
                adv += gs.charSpacing;
            if (wordSpaced)
                adv += gs.wordSpacing;
            if (vertical)
                gs.textMat = gs.textMat * Map2D::translating(0, adv);
            else
                gs.textMat = gs.textMat * Map2D::translating(adv * th, 0);
        }
        if (patternFill)
            cmd.render = cmd.render == 2 ? 1 : 3; // 填充交给图案：只描边，或整条不画
        // 图案描边：描边不随文字命令画，放到后面按描边轮廓剪裁着画（填充之后）
        const bool patternStroke = stroke && hasStrokePattern();
        if (!patternStroke)
            cmd.stroke = std::move(stroke);
        list->append(std::move(cmd));
        if (!patternOutline.empty()) {
            ClipPushCmd clip;
            clip.ctm = Map2D::identity(); // 轮廓已经是用户空间坐标
            clip.path = std::move(patternOutline);
            clip.evenOdd = false;
            Bounds bounds = boundsInPage(clip.path, Map2D::identity());
            list->append(std::move(clip));
            paintPattern(gs.fillPattern, gs.fillSpace, gs.fillComps, gs.fillN, gs.fillAlpha, bounds);
            list->append(ClipPopCmd{});
        }
        if (patternStroke) {
            StrokeClipCmd clip;
            clip.ctm = Map2D::identity(); // 轮廓已经是用户空间坐标
            clip.stroke = *stroke;
            paintStrokePattern(clip, boundsInPage(stroke->path, Map2D::identity()));
        }
    }

    // 一组（用户空间坐标，经 ctm 映射）路径的包围盒，换算到页面用户空间
    struct Bounds {
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        bool empty = true;
        void add(float x, float y)
        {
            if (!std::isfinite(x) || !std::isfinite(y))
                return;
            if (empty) {
                x0 = x1 = x;
                y0 = y1 = y;
                empty = false;
                return;
            }
            x0 = std::min(x0, x);
            x1 = std::max(x1, x);
            y0 = std::min(y0, y);
            y1 = std::max(y1, y);
        }
    };
    Bounds boundsInPage(const std::vector<PathContour> &paths, const Map2D &ctm) const
    {
        Bounds b;
        for (const PathContour &contour : paths)
            for (Vec2 p : contour)
                b.add(ctm.apply(p).x, ctm.apply(p).y);
        return b;
    }

    // 图案描边：先立描边轮廓的剪裁层，在其中画图案，再弹出。bounds 是轮廓所在的页面用户空间
    // 范围（平铺图案据此决定铺多少格）
    void paintStrokePattern(StrokeClipCmd &clip, Bounds bounds)
    {
        if (bounds.empty)
            return;
        // 描边比路径本身宽出去的部分：线宽的一半，斜接处最多到线宽 × 斜接限制的一半
        const float pad = 2.f * clip.stroke.width * std::max(1.f, clip.stroke.miterLimit) + 1.f;
        bounds.x0 -= pad;
        bounds.y0 -= pad;
        bounds.x1 += pad;
        bounds.y1 += pad;
        list->append(std::move(clip));
        paintPattern(gs.strokePattern, gs.strokeSpace, gs.strokeComps, gs.strokeN, gs.strokeAlpha,
                     bounds);
        list->append(ClipPopCmd{});
    }

    // 图案（或渐变）字典的 /Matrix：图案空间 → 默认用户空间（渐变：渐变坐标空间 → 用户空间）
    static Map2D patternMatrix(const PdfDict *d, DocumentCtx *ctx)
    {
        const PdfVar *mv = dictGet(d, "Matrix");
        const PdfArray *ma = mv ? varAsArray(ctx->resolve(*mv)) : nullptr;
        if (!ma || ma->items.size() != 6)
            return Map2D::identity();
        return Map2D(static_cast<float>(varNumber(ma->items[0], 1)),
                     static_cast<float>(varNumber(ma->items[1], 0)),
                     static_cast<float>(varNumber(ma->items[2], 0)),
                     static_cast<float>(varNumber(ma->items[3], 1)),
                     static_cast<float>(varNumber(ma->items[4], 0)),
                     static_cast<float>(varNumber(ma->items[5], 0)));
    }

    // 在已压入的剪裁区域里用图案着色。图案空间以默认用户空间为基准，与当前 CTM 无关；
    // bounds 是被着色区域在页面用户空间的包围盒（平铺图案据此决定铺多少格）
    void paintPattern(const PdfVar &pattern, const std::shared_ptr<ColorSpace> &base, const float *comps,
                      int nComps, float alpha, const Bounds &bounds)
    {
        if (alpha <= 0.f || bounds.empty)
            return;
        if (auto holder = std::get_if<std::shared_ptr<PdfDict>>(&pattern)) {
            // 渐变图案
            const PdfVar *sv = dictGet(holder->get(), "Shading");
            PdfVar shading = sv ? ctx->resolve(*sv) : PdfVar();
            ShadeCmd c;
            Map2D m = Map2D::identity();
            c.ctm = baseCtm * patternMatrix(holder->get(), ctx);
            c.alpha = alpha;
            c.blend = gs.blend;
            if (makeShadeCmd(shading, &c, &m)) {
                c.ctm = c.ctm * m;
                list->append(std::move(c));
            }
            return;
        }
        auto stream = std::get_if<std::shared_ptr<StreamPayload>>(&pattern);
        if (!stream || !*stream || depth >= 16)
            return;
        paintTiling(**stream, base, comps, nComps, alpha, bounds);
    }

    // 平铺图案：单元格内容只解释一次（裁到自己的包围盒），交给光栅器画成格子位图后
    // 按 XStep / YStep 铺满被着色区域
    void paintTiling(const StreamPayload &sp, const std::shared_ptr<ColorSpace> &base, const float *comps,
                     int nComps, float alpha, const Bounds &bounds)
    {
        const double xstep = dictNumber(&sp.dict, "XStep", 0.0), ystep = dictNumber(&sp.dict, "YStep", 0.0);
        if (xstep == 0.0 || ystep == 0.0 || !std::isfinite(xstep) || !std::isfinite(ystep))
            return;
        const Map2D toUser = baseCtm * patternMatrix(&sp.dict, ctx);
        if (!toUser.invertible())
            return;

        std::vector<uint8_t> data;
        if (!decodeStreamBytes(ctx, sp, data))
            return;
        std::vector<std::string> content;
        content.emplace_back(reinterpret_cast<const char *>(data.data()), data.size());
        PdfVar cellRes = dictGet(&sp.dict, "Resources") ? *dictGet(&sp.dict, "Resources") : resources;
        const int paintType = static_cast<int>(dictInteger(&sp.dict, "PaintType", 1));

        auto cell = std::make_shared<DrawList>();
        Runner sub{ctx, cell.get(), cellRes, depth + 1};
        sub.baseCtm = baseCtm;
        sub.inPattern = true;
        sub.uncolouredCell = paintType == 2;
        sub.inGlyph = inGlyph;
        sub.gs.ctm = toUser;
        // 无色平铺图案：单元格里的颜色取自 scn / SCN 给出的分量
        if (paintType == 2 && base) {
            sub.gs.fillSpace = sub.gs.strokeSpace = base;
            for (int k = 0; k < 4; ++k) {
                sub.gs.fillComps[k] = sub.gs.strokeComps[k] = comps[k];
            }
            sub.gs.fillN = sub.gs.strokeN = std::max(nComps, base->components());
        }
        // 单元格内容裁剪到自己的包围盒
        if (pushFormClip(&sp.dict, cell.get(), sub.gs.ctm))
            sub.gs.activeClips++;
        sub.run(content);
        while (sub.gs.activeClips > 0) {
            cell->append(ClipPopCmd{});
            sub.gs.activeClips--;
        }
        while (sub.gs.softMaskDepth > 0) {
            cell->append(SoftMaskPopCmd{});
            sub.gs.softMaskDepth--;
        }

        TileCmd c;
        c.cell = std::move(cell);
        c.ctm = toUser;
        c.xstep = static_cast<float>(xstep);
        c.ystep = static_cast<float>(ystep);
        c.x0 = bounds.x0;
        c.y0 = bounds.y0;
        c.x1 = bounds.x1;
        c.y1 = bounds.y1;
        c.alpha = alpha;
        c.blend = gs.blend;
        // 包围盒不超过一步：格子内容不会伸到邻格的范围内。超出一步的部分折合格数：
        // 贴图外两侧要多画的邻格数
        double box[4];
        if (boxOf(&sp.dict, box)) {
            c.hasBox = true;
            for (int k = 0; k < 4; ++k)
                c.box[k] = static_cast<float>(box[k]);
            const double loX = std::min(0.0, xstep), hiX = std::max(0.0, xstep);
            const double loY = std::min(0.0, ystep), hiY = std::max(0.0, ystep);
            const double overX = std::max(0.0, std::max(loX - box[0], box[2] - hiX));
            const double overY = std::max(0.0, std::max(loY - box[1], box[3] - hiY));
            c.spillX = overX > 1e-6 ? std::clamp(static_cast<int>(std::ceil(overX / (hiX - loX) - 1e-6)), 1, 8)
                                    : 0;
            c.spillY = overY > 1e-6 ? std::clamp(static_cast<int>(std::ceil(overY / (hiY - loY) - 1e-6)), 1, 8)
                                    : 0;
            c.spill = c.spillX > 0 || c.spillY > 0;
        }
        list->append(std::move(c));
    }

    // ET：文字对象内以剪裁模式显示的字形轮廓并入当前剪裁，持续到对应 q 层的 Q
    void flushTextClip()
    {
        if (textClipPath.empty())
            return;
        ClipPushCmd c;
        c.ctm = Map2D::identity();
        c.path = std::move(textClipPath);
        c.evenOdd = false;
        list->append(std::move(c));
        textClipPath.clear();
        gs.activeClips++;
    }

    // 图案 / 表单 / 字形过程字典的 /BBox：没有框、或框不是四个有限数时返回 false
    bool boxOf(const PdfDict *d, double out[4])
    {
        const PdfVar *v = d ? dictGet(d, "BBox") : nullptr;
        if (!v)
            return false;
        PdfVar resolved = ctx->resolve(*v); // 框可以是间接引用
        const PdfArray *a = varAsArray(resolved);
        if (!a || a->items.size() != 4)
            return false;
        for (int i = 0; i < 4; ++i) {
            out[i] = varNumber(a->items[i], 0.0);
            if (!std::isfinite(out[i]))
                return false;
        }
        return true;
    }

    // T*（以及 ' 、"）——移到下一行起点：横排沿文本空间的 −y 退一个行距，竖排沿 −x
    void nextLine()
    {
        gs.textLine = gs.textLine
                      * (gs.font && gs.font->isVertical() ? Map2D::translating(-gs.leading, 0)
                                                           : Map2D::translating(0, -gs.leading));
        gs.textMat = gs.textLine;
    }

    // ---- 虚线 ----
    // 图案归一：奇数个元素等价于自身重复一遍；含负值/非有限值或总和为 0 视为实线；
    // 相位折算到 [0, 周期) 内。
    void setDash(const std::vector<float> &pattern, double phase)
    {
        gs.dashPattern.clear();
        gs.dashPhase = 0.f;
        std::vector<float> pat = pattern;
        for (float v : pat) {
            if (!(v >= 0.f) || !std::isfinite(v))
                return;
        }
        if (pat.size() % 2 == 1)
            pat.insert(pat.end(), pat.begin(), pat.end());
        double total = 0.0;
        for (float v : pat)
            total += v;
        if (pat.empty() || !(total > 0.0))
            return;
        phase = std::fmod(phase, total);
        if (phase < 0.0)
            phase += total;
        if (!(phase >= 0.0 && phase < total))
            phase = 0.0;
        gs.dashPattern = std::move(pat);
        gs.dashPhase = static_cast<float>(phase);
    }

    // 虚线切分：沿各子路径的折线长度（用户空间）按图案交替取"落笔"段。
    // 零长度的落笔段保留为单点子路径（圆/方帽下描成点）。
    std::vector<PathContour> dashPath(const std::vector<PathContour> &in) const
    {
        const std::vector<float> &pat = gs.dashPattern;
        double total = 0.0, length = 0.0;
        for (float v : pat)
            total += v;
        for (const PathContour &c : in) {
            for (size_t k = 1; k < c.size(); ++k)
                length += std::hypot(static_cast<double>(c[k].x - c[k - 1].x),
                                     static_cast<double>(c[k].y - c[k - 1].y));
        }
        // 周期相对路径长度过密：切分段数会爆炸，而视觉上已与实线无异，按实线处理
        if (!(total > 0.0) || length / total > 1e5)
            return in;

        // 相位落在零长度元素上时停留在该元素（起点处的点要画出来）
        double phase = gs.dashPhase;
        size_t idx = 0;
        while (idx + 1 < pat.size()
               && (phase > pat[idx] || (phase >= pat[idx] && pat[idx] > 0.f))) {
            phase -= pat[idx];
            ++idx;
        }
        double remain = pat[idx] - phase; // 当前图案元素的剩余长度
        auto on = [&]() { return idx % 2 == 0; };

        std::vector<PathContour> out;
        for (const PathContour &c : in) {
            if (c.empty())
                continue;
            if (c.size() == 1) {
                if (on())
                    out.push_back(c);
                continue;
            }
            PathContour dash;
            auto finish = [&]() {
                if (!dash.empty()) {
                    out.push_back(dash);
                    dash.clear();
                }
            };
            Vec2 p0 = c[0];
            if (on())
                dash.push_back(p0);
            for (size_t k = 1; k < c.size(); ++k) {
                const Vec2 p1 = c[k];
                const double segLen = std::hypot(static_cast<double>(p1.x - p0.x),
                                                 static_cast<double>(p1.y - p0.y));
                double done = 0.0; // 本段内已切分的长度
                while (segLen - done > 1e-9) {
                    if (remain <= 1e-9) {
                        // 图案元素耗尽：切换落笔/抬笔
                        finish();
                        idx = (idx + 1) % pat.size();
                        remain = pat[idx];
                        if (on())
                            dash.push_back(p0 + (p1 - p0) * static_cast<float>(done / segLen));
                        continue;
                    }
                    const double step = std::min(remain, segLen - done);
                    done += step;
                    remain -= step;
                    if (on())
                        dash.push_back(p0 + (p1 - p0) * static_cast<float>(done / segLen));
                }
                p0 = p1;
            }
            finish();
        }
        return out;
    }

    // ---- 路径命令结束 ----
    void flushPath(const char *op)
    {
        bool doFill = false, doStroke = false, doClose = false;
        bool evenOdd = curEvenOdd;
        if (op[0] == 'f' || op[0] == 'F') {
            doFill = true;
        } else if (op[0] == 'B') {
            doFill = true;
            doStroke = true;
            evenOdd = op[1] == '*';
        } else if (op[0] == 'b') {
            // b：先闭合各子路径（只影响描边），再填充并描边
            doFill = true;
            doStroke = true;
            doClose = true;
            evenOdd = op[1] == '*';
        } else if (op[0] == 'S') {
            doStroke = true;
        } else if (op[0] == 's') {
            doStroke = true;
            doClose = true;
        } else if (op[0] == 'n') {
            // 无绘制
        }

        // Type3 字形过程：所在文字是描边类渲染模式时，字形里的填充操作按文字的画法来——
        // 1 只描边（填充的子路径当作闭合轮廓），2 填充并描边，3 不画。
        // 本来就只是描边的路径（S / s）不受影响：任何模式下都不额外填充
        if (forcedPaint > 0 && (doFill || doStroke)) {
            if (forcedPaint == 3) {
                doFill = doStroke = false;
            } else if (doFill) {
                if (!doStroke)
                    doClose = true;
                doStroke = true;
                doFill = forcedPaint == 2;
            }
        }

        if (doClose) {
            curClosed.resize(curPath.size(), 0);
            for (size_t k = 0; k < curPath.size(); ++k) {
                auto &contour = curPath[k];
                if (contour.size() > 1 && !(contour.back() == contour.front()))
                    contour.push_back(contour.front());
                curClosed[k] = 1;
            }
        }

        if (doFill && !curPath.empty()) {
            const bool eo = evenOdd || (op[0] == 'f' && op[1] == '*');
            if (hasFillPattern()) {
                // 图案填充：路径作剪裁，图案画在其中
                ClipPushCmd clip;
                clip.ctm = gs.ctm;
                clip.path = curPath;
                clip.evenOdd = eo;
                list->append(std::move(clip));
                paintPattern(gs.fillPattern, gs.fillSpace, gs.fillComps, gs.fillN, gs.fillAlpha,
                             boundsInPage(curPath, gs.ctm));
                list->append(ClipPopCmd{});
            } else {
                FillCmd c;
                c.ctm = gs.ctm;
                c.color = currentFillColor();
                c.alpha = gs.fillAlpha;
                c.blend = gs.blend;
                c.path = curPath;
                c.evenOdd = eo;
                list->append(std::move(c));
            }
        }
        if (doStroke && !curPath.empty()) {
            StrokeCmd c;
            c.ctm = gs.ctm;
            c.color = gs.strokeSpace->toRgb(gs.strokeComps);
            c.alpha = gs.strokeAlpha;
            c.blend = gs.blend;
            c.width = gs.lineWidth;
            c.cap = gs.lineCap;
            c.join = gs.lineJoin;
            c.miterLimit = gs.miterLimit;
            if (gs.dashPattern.empty()) {
                c.path = curPath;
                c.closed = curClosed;
            } else {
                c.path = dashPath(curPath); // 落笔段均为开放子路径
            }
            if (hasStrokePattern()) {
                // 图案描边：描边轮廓作剪裁区域，图案画在其中
                StrokeClipCmd clip;
                clip.ctm = gs.ctm;
                clip.stroke = std::move(c);
                paintStrokePattern(clip, boundsInPage(clip.stroke.path, gs.ctm));
            } else {
                list->append(std::move(c));
            }
        }
        curPath.clear();
        curClosed.clear();
    }

    // ---- 图像（XObject / 内联）解码并登记 ----
    // raw 为应用任何过滤器之前的流字节
    void appendImage(const PdfDict *dict, const uint8_t *raw, size_t rawLen)
    {
        if (forcedPaint == 3)
            return;
        int w = static_cast<int>(dictInteger(dict, "Width", 0));
        int h = static_cast<int>(dictInteger(dict, "Height", 0));
        int bpc = static_cast<int>(dictInteger(dict, "BitsPerComponent", 8));
        if (w <= 0 || h <= 0 || w > 65535 || h > 65535)
            return;
        const bool stencil = dictInteger(dict, "ImageMask", 0) != 0;
        if (stencil)
            bpc = 1; // ImageMask 固定 1 位且无 /ColorSpace
        else if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16)
            bpc = 8;
        const size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);

        ImageCmd cmd;
        cmd.ctm = gs.ctm;
        cmd.alpha = gs.fillAlpha;
        cmd.blend = gs.blend;
        cmd.stencil = stencil;
        cmd.stencilColor = currentFillColor();
        if (const PdfVar *csv = dictGet(dict, "ColorSpace"))
            cmd.space = resolveColorSpace(*csv);
        else
            cmd.space = ColorSpace::deviceGray();
        cmd.interpolate = dictInteger(dict, "Interpolate", 0) != 0;

        // 过滤器链：字节过滤器逐级应用；DCT/JPX/JBIG2 为终端编码
        std::string codec;
        std::vector<uint8_t> cur(raw, raw + rawLen);
        FilterChain chain = streamFilterChain(ctx, *dict);
        std::vector<uint8_t> next;
        for (size_t i = 0; i < chain.names.size(); ++i) {
            const std::string &f = chain.names[i];
            if (f == "CCITTFaxDecode") {
                FaxParams fp;
                if (const PdfDict *pd = chain.parms[i]) {
                    fp.k = static_cast<int>(dictInteger(pd, "K", 0));
                    fp.columns = static_cast<int>(dictInteger(pd, "Columns", w));
                    fp.blackIs1 = dictInteger(pd, "BlackIs1", 0) != 0;
                    fp.byteAlign = dictInteger(pd, "EncodedByteAlign", 0) != 0;
                    fp.endOfLine = dictInteger(pd, "EndOfLine", 0) != 0;
                } else {
                    fp.columns = w;
                }
                fp.rows = h;
                std::vector<uint8_t> bits;
                if (!decodeFax(cur.data(), cur.size(), fp, bits))
                    return;
                cur.swap(bits);
                bpc = 1;
                continue;
            }
            if (f == "DCTDecode" || f == "JPXDecode" || f == "JBIG2Decode") {
                codec = f;
                break;
            }
            if (!applyOneFilter(f, cur.data(), cur.size(), chain.parms[i], ctx, next))
                return;
            cur.swap(next);
            next.clear();
        }

        auto pixels = std::make_shared<DecodedImage>();
        if (codec == "DCTDecode") {
            if (!decodeDct(cur.data(), cur.size(), *pixels))
                return;
        } else if (codec == "JPXDecode") {
            if (!decodeJpx(cur.data(), cur.size(), *pixels))
                return;
        } else if (codec == "JBIG2Decode") {
            // JBIG2 解码器尚未实现：白色占位，不阻断整页渲染
            pixels->width = w;
            pixels->height = h;
            pixels->comps = 1;
            pixels->data.assign(pixelCount, 255);
            cmd.space = ColorSpace::deviceGray();
        } else {
            unpackSamples(cur.data(), cur.size(), w, h, stencil ? 1 : cmd.space->components(), bpc,
                          dict, *pixels, stencil ? nullptr : cmd.space.get());
        }
        if (stencil) {
            // ImageMask：样本 0（经 /Decode 映射后仍为 0）→ 涂当前填充色
            for (auto &v : pixels->data)
                v = static_cast<uint8_t>(255 - v);
            pixels->comps = 1;
        }
        cmd.pixels = pixels;

        // /SMask（灰度 alpha）与 /Mask（模板图像或颜色键）
        if (!stencil) {
            if (const PdfVar *sm = dictGet(dict, "SMask")) {
                PdfVar smv = ctx->resolve(*sm);
                StreamPayload *ssp = varAsStream(smv);
                // 带 /Matte 的软蒙版需去预乘，暂不处理
                if (ssp && !dictGet(&ssp->dict, "Matte")) {
                    if (auto mask = decodeMaskImage(*ssp, w, h, false))
                        cmd.smask = mask;
                }
            }
            if (const PdfVar *mv = dictGet(dict, "Mask")) {
                PdfVar mk = ctx->resolve(*mv);
                if (auto ranges = varAsArray(mk)) {
                    // 颜色键：分量区间，成对存放。区间端点为分量取值，
                    // 折算成 8 位样本字节后与样本比较
                    int nc = cmd.space->components();
                    for (int c = 0; c < nc && 2 * c + 1 < static_cast<int>(ranges->items.size());
                         ++c) {
                        float lo = static_cast<float>(varNumber(ranges->items[2 * c], 0));
                        float hi = static_cast<float>(varNumber(ranges->items[2 * c + 1], 0));
                        float slo, shi;
                        cmd.space->sampleRange(c, &slo, &shi);
                        float span = shi - slo;
                        auto toByte = [lo = slo, span](float v) -> uint8_t {
                            if (span <= 0.f)
                                return 0;
                            return static_cast<uint8_t>(
                                std::lround(std::clamp((v - lo) / span, 0.f, 1.f) * 255.f));
                        };
                        cmd.colorKey.push_back(toByte(std::min(lo, hi)));
                        cmd.colorKey.push_back(toByte(std::max(lo, hi)));
                    }
                } else if (StreamPayload *msp = varAsStream(mk)) {
                    if (auto mask = decodeMaskImage(*msp, w, h, true))
                        cmd.smask = mask;
                }
            }
        }
        // ImageMask 而当前填充色是图案（渐变或平铺）：掩码的形状作剪裁，图案画在其中——
        // 与用图案填充路径同理
        if (stencil && hasFillPattern()) {
            ImageClipCmd clip;
            clip.ctm = cmd.ctm;
            clip.image = std::move(cmd);
            PathContour unit; // 图像占单位方形
            for (Vec2 p : {Vec2(0.f, 0.f), Vec2(1.f, 0.f), Vec2(1.f, 1.f), Vec2(0.f, 1.f)})
                unit.push_back(p);
            const Bounds bounds = boundsInPage({unit}, gs.ctm);
            list->append(std::move(clip));
            paintPattern(gs.fillPattern, gs.fillSpace, gs.fillComps, gs.fillN, gs.fillAlpha, bounds);
            list->append(ClipPopCmd{});
            return;
        }
        list->append(std::move(cmd));
    }

    // 解码与主图像同尺寸的 1 字节蒙版（每像素 255 = 不透明）。
    // stencilMask：模板语义（样本 0 → 不透明）。
    std::shared_ptr<DecodedImage> decodeMaskImage(const StreamPayload &sp, int w, int h,
                                                  bool stencilMask)
    {
        int mw = static_cast<int>(dictInteger(&sp.dict, "Width", 0));
        int mh = static_cast<int>(dictInteger(&sp.dict, "Height", 0));
        if (mw <= 0 || mh <= 0 || mw != w || mh != h)
            return nullptr;
        int bpc = static_cast<int>(dictInteger(&sp.dict, "BitsPerComponent", 8));
        if (stencilMask || dictInteger(&sp.dict, "ImageMask", 0) != 0)
            bpc = 1;

        size_t len = 0;
        const uint8_t *raw = ctx->streamBytes(sp, &len);
        std::vector<uint8_t> cur(raw, raw + len);
        FilterChain chain = streamFilterChain(ctx, sp.dict);
        std::vector<uint8_t> next;
        std::string codec; // 终端编码（JPEG、JPX）：由图像解码器处理
        for (size_t i = 0; i < chain.names.size(); ++i) {
            const std::string &f = chain.names[i];
            if (f == "DCTDecode" || f == "JPXDecode") {
                codec = f;
                break;
            }
            if (f == "CCITTFaxDecode") {
                // 蒙版是 1 位图：传真解码后每像素一位，交给下面的样本展开
                FaxParams fp;
                fp.k = static_cast<int>(dictInteger(chain.parms[i], "K", 0));
                fp.columns = mw;
                fp.rows = mh;
                if (chain.parms[i]) {
                    fp.blackIs1 = dictInteger(chain.parms[i], "BlackIs1", 0) != 0;
                    fp.byteAlign = dictInteger(chain.parms[i], "EncodedByteAlign", 0) != 0;
                    fp.endOfLine = dictInteger(chain.parms[i], "EndOfLine", 0) != 0;
                }
                std::vector<uint8_t> bits;
                if (!decodeFax(cur.data(), cur.size(), fp, bits))
                    return nullptr;
                cur.swap(bits);
                bpc = 1;
                continue;
            }
            if (!applyOneFilter(f, cur.data(), cur.size(), chain.parms[i], ctx, next))
                return nullptr;
            cur.swap(next);
            next.clear();
        }
        auto img = std::make_shared<DecodedImage>();
        if (codec == "DCTDecode" || codec == "JPXDecode") {
            // JPEG、JPX 压缩的软蒙版不罕见（扫描、导出的透明图）。蒙版应当是灰度图；
            // 解出来若有多个分量，取第一个
            const bool ok = codec == "DCTDecode" ? decodeDct(cur.data(), cur.size(), *img)
                                                 : decodeJpx(cur.data(), cur.size(), *img);
            if (!ok || img->width != mw || img->height != mh)
                return nullptr;
            if (img->comps > 1) {
                for (size_t i = 0; i < img->data.size() / static_cast<size_t>(img->comps); ++i)
                    img->data[i] = img->data[i * static_cast<size_t>(img->comps)];
                img->data.resize(img->data.size() / static_cast<size_t>(img->comps));
                img->comps = 1;
            }
        } else {
            unpackSamples(cur.data(), cur.size(), mw, mh, 1, bpc, &sp.dict, *img);
        }
        if (stencilMask) {
            for (auto &v : img->data)
                v = static_cast<uint8_t>(255 - v);
        }
        return img;
    }

    // ---- 内联图像 BI <键值对> ID <二进制数据> EI ----
    void inlineImage(LexReader &r)
    {
        if (forcedPaint == 3)
            return;
        // 退出时恢复内容流词法模式
        struct Restore {
            LexReader &r;
            ~Restore() { r.setOperatorFusion(true); }
        } restore{r};

        // 字典阶段按对象语法解析（值可为数组/字典，如 [/ICCBased 12 0 R]）
        r.setOperatorFusion(false);
        PdfDict dict;
        while (true) {
            LexToken t = r.next();
            if (t.kind == LexToken::Kind::End)
                return;
            if (t.kind == LexToken::Kind::Keyword && t.s == "ID")
                break;
            r.pushBack(t);
            PdfVar key = parseTopLevelObject(r);
            LexToken v = r.next();
            if (v.kind == LexToken::Kind::End)
                return;
            if (v.kind == LexToken::Kind::Keyword && v.s == "ID")
                break;
            r.pushBack(v);
            if (const PdfName *kn = varAsName(key))
                dict.set(kn->text, parseTopLevelObject(r));
        }

        const ByteSource &src = r.source();
        size_t pos = r.pos();
        if (pos < src.size() && isPdfWs(src.byteAt(pos))) // ID 后恰好一个空白分隔符
            ++pos;
        size_t end = findInlineImageEnd(src, pos);

        // 缩写键/值归一化为 XObject 图像字典的全称
        PdfDict full;
        auto copyKey = [&](const char *abbr, const char *name) {
            if (const PdfVar *v = dictGet(&dict, abbr))
                full.set(name, *v);
        };
        copyKey("W", "Width");
        copyKey("H", "Height");
        copyKey("BPC", "BitsPerComponent");
        copyKey("IM", "ImageMask");
        // 过滤器只能写作 /F（缩写的名字或数组）；漏掉它，内联图像的原始字节会不经解码直接当像素画
        // （CCITT 扫描件成了黑块，Flate、DCT 的内联图像成了乱码）
        copyKey("F", "Filter");
        copyKey("DP", "DecodeParms");
        copyKey("D", "Decode");
        copyKey("I", "Interpolate");

        int w = static_cast<int>(dictInteger(&full, "Width", 0));
        int h = static_cast<int>(dictInteger(&full, "Height", 0));
        int bpc = static_cast<int>(dictInteger(&full, "BitsPerComponent", 8));
        bool stencil = dictInteger(&full, "ImageMask", 0) != 0;
        if (stencil)
            bpc = 1;

        int nc = 1;
        if (const std::string *csn = dictNameText(&dict, "CS")) {
            if (*csn == "RGB") {
                full.set("ColorSpace", makeName("DeviceRGB"));
                nc = 3;
            } else if (*csn == "CMYK") {
                full.set("ColorSpace", makeName("DeviceCMYK"));
                nc = 4;
            } else if (*csn == "G") {
                full.set("ColorSpace", makeName("DeviceGray"));
            } else if (*csn == "I") {
                full.set("ColorSpace", makeName("Indexed"));
            } else if (const PdfVar *cv = resEntry("ColorSpace", csn->c_str())) {
                full.set("ColorSpace", *cv);
                nc = ColorSpace::resolve(ctx, *cv)->components();
            } else {
                full.set("ColorSpace", makeName("DeviceGray"));
            }
        }

        size_t rawLen = end - pos;
        const std::string flt = dictNameText(&dict, "F") ? *dictNameText(&dict, "F") : std::string();
        if (flt.empty() && w > 0 && h > 0)
            rawLen = (static_cast<size_t>(w) * h * (stencil ? 1 : nc) * bpc + 7) / 8;

        if (w > 0 && h > 0 && rawLen > 0)
            appendImage(&full, src.ptrAt(pos), rawLen);

        r.setPos(end + 2); // 越过数据与 EI
    }

    // 解释 Form XObject 流的内容，得到独立的绘制列表（不写入当前列表）。
    // 列表中命令的 ctm 为页面用户空间：baseCtm × Form /Matrix。
    // inheritGs：true = 以当前图形状态起步（普通 Do 的语义）；
    //            false = 以默认图形状态起步（软蒙版透明度组的语义）。
    // implicitResources：表单自己没有声明 /Resources 时沿用的资源
    //   （普通 Do：当前资源；注释外观流：所在页的资源；软蒙版组：空）
    // 把表单的 /BBox（经 ctm：baseCtm × 表单 /Matrix）作为剪裁压入 target。
    // 返回是否压入；调用方负责在表单结束时弹回
    bool pushFormClip(const PdfDict *d, DrawList *target, const Map2D &ctm)
    {
        const PdfVar *bv = dictGet(d, "BBox");
        if (!bv)
            return false;
        PdfVar br = ctx->resolve(*bv);
        const PdfArray *ba = varAsArray(br);
        if (!ba || ba->items.size() != 4)
            return false;
        const float x1 = static_cast<float>(varNumber(ba->items[0], 0));
        const float y1 = static_cast<float>(varNumber(ba->items[1], 0));
        const float x2 = static_cast<float>(varNumber(ba->items[2], 0));
        const float y2 = static_cast<float>(varNumber(ba->items[3], 0));
        if (!std::isfinite(x1) || !std::isfinite(y1) || !std::isfinite(x2) || !std::isfinite(y2))
            return false;
        ClipPushCmd c;
        c.ctm = ctm;
        c.evenOdd = false;
        PathContour k;
        k.push_back(Vec2(x1, y1));
        k.push_back(Vec2(x2, y1));
        k.push_back(Vec2(x2, y2));
        k.push_back(Vec2(x1, y2));
        c.path.push_back(std::move(k));
        target->append(std::move(c));
        return true;
    }

    std::shared_ptr<DrawList> interpretForm(const StreamPayload &sp, const Map2D &baseCtm,
                                            bool inheritGs, const PdfVar &implicitResources)
    {
        if (depth >= 16)
            return nullptr;
        const PdfDict *d = &sp.dict;
        PdfVar formRes = dictGet(d, "Resources") ? *dictGet(d, "Resources") : implicitResources;

        std::vector<uint8_t> data;
        decodeStreamBytes(ctx, sp, data);
        std::vector<std::string> content;
        content.emplace_back(reinterpret_cast<const char *>(data.data()), data.size());

        auto out = std::make_shared<DrawList>();
        // 其余成员取默认值（空栈、空路径）；按需继承调用方的图形状态。
        // 剪裁 / 软蒙版的嵌套计数不继承：子环境独立配对
        Runner sub{ctx, out.get(), formRes, depth + 1};
        sub.baseCtm = baseCtm; // 图案空间挂在表单自己的坐标系上（内容起始时的 CTM），见下面 /Matrix 之后的说明
        sub.inPattern = inPattern;
        sub.uncolouredCell = uncolouredCell;
        sub.inGlyph = inGlyph;
        if (inheritGs)
            sub.gs = gs;
        sub.gsStack.clear();
        sub.gs.activeClips = 0;
        sub.gs.softMaskDepth = 0;
        sub.gs.ctm = baseCtm;
        if (const PdfVar *mv = dictGet(d, "Matrix")) {
            if (const PdfArray *ma = varAsArray(ctx->resolve(*mv))) {
                if (ma->items.size() == 6) {
                    Map2D m(static_cast<float>(varNumber(ma->items[0], 1)),
                            static_cast<float>(varNumber(ma->items[1], 0)),
                            static_cast<float>(varNumber(ma->items[2], 0)),
                            static_cast<float>(varNumber(ma->items[3], 1)),
                            static_cast<float>(varNumber(ma->items[4], 0)),
                            static_cast<float>(varNumber(ma->items[5], 0)));
                    sub.gs.ctm = sub.gs.ctm * m;
                    sub.baseCtm = sub.gs.ctm;
                }
            }
        }
        // 表单内容裁剪到它的 /BBox（PDF 规范； Acrobat / pdfium / poppler 均如此）
        if (pushFormClip(d, out.get(), sub.gs.ctm))
            sub.gs.activeClips++;
        sub.run(content);
        // 组内未闭合的剪裁与软蒙版随组结束而闭合（独立环境）
        while (sub.gs.activeClips > 0) {
            out->append(ClipPopCmd{});
            sub.gs.activeClips--;
        }
        while (sub.gs.softMaskDepth > 0) {
            out->append(SoftMaskPopCmd{});
            sub.gs.softMaskDepth--;
        }
        return out;
    }

    // ---- XObject ----
    void doXObject(const std::string &name)
    {
        const PdfVar *xv = resEntry("XObject", name.c_str());
        if (!xv)
            return;
        PdfVar v = ctx->resolve(*xv);
        // XObject（Image/Form）是流对象：字典在 StreamPayload 内
        auto *spHolder = std::get_if<std::shared_ptr<StreamPayload>>(&v);
        if (!spHolder)
            return;
        StreamPayload *sp = spHolder->get();
        if (!sp)
            return;
        const PdfDict *d = &sp->dict;
        const std::string *sub = dictNameText(d, "Subtype");
        if (!sub)
            return;
        if (*sub == "Image") {
            size_t rawLen = 0;
            const uint8_t *raw = ctx->streamBytes(*sp, &rawLen);
            appendImage(d, raw, rawLen);
        } else if (*sub == "Form" && depth < 16) {
            // 透明度组：独立环境渲染，调用时刻的常量不透明度/混合模式作用于组整体。
            // （组内的 gs 会重置自己的状态，不应影响组外设置的合成参数）
            PdfVar groupDict = dictGet(d, "Group") ? ctx->resolve(*dictGet(d, "Group")) : PdfVar();
            const PdfDict *gd = varAsDict(groupDict);
            const std::string *groupType = gd ? dictNameText(gd, "S") : nullptr;
            if (groupType && *groupType == "Transparency") {
                GroupCmd cmd;
                cmd.alpha = gs.fillAlpha;
                cmd.blend = gs.blend;
                cmd.isolated = dictInteger(gd, "I", 0) != 0;
                cmd.knockout = dictInteger(gd, "K", 0) != 0;
                // 表单没有 /Resources 时继承调用方的（Distiller 一类工具这么写）
                cmd.group = interpretForm(*sp, gs.ctm, false, resources);
                list->append(std::move(cmd));
                return;
            }
            // 普通 Form：内容直接并入当前列表（继承图形状态），矩阵复合到 CTM
            PdfVar formRes = dictGet(d, "Resources") ? *dictGet(d, "Resources") : resources;
            std::vector<uint8_t> data;
            decodeStreamBytes(ctx, *sp, data);
            std::vector<std::string> formContent;
            formContent.emplace_back(reinterpret_cast<const char *>(data.data()), data.size());

            Runner sub2{ctx, list, formRes, depth + 1};
            sub2.baseCtm = gs.ctm; // 图案空间挂在表单自己的坐标系上：不随表单内容里的 cm 变，
                                   // 但随表单被放置到页面上的位置变（pdfium、poppler、pdf.js 均如此）
            sub2.inPattern = inPattern;
            sub2.uncolouredCell = uncolouredCell;
            sub2.inGlyph = inGlyph;
            sub2.gsStack.clear();
            sub2.gs = gs;
            if (const PdfVar *mv = dictGet(d, "Matrix")) {
                if (const PdfArray *ma = varAsArray(ctx->resolve(*mv))) {
                    if (ma->items.size() == 6) {
                        Map2D m(static_cast<float>(varNumber(ma->items[0], 1)),
                                static_cast<float>(varNumber(ma->items[1], 0)),
                                static_cast<float>(varNumber(ma->items[2], 0)),
                                static_cast<float>(varNumber(ma->items[3], 1)),
                                static_cast<float>(varNumber(ma->items[4], 0)),
                                static_cast<float>(varNumber(ma->items[5], 0)));
                        sub2.gs.ctm = gs.ctm * m;
                        sub2.baseCtm = sub2.gs.ctm;
                    }
                }
            }
            int clipsBefore = gs.activeClips;
            if (pushFormClip(d, list, sub2.gs.ctm))
                sub2.gs.activeClips++;
            sub2.run(formContent);
            // Form 内未闭合的剪裁随 Form 结束而失效（图形状态隔离语义）
            while (sub2.gs.activeClips > clipsBefore) {
                list->append(ClipPopCmd{});
                sub2.gs.activeClips--;
            }
        }
    }

    // ---- 主循环 ----
    void run(const std::vector<std::string> &contents)
    {
        for (const std::string &text : contents)
            runOne(text);
        flushTextClip(); // 缺 ET 的文字对象：内容结束时剪裁照常生效
    }

    void runOne(const std::string &text)
    {
        ByteSource src = ByteSource::wrap(reinterpret_cast<const uint8_t *>(text.data()),
                                          text.size());
        LexReader r(src);
        r.setOperatorFusion(true);

        std::vector<LexToken> ops; // 操作数栈（关键词前清空）
        ops.reserve(8);
        Vec2 cur = {0, 0};

        while (true) {
            LexToken t = r.next();
            if (t.kind == LexToken::Kind::End)
                break;
            if (t.kind != LexToken::Kind::Keyword) {
                ops.push_back(t);
                // 上限只用来兜住没有操作符的垃圾内容：TJ 数组的每个字符串、每个位移
                // 都是操作数，一段带字距调整的文字动辄几百个
                if (ops.size() > 1000000)
                    ops.clear();
                continue;
            }
            const std::string &op = t.s;
            auto popNum = [&](double def = 0) -> double {
                if (ops.empty())
                    return def;
                LexToken v = ops.back();
                ops.pop_back();
                return v.kind == LexToken::Kind::Integer ? static_cast<double>(v.i) : v.d;
            };
            auto popStr = [&]() -> std::string {
                if (ops.empty())
                    return std::string();
                LexToken v = ops.back();
                ops.pop_back();
                return v.s;
            };
            auto popName = [&]() -> std::string {
                std::string s = popStr();
                return s;
            };
            auto numAt = [&](size_t backIdx) -> double { // 从栈顶往回
                if (ops.size() <= backIdx)
                    return 0;
                const LexToken &v = ops[ops.size() - 1 - backIdx];
                return v.kind == LexToken::Kind::Integer ? static_cast<double>(v.i) : v.d;
            };

            if (op == "q") {
                gsStack.push_back(gs);
            } else if (op == "Q") {
                if (!gsStack.empty()) {
                    // 闭合本层 q 期间新开的剪裁（剪裁持续到 Q 的语义）
                    int target = gsStack.back().activeClips;
                    while (gs.activeClips > target) {
                        list->append(ClipPopCmd{});
                        gs.activeClips--;
                    }
                    // 本层 q 期间压入的软蒙版随之弹出（恢复后其下的蒙版重新生效）
                    int masksTarget = gsStack.back().softMaskDepth;
                    while (gs.softMaskDepth > masksTarget) {
                        list->append(SoftMaskPopCmd{});
                        gs.softMaskDepth--;
                    }
                    gs = gsStack.back();
                    gsStack.pop_back();
                }
            } else if (op == "cm") {
                if (ops.size() >= 6) {
                    // 操作数自栈底到栈顶依次为 a b c d e f
                    double a = numAt(5), b = numAt(4), c = numAt(3);
                    double d = numAt(2), e = numAt(1), f = numAt(0);
                    ops.clear();
                    Map2D m(static_cast<float>(a), static_cast<float>(b), static_cast<float>(c),
                            static_cast<float>(d), static_cast<float>(e), static_cast<float>(f));
                    // cm：新矩阵作用在先，再经原 CTM
                    gs.ctm = gs.ctm * m;
                }
            }
            // ---- 路径 ----
            else if (op == "m") {
                double y = popNum(), x = popNum();
                cur = Vec2(static_cast<float>(x), static_cast<float>(y));
                openContour(false).push_back(cur);
            } else if (op == "l") {
                double y = popNum(), x = popNum();
                cur = Vec2(static_cast<float>(x), static_cast<float>(y));
                if (curPath.empty())
                    openContour(false);
                curPath.back().push_back(cur);
            } else if (op == "c" || op == "v" || op == "y") {
                // 弹出顺序与压栈相反：栈顶是 y3
                double y3 = popNum(), x3 = popNum();
                double y2 = popNum(), x2 = popNum();
                double y1 = cur.y, x1 = cur.x;
                if (op == "c") {
                    y1 = popNum();
                    x1 = popNum();
                } else if (op == "y") {
                    // y：第二控制点 = 终点；x1 y1 仍需弹出（压栈在 x3 之前）
                    y2 = y3;
                    x2 = x3;
                    y1 = popNum();
                    x1 = popNum();
                } // v：第一控制点 = 当前点，无需再弹
                if (curPath.empty())
                    openContour(false);
                Vec2 p0 = cur;
                Vec2 c1(static_cast<float>(x1), static_cast<float>(y1));
                Vec2 c2(static_cast<float>(x2), static_cast<float>(y2));
                Vec2 p3(static_cast<float>(x3), static_cast<float>(y3));
                if (op == "v")
                    c1 = p0;
                if (op == "y")
                    c2 = p3;
                // 三次贝塞尔展平：按控制点偏离弦的距离自适应分段——n 段弦线近似的
                // 误差约为 (3/4)d/n²（d 为控制点到弦的最大距离），取 n 使误差在
                // 用户空间不超过 0.02pt，高倍缩放下大弧线也不显多边形化
                Vec2 chord = p3 - p0;
                float chordLen = std::sqrt(chord.x * chord.x + chord.y * chord.y);
                auto distToChord = [&](Vec2 q) -> float {
                    if (chordLen < 1e-9f)
                        return std::sqrt((q.x - p0.x) * (q.x - p0.x)
                                         + (q.y - p0.y) * (q.y - p0.y));
                    return std::fabs((q.x - p0.x) * chord.y - (q.y - p0.y) * chord.x) / chordLen;
                };
                float dev = std::max(distToChord(c1), distToChord(c2));
                int steps = static_cast<int>(std::ceil(std::sqrt(0.75f * dev / 0.02f)));
                steps = std::clamp(steps, 8, 128);
                for (int i = 1; i <= steps; ++i) {
                    float tt = static_cast<float>(i) / static_cast<float>(steps);
                    float mt = 1 - tt;
                    float a0 = mt * mt * mt, b0 = 3 * mt * mt * tt, c0 = 3 * mt * tt * tt,
                          d0 = tt * tt * tt;
                    curPath.back().push_back(Vec2(a0 * p0.x + b0 * c1.x + c0 * c2.x + d0 * p3.x,
                                                  a0 * p0.y + b0 * c1.y + c0 * c2.y + d0 * p3.y));
                }
                cur = p3;
            } else if (op == "h") {
                if (!curPath.empty() && curPath.back().size() > 1) {
                    curPath.back().push_back(curPath.back().front());
                    if (curClosed.size() < curPath.size())
                        curClosed.resize(curPath.size(), 0);
                    curClosed.back() = 1;
                }
            } else if (op == "re") {
                double hgt = popNum(), wid = popNum(), y0 = popNum(), x0 = popNum();
                PathContour &rect = openContour(true);
                Vec2 a(static_cast<float>(x0), static_cast<float>(y0));
                Vec2 b(static_cast<float>(x0 + wid), static_cast<float>(y0));
                Vec2 c(static_cast<float>(x0 + wid), static_cast<float>(y0 + hgt));
                Vec2 d(static_cast<float>(x0), static_cast<float>(y0 + hgt));
                for (Vec2 p : {a, b, c, d, a})
                    rect.push_back(p);
                cur = a;
            } else if (op == "W" || op == "W*") {
                gs.clipPath = curPath;
                gs.clipEvenOdd = (op == "W*");
                gs.hasClip = !curPath.empty();
            } else if (op == "n") {
                flushPath("n");
                applyClipIfNeeded();
            } else if (op == "S" || op == "s" || op == "f" || op == "F" || op == "f*"
                       || op == "B" || op == "B*" || op == "b" || op == "b*") {
                // F 等价于 f（evenodd 标志与操作符尾部的 * 对应，见 flushPath）
                std::string norm = op;
                if (norm == "F")
                    norm = "f";
                flushPath(norm.c_str());
                applyClipIfNeeded();
            }
            // ---- 颜色 ----
            else if (op == "g" || op == "G" || op == "rg" || op == "RG" || op == "k" || op == "K") {
                // 设备颜色操作符：分量按操作数顺序（先出现的在最后弹出）
                if (uncolouredCell) {
                    ops.clear();
                    continue;
                }
                const bool fill = op == "g" || op == "rg" || op == "k";
                std::shared_ptr<ColorSpace> &space = fill ? gs.fillSpace : gs.strokeSpace;
                float *comps = fill ? gs.fillComps : gs.strokeComps;
                int &n = fill ? gs.fillN : gs.strokeN;
                PdfVar &pattern = fill ? gs.fillPattern : gs.strokePattern;
                if (op == "g" || op == "G") {
                    space = ColorSpace::deviceGray();
                    n = 1;
                } else if (op == "rg" || op == "RG") {
                    space = ColorSpace::deviceRgb();
                    n = 3;
                } else {
                    space = ColorSpace::deviceCmyk();
                    n = 4;
                }
                for (int i = n - 1; i >= 0; --i)
                    comps[i] = static_cast<float>(popNum());
                pattern = PdfVar();
            } else if (op == "cs" || op == "CS") {
                const bool fill = op == "cs";
                std::string nm = popName();
                const PdfVar *cv = resEntry("ColorSpace", nm.c_str());
                std::shared_ptr<ColorSpace> base;
                PdfVar bare = PdfVar(PdfName{nm});
                if (uncolouredCell) {
                    // 无色单元格里的 cs 只换分量个数，颜色仍取自外面的 scn
                } else if ((cv && patternColourSpace(*cv, &base)) || patternColourSpace(bare, &base)) {
                    // 图案色彩空间：颜色分量属于底色空间，图案本身由 scn / SCN 选
                    if (!base)
                        base = ColorSpace::deviceGray();
                    if (fill) {
                        gs.fillSpace = base;
                        gs.fillN = base->components();
                    } else {
                        gs.strokeSpace = base;
                        gs.strokeN = base->components();
                    }
                } else if (cv) {
                    auto sp = ColorSpace::resolve(ctx, *cv);
                    if (sp) {
                        if (fill) {
                            gs.fillSpace = sp;
                            gs.fillN = sp->components();
                            gs.fillPattern = PdfVar();
                        } else {
                            gs.strokeSpace = sp;
                            gs.strokeN = sp->components();
                            gs.strokePattern = PdfVar();
                        }
                    }
                } else {
                    // 直接写设备色彩空间名：/DeviceGray /DeviceRGB /DeviceCMYK（及简写 G RGB CMYK）
                    std::shared_ptr<ColorSpace> sp;
                    if (nm == "DeviceGray" || nm == "G")
                        sp = ColorSpace::deviceGray();
                    else if (nm == "DeviceRGB" || nm == "RGB")
                        sp = ColorSpace::deviceRgb();
                    else if (nm == "DeviceCMYK" || nm == "CMYK")
                        sp = ColorSpace::deviceCmyk();
                    if (sp) {
                        if (fill) {
                            gs.fillSpace = sp;
                            gs.fillN = sp->components();
                            gs.fillPattern = PdfVar();
                        } else {
                            gs.strokeSpace = sp;
                            gs.strokeN = sp->components();
                            gs.strokePattern = PdfVar();
                        }
                    }
                }
            } else if (op == "sc" || op == "scn" || op == "SC" || op == "SCN") {
                // 操作数：若干分量，选图案时最后再跟一个名字（/P0）。
                // 无色平铺图案两种都有：分量是单元格的颜色
                if (uncolouredCell) {
                    ops.clear();
                    continue;
                }
                const bool fill = op == "sc" || op == "scn";
                float *comps = fill ? gs.fillComps : gs.strokeComps;
                int &n = fill ? gs.fillN : gs.strokeN;
                PdfVar &pattern = fill ? gs.fillPattern : gs.strokePattern;
                std::string patternName;
                std::vector<float> given;
                for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
                    if (it->kind == LexToken::Kind::Name) {
                        patternName = it->s;
                        given.clear(); // 名字之后的分量不属于这次操作
                    } else if ((it->kind == LexToken::Kind::Integer || it->kind == LexToken::Kind::Real)
                               && given.size() < 4) {
                        given.push_back(it->kind == LexToken::Kind::Integer ? static_cast<float>(it->i)
                                                                            : static_cast<float>(it->d));
                    }
                }
                if (patternName.empty()) {
                    pattern = PdfVar();
                } else if (const PdfVar *pv = resEntry("Pattern", patternName.c_str())) {
                    pattern = ctx->resolve(*pv);
                } else {
                    pattern = PdfVar(); // 找不到图案：黑色
                    n = 1;
                    comps[0] = 0.f;
                    ops.clear();
                    continue;
                }
                n = static_cast<int>(given.size());
                for (size_t i = 0; i < given.size(); ++i)
                    comps[i] = given[given.size() - 1 - i];
            }
            // ---- 图形状态扩展 ----
            else if (op == "gs") {
                std::string nm = popName();
                if (const PdfVar *gv = resEntry("ExtGState", nm.c_str())) {
                    PdfVar g = ctx->resolve(*gv);
                    if (const PdfDict *gd = varAsDict(g)) {
                        gs.fillAlpha = static_cast<float>(dictNumber(gd, "ca", gs.fillAlpha));
                        gs.strokeAlpha = static_cast<float>(dictNumber(gd, "CA", gs.strokeAlpha));
                        if (const PdfVar *lwv = dictGet(gd, "LW")) {
                            double lw = varNumber(*lwv, -1.0);
                            if (lw >= 0.0)
                                gs.lineWidth = static_cast<float>(lw);
                        }
                        // 线帽 / 线连接：越界值忽略（状态保持不变）
                        if (const PdfVar *lcv = dictGet(gd, "LC")) {
                            int64_t v = varInteger(*lcv, -1);
                            if (v >= 0 && v <= 2)
                                gs.lineCap = static_cast<int>(v);
                        }
                        if (const PdfVar *ljv = dictGet(gd, "LJ")) {
                            int64_t v = varInteger(*ljv, -1);
                            if (v >= 0 && v <= 2)
                                gs.lineJoin = static_cast<int>(v);
                        }
                        if (const PdfVar *mlv = dictGet(gd, "ML")) {
                            double ml = varNumber(*mlv, -1.0);
                            if (ml >= 1.0)
                                gs.miterLimit = static_cast<float>(ml);
                        }
                        // /D [ [图案…] 相位 ]：给出即替换当前虚线设置
                        if (const PdfVar *dv = dictGet(gd, "D")) {
                            PdfVar darr = ctx->resolve(*dv);
                            const PdfArray *da = varAsArray(darr);
                            if (da && !da->items.empty()) {
                                std::vector<float> pattern;
                                PdfVar arr = ctx->resolve(da->items[0]);
                                if (const PdfArray *pa = varAsArray(arr)) {
                                    for (const PdfVar &e : pa->items)
                                        pattern.push_back(static_cast<float>(varNumber(e, -1.0)));
                                }
                                double phase = da->items.size() > 1 ? varNumber(da->items[1], 0.0)
                                                                     : 0.0;
                                setDash(pattern, phase);
                            }
                        }
                        // /BM 可为名称或名称数组（数组时取首个可识别项）
                        if (const PdfVar *bmv = dictGet(gd, "BM")) {
                            PdfVar bm = ctx->resolve(*bmv);
                            if (auto bn = varAsName(bm)) {
                                gs.blend = blendModeFromName(bn->text);
                            } else if (auto barr = varAsArray(bm)) {
                                // 数组：按规范取首个可识别项（全部模式均受支持）
                                if (!barr->items.empty()) {
                                    if (auto bn = varAsName(barr->items[0]))
                                        gs.blend = blendModeFromName(bn->text);
                                }
                            }
                        }
                        // /SMask：/None 或 { /S /Luminosity|/Alpha  /G 组  /BC 背景色  /TR }
                        // 设置即压入新蒙版（覆盖当前），直至被再次设置或由 Q 恢复
                        if (const PdfVar *smv = dictGet(gd, "SMask")) {
                            PdfVar sm = ctx->resolve(*smv);
                            SoftMaskPushCmd cmd;
                            if (const PdfDict *sd = varAsDict(sm)) {
                                const std::string *kind = dictNameText(sd, "S");
                                cmd.luminosity = !kind || *kind == "Luminosity";
                                if (const PdfVar *gv = dictGet(sd, "G")) {
                                    PdfVar group = ctx->resolve(*gv);
                                    if (StreamPayload *gsp = varAsStream(group))
                                        cmd.group = interpretForm(*gsp, gs.ctm, false, resources);
                                }
                            }
                            list->append(std::move(cmd));
                            gs.softMaskDepth++;
                        }
                    }
                }
            } else if (op == "w") {
                // 负线宽非法，忽略（0 = 设备分辨率下最细的线）
                double v = popNum();
                if (v >= 0.0)
                    gs.lineWidth = static_cast<float>(v);
            } else if (op == "J") {
                // 线帽样式只接受 0..2，越界值忽略（状态保持不变）
                double v = popNum();
                if (v >= 0.0 && v <= 2.0)
                    gs.lineCap = static_cast<int>(v);
            } else if (op == "j") {
                double v = popNum();
                if (v >= 0.0 && v <= 2.0)
                    gs.lineJoin = static_cast<int>(v);
            } else if (op == "M") {
                // 斜接限制：小于 1 的值忽略
                double v = popNum();
                if (v >= 1.0)
                    gs.miterLimit = static_cast<float>(v);
            } else if (op == "d") {
                // [图案…] 相位：图案取自操作数栈中的数组，相位为其后的数值
                std::vector<float> pattern;
                bool inArray = false;
                double phase = 0.0;
                for (const LexToken &t : ops) {
                    if (t.kind == LexToken::Kind::ArrayOpen) {
                        inArray = true;
                    } else if (t.kind == LexToken::Kind::ArrayClose) {
                        inArray = false;
                    } else if (t.kind == LexToken::Kind::Integer
                               || t.kind == LexToken::Kind::Real) {
                        double v = t.kind == LexToken::Kind::Integer ? static_cast<double>(t.i)
                                                                     : t.d;
                        if (inArray)
                            pattern.push_back(static_cast<float>(v));
                        else
                            phase = v;
                    }
                }
                setDash(pattern, phase);
                ops.clear();
            }
            // ---- 文本 ----
            else if (op == "BT") {
                gs.textLine = Map2D::identity();
                gs.textMat = Map2D::identity();
                textClipPath.clear(); // 上一个文字对象缺 ET：它的剪裁不再补发
            } else if (op == "ET") {
                flushTextClip();
            } else if (op == "Tr") {
                // 渲染模式 0–7；越界值忽略（状态保持不变）
                const double v = popNum();
                if (v >= 0.0 && v <= 7.0)
                    gs.textRender = static_cast<int>(v);
            } else if (op == "Tf") {
                double size = popNum();
                std::string nm = popName();
                std::shared_ptr<FontFace> f;
                if (const PdfVar *fv = resEntry("Font", nm.c_str())) {
                    PdfVar fd = ctx->resolve(*fv);
                    if (const PdfDict *fdd = varAsDict(fd))
                        f = FontFace::fromFontDict(ctx, fdd, &fd);
                }
                gs.font = f;
                gs.fontSize = static_cast<float>(size);
            } else if (op == "Tc") {
                gs.charSpacing = static_cast<float>(popNum());
            } else if (op == "Tw") {
                gs.wordSpacing = static_cast<float>(popNum());
            } else if (op == "Tz") {
                gs.horScale = static_cast<float>(popNum());
            } else if (op == "TL") {
                gs.leading = static_cast<float>(popNum());
            } else if (op == "Ts") {
                gs.rise = static_cast<float>(popNum());
            } else if (op == "Td" || op == "TD") {
                double ty = popNum(), tx = popNum();
                if (op == "TD")
                    gs.leading = static_cast<float>(-ty);
                // Tlm' = Tlm × T(列向量)：行内偏移作用在先
                gs.textLine = gs.textLine
                              * Map2D::translating(static_cast<float>(tx), static_cast<float>(ty));
                gs.textMat = gs.textLine;
            } else if (op == "Tm") {
                if (ops.size() >= 6) {
                    // 操作数自栈底到栈顶依次为 a b c d e f
                    double a = numAt(5), b = numAt(4), c = numAt(3);
                    double d = numAt(2), e = numAt(1), f = numAt(0);
                    ops.clear();
                    gs.textMat = Map2D(static_cast<float>(a), static_cast<float>(b),
                                       static_cast<float>(c), static_cast<float>(d),
                                       static_cast<float>(e), static_cast<float>(f));
                    gs.textLine = gs.textMat;
                }
            } else if (op == "T*") {
                nextLine();
            } else if (op == "Tj" || op == "'" || op == "\"") {
                if (op != "Tj")
                    nextLine();
                std::string s = popStr();
                if (op == "\"") {
                    // 操作数序：aw ac string（栈顶为 string）
                    gs.charSpacing = static_cast<float>(popNum());
                    gs.wordSpacing = static_cast<float>(popNum());
                }
                std::vector<uint32_t> codes;
                decodeString(s, codes);
                emitText(codes, {}, {});
            } else if (op == "TJ") {
                // 数组元素按序处理：字符串里的码位依次排开，数字为位移（千分之一字号，
                // 正值向左）。整个数组是一条命令；相邻两段字符串之间有一个定位项，
                // 其值为它们之间数字之和（没有数字时为 0）；开头（第一段之前）的数字
                // 只移动文本位置，不构成定位项
                std::vector<uint32_t> codes;
                std::vector<float> shifts;
                std::vector<uint8_t> starts;
                float pending = 0.f;
                bool haveSegment = false;
                for (auto &tk : ops) {
                    if (tk.kind == LexToken::Kind::Str) {
                        std::vector<uint32_t> part;
                        decodeString(tk.s, part);
                        if (part.empty())
                            continue; // 空字符串不占一段
                        for (uint32_t code : part) {
                            codes.push_back(code);
                            shifts.push_back(pending);
                            starts.push_back(haveSegment ? 1 : 0);
                            pending = 0.f;
                        }
                        haveSegment = true;
                    } else if (tk.kind == LexToken::Kind::Integer
                               || tk.kind == LexToken::Kind::Real) {
                        const double dx = tk.kind == LexToken::Kind::Integer
                                              ? static_cast<double>(tk.i)
                                              : tk.d;
                        pending += static_cast<float>(-dx) / 1000.f;
                    }
                }
                emitText(codes, shifts, starts);
                // 末尾（最后一段之后）的数字：只移动此后的文本位置，本数组里的字形不受它影响
                if (!codes.empty() && pending != 0.f)
                    gs.textMat = gs.textMat
                                 * Map2D::translating(pending * gs.fontSize
                                                              * (gs.horScale / 100.f),
                                                      0);
                ops.clear();
            }
            // ---- 图像/XObject/Shading ----
            else if (op == "Do") {
                std::string nm = popName();
                doXObject(nm);
            } else if (op == "BI") {
                inlineImage(r);
            } else if (op == "sh") {
                std::string nm = popName();
                doShading(nm);
            }
            // ---- 忽略 ----
            else {
                // ri i d0 d1 MP DP BMC BDC EMC ...
            }

            if (op != "TJ")
                ops.clear();
        }
    }

    void applyClipIfNeeded()
    {
        if (gs.hasClip && !gs.clipPath.empty()) {
            ClipPushCmd c;
            c.ctm = gs.ctm;
            c.path = gs.clipPath;
            c.evenOdd = gs.clipEvenOdd;
            list->append(std::move(c));
            gs.activeClips++; // 持续生效，直到对应 q 层的 Q
            gs.hasClip = false;
            gs.clipPath.clear();
        }
    }

    // 网格渐变位流的读取：大端、高位在前；越过数据末尾返回 0 并记下 over
    struct MeshReader {
        const uint8_t *d;
        size_t n;
        size_t bit = 0;
        bool over = false;

        uint32_t read(int width)
        {
            uint32_t v = 0;
            for (int k = 0; k < width; ++k) {
                const size_t p = bit + static_cast<size_t>(k);
                if (p >= n * 8) {
                    over = true;
                    return 0;
                }
                v = (v << 1) | ((d[p >> 3] >> (7 - (p & 7))) & 1);
            }
            bit += static_cast<size_t>(width);
            return v;
        }
        void align() { bit = (bit + 7) & ~size_t(7); }
        bool hasData() const { return bit < n * 8; }
    };

    // 网格渐变（ShadingType 4 自由网格、5 格点网格、6 Coons 曲面片、7 张量积曲面片）→ 三角形表
    std::shared_ptr<ShadeMesh> buildMesh(const PdfVar &shading, int type,
                                         const std::shared_ptr<ColorSpace> &space,
                                         const std::shared_ptr<PdfFunction> &func)
    {
        constexpr size_t kMaxTris = 1u << 20; // 三角形数上限：再大的网格按截断处理
        auto holder = std::get_if<std::shared_ptr<StreamPayload>>(&shading);
        if (!holder || !*holder || !space)
            return nullptr;
        std::vector<uint8_t> data;
        if (!decodeStreamBytes(ctx, **holder, data) || data.empty())
            return nullptr;
        const PdfDict *d = &(*holder)->dict;
        const int bpc = static_cast<int>(dictInteger(d, "BitsPerCoordinate", 32));
        const int bcm = static_cast<int>(dictInteger(d, "BitsPerComponent", 8));
        const int bfl = static_cast<int>(dictInteger(d, "BitsPerFlag", 8));
        if (bpc < 1 || bpc > 32 || bcm < 1 || bcm > 32 || bfl < 1 || bfl > 8)
            return nullptr;
        const int nComps = space->components();
        // 带函数时每个顶点只给一个数据值，由函数算出颜色（可再带一个不透明度）
        const bool withAlpha = func && func->outputCount() >= nComps + 1;
        const int dataComps = func ? 1 : nComps;
        if (func && func->inputCount() != 1)
            return nullptr;

        // Decode：[xmin xmax ymin ymax c1min c1max …]，缺省都是 0…1
        float dec[72];
        const int decN = 4 + 2 * dataComps;
        for (int i = 0; i < decN && i < 72; ++i)
            dec[i] = (i & 1) ? 1.f : 0.f;
        if (const PdfVar *dv = dictGet(d, "Decode")) {
            if (const PdfArray *da = varAsArray(ctx->resolve(*dv))) {
                for (int i = 0; i < decN && i < static_cast<int>(da->items.size()); ++i)
                    dec[i] = static_cast<float>(varNumber(da->items[static_cast<size_t>(i)], 0.f));
            }
        }
        // 满量程：bpc 位无符号整数的最大值（32 位时超出整型范围，按双精度算）
        const double coordMax = std::ldexp(1.0, bpc) - 1.0;
        const double compMax = std::ldexp(1.0, bcm) - 1.0;
        MeshReader rd{data.data(), data.size()};

        struct V {
            Vec2 p;
            Rgb8 c;
            float a = 1.f;
        };
        auto readValue = [&](int k) -> float {
            return static_cast<float>(dec[4 + 2 * k] + (dec[5 + 2 * k] - dec[4 + 2 * k])
                                                       * static_cast<double>(rd.read(bcm)) / compMax);
        };
        auto readPoint = [&]() -> Vec2 {
            const double rx = rd.read(bpc), ry = rd.read(bpc);
            return Vec2(static_cast<float>(dec[0] + (dec[1] - dec[0]) * rx / coordMax),
                        static_cast<float>(dec[2] + (dec[3] - dec[2]) * ry / coordMax));
        };
        // 顶点的颜色：要么一个数据值交给函数，要么直接是色彩空间的分量
        auto readColour = [&](V *v) -> bool {
            float comps[36] = {0.f};
            for (int k = 0; k < dataComps && k < 36; ++k)
                comps[k] = readValue(k);
            if (rd.over)
                return false;
            if (func) {
                float in[1] = {std::clamp(comps[0], 0.f, 1.f)};
                float out[36] = {0.f};
                func->evaluate(in, out);
                v->c = space->toRgb(out);
                v->a = withAlpha ? std::clamp(out[nComps], 0.f, 1.f) : 1.f;
            } else {
                v->c = space->toRgb(comps);
            }
            return true;
        };
        auto readVertex = [&](V *v) -> bool {
            v->p = readPoint();
            return readColour(v);
        };

        auto mesh = std::make_shared<ShadeMesh>();
        auto addTri = [&](const V &a, const V &b, const V &c) {
            if (mesh->tris.size() >= kMaxTris)
                return;
            // 退化三角形（面积为 0）没有可着色的内部，丢掉
            const float area = (b.p.x - a.p.x) * (c.p.y - a.p.y) - (c.p.x - a.p.x) * (b.p.y - a.p.y);
            if (!std::isfinite(area) || std::fabs(area) < 1e-12f)
                return;
            ShadeMesh::Tri t;
            t.p[0] = a.p, t.p[1] = b.p, t.p[2] = c.p;
            t.c[0] = a.c, t.c[1] = b.c, t.c[2] = c.c;
            t.a[0] = a.a, t.a[1] = b.a, t.a[2] = c.a;
            mesh->tris.push_back(t);
        };

        if (type == 4) {
            // 每个顶点以旗标开头，从一个字节边界起算。拼完一个三角形后，下一个顶点的旗标决定怎么拼：
            // 0 另起一个三角形；1 接着前两个顶点；2 隔一个顶点（与往前数第三个、以及上一个顶点）
            std::vector<V> vs;
            int verticesLeft = 0;
            while (rd.hasData() && !rd.over && mesh->tris.size() < kMaxTris) {
                // 每个顶点都以旗标开头；只有拼完一个三角形之后的那个顶点才去看它
                const uint32_t f = rd.read(bfl);
                if (verticesLeft == 0) {
                    if (f > 2)
                        break;
                    if (f == 1 && vs.size() >= 2) {
                        vs.push_back(vs[vs.size() - 2]);
                        vs.push_back(vs[vs.size() - 2]);
                    } else if (f == 2 && vs.size() >= 3) {
                        vs.push_back(vs[vs.size() - 3]);
                        vs.push_back(vs[vs.size() - 2]);
                    } else if (f != 0) {
                        break; // 前面还没有足够的顶点
                    }
                    verticesLeft = f == 0 ? 3 : 1;
                }
                V v;
                if (!readVertex(&v))
                    break;
                vs.push_back(v);
                --verticesLeft;
                rd.align();
            }
            for (size_t i = 0; i + 2 < vs.size() && mesh->tris.size() < kMaxTris; i += 3)
                addTri(vs[i], vs[i + 1], vs[i + 2]);
            return mesh->tris.empty() ? nullptr : mesh;
        }

        if (type == 5) {
            // 格点：每行 perRow 个顶点，依次排列；相邻四个点拼两个三角形
            int perRow = static_cast<int>(dictInteger(d, "VerticesPerRow", 0));
            if (perRow < 2) {
                // 规范没给行宽时，按 x 的取值范围推：相邻格点间距为 1
                const double span = dec[1] - dec[0];
                perRow = std::isfinite(span) && span >= 1 ? static_cast<int>(std::lround(span)) + 1 : 0;
            }
            if (perRow < 2 || perRow > 1000000)
                return nullptr;
            std::vector<V> vs;
            while (rd.hasData() && !rd.over && vs.size() < 4000000) {
                V v;
                if (!readVertex(&v))
                    break;
                vs.push_back(v);
            }
            for (size_t i = perRow; i < vs.size() && mesh->tris.size() < kMaxTris; ++i) {
                if (i % static_cast<size_t>(perRow) == 0)
                    continue; // 行首没有左邻
                const V &v00 = vs[i - static_cast<size_t>(perRow) - 1], &v10 = vs[i - static_cast<size_t>(perRow)];
                const V &v01 = vs[i - 1], &v11 = vs[i];
                addTri(v00, v10, v01);
                addTri(v10, v11, v01);
            }
            return mesh->tris.empty() ? nullptr : mesh;
        }

        // ---- 曲面片网格（6 Coons、7 张量积）----
        // 一个曲面片用绕边界一圈的 12 个控制点 B[0..11] 描述：先沿一条边 4 个（B0、B1、B2、B3），
        // 再沿下一条边 3 个，再 3 个，再 2 个回到起点；四个角依次是 B0、B3、B6、B9，颜色按这个
        // 次序给。放进 4×4 的控制网 G[列][行]：B0–B3 是底边（左到右），B3–B6 右边（下到上），
        // B6–B9 顶边（右到左），B9–B0 左边（上到下）
        static const int kOrder[12][2] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {3, 1}, {3, 2},
                                          {3, 3}, {2, 3}, {1, 3}, {0, 3}, {0, 2}, {0, 1}};
        // 张量积曲面片（类型 7）另外给出中间 4 个点，流里的次序
        static const int kInner[4][2] = {{2, 1}, {2, 2}, {1, 1}, {1, 2}};
        Vec2 B[12];
        Rgb8 K[4];               // 角 B0、B3、B6、B9 的颜色
        float A[4] = {1.f, 1.f, 1.f, 1.f};
        Vec2 prevB[12];          // 上一片：续片从它的一条边长出去
        Rgb8 prevK[4];
        float prevA[4];
        bool havePrev = false;
        Vec2 G[4][4];
        auto surface = [&](double u, double v, double *x, double *y) {
            const double bu[4] = {(1 - u) * (1 - u) * (1 - u), 3 * u * (1 - u) * (1 - u), 3 * u * u * (1 - u), u * u * u};
            const double bv[4] = {(1 - v) * (1 - v) * (1 - v), 3 * v * (1 - v) * (1 - v), 3 * v * v * (1 - v), v * v * v};
            double sx = 0, sy = 0;
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i) {
                    const double w = bu[i] * bv[j];
                    sx += w * G[i][j].x;
                    sy += w * G[i][j].y;
                }
            *x = sx;
            *y = sy;
        };
        auto addPatch = [&]() {
            // 控制网越大分得越细；颜色在四个角之间按参数双线性插值
            float x0 = G[0][0].x, x1 = x0, y0 = G[0][0].y, y1 = y0;
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i) {
                    x0 = std::min(x0, G[i][j].x), x1 = std::max(x1, G[i][j].x);
                    y0 = std::min(y0, G[i][j].y), y1 = std::max(y1, G[i][j].y);
                }
            const int n = std::clamp(static_cast<int>(std::max(x1 - x0, y1 - y0) / 6) + 2, 2, 32);
            std::vector<V> node(static_cast<size_t>(n + 1) * static_cast<size_t>(n + 1));
            // 参数 (u, v) 处的角颜色权：u 沿底边（B0 → B3），v 沿左边（B0 → B9）
            for (int j = 0; j <= n; ++j) {
                for (int i = 0; i <= n; ++i) {
                    const double u = static_cast<double>(i) / n, v = static_cast<double>(j) / n;
                    V &nv = node[static_cast<size_t>(j) * static_cast<size_t>(n + 1) + static_cast<size_t>(i)];
                    double px = 0, py = 0;
                    surface(u, v, &px, &py);
                    nv.p = Vec2(static_cast<float>(px), static_cast<float>(py));
                    const float w0 = static_cast<float>((1 - u) * (1 - v)), w1 = static_cast<float>(u * (1 - v));
                    const float w2 = static_cast<float>((1 - u) * v), w3 = static_cast<float>(u * v);
                    // 角与权重的对应：B0 → (0,0)，B3 → (3,0)，B6 → (3,3)，B9 → (0,3)
                    auto mix = [&](uint8_t Rgb8::*ch) {
                        return static_cast<uint8_t>(std::lround(K[0].*ch * w0 + K[1].*ch * w1
                                                               + K[3].*ch * w2 + K[2].*ch * w3));
                    };
                    nv.c = Rgb8{mix(&Rgb8::r), mix(&Rgb8::g), mix(&Rgb8::b)};
                    nv.a = A[0] * w0 + A[1] * w1 + A[3] * w2 + A[2] * w3;
                }
            }
            const size_t row = static_cast<size_t>(n + 1);
            for (int j = 0; j < n && mesh->tris.size() + 2 <= kMaxTris; ++j)
                for (int i = 0; i < n; ++i) {
                    const V &a = node[static_cast<size_t>(j) * row + static_cast<size_t>(i)];
                    const V &b = node[static_cast<size_t>(j) * row + static_cast<size_t>(i + 1)];
                    const V &c = node[static_cast<size_t>(j + 1) * row + static_cast<size_t>(i)];
                    const V &e = node[static_cast<size_t>(j + 1) * row + static_cast<size_t>(i + 1)];
                    addTri(a, b, c);
                    addTri(b, e, c);
                }
        };

        while (rd.hasData() && !rd.over && mesh->tris.size() < kMaxTris) {
            const uint32_t f = rd.read(bfl);
            if (f > 3)
                break; // 旗标只有 0–3
            V corner;
            if (f == 0) {
                // 新的一片：12 个边界点（张量积再加 4 个中间点）、4 个角颜色
                for (int k = 0; k < 12; ++k)
                    B[k] = readPoint();
                Vec2 inner[4];
                if (type == 7)
                    for (int k = 0; k < 4; ++k)
                        inner[k] = readPoint();
                for (int k = 0; k < 4; ++k) {
                    if (!readColour(&corner))
                        break;
                    K[k] = corner.c;
                    A[k] = corner.a;
                }
                if (type == 7)
                    for (int k = 0; k < 4; ++k)
                        G[kInner[k][0]][kInner[k][1]] = inner[k];
            } else {
                if (!havePrev)
                    break; // 续片之前得有一片
                // 续片：接在上一片的一条边上长出去——1 接远端那条边（B3–B6），2 接右边的
                // 下一条（B6–B9），3 接回到起点的最后一条（B9–B0）。新片的 B0–B3 依次就是
                // 这条边的 4 个点（方向不变），两端的角颜色随点带过来；其余 8 个边界点
                // （张量积再加 4 个中间点）和 2 个新角（B6、B9）的颜色照常从流里读
                const int e = 3 * static_cast<int>(f); // 这条边的起点在 B 里的下标（9 的下一条首尾相接）
                for (int k = 0; k < 4; ++k)
                    B[k] = prevB[(e + k) % 12];
                K[0] = prevK[e / 3], A[0] = prevA[e / 3];
                K[1] = prevK[(e / 3 + 1) % 4], A[1] = prevA[(e / 3 + 1) % 4];
                for (int k = 0; k < 8; ++k)
                    B[4 + k] = readPoint();
                Vec2 inner[4];
                if (type == 7)
                    for (int k = 0; k < 4; ++k)
                        inner[k] = readPoint();
                for (int k = 2; k < 4; ++k) {
                    if (!readColour(&corner))
                        break;
                    K[k] = corner.c;
                    A[k] = corner.a;
                }
                if (type == 7)
                    for (int k = 0; k < 4; ++k)
                        G[kInner[k][0]][kInner[k][1]] = inner[k];
            }
            if (rd.over)
                break;
            havePrev = true;
            for (int k = 0; k < 12; ++k) {
                prevB[k] = B[k];
                G[kOrder[k][0]][kOrder[k][1]] = B[k];
            }
            for (int k = 0; k < 4; ++k) {
                prevK[k] = K[k];
                prevA[k] = A[k];
            }
            if (type == 6) {
                // Coons 曲面片：由 12 个边界控制点算出中间 4 个（与双三次张量积曲面相容的换算）
                const Vec2 &p00 = G[0][0], &p30 = G[3][0], &p03 = G[0][3], &p33 = G[3][3];
                const double k = 1.0 / 9.0;
                for (int axis = 0; axis < 2; ++axis) {
                    const double c00 = axis ? p00.y : p00.x, c30 = axis ? p30.y : p30.x;
                    const double c03 = axis ? p03.y : p03.x, c33 = axis ? p33.y : p33.x;
                    const double c10 = axis ? G[1][0].y : G[1][0].x, c20 = axis ? G[2][0].y : G[2][0].x;
                    const double c01 = axis ? G[0][1].y : G[0][1].x, c02 = axis ? G[0][2].y : G[0][2].x;
                    const double c31 = axis ? G[3][1].y : G[3][1].x, c32 = axis ? G[3][2].y : G[3][2].x;
                    const double c13 = axis ? G[1][3].y : G[1][3].x, c23 = axis ? G[2][3].y : G[2][3].x;
                    float &v11 = axis ? G[1][1].y : G[1][1].x, &v21 = axis ? G[2][1].y : G[2][1].x;
                    float &v12 = axis ? G[1][2].y : G[1][2].x, &v22 = axis ? G[2][2].y : G[2][2].x;
                    v11 = static_cast<float>(k * (-4 * c00 + 6 * (c10 + c01) - 2 * (c30 + c03) + 3 * (c31 + c13) - c33));
                    v21 = static_cast<float>(k * (-4 * c30 + 6 * (c20 + c31) - 2 * (c00 + c33) + 3 * (c01 + c23) - c03));
                    v12 = static_cast<float>(k * (-4 * c03 + 6 * (c13 + c02) - 2 * (c33 + c00) + 3 * (c32 + c10) - c30));
                    v22 = static_cast<float>(k * (-4 * c33 + 6 * (c23 + c32) - 2 * (c03 + c30) + 3 * (c02 + c20) - c00));
                }
            }
            addPatch();
        }
        return mesh->tris.empty() ? nullptr : mesh;
    }

    // 渐变对象 → 渐变命令（轴向、径向、网格）。ctm、alpha、blend 由调用方填。
    // 渐变自带的 /Matrix 把渐变坐标空间映到用户空间，由调用方复合到 ctm 上
    bool makeShadeCmd(const PdfVar &shading, ShadeCmd *out, Map2D *shadeMatrix = nullptr)
    {
        // 渐变是普通的间接字典；网格渐变带着位流，字典在流对象里
        const PdfDict *d = varAsDict(shading);
        if (!d) {
            if (const StreamPayload *sp = varAsStream(shading))
                d = &sp->dict;
        }
        if (!d)
            return false;
        if (shadeMatrix)
            *shadeMatrix = patternMatrix(d, ctx);
        const int type = static_cast<int>(dictInteger(d, "ShadingType", 0));
        ShadeCmd &c = *out;
        if (type >= 4 && type <= 7) {
            if (const PdfVar *csv = dictGet(d, "ColorSpace"))
                c.space = resolveColorSpace(*csv);
            else
                c.space = ColorSpace::deviceGray();
            if (const PdfVar *fnv = dictGet(d, "Function"))
                c.func = PdfFunction::resolve(ctx, *fnv);
            c.mesh = buildMesh(shading, type, c.space, c.func);
            if (!c.mesh)
                return false;
            c.kind = ShadeCmd::Kind::Mesh;
            if (const PdfVar *bv = dictGet(d, "Background")) {
                if (auto ba = varAsArray(ctx->resolve(*bv))) {
                    float comps[4] = {0.f, 0.f, 0.f, 0.f};
                    const int n = std::min<int>(c.space->components(), 4);
                    for (int i = 0; i < n && i < static_cast<int>(ba->items.size()); ++i)
                        comps[i] = static_cast<float>(varNumber(ba->items[static_cast<size_t>(i)], 0));
                    c.background = c.space->toRgb(comps);
                    c.hasBackground = true;
                }
            }
            return true;
        }
        if (type != 2 && type != 3)
            return false; // 其余（函数型渐变）暂不支持
        c.kind = type == 2 ? ShadeCmd::Kind::Axial : ShadeCmd::Kind::Radial;
        if (const PdfVar *cov = dictGet(d, "Coords")) {
            if (const PdfArray *co = varAsArray(ctx->resolve(*cov))) {
                auto at = [&](size_t i) -> float {
                    return i < co->items.size()
                               ? static_cast<float>(varNumber(co->items[i], 0))
                               : 0.f;
                };
                if (type == 2 && co->items.size() >= 4) {
                    c.p0 = Vec2(at(0), at(1));
                    c.p1 = Vec2(at(2), at(3));
                } else if (type == 3 && co->items.size() >= 6) {
                    c.p0 = Vec2(at(0), at(1));
                    c.r0 = at(2);
                    c.p1 = Vec2(at(3), at(4));
                    c.r1 = at(5);
                }
            }
        }
        if (const PdfVar *csv = dictGet(d, "ColorSpace"))
            c.space = resolveColorSpace(*csv);
        else
            c.space = ColorSpace::deviceGray();
        // 轴向、径向渐变的函数只吃一个输入（轴上的参数），给出色彩空间的各个分量
        // （可再带一个不透明度）。函数缺失、输入个数不对、分量不够的渐变无从求值：整条不画
        // （有制作工具写出自变量个数一大串的采样函数，别拿它把整页涂黑）
        if (const PdfVar *fnv = dictGet(d, "Function"))
            c.func = PdfFunction::resolve(ctx, *fnv);
        if (!c.func || c.func->inputCount() != 1
            || c.func->outputCount() < c.space->components())
            return false;
        if (const PdfVar *ev = dictGet(d, "Extend")) {
            if (auto ea = varAsArray(ctx->resolve(*ev))) {
                c.extend0 = !ea->items.empty() && varInteger(ea->items[0], 0) != 0;
                c.extend1 = ea->items.size() > 1 && varInteger(ea->items[1], 0) != 0;
            }
        }
        // /Domain [t0 t1]：轴上参数 0…1 映射到它再交给函数（缺省 [0 1]）
        if (const PdfVar *dv = dictGet(d, "Domain")) {
            if (auto da = varAsArray(ctx->resolve(*dv))) {
                if (da->items.size() == 2) {
                    const float lo = static_cast<float>(varNumber(da->items[0], 0.0));
                    const float hi = static_cast<float>(varNumber(da->items[1], 1.0));
                    if (std::isfinite(lo) && std::isfinite(hi) && lo != hi) {
                        c.dom0 = lo;
                        c.dom1 = hi;
                    }
                }
            }
        }
        // /BBox：渐变坐标空间里的绘制范围，矩形之外不画（渐变图案铺满整页时靠它限定区域）
        if (const PdfVar *bv = dictGet(d, "BBox")) {
            if (auto ba = varAsArray(ctx->resolve(*bv))) {
                if (ba->items.size() == 4) {
                    const float x0 = static_cast<float>(varNumber(ba->items[0], 0.0));
                    const float y0 = static_cast<float>(varNumber(ba->items[1], 0.0));
                    const float x1 = static_cast<float>(varNumber(ba->items[2], 0.0));
                    const float y1 = static_cast<float>(varNumber(ba->items[3], 0.0));
                    if (std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1)) {
                        c.boxMin = Vec2(std::min(x0, x1), std::min(y0, y1));
                        c.boxMax = Vec2(std::max(x0, x1), std::max(y0, y1));
                        c.hasBox = true;
                    }
                }
            }
        }
        if (const PdfVar *bv = dictGet(d, "Background")) {
            if (auto ba = varAsArray(ctx->resolve(*bv))) {
                float comps[4] = {0.f, 0.f, 0.f, 0.f};
                int n = std::min<int>(c.space->components(), 4);
                for (int i = 0; i < n && i < static_cast<int>(ba->items.size()); ++i)
                    comps[i] = static_cast<float>(varNumber(ba->items[static_cast<size_t>(i)], 0));
                c.background = c.space->toRgb(comps);
                c.hasBackground = true;
            }
        }
        return true;
    }

    void doShading(const std::string &name)
    {
        if (forcedPaint == 3)
            return;
        const PdfVar *sv = resEntry("Shading", name.c_str());
        if (!sv)
            return;
        PdfVar v = ctx->resolve(*sv);
        ShadeCmd c;
        Map2D m = Map2D::identity();
        c.ctm = gs.ctm;
        c.alpha = gs.fillAlpha; // sh 用非描边的不透明度 ca
        c.blend = gs.blend;
        if (makeShadeCmd(v, &c, &m)) {
            c.ctm = c.ctm * m;
            list->append(std::move(c));
        }
    }
};

} // namespace

std::shared_ptr<DrawList> interpretAppearance(DocumentCtx *ctx, const StreamPayload &sp,
                                               const Map2D &baseCtm,
                                               const PdfVar &pageResources)
{
    auto out = std::make_shared<DrawList>();
    Runner runner{ctx, out.get(), PdfVar(), 0};
    runner.baseCtm = baseCtm; // 外观流自己的坐标系就是它的默认用户空间
    auto form = runner.interpretForm(sp, baseCtm, false, pageResources);
    if (!form)
        return nullptr;
    for (auto &cmd : form->items)
        out->items.push_back(std::move(cmd));
    return out;
}

std::shared_ptr<DrawList> interpretContent(DocumentCtx *ctx, const PdfVar &contentVar,
                                           const PdfVar &resourcesVar,
                                           const std::vector<std::string> &extraContents)
{
    auto list = std::make_shared<DrawList>();

    // /Contents 是数组时，各段按顺序首尾相接、中间隔一个换行，当成一个流来解释：
    // 操作数、数组甚至操作符都可能跨在两段的边界上（有的制作工具按固定长度切块）
    std::string pageContent;
    PdfVar arr = ctx->resolve(contentVar);
    auto appendStream = [&](const StreamPayload &sp) {
        std::vector<uint8_t> data;
        if (!decodeStreamBytes(ctx, sp, data))
            return;
        if (!pageContent.empty())
            pageContent.push_back('\n');
        pageContent.append(reinterpret_cast<const char *>(data.data()), data.size());
    };
    if (const PdfArray *a = varAsArray(arr)) {
        for (auto &e : a->items) {
            PdfVar sv = ctx->resolve(e);
            if (StreamPayload *sp = varAsStream(sv))
                appendStream(*sp);
        }
    } else if (StreamPayload *sp = varAsStream(arr)) {
        appendStream(*sp);
    }
    // 追加的内容各是完整的一段，各自解释
    std::vector<std::string> contents(1, std::move(pageContent));
    for (auto &e : extraContents)
        contents.push_back(e);

    Runner runner{ctx, list.get(), resourcesVar};
    runner.run(contents);
    return list;
}

} // namespace dpeng
