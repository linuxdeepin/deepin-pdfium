// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "colorspace.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>

#include <lcms2.h>

#include "filters/streamdec.h"
#include "format/docctx.h"
#include "format/pdfvar.h"

namespace dpeng {

namespace {

inline uint8_t clampByte(float v)
{
    if (v <= 0)
        return 0;
    if (v >= 255)
        return 255;
    return static_cast<uint8_t>(v + 0.5f);
}

// 安全取数组键值（缺失键返回 nullptr）
const PdfArray *arrayAt(const PdfDict *d, const char *key)
{
    const PdfVar *v = dictGet(d, key);
    return v ? varAsArray(*v) : nullptr;
}

inline float clamp01(float v)
{
    return v < 0 ? 0 : (v > 1 ? 1 : v);
}

// ---------- Device ----------
class GraySpace final : public ColorSpace {
public:
    int components() const override { return 1; }
    Rgb8 toRgb(const float *c) const override
    {
        uint8_t v = clampByte(clamp01(c[0]) * 255);
        return {v, v, v};
    }
    void samplesToRgb(const uint8_t *src, size_t n, std::vector<uint8_t> &rgb) const override
    {
        rgb.resize(n * 3);
        for (size_t i = 0; i < n; ++i)
            rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = src[i];
    }
};

class RgbSpace final : public ColorSpace {
public:
    int components() const override { return 3; }
    Rgb8 toRgb(const float *c) const override
    {
        return {clampByte(clamp01(c[0]) * 255), clampByte(clamp01(c[1]) * 255),
                clampByte(clamp01(c[2]) * 255)};
    }
    void samplesToRgb(const uint8_t *src, size_t n, std::vector<uint8_t> &rgb) const override
    {
        rgb.resize(n * 3);
        if (n)
            std::memcpy(rgb.data(), src, n * 3);
    }
};

class CmykSpace final : public ColorSpace {
public:
    int components() const override { return 4; }
    Rgb8 toRgb(const float *c) const override
    {
        float k = clamp01(c[3]);
        float r = (1 - clamp01(c[0])) * (1 - k);
        float g = (1 - clamp01(c[1])) * (1 - k);
        float b = (1 - clamp01(c[2])) * (1 - k);
        return {clampByte(r * 255), clampByte(g * 255), clampByte(b * 255)};
    }
};

// ---------- CIE XYZ → sRGB ----------
// 3×3 矩阵，行主序
struct Mat3 {
    float a[9];
    static Mat3 identity()
    {
        return Mat3{{1, 0, 0, 0, 1, 0, 0, 0, 1}};
    }
    Mat3 operator*(const Mat3 &o) const
    {
        Mat3 r{{0, 0, 0, 0, 0, 0, 0, 0, 0}};
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 3; ++k)
                for (int j = 0; j < 3; ++j)
                    r.a[i * 3 + j] += a[i * 3 + k] * o.a[k * 3 + j];
        return r;
    }
    // 伴随矩阵法求逆；行列式接近 0 返回 false
    bool invertTo(Mat3 *out) const
    {
        const float det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6])
                          + a[2] * (a[3] * a[7] - a[4] * a[6]);
        if (std::fabs(det) < 1e-9f)
            return false;
        const float inv = 1.f / det;
        *out = Mat3{{(a[4] * a[8] - a[5] * a[7]) * inv, (a[2] * a[7] - a[1] * a[8]) * inv,
                     (a[1] * a[5] - a[2] * a[4]) * inv,
                     (a[5] * a[6] - a[3] * a[8]) * inv, (a[0] * a[8] - a[2] * a[6]) * inv,
                     (a[2] * a[3] - a[0] * a[5]) * inv,
                     (a[3] * a[7] - a[4] * a[6]) * inv, (a[1] * a[6] - a[0] * a[7]) * inv,
                     (a[0] * a[4] - a[1] * a[3]) * inv}};
        return true;
    }
    void apply(float x, float y, float z, float *ox, float *oy, float *oz) const
    {
        *ox = a[0] * x + a[1] * y + a[2] * z;
        *oy = a[3] * x + a[4] * y + a[5] * z;
        *oz = a[6] * x + a[7] * y + a[8] * z;
    }
};

// sRGB（参考白 D65）各原色 → CIE XYZ
const Mat3 kSrgbToXyz = Mat3{{0.4124564f, 0.3575761f, 0.1804375f, 0.2126729f, 0.7151522f, 0.0721750f,
                             0.0193339f, 0.1191920f, 0.9503041f}};
const float kD65[3] = {0.95047f, 1.f, 1.08883f};
// D50 的白点（ICC 的 PCS 白点）
const float kD50[3] = {0.9642f, 1.f, 0.8249f};
// Bradford 色适应：在线性锥体响应空间里按白点配平
const Mat3 kBradford = Mat3{{0.8951f, 0.2664f, -0.1614f, -0.7502f, 1.7135f, 0.0367f, 0.0389f, -0.0685f,
                            1.0296f}};

// 以 white 为参考白的 XYZ → sRGB 的线性 RGB。参考白不是 D65 的先做色适应：
// 源白点处的中性色换到 sRGB 仍是中性色。白点无效（非有限、亮度不为正）按 D65
Mat3 xyzToLinearSrgb(const float white[3])
{
    Mat3 adapt = Mat3::identity();
    bool d65 = true;
    for (int i = 0; i < 3; ++i)
        d65 = d65 && std::isfinite(white[i]) && std::fabs(white[i] - kD65[i]) < 1e-4f;
    if (!d65 && white[1] > 0.f && std::isfinite(white[0]) && std::isfinite(white[1])
        && std::isfinite(white[2])) {
        Mat3 inverse;
        if (kBradford.invertTo(&inverse)) {
            float src[3], dst[3];
            kBradford.apply(white[0], white[1], white[2], src, src + 1, src + 2);
            kBradford.apply(kD65[0], kD65[1], kD65[2], dst, dst + 1, dst + 2);
            Mat3 scale = Mat3::identity();
            bool ok = true;
            for (int i = 0; i < 3; ++i) {
                // 锥体响应应为正；配平系数落在合理范围内才采用
                const float ratio = dst[i] / src[i];
                ok = ok && std::isfinite(ratio) && ratio > 0.1f && ratio < 10.f;
                scale.a[i * 3 + i] = ratio;
            }
            if (ok)
                adapt = inverse * scale * kBradford;
        }
    }
    Mat3 srgbInverse;
    if (!kSrgbToXyz.invertTo(&srgbInverse))
        return Mat3::identity();
    return srgbInverse * adapt;
}

// sRGB 的传递函数（线性 → 显示值）
inline float srgbEncode(float v)
{
    v = clamp01(v);
    return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
}

