// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_DRAWLIST_H
#define DPENG_DRAWLIST_H

#include <cstdint>
#include <memory>
#include <vector>

#include "base/geom.h"
#include "content/colorspace.h"
#include "filters/imgdec.h"
#include "fonts/fontface.h"

namespace dpeng {

// 一条闭合轮廓（贝塞尔已按精度展平为折线；PDF 用户空间坐标）
using PathContour = std::vector<Vec2>;

struct DrawList; // 软蒙版组以 shared_ptr<DrawList> 引用，定义见文件末尾

// 绘制命令基类：捕获命令生效时的变换、颜色与混合方式
struct DrawCmd {
    virtual ~DrawCmd() = default;
    Map2D ctm = Map2D::identity();
    Rgb8 color{0, 0, 0};
    float alpha = 1.f;
    BlendMode blend = BlendMode::Normal;
};

struct FillCmd : DrawCmd {
    std::vector<PathContour> path;
    bool evenOdd = false;
};

struct StrokeCmd : DrawCmd {
    // path：已按 /d 展开为落笔段的折线；单点子路径表示一个点（圆/方帽下描成点）
    std::vector<PathContour> path;
    // 与 path 对应：1 = 经 h / re / s / b 闭合（末点即首点，两端不画线帽）。
    // 未闭合但末点恰好落在首点上的子路径仍视为开放。虚线展开后全为 0。
    std::vector<uint8_t> closed;
    float width = 1.f;
    int cap = 0, join = 0; // cap: 0=butt 1=round 2=projecting；join: 0=miter 1=round 2=bevel
    float miterLimit = 10.f;
};

struct ImageCmd : DrawCmd {
    std::shared_ptr<DecodedImage> pixels;
    std::shared_ptr<ColorSpace> space;
    bool interpolate = false;
    std::shared_ptr<DecodedImage> smask; // 软蒙版（每像素 1 字节，255 = 不透明）
    bool stencil = false;                // ImageMask：pixels 为每像素 1 字节 alpha，颜色取 stencilColor
    Rgb8 stencilColor{0, 0, 0};
    // 颜色键掩码（/Mask [min0 max0 min1 max1 ...]，分量值 0..255）：全部分量落入区间则透明
    std::vector<uint8_t> colorKey;
    // 首次绘制时预转换的 RGBA（惰性缓存；绘制在引擎全局串行化下执行）
    mutable std::shared_ptr<DecodedImage> rgba;
};

// 图像的 RGBA 表示（惰性构建并缓存于 ImageCmd::rgba）
const DecodedImage *imageRgba(const ImageCmd &c);

struct GlyphItem {
    std::shared_ptr<FontFace> font;   // 绘制用字体（原字体缺该字形时为回退的系统字体）
    std::shared_ptr<FontFace> source; // 内容流指定的原字体（度量与字符盒）；缺字形回退时与 font 不同
    char32_t unicode = 0;             // 该字符的 Unicode（提取/搜索用；0 = 未知）
    std::u32string moreUnicode;       // ToUnicode 把这个字形映射到多个字符时（连字等），首字符之后的部分
    uint32_t gid = 0;                 // 在 font 中的字形号
    uint32_t code = 0;                // 原始码位
    float advanceEm = 0;              // 推进量（em 比例）
    Map2D trm;                        // 字形渲染矩阵：字形空间（1 单位 = 字号）→ 用户空间
    // ---- 文本层（选区、取词、搜索）的原始信息 ----
    float fontSizePt = 0;    // Tf 字号（不含文本矩阵的缩放）
    float shiftEm = 0;       // 本字形之前 TJ 调整累积的位移（em 比例，正值向后）；已计入 trm 的位置
    bool segmentStart = false; // 本字形是 TJ 数组里一个新字符串段的开头（前面有定位项）
    bool wordSpaced = false; // 本字形的推进里是否加了词间距 Tw
};

// 一次显示文字操作（Tj / TJ / ' / "）。
struct TextCmd : DrawCmd {
    std::vector<GlyphItem> glyphs;
    // 文本矩阵 × CTM（不含字号与横向缩放）：文本空间（pt）→ 页面用户空间
    Map2D textMatrix = Map2D::identity();
    float fontSize = 0;   // Tf
    float hScale = 1.f;   // Tz / 100
    float charSpace = 0;  // Tc（未缩放的文本空间单位）
    float wordSpace = 0;  // Tw
    int segments = 1;     // TJ 数组里非空字符串段的数目（Tj 等为 1）
    // 文字渲染模式（Tr）的画法：0 填充，1 描边，2 先填充后描边，3 只进文本层、不画。
    // 4–7 在此之外还有文字剪裁，由解释器在 ET 处另发一条剪裁命令
    int render = 0;
    // 描边（render 为 1、2）：各字形轮廓已变换到用户空间并闭合，连同线型，可直接描边
    std::shared_ptr<const StrokeCmd> stroke;
    // 平铺图案单元格里的文字：只是花纹的一部分，照画但不进文本层（否则每铺一格就重复一遍）
    bool decorative = false;
};

// 网格渐变（ShadingType 4–7）化成的三角形表：顶点在渐变自己的坐标空间，
// 颜色已换算成 RGB，另有各自的不透明度
struct ShadeMesh {
    struct Tri {
        Vec2 p[3];
        Rgb8 c[3];
        float a[3] = {1.f, 1.f, 1.f};
    };
    std::vector<Tri> tris;
};

// 渐变（ShadingType 2 轴向 / 3 径向）。渐变填充整个当前剪裁区域；
// 参数 t∈[0,1] 沿轴（或沿圆族）取值，端点之外由 /Extend 决定延续端点色，
// 否则填 /Background（未给出则不画）。
struct ShadeCmd : DrawCmd {
    enum class Kind { Axial, Radial, Mesh } kind = Kind::Axial;
    // kind == Mesh：三角形表。轴向、径向的其余成员不用
    std::shared_ptr<const ShadeMesh> mesh;
    Vec2 p0, p1;                            // 轴向：两端点；径向：两圆心
    float r0 = 0, r1 = 1;                   // 径向：两端半径
    bool extend0 = false, extend1 = false;  // /Extend
    float dom0 = 0.f, dom1 = 1.f;           // /Domain：轴上参数 0…1 对应的函数输入区间
    bool hasBackground = false;             // /Background
    Rgb8 background{0, 0, 0};
    bool hasBox = false;                    // /BBox（渐变坐标空间）：矩形之外的渐变不画
    Vec2 boxMin, boxMax;
    std::shared_ptr<PdfFunction> func;      // 1 维输入
    std::shared_ptr<ColorSpace> space;
};

// 剪裁（成对）：clipPush 后的命令受其约束，直至 clipPop。多层剪裁取交集。
struct ClipPushCmd : DrawCmd {
    std::vector<PathContour> path;
    bool evenOdd = false;
};
struct ClipPopCmd : DrawCmd {};

// 图案描边：把一条描边的轮廓立为剪裁层（随后的命令只在描边轮廓里着色，由 ClipPopCmd 弹出）。
// 图案不能直接当描边色：先按描边的范围剪裁，再在里面画图案。stroke 的 alpha 恒为 1——
// 描边的不透明度由随后画的图案带着
struct StrokeClipCmd : DrawCmd {
    StrokeCmd stroke;
};

// 用图案着色的模板图像（ImageMask，而当前填充色是图案）：把掩码的形状立为剪裁层，
// 随后的命令只在掩码里着色，由 ClipPopCmd 弹出。image 的 alpha 恒为 1——不透明度由图案带着
struct ImageClipCmd : DrawCmd {
    ImageCmd image;
};

// 平铺图案：一格的内容（cell，里面已裁到格子包围盒）按步长铺满一个矩形区域。
// cell 里命令的 ctm 与这里的 ctm 相同：图案空间 → 页面用户空间（不含格子平移）。
// 光栅器把一格画成位图再铺开，格子之间没有接缝；alpha 是着色的不透明度
struct TileCmd : DrawCmd {
    std::shared_ptr<DrawList> cell;
    float xstep = 0, ystep = 0;               // 图案空间的步长
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;     // 被着色区域（页面用户空间）；真正的剪裁在外面
    bool spill = true;                        // 格子内容伸出自己的步长（包围盒比一步大）：位图边缘要由邻格补
    int spillX = 1, spillY = 1;               // 沿 x、y 伸出了几格（两侧各几格；不伸出时为 0）
    bool hasBox = false;                      // box 有效：图案空间的包围盒，格子内容裁在它的里面
    float box[4] = {0, 0, 0, 0};              // x0 y0 x1 y1
};

// 软蒙版（/ExtGState /SMask）。group 为透明度组的绘制列表（命令 ctm 为页面用户
// 空间），先渲染到透明画布，再取亮度/不透明度作为遮罩。group 为空表示清除当前蒙版
// （/SMask /None）。多个蒙版按栈嵌套，仅栈顶生效，由 SoftMaskPopCmd 弹出。
// luminosity：遮罩取组内容的亮度 × 不透明度；否则取不透明度。
struct SoftMaskPushCmd : DrawCmd {
    std::shared_ptr<DrawList> group;
    bool luminosity = true;
};
struct SoftMaskPopCmd : DrawCmd {};

// 透明度组（Form XObject 的 /Group /S /Transparency）。组内容在独立的画布上渲染，
// 再以调用时刻的常量不透明度（alpha）与混合模式（blend）整体合成到背景。
// group 内命令的 ctm 为页面用户空间。
struct GroupCmd : DrawCmd {
    std::shared_ptr<DrawList> group;
    bool isolated = false; // /I：组内看不到底下的内容，混合只对组内已画的部分生效
    bool knockout = false; // /K：组内的元素互相"挖掉"而不是叠加（只在整组半透明时有别）
};


// 保留模式绘制列表：与分辨率无关，光栅化可多次执行
struct DrawList {
    std::vector<std::unique_ptr<DrawCmd>> items;

    template <typename T>
    T *append(T cmd)
    {
        auto p = std::make_unique<T>(std::move(cmd));
        T *raw = p.get();
        items.push_back(std::move(p));
        return raw;
    }

    size_t glyphCount() const
    {
        size_t n = 0;
        for (auto &c : items) {
            if (auto t = dynamic_cast<const TextCmd *>(c.get()))
                n += t->glyphs.size();
        }
        return n;
    }
};

} // namespace dpeng

#endif // DPENG_DRAWLIST_H
