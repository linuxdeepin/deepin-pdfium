// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_GSTATE_H
#define DPENG_GSTATE_H

#include <memory>
#include <vector>

#include "base/geom.h"
#include "content/colorspace.h"
#include "content/drawlist.h"
#include "fonts/fontface.h"

namespace dpeng {

class DocumentCtx;

// 内容流解释期间的图形状态（q/Q 栈帧）
struct GraphicsState {
    Map2D ctm = Map2D::identity();

    // 颜色（分量按当前色彩空间存，绘制前解析为 RGB）
    std::shared_ptr<ColorSpace> fillSpace = ColorSpace::deviceGray();
    std::shared_ptr<ColorSpace> strokeSpace = ColorSpace::deviceGray();
    float fillComps[4] = {0, 0, 0, 0};
    float strokeComps[4] = {0, 0, 0, 0};
    int fillN = 1, strokeN = 1;
    // 图案填充：色彩空间是 Pattern 时，scn / SCN 用 /Pattern 资源里的名字选中的图案
    // （平铺图案是流对象，渐变图案是字典）。为空表示纯色
    PdfVar fillPattern, strokePattern;
    float fillAlpha = 1.f, strokeAlpha = 1.f; // ca / CA
    BlendMode blend = BlendMode::Normal;       // /BM（填充与描边共用）

    // 描边
    float lineWidth = 1.f;
    int lineCap = 0, lineJoin = 0;
    float miterLimit = 10.f;
    // 虚线（/d）：图案元素（用户空间长度，偶数下标为落笔段）；空 = 实线
    std::vector<float> dashPattern;
    float dashPhase = 0.f;

    // 文本（BT..ET 内）
    std::shared_ptr<FontFace> font;
    float fontSize = 0;
    float charSpacing = 0, wordSpacing = 0, horScale = 100, leading = 0, rise = 0;
    int textRender = 0; // Tr：0 填充，1 描边，2 填充并描边，3 不画，4–7 另加文字剪裁
    Map2D textLine = Map2D::identity(); // Tlm
    Map2D textMat = Map2D::identity();  // Tm

    // 剪裁（路径，W n 设置）
    std::vector<PathContour> clipPath;
    bool clipEvenOdd = false;
    bool hasClip = false;
    int activeClips = 0; // 当前生效（未闭合）的剪裁层数：Q 恢复的依据
    int softMaskDepth = 0; // 已压入的软蒙版层数（仅栈顶生效）：Q 恢复的依据
};

} // namespace dpeng

#endif // DPENG_GSTATE_H