// 色彩空间字典里的 /WhitePoint：三个有限数、亮度为正才算有效
bool whitePointOf(const PdfDict *d, float out[3])
{
    if (const PdfArray *a = d ? arrayAt(d, "WhitePoint") : nullptr) {
        if (a->items.size() == 3) {
            float w[3];
            for (int i = 0; i < 3; ++i)
                w[i] = static_cast<float>(varNumber(a->items[i], 0.0));
            if (w[0] > 0.f && w[1] > 0.f && w[2] > 0.f && std::isfinite(w[0]) && std::isfinite(w[1])
                && std::isfinite(w[2])) {
                std::copy(w, w + 3, out);
                return true;
            }
        }
    }
    return false;
}

// ---------- CalGray / CalRGB：伽马 → CIE XYZ（白点、矩阵）→ sRGB ----------
class CalGraySpace final : public ColorSpace {
    float mGamma = 1.f;
public:
    explicit CalGraySpace(const PdfDict *d)
    {
        if (d)
            mGamma = static_cast<float>(dictNumber(d, "Gamma", 1.0));
        if (mGamma <= 0 || !std::isfinite(mGamma))
            mGamma = 1;
    }
    int components() const override { return 1; }
    Rgb8 toRgb(const float *c) const override
    {
        // 灰度值取伽马后是与白点成比例的 XYZ；白点处是中性色，换到 sRGB 仍是中性的灰，
        // 线性值就是它本身，只差传递函数
        const uint8_t v = clampByte(srgbEncode(std::pow(clamp01(c[0]), mGamma)) * 255);
        return {v, v, v};
    }
};

class CalRgbSpace final : public ColorSpace {
    float mGamma[3] = {1, 1, 1};
    // RGB（取伽马后）→ XYZ，缺省单位阵。按列存：下标 0..2 是红原色的 XYZ，3..5 绿，6..8 蓝。
    // 规范的公式写的是行主序，但制作工具和各家渲染器（Acrobat、poppler、pdf.js）都按
    // ICC 的列主序理解（如 Typst 写的就是 sRGB 的三列原色）
    float mMatrix[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    Mat3 mToRgb;
public:
    explicit CalRgbSpace(const PdfDict *d) : mToRgb(xyzToLinearSrgb(kD65))
    {
        if (!d)
            return;
        if (const PdfArray *g = arrayAt(d, "Gamma")) {
            for (size_t i = 0; i < g->items.size() && i < 3; ++i) {
                float v = static_cast<float>(varNumber(g->items[i], 1.0));
                if (v > 0 && std::isfinite(v))
                    mGamma[i] = v;
            }
        }
        if (const PdfArray *m = arrayAt(d, "Matrix")) {
            if (m->items.size() == 9) {
                float v[9];
                bool ok = true;
                for (int i = 0; i < 9; ++i) {
                    v[i] = static_cast<float>(varNumber(m->items[i], 0.0));
                    ok = ok && std::isfinite(v[i]);
                }
                if (ok)
                    std::copy(v, v + 9, mMatrix);
            }
        }
        float white[3] = {kD65[0], kD65[1], kD65[2]};
        whitePointOf(d, white);
        mToRgb = xyzToLinearSrgb(white);
    }
    int components() const override { return 3; }
    Rgb8 toRgb(const float *c) const override
    {
        const float p[3] = {std::pow(clamp01(c[0]), mGamma[0]), std::pow(clamp01(c[1]), mGamma[1]),
                            std::pow(clamp01(c[2]), mGamma[2])};
        float r, g, b;
        mToRgb.apply(mMatrix[0] * p[0] + mMatrix[3] * p[1] + mMatrix[6] * p[2],
                     mMatrix[1] * p[0] + mMatrix[4] * p[1] + mMatrix[7] * p[2],
                     mMatrix[2] * p[0] + mMatrix[5] * p[1] + mMatrix[8] * p[2], &r, &g, &b);
        return {clampByte(srgbEncode(r) * 255), clampByte(srgbEncode(g) * 255),
                clampByte(srgbEncode(b) * 255)};
    }
};

// ---------- ICCBased（lcms2） ----------
// ICCBased（lcms2）：配置文件色彩空间 → sRGB。
// 支持 Gray/RGB/CMYK/Lab/XYZ/YCbCr；其余或配置文件无效时 unusable()，由工厂回退。
class IccSpace final : public ColorSpace {
    int mComps = 3;
    cmsHTRANSFORM mXform = nullptr;
    // 输入分量 → lcms 输入缓冲的换算方式
    enum class Layout { Bytes, Lab, Xyz, YCbCr } mLayout = Layout::Bytes;

    static cmsHPROFILE srgbProfile()
    {
        // 进程级共享，不关闭
        static cmsHPROFILE prof = cmsCreate_sRGBProfile();
        return prof;
    }

public:
    // profile：已解码的配置文件字节
    IccSpace(const uint8_t *profile, size_t len)
    {
        cmsHPROFILE prof = cmsOpenProfileFromMem(profile, static_cast<cmsUInt32Number>(len));
        if (!prof)
            return;

        cmsUInt32Number inputFormat = 0;
        switch (cmsGetColorSpace(prof)) {
        case cmsSigGrayData:
            mComps = 1;
            inputFormat = TYPE_GRAY_8;
            break;
        case cmsSigRgbData:
            mComps = 3;
            inputFormat = TYPE_RGB_8;
            break;
        case cmsSigCmykData:
            mComps = 4;
            inputFormat = TYPE_CMYK_8;
            break;
        case cmsSigLabData:
            mComps = 3;
            inputFormat = TYPE_Lab_DBL;
            mLayout = Layout::Lab;
            break;
        case cmsSigXYZData:
            mComps = 3;
            inputFormat = TYPE_XYZ_DBL;
            mLayout = Layout::Xyz;
            break;
        case cmsSigYCbCrData:
            mComps = 3;
            inputFormat = TYPE_YCbCr_8;
            mLayout = Layout::YCbCr;
            break;
        default:
            cmsCloseProfile(prof);
            return;
        }
        mXform = cmsCreateTransform(prof, inputFormat, srgbProfile(), TYPE_RGB_8,
                                    INTENT_PERCEPTUAL, 0);
        cmsCloseProfile(prof);
    }
    ~IccSpace() override
    {
        if (mXform)
            cmsDeleteTransform(mXform);
    }
    int components() const override { return mComps; }
    bool usable() const { return mXform != nullptr; }

    void sampleRange(int comp, float *lo, float *hi) const override
    {
        // 只有 Lab 配置文件的分量不是 0..1：L ∈ [0,100]，a/b ∈ [-128,127]
        if (mLayout == Layout::Lab) {
            *lo = comp == 0 ? 0.f : -128.f;
            *hi = comp == 0 ? 100.f : 127.f;
            return;
        }
        ColorSpace::sampleRange(comp, lo, hi);
    }

