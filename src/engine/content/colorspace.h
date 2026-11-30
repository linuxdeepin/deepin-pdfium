// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_COLORSPACE_H
#define DPENG_COLORSPACE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "format/pdfvar.h"

namespace dpeng {

// 混合模式（PDF 32000-1 11.3.5，透明度扩展的 /ExtGState /BM 与组 /Group /BM）
enum class BlendMode {
    Normal,
    Multiply,
    Screen,
    Overlay,
    Darken,
    Lighten,
    ColorDodge,
    ColorBurn,
    HardLight,
    SoftLight,
    Difference,
    Exclusion,
    Hue,
    Saturation,
    Color,
    Luminosity
};

// 名称 → 混合模式；未知名称按 Normal
BlendMode blendModeFromName(const std::string &name);


class DocumentCtx;
struct PdfDict;

struct Rgb8 {
    uint8_t r = 0, g = 0, b = 0;
};

// 色彩空间：分量浮点 → 显示 RGB 的转换抽象。
// 支持：DeviceGray/RGB/CMYK、CalGray/CalRGB、ICCBased(lcms2)、Indexed、
// Lab、Separation/DeviceN（经函数求值到替代空间）。
//
// 分量取值约定（toRgb 的输入）：PDF 操作数的自然取值——Gray/RGB/CMYK 为 0..1，
// 索引色 0..1 线性对应下标 0..255，Lab 为 L ∈ [0,100]、a/b ∈ [-128,127]，
// XYZ 为相对 D50 的 0..1。
class ColorSpace {
public:
    virtual ~ColorSpace();

    virtual int components() const = 0;
    virtual Rgb8 toRgb(const float *comps) const = 0;

    // 索引色：单分量为调色板下标（操作数 0..1 线性对应下标 0..255）
    virtual bool isIndexed() const { return false; }

    // 图像样本分量的缺省取值范围（图像未给出 /Decode 时各分量的 decode 区间）。
    // 缺省为 [0, 1]；Lab 为 [0,100]、[-128,127]、[-128,127]。
    virtual void sampleRange(int comp, float *lo, float *hi) const;

    // 8 位样本字节 → 分量取值：字节 b 表示分量落在缺省范围内的相对位置，
    // 即 comps = lo + b/255 · (hi − lo)（/Decode 已在解样本时折算进字节）。
    void sampleToComps(const uint8_t *bytes, int count, float *comps) const;

    // 交织的 8 位样本 → RGB 三元组数组（rgb.resize(pixelCount * 3)）。
    // 缺省逐像素换算后调 toRgb；ICC 等空间覆写为整块批量转换。
    virtual void samplesToRgb(const uint8_t *src, size_t pixelCount,
                              std::vector<uint8_t> &rgb) const;

    // 工厂：csVar 可为名称（Device*）或数组（Cal*/ICC/Indexed/...）
    static std::shared_ptr<ColorSpace> resolve(DocumentCtx *ctx, const PdfVar &csVar);

    static std::shared_ptr<ColorSpace> deviceGray();
    static std::shared_ptr<ColorSpace> deviceRgb();
    static std::shared_ptr<ColorSpace> deviceCmyk();
};

// PDF 函数求值（Function）：type 0 采样、type 2 指数、type 3 拼接、type 4 算术
class PdfFunction {
public:
    static std::shared_ptr<PdfFunction> resolve(DocumentCtx *ctx, const PdfVar &fnVar);
    virtual ~PdfFunction();

    virtual int inputCount() const = 0;
    virtual int outputCount() const = 0;
    // 输入输出均按定义域截断；out 长度需 ≥ outputCount
    virtual void evaluate(const float *in, float *out) const = 0;
};

} // namespace dpeng

#endif // DPENG_COLORSPACE_H