    Rgb8 toRgb(const float *c) const override
    {
        if (!mXform)
            return {0, 0, 0};
        Rgb8 out{0, 0, 0};
        switch (mLayout) {
        case Layout::Bytes: {
            uint8_t in[4] = {0, 0, 0, 0};
            for (int i = 0; i < mComps; ++i)
                in[i] = clampByte(clamp01(c[i]) * 255);
            cmsDoTransform(mXform, in, &out, 1);
            break;
        }
        case Layout::YCbCr: {
            uint8_t in[3];
            for (int i = 0; i < 3; ++i)
                in[i] = clampByte(clamp01(c[i]) * 255);
            cmsDoTransform(mXform, in, &out, 1);
            break;
        }
        case Layout::Lab:
        case Layout::Xyz: {
            double in[3];
            if (mLayout == Layout::Lab) {
                in[0] = std::clamp(static_cast<double>(c[0]), 0.0, 100.0);
                in[1] = std::clamp(static_cast<double>(c[1]), -128.0, 127.0);
                in[2] = std::clamp(static_cast<double>(c[2]), -128.0, 127.0);
            } else {
                // PDF：分量相对 D50 白点，范围 [0,1]
                in[0] = std::clamp(static_cast<double>(c[0]), 0.0, 1.0);
                in[1] = std::clamp(static_cast<double>(c[1]), 0.0, 1.0);
                in[2] = std::clamp(static_cast<double>(c[2]), 0.0, 1.0);
            }
            cmsDoTransform(mXform, in, &out, 1);
            break;
        }
        }
        return out;
    }

    // 整块变换：逐像素调用 cmsDoTransform 的开销是整块调用的百倍以上
    void samplesToRgb(const uint8_t *src, size_t n, std::vector<uint8_t> &rgb) const override
    {
        rgb.assign(n * 3, 0);
        if (!mXform || n == 0)
            return;
        if (mLayout == Layout::Bytes || mLayout == Layout::YCbCr) {
            run(src, rgb.data(), n);
            return;
        }
        // Lab / XYZ：lcms 的输入是双精度三元组，整块打包后一次变换
        std::vector<double> in(n * 3);
        for (size_t i = 0; i < n; ++i) {
            double *d = &in[i * 3];
            if (mLayout == Layout::Lab) {
                d[0] = src[i * 3] * (100.0 / 255.0);
                d[1] = static_cast<double>(src[i * 3 + 1]) - 128.0;
                d[2] = static_cast<double>(src[i * 3 + 2]) - 128.0;
            } else {
                d[0] = src[i * 3] / 255.0;
                d[1] = src[i * 3 + 1] / 255.0;
                d[2] = src[i * 3 + 2] / 255.0;
            }
        }
        run(in.data(), rgb.data(), n);
    }

private:
    // 像素数上限为 32 位，超大图分块
    void run(const void *in, uint8_t *out, size_t n) const
    {
        const size_t chunk = 1u << 24;
        const size_t inSize = mLayout == Layout::Bytes || mLayout == Layout::YCbCr
                                  ? static_cast<size_t>(mComps)
                                  : 3 * sizeof(double);
        for (size_t done = 0; done < n; done += chunk) {
            const size_t k = std::min(chunk, n - done);
            cmsDoTransform(mXform, static_cast<const uint8_t *>(in) + done * inSize,
                           out + done * 3, static_cast<cmsUInt32Number>(k));
        }
    }
};

// 同一配置文件的色彩空间只建一次：各页重复引用同一 ICC 时免去反复打开配置文件、
// 构建变换。条目持弱引用，无人使用即随条目清理。
std::map<std::string, std::weak_ptr<ColorSpace>> &iccCache()
{
    static std::map<std::string, std::weak_ptr<ColorSpace>> cache;
    return cache;
}

std::shared_ptr<ColorSpace> iccFromStream(DocumentCtx *ctx, const StreamPayload *sp)
{
    if (!sp)
        return nullptr;
    std::vector<uint8_t> raw;
    decodeStreamBytes(ctx, *sp, raw); // ICC 配置文件流通常带 FlateDecode
    if (raw.empty())
        return nullptr;

    const std::string key(reinterpret_cast<const char *>(raw.data()), raw.size());
    auto &cache = iccCache();
    if (auto it = cache.find(key); it != cache.end()) {
        if (auto live = it->second.lock())
            return live;
        cache.erase(it);
    }
    auto space = std::make_shared<IccSpace>(raw.data(), raw.size());
    if (!space->usable())
        return nullptr;
    // 顺带清理已无人持有的条目
    for (auto it = cache.begin(); it != cache.end();) {
        if (it->second.expired())
            it = cache.erase(it);
        else
            ++it;
    }
    cache.emplace(key, space);
    return space;
}

class IndexedSpace final : public ColorSpace {
    std::shared_ptr<ColorSpace> mBase;
    std::vector<Rgb8> mPaletteRgb; // 下标 → RGB（构造时经基础色彩空间一次转换）
    int mHi = 0;
public:
    IndexedSpace(DocumentCtx *ctx, const PdfArray *arr)
    {
        if (!arr || arr->items.size() < 4)
            return;
        mBase = ColorSpace::resolve(ctx, arr->items[1]);
        mHi = static_cast<int>(varInteger(arr->items[2], 0));
        if (mHi < 0)
            mHi = 0;
        if (mHi > 255)
            mHi = 255;
        // 查找表可为字符串或流（流的字节经自身过滤器解码）
        std::vector<uint8_t> palette;
        PdfVar lookup = ctx->resolve(arr->items[3]);
        if (auto s = varAsStr(lookup)) {
            palette.assign(s->bytes.begin(), s->bytes.end());
        } else if (const StreamPayload *sp = varAsStream(lookup)) {
            decodeStreamBytes(ctx, *sp, palette);
        }

        int bc = mBase ? mBase->components() : 0;
        mPaletteRgb.assign(static_cast<size_t>(mHi) + 1, Rgb8{0, 0, 0});
        if (!mBase)
            return;
        float comps[4];
        for (int idx = 0; idx <= mHi; ++idx) {
            size_t off = static_cast<size_t>(idx) * static_cast<size_t>(bc);
            if (off + static_cast<size_t>(bc) > palette.size())
                break; // 查找表不足：其余项保持黑色
            // 查找表字节即基础空间的 8 位样本
            mBase->sampleToComps(palette.data() + off, bc, comps);
            mPaletteRgb[static_cast<size_t>(idx)] = mBase->toRgb(comps);
        }
    }
    int components() const override { return 1; }
    bool isIndexed() const override { return true; }
    Rgb8 toRgb(const float *c) const override
    {
        // 操作数 0..1 线性对应下标 0..255；超出 hival 的下标取最后一项
        int idx = static_cast<int>(clamp01(c[0]) * 255.f + 0.5f);
        if (idx > mHi)
            idx = mHi;
        return mPaletteRgb[static_cast<size_t>(idx)];
    }
    // 样本字节即下标；超出 hival 的按规范取最后一项
    void samplesToRgb(const uint8_t *src, size_t n, std::vector<uint8_t> &rgb) const override
    {
        rgb.resize(n * 3);
        for (size_t i = 0; i < n; ++i) {
            int idx = src[i];
            if (idx > mHi)
                idx = mHi;
            const Rgb8 &v = mPaletteRgb[static_cast<size_t>(idx)];
            rgb[i * 3] = v.r;
            rgb[i * 3 + 1] = v.g;
            rgb[i * 3 + 2] = v.b;
        }
    }
};

// ---------- Lab ----------
class LabSpace final : public ColorSpace {
    Mat3 mToRgb;
public:
    // Lab 的参考白缺省是 D50；字典里的 /WhitePoint 写了别的（如 D65）就按它算
    explicit LabSpace(const PdfDict *d) : mToRgb(xyzToLinearSrgb(kD50))
    {
        float white[3] = {kD50[0], kD50[1], kD50[2]};
        if (whitePointOf(d, white))
            mToRgb = xyzToLinearSrgb(white);
        mWhite[0] = white[0];
        mWhite[1] = white[1];
        mWhite[2] = white[2];
    }
    int components() const override { return 3; }
    void sampleRange(int comp, float *lo, float *hi) const override
    {
        *lo = comp == 0 ? 0.f : -128.f;
        *hi = comp == 0 ? 100.f : 127.f;
    }
    Rgb8 toRgb(const float *c) const override
    {
        // PDF：L ∈ [0,100]，a/b ∈ [-128,127]
        float l = std::clamp(c[0], 0.f, 100.f);
        float a = std::clamp(c[1], -128.f, 127.f);
        float b = std::clamp(c[2], -128.f, 127.f);
        // Lab → XYZ（以参考白为 1）→ 线性 sRGB（色适应）→ 传递函数
        float fy = (l + 16.f) / 116.f;
        float fx = fy + a / 500.f;
        float fz = fy - b / 200.f;
        auto finv = [](float t) -> float {
            float t3 = t * t * t;
            return t3 > 0.008856f ? t3 : (t - 16.f / 116.f) / 7.787f;
        };
        float r, g, bl;
        mToRgb.apply(mWhite[0] * finv(fx), mWhite[1] * finv(fy), mWhite[2] * finv(fz), &r, &g, &bl);
        return {clampByte(srgbEncode(r) * 255), clampByte(srgbEncode(g) * 255),
                clampByte(srgbEncode(bl) * 255)};
    }

private:
    float mWhite[3] = {1, 1, 1};
};

// Separation / DeviceN：着色分量经函数映射到替代色彩空间
class TintSpace final : public ColorSpace {
    std::shared_ptr<ColorSpace> mAlt;
    std::shared_ptr<PdfFunction> mFn;
    int mComps = 1;

public:
    TintSpace(DocumentCtx *ctx, const PdfArray *arr)
    {
        if (!arr || arr->items.size() < 4)
            return;
        if (auto n = varAsName(arr->items[0])) {
            if (n->text == "Separation") {
                mComps = 1;
            } else { // DeviceN：着色剂名数组
                mComps = 1;
                PdfVar names = ctx->resolve(arr->items[1]);
                if (auto na = varAsArray(names))
                    mComps = static_cast<int>(std::min<size_t>(na->items.size(), 4));
            }
        }
        mAlt = ColorSpace::resolve(ctx, arr->items[2]);
        mFn = PdfFunction::resolve(ctx, arr->items[3]);
    }
    int components() const override { return mComps; }
    Rgb8 toRgb(const float *c) const override
    {
        if (!mAlt || !mFn) {
            // 无替代变换时按 CMYK 分量近似着色
            float k = mComps >= 4 ? clamp01(c[3]) : 0.f;
            float r = (1 - (mComps > 0 ? clamp01(c[0]) : 0.f)) * (1 - k);
            float g = (1 - (mComps > 1 ? clamp01(c[1]) : 0.f)) * (1 - k);
            float b = (1 - (mComps > 2 ? clamp01(c[2]) : 0.f)) * (1 - k);
            return {clampByte(r * 255), clampByte(g * 255), clampByte(b * 255)};
        }
        float out[4] = {0, 0, 0, 0};
        mFn->evaluate(c, out);
        return mAlt->toRgb(out);
    }
};

// ---------- 函数公共：定义域 / 值域 ----------
// 按 /Domain 截断第 i 个输入；无定义域时原样返回
inline float clampToDomain(const std::vector<float> &domain, int i, float v)
{
    if (domain.size() < static_cast<size_t>(2 * i + 2))
        return v;
    return std::clamp(v, std::min(domain[2 * i], domain[2 * i + 1]),
                      std::max(domain[2 * i], domain[2 * i + 1]));
}

// 按 /Range 截断前 n 个输出
inline void clampToRange(const std::vector<float> &range, int n, float *out)
{
    for (int i = 0; i < n && static_cast<size_t>(2 * i + 1) < range.size(); ++i) {
        out[i] = std::clamp(out[i], std::min(range[2 * i], range[2 * i + 1]),
                            std::max(range[2 * i], range[2 * i + 1]));
    }
}

inline void readNumberPairs(const PdfDict *d, const char *key, std::vector<float> &out)
{
    if (const PdfVar *v = dictGet(d, key)) {
        if (auto arr = varAsArray(*v)) {
            for (auto &e : arr->items)
                out.push_back(static_cast<float>(varNumber(e, 0)));
        }
    }
}

// ---------- 函数：type 0 采样（多重线性插值） ----------
class SampledFunction final : public PdfFunction {
    static constexpr int kMaxIn = 4;

    int mIn = 0;
    int mOut = 0;
    int mSizes[kMaxIn] = {0, 0, 0, 0};
    std::vector<float> mDomain;
    std::vector<float> mRange;
    std::vector<float> mSamples;

public:
    SampledFunction(DocumentCtx *ctx, const PdfDict *d, const StreamPayload *sp)
    {
        (void)ctx;
        if (!d || !sp)
            return;
        std::vector<int> sizes;
        if (const PdfVar *sv = dictGet(d, "Size")) {
            if (auto arr = varAsArray(*sv)) {
                for (auto &e : arr->items)
                    sizes.push_back(static_cast<int>(varInteger(e, 0)));
            }
        }
        if (sizes.empty())
            return;
        mIn = static_cast<int>(std::min<size_t>(sizes.size(), kMaxIn));
        size_t total = 1;
        for (int i = 0; i < mIn; ++i) {
            mSizes[i] = std::max(1, sizes[static_cast<size_t>(i)]);
            total *= static_cast<size_t>(mSizes[i]);
        }
        readNumberPairs(d, "Domain", mDomain);
        readNumberPairs(d, "Range", mRange);
        mOut = mRange.size() >= 2 ? static_cast<int>(mRange.size() / 2) : 1;
        mOut = std::clamp(mOut, 1, 4);

        // 样本值 → 输出的映射区间（/Decode 缺省 [0 1]）
        std::vector<float> decode;
        readNumberPairs(d, "Decode", decode);
        if (decode.size() < static_cast<size_t>(2 * mOut))
            decode.assign(static_cast<size_t>(2 * mOut), 0.f);
        for (int o = 0; o < mOut; ++o) {
            if (static_cast<size_t>(2 * o) >= decode.size() || decode[2 * o] == 0.f) {
                if (static_cast<size_t>(2 * o + 1) < decode.size() && decode[2 * o + 1] == 0.f)
                    decode[2 * o + 1] = 1.f;
            }
        }

        std::vector<uint8_t> data;
        decodeStreamBytes(ctx, *sp, data);
        int bits = static_cast<int>(dictInteger(d, "BitsPerSample", 8));
        if (bits <= 0 || bits > 32)
            return;
        const double maxV = bits >= 32 ? 4294967295.0 : static_cast<double>((1ull << bits) - 1);
        total *= static_cast<size_t>(mOut);
        // 样本数以数据实际容纳的个数为上限：/Size 不可信，畸形的大值不致触发巨额预留
        const size_t available = data.empty() ? 0 : (data.size() * 8) / static_cast<size_t>(bits);
        total = std::min(total, available);

        // 位流按大端序排列；样本自第一维（变化最慢）到最后一维（变化最快）
        mSamples.reserve(total);
        size_t bitPos = 0;
        for (size_t i = 0; i < total; ++i) {
            int o = static_cast<int>(i % static_cast<size_t>(mOut));
            size_t end = bitPos + static_cast<size_t>(bits);
            if ((end + 7) / 8 > data.size())
                break;
            uint32_t v = 0;
            for (int b = 0; b < bits; ++b) {
                size_t p = bitPos + static_cast<size_t>(b);
                v = (v << 1) | ((data[p >> 3] >> (7 - (p & 7))) & 1);
            }
            bitPos = end;
            float t = static_cast<float>(v / maxV);
            t = decode[2 * o] + t * (decode[2 * o + 1] - decode[2 * o]);
            mSamples.push_back(t);
        }
    }

    int inputCount() const override { return mIn; }
    int outputCount() const override { return mOut; }

    void evaluate(const float *in, float *out) const override
    {
        if (mIn <= 0 || mSamples.empty()) {
            for (int o = 0; o < mOut; ++o)
                out[o] = 0.f;
            return;
        }
        float frac[kMaxIn];
        int base[kMaxIn];
        int stride[kMaxIn];
        for (int d = 0; d < mIn; ++d) {
            float v = clampToDomain(mDomain, d, in[d]);
            float lo = mDomain.size() >= static_cast<size_t>(2 * d + 2) ? mDomain[2 * d] : 0.f;
            float hi = mDomain.size() >= static_cast<size_t>(2 * d + 2) ? mDomain[2 * d + 1] : 1.f;
            float t = hi > lo ? (v - lo) / (hi - lo) : 0.f;
            float pos = std::clamp(t, 0.f, 1.f) * static_cast<float>(mSizes[d] - 1);
            base[d] = std::min(static_cast<int>(pos), mSizes[d] - 1);
            frac[d] = pos - static_cast<float>(base[d]);
        }
        stride[mIn - 1] = 1;
        for (int d = mIn - 2; d >= 0; --d)
            stride[d] = stride[d + 1] * mSizes[d + 1];

        const int corners = 1 << mIn;
        for (int o = 0; o < mOut; ++o) {
            double acc = 0;
            for (int corner = 0; corner < corners; ++corner) {
                double w = 1;
                int index = 0;
                for (int d = 0; d < mIn; ++d) {
                    bool up = (corner >> d) & 1;
                    w *= up ? frac[d] : (1.f - frac[d]);
                    index += (base[d] + (up ? 1 : 0)) * stride[d];
                }
                size_t si = static_cast<size_t>(index) * mOut + static_cast<size_t>(o);
                if (si < mSamples.size())
                    acc += w * mSamples[si];
            }
            out[o] = static_cast<float>(acc);
        }
    }
};

// ---------- 函数：type 2 指数插值 ----------
class ExponentialFunction final : public PdfFunction {
    int mOut = 1;
    float mC0[4] = {0.f, 0.f, 0.f, 0.f};
    float mC1[4] = {1.f, 1.f, 1.f, 1.f};
    float mN = 1.f;
    std::vector<float> mDomain;

public:
    explicit ExponentialFunction(const PdfDict *d)
    {
        if (!d)
            return;
        auto readVec = [&](const char *key, float *dst) -> int {
            if (const PdfVar *v = dictGet(d, key)) {
                if (auto arr = varAsArray(*v)) {
                    int n = static_cast<int>(std::min<size_t>(arr->items.size(), 4));
                    for (int i = 0; i < n; ++i)
                        dst[i] = static_cast<float>(varNumber(arr->items[static_cast<size_t>(i)], 0));
                    return static_cast<int>(arr->items.size());
                }
            }
            return -1;
        };
        int n0 = readVec("C0", mC0);
        int n1 = readVec("C1", mC1);
        mOut = n0 > 0 ? n0 : (n1 > 0 ? n1 : 1);
        mOut = std::clamp(mOut, 1, 4);
        mN = static_cast<float>(dictNumber(d, "N", 1));
        readNumberPairs(d, "Domain", mDomain);
    }

    int inputCount() const override { return 1; }
    int outputCount() const override { return mOut; }

    void evaluate(const float *in, float *out) const override
    {
        float v = clampToDomain(mDomain, 0, in[0]);
        float lo = mDomain.size() >= 2 ? mDomain[0] : 0.f;
        float hi = mDomain.size() >= 2 ? mDomain[1] : 1.f;
        float t = hi > lo ? (v - lo) / (hi - lo) : 0.f;
        t = std::clamp(t, 0.f, 1.f);
        float p = (mN == 1.f) ? t : std::pow(t, mN);
        for (int i = 0; i < mOut; ++i)
            out[i] = mC0[i] + p * (mC1[i] - mC0[i]);
    }
};

// ---------- 函数：type 3 拼接 ----------
// 输入按 /Bounds 分段，段内先经 /Encode 映射到子函数的定义域，再求子函数
class StackingFunction final : public PdfFunction {
    std::vector<std::shared_ptr<PdfFunction>> mFns;
    std::vector<float> mBounds;
    std::vector<float> mEncode;
    std::vector<float> mDomain;
    int mOut = 0;

public:
    StackingFunction(DocumentCtx *ctx, const PdfDict *d)
    {
        if (!d)
            return;
        if (const PdfVar *fv = dictGet(d, "Functions")) {
            PdfVar f = ctx->resolve(*fv);
            if (auto arr = varAsArray(f)) {
                for (auto &e : arr->items) {
                    if (auto fn = PdfFunction::resolve(ctx, e)) {
                        mFns.push_back(fn);
                        mOut = std::max(mOut, fn->outputCount());
                    }
                }
            }
        }
        readNumberPairs(d, "Bounds", mBounds);
        readNumberPairs(d, "Encode", mEncode);
        readNumberPairs(d, "Domain", mDomain);
    }

    int inputCount() const override { return 1; }
    int outputCount() const override { return mOut; }

    void evaluate(const float *in, float *out) const override
    {
        for (int i = 0; i < mOut; ++i)
            out[i] = 0.f;
        if (mFns.empty())
            return;
        float x = clampToDomain(mDomain, 0, in[0]);
        float dLo = mDomain.size() >= 2 ? std::min(mDomain[0], mDomain[1]) : 0.f;
        float dHi = mDomain.size() >= 2 ? std::max(mDomain[0], mDomain[1]) : 1.f;

        // 定位段：[dLo, b0), [b0, b1), ..., [b_{k-1}, dHi]
        size_t k = 0;
        while (k < mBounds.size() && k + 1 < mFns.size() && x > mBounds[k])
            ++k;
        float lo = k == 0 ? dLo : mBounds[k - 1];
        float hi = k < mBounds.size() ? mBounds[k] : dHi;
        float e0 = 2 * k < mEncode.size() ? mEncode[2 * k] : 0.f;
        float e1 = 2 * k + 1 < mEncode.size() ? mEncode[2 * k + 1] : 1.f;
        float t = hi > lo ? e0 + (x - lo) / (hi - lo) * (e1 - e0) : e0;
        float sub[4] = {0.f, 0.f, 0.f, 0.f};
        mFns[k]->evaluate(&t, sub);
        for (int i = 0; i < mOut; ++i)
            out[i] = sub[i];
    }
};

// ---------- 函数：type 4 PostScript 计算器 ----------
// PDF 32000-1 7.10.5 定义的 PostScript 子集：栈式求值，含过程块 { } 与 if / ifelse
class PostScriptFunction final : public PdfFunction {
    struct Item {
        enum class Kind { Num, Name, Block, Array };
        Kind kind = Kind::Num;
        float num = 0.f;
        std::string name;
        std::vector<Item> items; // Block / Array 的子项
    };

    std::vector<Item> mProg;
    int mIn = 1;
    int mOut = 1;
    std::vector<float> mDomain;
    std::vector<float> mRange;

    // 词法：空白与括号分隔
    static std::vector<std::string> tokenize(const std::string &src)
    {
        std::vector<std::string> toks;
        std::string cur;
        auto flush = [&]() {
            if (!cur.empty()) {
                toks.push_back(cur);
                cur.clear();
            }
        };
        for (char ch : src) {
            if (ch == '{' || ch == '}' || ch == '[' || ch == ']') {
                flush();
                toks.push_back(std::string(1, ch));
            } else if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f'
                       || ch == '\0' || ch == '%' || ch == '<' || ch == '>' || ch == '('
                       || ch == ')') {
                flush();
            } else {
                cur.push_back(ch);
            }
        }
        flush();
        return toks;
    }

    // 递归解析；close 为本层的结束括号。嵌套深度封顶：超深嵌套的过程体丢弃，
    // 只推进到本层的配对括号（防畸形输入撑爆调用栈）
    static void parseTokens(const std::vector<std::string> &toks, size_t &i, char close,
                            std::vector<Item> &out, int depth = 0)
    {
        if (depth > 64) {
            int nested = 0;
            while (i < toks.size()) {
                const std::string &t = toks[i++];
                if (t.size() != 1)
                    continue;
                if (t[0] == '{' || t[0] == '[') {
                    ++nested;
                } else if (t[0] == '}' || t[0] == ']') {
                    if (nested == 0)
                        return;
                    --nested;
                }
            }
            return;
        }
        while (i < toks.size()) {
            const std::string &t = toks[i];
            if (t.size() == 1 && (t[0] == '}' || t[0] == ']')) {
                bool matched = (t[0] == close);
                ++i;
                if (matched)
                    return;
                continue; // 不配对的括号跳过
            }
            if (t.size() == 1 && (t[0] == '{' || t[0] == '[')) {
                Item blk;
                blk.kind = t[0] == '{' ? Item::Kind::Block : Item::Kind::Array;
                ++i;
                parseTokens(toks, i, t[0] == '{' ? '}' : ']', blk.items, depth + 1);
                out.push_back(std::move(blk));
                continue;
            }
            Item it;
            char *end = nullptr;
            double v = std::strtod(t.c_str(), &end);
            if (!t.empty() && end && *end == '\0') {
                it.kind = Item::Kind::Num;
                it.num = static_cast<float>(v);
            } else {
                it.kind = Item::Kind::Name;
                it.name = t;
            }
            out.push_back(std::move(it));
            ++i;
        }
    }

    static bool truthy(const std::vector<Item> &st, size_t idx)
    {
        return idx < st.size() && st[idx].kind == Item::Kind::Num && st[idx].num != 0.f;
    }

    // 执行过程；栈容量封顶，递归深度封顶（防畸形输入）
    static void exec(const std::vector<Item> &prog, std::vector<Item> &st, int depth)
    {
        if (depth > 32)
            return;
        constexpr size_t kMaxStack = 96;
        auto push = [&](float v) {
            if (st.size() < kMaxStack)
                st.push_back(Item{Item::Kind::Num, v, {}, {}});
        };
        auto pop = [&](float &v) -> bool {
            if (st.empty())
                return false;
            v = st.back().kind == Item::Kind::Num ? st.back().num : 0.f;
            st.pop_back();
            return true;
        };
        for (const Item &it : prog) {
            if (it.kind == Item::Kind::Num || it.kind == Item::Kind::Block
                || it.kind == Item::Kind::Array) {
                if (st.size() < kMaxStack)
                    st.push_back(it);
                continue;
            }
            const std::string &op = it.name;
            float a = 0.f, b = 0.f, c = 0.f;
            if (op == "if" || op == "ifelse") {
                size_t need = op == "if" ? 2 : 3;
                if (st.size() < need) {
                    st.clear();
                    continue;
                }
                Item blkT = st[st.size() - (op == "if" ? 1 : 2)];
                Item blkF = op == "if" ? Item{} : st.back();
                Item cond = st[st.size() - need];
                st.resize(st.size() - need);
                if (cond.kind != Item::Kind::Num) {
                    continue;
                }
                if (cond.num != 0.f) {
                    if (blkT.kind == Item::Kind::Block)
                        exec(blkT.items, st, depth + 1);
                } else if (op == "ifelse" && blkF.kind == Item::Kind::Block) {
                    exec(blkF.items, st, depth + 1);
                }
                continue;
            }
            if (op == "true" || op == "false") {
                push(op == "true" ? 1.f : 0.f);
                continue;
            }
            if (op == "dup") {
                if (!st.empty() && st.size() < kMaxStack)
                    st.push_back(st.back());
                continue;
            }
            if (op == "exch") {
                if (st.size() >= 2)
                    std::swap(st[st.size() - 1], st[st.size() - 2]);
                continue;
            }
            if (op == "pop") {
                if (!st.empty())
                    st.pop_back();
                continue;
            }
            if (op == "copy") {
                float n = 0.f;
                if (pop(n) && n >= 1.f) {
                    size_t count = std::min<size_t>(static_cast<size_t>(n), st.size());
                    size_t base = st.size() - count;
                    for (size_t i = 0; i < count && st.size() < kMaxStack; ++i)
                        st.push_back(st[base + i]);
                }
                continue;
            }
            if (op == "index") {
                float n = 0.f;
                if (pop(n) && n >= 0.f && static_cast<size_t>(n) < st.size())
                    st.push_back(st[st.size() - 1 - static_cast<size_t>(n)]);
                continue;
            }
            if (op == "roll") {
                float j = 0.f, n = 0.f;
                bool okJ = pop(j);
                bool okN = pop(n);
                if (okJ && okN && n >= 1.f) {
                    size_t count = std::min<size_t>(static_cast<size_t>(n), st.size());
                    long steps = static_cast<long>(j) % static_cast<long>(count);
                    if (steps < 0)
                        steps += static_cast<long>(count);
                    std::rotate(st.begin() + static_cast<long>(st.size() - count),
                                st.begin() + static_cast<long>(st.size() - count + steps), st.end());
                }
                continue;
            }
            // 二元运算
            bool binary = op == "add" || op == "sub" || op == "mul" || op == "div" || op == "idiv"
                          || op == "min" || op == "max" || op == "atan" || op == "eq"
                          || op == "ne" || op == "gt" || op == "lt" || op == "ge" || op == "le"
                          || op == "and" || op == "or" || op == "xor";
            if (binary) {
                if (!pop(b) || !pop(a))
                    continue;
                float r = 0.f;
                if (op == "add") r = a + b;
                else if (op == "sub") r = a - b;
                else if (op == "mul") r = a * b;
                else if (op == "div" || op == "idiv") r = (b == 0.f) ? 0.f : a / b;
                else if (op == "min") r = std::min(a, b);
                else if (op == "max") r = std::max(a, b);
                else if (op == "atan") r = (a == 0.f && b == 0.f) ? 0.f
                                              : static_cast<float>(std::atan2(b, a) * 180.0 / 3.141592653589793);
                else if (op == "eq") r = a == b ? 1.f : 0.f;
                else if (op == "ne") r = a != b ? 1.f : 0.f;
                else if (op == "gt") r = a > b ? 1.f : 0.f;
                else if (op == "lt") r = a < b ? 1.f : 0.f;
                else if (op == "ge") r = a >= b ? 1.f : 0.f;
                else if (op == "le") r = a <= b ? 1.f : 0.f;
                else if (op == "and") r = (a != 0.f && b != 0.f) ? 1.f : 0.f;
                else if (op == "or") r = (a != 0.f || b != 0.f) ? 1.f : 0.f;
                else r = ((a != 0.f) != (b != 0.f)) ? 1.f : 0.f; // xor
                push(r);
                continue;
            }
            // 一元运算
            bool unary = op == "neg" || op == "abs" || op == "ceil" || op == "floor"
                         || op == "round" || op == "sqrt" || op == "exp" || op == "ln"
                         || op == "log" || op == "sin" || op == "cos" || op == "not";
            if (unary) {
                if (!pop(a))
                    continue;
                float r = 0.f;
                if (op == "neg") r = -a;
                else if (op == "abs") r = std::fabs(a);
                else if (op == "ceil") r = std::ceil(a);
                else if (op == "floor") r = std::floor(a);
                else if (op == "round") r = std::round(a);
                else if (op == "sqrt") r = a > 0.f ? std::sqrt(a) : 0.f;
                else if (op == "exp") r = std::exp(a);
                else if (op == "ln") r = a > 0.f ? std::log(a) : 0.f;
                else if (op == "log") r = a > 0.f ? std::log10(a) : 0.f;
                else if (op == "sin") r = static_cast<float>(std::sin(a * 3.141592653589793 / 180.0));
                else if (op == "cos") r = static_cast<float>(std::cos(a * 3.141592653589793 / 180.0));
                else r = a != 0.f ? 0.f : 1.f; // not
                push(r);
                continue;
            }
            (void)c;
            // 其余记号（mark / cleartomark / cvi / cvr 等）忽略
        }
    }

public:
    PostScriptFunction(DocumentCtx *ctx, const PdfDict *d, const StreamPayload *sp)
    {
        if (!d || !sp)
            return;
        readNumberPairs(d, "Domain", mDomain);
        readNumberPairs(d, "Range", mRange);
        mIn = mDomain.empty() ? 1 : static_cast<int>(mDomain.size() / 2);
        mIn = std::clamp(mIn, 1, 4);
        mOut = mRange.empty() ? 1 : static_cast<int>(mRange.size() / 2);
        mOut = std::clamp(mOut, 1, 4);

        std::vector<uint8_t> data;
        decodeStreamBytes(ctx, *sp, data);
        std::vector<std::string> toks =
            tokenize(std::string(reinterpret_cast<const char *>(data.data()), data.size()));
        size_t i = 0;
        parseTokens(toks, i, 0, mProg);
        // 函数体整体是一对花括号包着的过程：最外层的过程块就是要执行的程序，
        // 不能当作数据压栈。取其内容，其后若有残余记号接在后面
        if (!mProg.empty() && mProg[0].kind == Item::Kind::Block) {
            std::vector<Item> body = mProg[0].items;
            body.insert(body.end(), std::make_move_iterator(mProg.begin() + 1),
                        std::make_move_iterator(mProg.end()));
            mProg = std::move(body);
        }
    }

    int inputCount() const override { return mIn; }
    int outputCount() const override { return mOut; }

    void evaluate(const float *in, float *out) const override
    {
        std::vector<Item> st;
        st.reserve(16);
        for (int i = 0; i < mIn; ++i)
            st.push_back(Item{Item::Kind::Num, clampToDomain(mDomain, i, in[i]), {}, {}});
        exec(mProg, st, 0);
        // 取栈顶 mOut 个作为输出（保持顺序）
        for (int o = 0; o < mOut; ++o) {
            size_t idx = st.size() >= static_cast<size_t>(mOut)
                             ? st.size() - static_cast<size_t>(mOut) + static_cast<size_t>(o)
                             : static_cast<size_t>(-1);
            out[o] = (idx < st.size() && st[idx].kind == Item::Kind::Num) ? st[idx].num : 0.f;
        }
        clampToRange(mRange, mOut, out);
    }
};

} // namespace

ColorSpace::~ColorSpace() = default;

void ColorSpace::sampleRange(int, float *lo, float *hi) const
{
    *lo = 0.f;
    *hi = 1.f;
}

void ColorSpace::sampleToComps(const uint8_t *bytes, int count, float *comps) const
{
    for (int c = 0; c < count; ++c) {
        float lo, hi;
        sampleRange(c, &lo, &hi);
        comps[c] = lo + (static_cast<float>(bytes[c]) / 255.f) * (hi - lo);
    }
}

void ColorSpace::samplesToRgb(const uint8_t *src, size_t pixelCount,
                              std::vector<uint8_t> &rgb) const
{
    rgb.resize(pixelCount * 3);
    const int nc = std::min(components(), 4);
    float comps[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < pixelCount; ++i) {
        sampleToComps(src + i * static_cast<size_t>(nc), nc, comps);
        const Rgb8 v = toRgb(comps);
        rgb[i * 3] = v.r;
        rgb[i * 3 + 1] = v.g;
        rgb[i * 3 + 2] = v.b;
    }
}

std::shared_ptr<ColorSpace> ColorSpace::deviceGray()
{
    static auto inst = std::make_shared<GraySpace>();
    return inst;
}
std::shared_ptr<ColorSpace> ColorSpace::deviceRgb()
{
    static auto inst = std::make_shared<RgbSpace>();
    return inst;
}
std::shared_ptr<ColorSpace> ColorSpace::deviceCmyk()
{
    static auto inst = std::make_shared<CmykSpace>();
    return inst;
}

namespace {

// 数组形式的色彩空间（ICCBased / Cal* / Lab / Indexed / Separation / DeviceN）。
// cs 为已解析引用的数组。
std::shared_ptr<ColorSpace> resolveArraySpace(DocumentCtx *ctx, const PdfVar &cs)
{
    const PdfArray *arr = varAsArray(cs);
    if (!arr || arr->items.empty())
        return ColorSpace::deviceGray();
    auto item = [&](size_t i) { return ctx ? ctx->resolve(arr->items[i]) : arr->items[i]; };
    if (auto n = varAsName(arr->items[0])) {
        const std::string &fam = n->text;
        if (fam == "ICCBased") {
            if (arr->items.size() >= 2) {
                PdfVar v = item(1);
                StreamPayload *sp = varAsStream(v);
                if (sp) {
                    int n = static_cast<int>(dictInteger(&sp->dict, "N", 3));
                    auto space = iccFromStream(ctx, sp);
                    if (space && space->components() == n)
                        return space;
                    // 配置文件无效/不支持，或与 /N 不符：按分量数回退设备色彩空间
                    if (n == 1)
                        return ColorSpace::deviceGray();
                    if (n == 4)
                        return ColorSpace::deviceCmyk();
                    return ColorSpace::deviceRgb();
                }
            }
            return ColorSpace::deviceRgb();
        }
        if (fam == "CalGray")
            return std::make_shared<CalGraySpace>(varAsDict(item(1)));
        if (fam == "CalRGB")
            return std::make_shared<CalRgbSpace>(varAsDict(item(1)));
        if (fam == "Lab")
            return std::make_shared<LabSpace>(varAsDict(item(1)));
        if (fam == "Indexed" || fam == "I")
            return std::make_shared<IndexedSpace>(ctx, arr);
        if (fam == "Separation")
            return std::make_shared<TintSpace>(ctx, arr);
        if (fam == "DeviceN")
            return std::make_shared<TintSpace>(ctx, arr);
    }
    return ColorSpace::deviceGray();
}

} // namespace

std::shared_ptr<ColorSpace> ColorSpace::resolve(DocumentCtx *ctx, const PdfVar &csVar)
{
    // 取值可为间接引用（资源字典与数组元素均常见），先解析
    PdfVar resolved = ctx ? ctx->resolve(csVar) : csVar;
    if (auto n = varAsName(resolved)) {
        if (n->text == "DeviceGray" || n->text == "G")
            return deviceGray();
        if (n->text == "DeviceRGB" || n->text == "RGB")
            return deviceRgb();
        if (n->text == "DeviceCMYK" || n->text == "CMYK")
            return deviceCmyk();
        if (n->text == "Pattern")
            return deviceGray(); // Pattern 填充在内容层降级
        return deviceGray();
    }
    // 数组形式解析代价较高（ICC 建变换、索引色建调色板、着色空间解析函数），
    // 而内容流会反复引用同一对象：按源对象缓存
    if (ctx) {
        if (const std::shared_ptr<void> *hit =
                ctx->derivedFind(DocumentCtx::DerivedColorSpace, resolved))
            return std::static_pointer_cast<ColorSpace>(*hit);
    }
    std::shared_ptr<ColorSpace> space = resolveArraySpace(ctx, resolved);
    if (ctx)
        ctx->derivedStore(DocumentCtx::DerivedColorSpace, resolved, space);
    return space;
}

PdfFunction::~PdfFunction() = default;

std::shared_ptr<PdfFunction> PdfFunction::resolve(DocumentCtx *ctx, const PdfVar &fnVar)
{
    PdfVar v = ctx->resolve(fnVar);
    const PdfDict *d = varAsDict(v);
    StreamPayload *sp = varAsStream(v);
    if (!d && sp)
        d = &sp->dict;
    if (!d)
        return nullptr;
    switch (dictInteger(d, "FunctionType", -1)) {
    case 2:
        return std::make_shared<ExponentialFunction>(d);
    case 3:
        return std::make_shared<StackingFunction>(ctx, d);
    case 0:
        return sp ? std::make_shared<SampledFunction>(ctx, d, sp) : nullptr;
    case 4:
        return sp ? std::make_shared<PostScriptFunction>(ctx, d, sp) : nullptr;
    default:
        return nullptr;
    }
}

BlendMode blendModeFromName(const std::string &name)
{
    static const struct {
        const char *name;
        BlendMode mode;
    } table[] = {
        {"Multiply", BlendMode::Multiply},       {"Screen", BlendMode::Screen},
        {"Overlay", BlendMode::Overlay},         {"Darken", BlendMode::Darken},
        {"Lighten", BlendMode::Lighten},         {"ColorDodge", BlendMode::ColorDodge},
        {"ColorBurn", BlendMode::ColorBurn},     {"HardLight", BlendMode::HardLight},
        {"SoftLight", BlendMode::SoftLight},     {"Difference", BlendMode::Difference},
        {"Exclusion", BlendMode::Exclusion},     {"Hue", BlendMode::Hue},
        {"Saturation", BlendMode::Saturation},   {"Color", BlendMode::Color},
        {"Luminosity", BlendMode::Luminosity},
    };
    for (auto &e : table) {
        if (name == e.name)
            return e.mode;
    }
    return BlendMode::Normal;
}

} // namespace dpeng
