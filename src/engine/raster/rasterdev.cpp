// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// 光栅化实现：扫描线填充（4 子扫描线 AA）、描边转填充、字形位图贴图、
// 图像逆映射采样、轴向/径向渐变、剪裁掩码（像素中心采样）。

#include "rasterdev.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>

namespace dpeng {

namespace {

inline uint8_t mul255(uint8_t a, uint8_t b)
{
    return static_cast<uint8_t>((static_cast<uint16_t>(a) * b + 127) / 255);
}

// 同上的 32 位版本（合成快速路径用；a、b 均 ≤ 255）
inline uint32_t mul255w(uint32_t a, uint32_t b)
{
    return (a * b + 127) / 255;
}

struct EdgeSpan {
    float x0, y0, x1, y1; // 像素坐标（y0 < y1）
    int dir;
};

// 多边形变换 + 覆盖盒；边按 y 升序规范化
bool buildEdges(const std::vector<PathContour> &path, const Map2D &m, std::vector<EdgeSpan> &edges,
                Area *bounds)
{
    Area box = Area::invalid();
    for (const auto &contour : path) {
        if (contour.size() < 2)
            continue;
        for (size_t i = 0; i < contour.size(); ++i) {
            Vec2 a = m.apply(contour[i]);
            Vec2 b = m.apply(contour[(i + 1) % contour.size()]);
            box.expandTo(a);
            box.expandTo(b);
            if (a.y == b.y)
                continue;
            EdgeSpan e;
            if (a.y < b.y) {
                e.x0 = a.x; e.y0 = a.y; e.x1 = b.x; e.y1 = b.y; e.dir = 1;
            } else {
                e.x0 = b.x; e.y0 = b.y; e.x1 = a.x; e.y1 = a.y; e.dir = -1;
            }
            edges.push_back(e);
        }
    }
    *bounds = box;
    return !edges.empty() && box.isFinite();
}

// 轴对齐矩形填充的像素对齐：单条四点轮廓、变换后四边与坐标轴平行时，各边四舍五入到
// 像素边界，厚度不足 1 像素的维度撑到 1 像素（取中心所在的像素）。
// 单元格底色一类的填充由此得到清晰的边缘；用填充画出的细线与描边的画法观感一致。
// 命中时 out 为设备坐标下的矩形（其余属性同 src）。
bool snapRectFill(const FillCmd &src, const Map2D &m, FillCmd *out)
{
    if (src.path.size() != 1)
        return false;
    const PathContour &p = src.path[0];
    const size_t n = p.size();
    if (n < 4 || n > 5 || (n == 5 && !(p[4] == p[0])))
        return false;
    float xmin = 0, xmax = 0, ymin = 0, ymax = 0;
    Vec2 q[4];
    for (int i = 0; i < 4; ++i) {
        q[i] = m.apply(p[i]);
        if (i == 0) {
            xmin = xmax = q[i].x;
            ymin = ymax = q[i].y;
        } else {
            xmin = std::min(xmin, q[i].x);
            xmax = std::max(xmax, q[i].x);
            ymin = std::min(ymin, q[i].y);
            ymax = std::max(ymax, q[i].y);
        }
    }
    // 每个顶点都是四个角之一：四边与坐标轴平行
    for (int i = 0; i < 4; ++i) {
        if (!((q[i].x == xmin || q[i].x == xmax) && (q[i].y == ymin || q[i].y == ymax)))
            return false;
    }
    if (!(xmax > xmin) || !(ymax > ymin))
        return false;
    float l = static_cast<float>(std::lround(xmin)), r = static_cast<float>(std::lround(xmax));
    float t = static_cast<float>(std::lround(ymin)), b = static_cast<float>(std::lround(ymax));
    if (r <= l) {
        l = std::floor((xmin + xmax) * 0.5f);
        r = l + 1.f;
    }
    if (b <= t) {
        t = std::floor((ymin + ymax) * 0.5f);
        b = t + 1.f;
    }
    *out = FillCmd();
    out->ctm = src.ctm;
    out->color = src.color;
    out->alpha = src.alpha;
    out->blend = src.blend;
    out->path.resize(1);
    out->path[0] = PathContour{Vec2(l, t), Vec2(r, t), Vec2(r, b), Vec2(l, b)};
    return true;
}

// nonzero/evenodd 区段判定，对 [a,b) 像素跨度回调
template <typename Accum>
void emitSpans(const std::vector<std::pair<float, int>> &crossings, bool evenOdd, float x0f,
               float x1f, const Accum &accum)
{
    int wind = 0;
    float spanStart = 0;
    for (size_t i = 0; i < crossings.size(); ++i) {
        bool spanEnd = false;
        if (evenOdd) {
            if (i % 2 == 0)
                spanStart = crossings[i].first;
            else
                spanEnd = true;
        } else {
            int prevWind = wind;
            wind += crossings[i].second;
            if (prevWind == 0 && wind != 0)
                spanStart = crossings[i].first;
            else if (prevWind != 0 && wind == 0)
                spanEnd = true;
        }
        if (spanEnd) {
            float a = std::max(spanStart, x0f);
            float b = std::min(crossings[i].first, x1f);
            if (b > a)
                accum(a, b);
        }
    }
}

// 剪裁掩码：每个像素记剪裁区域盖住它的比例（0..255，纵向 4 条子扫描线、横向按精确长度）
void rasterizeMask(const std::vector<PathContour> &path, const Map2D &m, int w, int h,
                   bool evenOdd, std::vector<uint8_t> &mask)
{
    mask.assign(static_cast<size_t>(w) * h, 0);
    std::vector<EdgeSpan> edges;
    Area bounds;
    if (!buildEdges(path, m, edges, &bounds))
        return;
    const int y0 = std::max(0, static_cast<int>(std::floor(bounds.b)) - 1);
    const int y1 = std::min(h - 1, static_cast<int>(std::ceil(bounds.t)) + 1);
    const int x0 = std::max(0, static_cast<int>(std::floor(bounds.l)) - 1);
    const int x1 = std::min(w - 1, static_cast<int>(std::ceil(bounds.r)) + 1);
    if (x0 > x1 || y0 > y1)
        return;

    constexpr int kSub = 4;
    const float subY[kSub] = {0.125f, 0.375f, 0.625f, 0.875f};

    // 轴对齐的矩形（表单、图案的包围盒剪裁都是）：每行各条子扫描线与左右两条边的交点相同，
    // 一个像素的覆盖只取决于有几条子扫描线落在上下边之间。按左右边直接写出，夹在两边
    // 之间整段像素的覆盖相同；结果与下面的通用算法逐字节相同。整页大小的剪裁框原来要
    // 逐行逐条扫描线求交，一个就是三百多万次内层运算
    if (path.size() == 1) {
        const PathContour &contour = path[0];
        const size_t n = contour.size();
        if (n == 4 || (n == 5 && contour[4] == contour[0])) {
            Vec2 q[4];
            float xmin = 0, xmax = 0, ymin = 0, ymax = 0;
            for (int i = 0; i < 4; ++i) {
                q[i] = m.apply(contour[i]);
                if (i == 0) {
                    xmin = xmax = q[i].x;
                    ymin = ymax = q[i].y;
                } else {
                    xmin = std::min(xmin, q[i].x);
                    xmax = std::max(xmax, q[i].x);
                    ymin = std::min(ymin, q[i].y);
                    ymax = std::max(ymax, q[i].y);
                }
            }
            bool rect = xmax > xmin && ymax > ymin;
            for (int i = 0; rect && i < 4; ++i) {
                // 顶点都是四个角之一，每条边恰与一条坐标轴平行（交叉的顶点顺序是两个三角形）
                const Vec2 &a = q[i], &b = q[(i + 1) % 4];
                rect = (a.x == xmin || a.x == xmax) && (a.y == ymin || a.y == ymax)
                       && ((a.x == b.x) != (a.y == b.y));
            }
            if (rect) {
                const float spanA = std::max(xmin, static_cast<float>(x0));
                const float spanB = std::min(xmax, static_cast<float>(x1 + 1));
                if (spanB > spanA) {
                    const int px0 = std::max(x0, static_cast<int>(std::floor(spanA)));
                    const int px1 = std::min(x1, static_cast<int>(std::ceil(spanB)) - 1);
                    for (int py = y0; py <= y1; ++py) {
                        int inside = 0; // 落在上下边之间的子扫描线数
                        for (int sub = 0; sub < kSub; ++sub)
                            if (py + subY[sub] >= ymin && py + subY[sub] < ymax)
                                ++inside;
                        if (!inside)
                            continue;
                        auto coverOf = [&](int px) {
                            const float d = std::min(spanB, px + 1.f) - std::max(spanA, static_cast<float>(px));
                            float c = 0.f;
                            for (int k = 0; k < inside; ++k)
                                c += d / kSub;
                            return c > 0.f ? (c >= 1.f ? 255 : static_cast<int>(c * 255.f + 0.5f)) : 0;
                        };
                        uint8_t *row = mask.data() + static_cast<size_t>(py) * w;
                        const int full0 = std::max(px0, static_cast<int>(std::ceil(spanA)));
                        const int full1 = std::min(px1 + 1, static_cast<int>(std::floor(spanB)));
                        for (int px = px0; px < full0; ++px)
                            if (const int v = coverOf(px))
                                row[px] = static_cast<uint8_t>(v);
                        for (int px = full1; px <= px1; ++px)
                            if (const int v = coverOf(px))
                                row[px] = static_cast<uint8_t>(v);
                        if (full1 > full0) {
                            if (const int v = coverOf(full0))
                                std::memset(row + full0, v, static_cast<size_t>(full1 - full0));
                        }
                    }
                }
                return;
            }
        }
    }

    std::vector<std::pair<float, int>> crossings;
    std::vector<float> cover;
    for (int py = y0; py <= y1; ++py) {
        cover.assign(static_cast<size_t>(x1 - x0) + 1, 0.f);
        for (int sub = 0; sub < kSub; ++sub) {
            const float sy = py + subY[sub];
            crossings.clear();
            for (auto &e : edges) {
                if (sy >= e.y0 && sy < e.y1) {
                    float t = (sy - e.y0) / (e.y1 - e.y0);
                    crossings.emplace_back(e.x0 + t * (e.x1 - e.x0), e.dir);
                }
            }
            if (crossings.empty())
                continue;
            std::sort(crossings.begin(), crossings.end(),
                      [](auto &a, auto &b) { return a.first < b.first; });
            emitSpans(crossings, evenOdd, static_cast<float>(x0), static_cast<float>(x1 + 1),
                      [&](float a, float b) {
                          const int from = std::max(x0, static_cast<int>(std::floor(a)));
                          const int to = std::min(x1, static_cast<int>(std::ceil(b)) - 1);
                          for (int px = from; px <= to; ++px) {
                              const float c = std::min(b, px + 1.f) - std::max(a, static_cast<float>(px));
                              if (c > 0.f)
                                  cover[static_cast<size_t>(px - x0)] += c / kSub;
                          }
                      });
        }
        for (int px = x0; px <= x1; ++px) {
            const float c = cover[static_cast<size_t>(px - x0)];
            if (c > 0.f)
                mask[static_cast<size_t>(py) * w + px] =
                    static_cast<uint8_t>(c >= 1.f ? 255 : c * 255.f + 0.5f);
        }
    }
}

} // namespace

namespace {

// 可分离混合函数 B(Cb, Cs)（ISO 32000-1 表 104）；Cb 背景色、Cs 源色，0..1
inline float sepBlend(BlendMode m, float cb, float cs)
{
    switch (m) {
    case BlendMode::Multiply: return cb * cs;
    case BlendMode::Screen: return cb + cs - cb * cs;
    case BlendMode::Overlay:
        return cb <= 0.5f ? cb * cs * 2.f : 2.f * (cb + cs - cb * cs) - 1.f;
    case BlendMode::Darken: return std::min(cb, cs);
    case BlendMode::Lighten: return std::max(cb, cs);
    case BlendMode::ColorDodge:
        if (cb <= 0.f)
            return 0.f;
        return cs >= 1.f ? 1.f : std::min(1.f, cb / (1.f - cs));
    case BlendMode::ColorBurn:
        if (cb >= 1.f)
            return 1.f;
        return cs <= 0.f ? 0.f : 1.f - std::min(1.f, (1.f - cb) / cs);
    case BlendMode::HardLight:
        return cs <= 0.5f ? cb * cs * 2.f : 2.f * (cb + cs - cb * cs) - 1.f;
    case BlendMode::SoftLight:
        if (cs <= 0.5f)
            return cb - (1.f - 2.f * cs) * cb * (1.f - cb);
        return cb + (2.f * cs - 1.f) * ((cb <= 0.25f ? ((16.f * cb - 12.f) * cb + 4.f) * cb
                                                       : std::sqrt(cb))
                                        - cb);
    case BlendMode::Difference: return std::fabs(cb - cs);
    case BlendMode::Exclusion: return cb + cs - 2.f * cb * cs;
    default: return cs;
    }
}

inline float lumOf(float r, float g, float b)
{
    return 0.3f * r + 0.59f * g + 0.11f * b;
}

inline float satOf(float r, float g, float b)
{
    return std::max(r, std::max(g, b)) - std::min(r, std::min(g, b));
}

// 把颜色限制到 0..1 且保持亮度（ISO 32000-1 11.3.5.2 ClipColor）
inline void clipColor(float &r, float &g, float &b)
{
    float l = lumOf(r, g, b);
    float n = std::min(r, std::min(g, b));
    float x = std::max(r, std::max(g, b));
    if (n < 0.f) {
        r = l + (r - l) * l / (l - n);
        g = l + (g - l) * l / (l - n);
        b = l + (b - l) * l / (l - n);
    }
    if (x > 1.f) {
        r = l + (r - l) * (1.f - l) / (x - l);
        g = l + (g - l) * (1.f - l) / (x - l);
        b = l + (b - l) * (1.f - l) / (x - l);
    }
}

inline void setLum(float &r, float &g, float &b, float l)
{
    float d = l - lumOf(r, g, b);
    r += d;
    g += d;
    b += d;
    clipColor(r, g, b);
}

inline void setSat(float &r, float &g, float &b, float s)
{
    // 按分量大小分别缩放：最小→0，最大→s，居中者按比例
    float mn = std::min(r, std::min(g, b));
    float mx = std::max(r, std::max(g, b));
    if (mx <= mn) {
        r = g = b = 0.f;
        return;
    }
    auto scale = [&](float v) -> float { return v <= mn ? 0.f : (v >= mx ? s : (v - mn) * s / (mx - mn)); };
    float nr = scale(r), ng = scale(g), nb = scale(b);
    r = nr;
    g = ng;
    b = nb;
}

// 混合 + SourceOver 合成（非预乘，各分量 0..1）。
// 背景：dr dg db da；源：sr sg sb sa；输出 or og ob oa。
void composite(float dr, float dg, float db, float da, float sr, float sg, float sb, float sa,
               BlendMode mode, float *out)
{
    float cr = sr, cg = sg, cb = sb; // 合成色 Cs'
    if (mode != BlendMode::Normal && da > 1e-6f) {
        float br = sr, bg = sg, bb = sb; // 混合函数 B(Cb, Cs)
        if (mode == BlendMode::Hue) {
            setSat(br, bg, bb, satOf(dr, dg, db));
            setLum(br, bg, bb, lumOf(dr, dg, db));
        } else if (mode == BlendMode::Saturation) {
            br = dr;
            bg = dg;
            bb = db;
            setSat(br, bg, bb, satOf(sr, sg, sb));
            setLum(br, bg, bb, lumOf(dr, dg, db));
        } else if (mode == BlendMode::Color) {
            setLum(br, bg, bb, lumOf(dr, dg, db));
        } else if (mode == BlendMode::Luminosity) {
            br = dr;
            bg = dg;
            bb = db;
            setLum(br, bg, bb, lumOf(sr, sg, sb));
        } else {
            br = sepBlend(mode, dr, sr);
            bg = sepBlend(mode, dg, sg);
            bb = sepBlend(mode, db, sb);
        }
        // 背景越透明，混合色越接近源色：Cr = (1 − αb)·Cs + αb·B
        cr = sr + (br - sr) * da;
        cg = sg + (bg - sg) * da;
        cb = sb + (bb - sb) * da;
    }
    float oa = sa + da * (1.f - sa);
    if (oa < 1e-6f) {
        out[0] = out[1] = out[2] = out[3] = 0.f;
        return;
    }
    float k = da * (1.f - sa) / oa;
    out[0] = cr * sa / oa + dr * k;
    out[1] = cg * sa / oa + dg * k;
    out[2] = cb * sa / oa + db * k;
    out[3] = oa;
}

} // namespace

void RasterDevice::blendPixel(uint8_t *dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa,
                              BlendMode mode)
{
    if (sa == 0)
        return;

    if (mTouch) {
        const size_t p = static_cast<size_t>(dst - mTouchBase) >> 2;
        const int ty = static_cast<int>(p / mTouchRow), tx = static_cast<int>(p % mTouchRow);
        mTouch[p] = 1;
        if (tx < mTouchX0)
            mTouchX0 = tx;
        if (tx > mTouchX1)
            mTouchX1 = tx;
        if (ty < mTouchY0)
            mTouchY0 = ty;
        if (ty > mTouchY1)
            mTouchY1 = ty;
    }

    const uint32_t db = dst[0], dg = dst[1], dr = dst[2], da = dst[3];
    if (da == 0) {
        // 背景透明：没有可与之混合的颜色，任何混合模式下结果都是源色
        dst[0] = sb;
        dst[1] = sg;
        dst[2] = sr;
        dst[3] = sa;
        return;
    }

    // 整数快速路径（逐像素调用的热点）。页面画布恒不透明，透明离屏画布的已覆盖区域
    // 亦然：此时合成简化为 混合色×sa + 背景×(1−sa)，无需除法。
    // 半透明背景、以及非线性较强的混合模式走通用浮点路径。
    uint32_t cr, cg, cb;
    bool simple = true;
    switch (mode) {
    case BlendMode::Normal:
        cr = sr;
        cg = sg;
        cb = sb;
        break;
    case BlendMode::Multiply:
        cr = mul255w(dr, sr);
        cg = mul255w(dg, sg);
        cb = mul255w(db, sb);
        break;
    case BlendMode::Screen:
        cr = dr + sr - mul255w(dr, sr);
        cg = dg + sg - mul255w(dg, sg);
        cb = db + sb - mul255w(db, sb);
        break;
    case BlendMode::Darken:
        cr = std::min(dr, uint32_t(sr));
        cg = std::min(dg, uint32_t(sg));
        cb = std::min(db, uint32_t(sb));
        break;
    case BlendMode::Lighten:
        cr = std::max(dr, uint32_t(sr));
        cg = std::max(dg, uint32_t(sg));
        cb = std::max(db, uint32_t(sb));
        break;
    case BlendMode::Difference:
        cr = dr > sr ? dr - sr : sr - dr;
        cg = dg > sg ? dg - sg : sg - dg;
        cb = db > sb ? db - sb : sb - db;
        break;
    case BlendMode::Exclusion:
        cr = dr + sr - 2 * mul255w(dr, sr);
        cg = dg + sg - 2 * mul255w(dg, sg);
        cb = db + sb - 2 * mul255w(db, sb);
        break;
    case BlendMode::HardLight:
        // Cs ≤ 0.5：正片叠底；否则：滤色（2Cs − 1）
        if (sr <= 127) {
            cr = mul255w(dr, 2u * sr);
            cg = mul255w(dg, 2u * sg);
            cb = mul255w(db, 2u * sb);
        } else {
            cr = dr + (2u * sr - 255u) - mul255w(dr, 2u * sr - 255u);
            cg = dg + (2u * sg - 255u) - mul255w(dg, 2u * sg - 255u);
            cb = db + (2u * sb - 255u) - mul255w(db, 2u * sb - 255u);
        }
        break;
    default:
        simple = false;
        break;
    }
    if (simple) {
        if (sa == 255 && da == 255) {
            dst[0] = static_cast<uint8_t>(std::min<uint32_t>(cb, 255));
            dst[1] = static_cast<uint8_t>(std::min<uint32_t>(cg, 255));
            dst[2] = static_cast<uint8_t>(std::min<uint32_t>(cr, 255));
            dst[3] = 255;
            return;
        }
        if (da == 255) {
            const uint32_t ia = 255u - sa;
            dst[0] = static_cast<uint8_t>(mul255w(cb, sa) + mul255w(db, ia));
            dst[1] = static_cast<uint8_t>(mul255w(cg, sa) + mul255w(dg, ia));
            dst[2] = static_cast<uint8_t>(mul255w(cr, sa) + mul255w(dr, ia));
            return;
        }
    }

    float out[4];
    composite(dr / 255.f, dg / 255.f, db / 255.f, da / 255.f, sr / 255.f, sg / 255.f, sb / 255.f,
              sa / 255.f, mode, out);
    dst[0] = static_cast<uint8_t>(std::lround(out[2] * 255.f));
    dst[1] = static_cast<uint8_t>(std::lround(out[1] * 255.f));
    dst[2] = static_cast<uint8_t>(std::lround(out[0] * 255.f));
    dst[3] = static_cast<uint8_t>(std::lround(out[3] * 255.f));
}

float RasterDevice::pixelCoverage(int px, int py) const
{
    size_t idx = static_cast<size_t>(py) * mGate.width + px;
    float cover = 1.f;
    if (mGate.clipMasks) {
        for (const auto &m : *mGate.clipMasks) {
            if (idx >= m.size())
                return 0.f;
            const uint32_t v = m[idx];
            if (!v)
                return 0.f;
            if (v != 255)
                cover *= v / 255.f; // 剪裁边缘的抗锯齿：按盖住的比例
        }
    }
    if (mGate.softMask) {
        if (idx >= mGate.softMask->size())
            return 0.f;
        return (*mGate.softMask)[idx] / 255.f * cover;
    }
    return cover;
}

void RasterDevice::render(const DrawList &list, PixelBuffer &buf, const Map2D &pageMatrix)
{
    std::vector<std::vector<uint8_t>> clipMasks; // 每层剪裁独立掩码（0/255），取交集
    std::vector<std::vector<uint8_t>> softMasks; // 软蒙版栈（0..255），仅栈顶生效
    run(list, buf, pageMatrix, clipMasks, softMasks);
    mGate.clipMasks = nullptr;
    mGate.softMask = nullptr;
}

void RasterDevice::run(const DrawList &list, PixelBuffer &buf, const Map2D &pageMatrix,
                       std::vector<std::vector<uint8_t>> &clipMasks,
                       std::vector<std::vector<uint8_t>> &softMasks)
{
    std::vector<uint8_t> tmpMask;

    // 容器增删后同步遮蔽门（vector 扩容会使元素地址失效）
    auto syncGate = [&]() {
        mGate.clipMasks = &clipMasks;
        // 空掩码表示 /SMask /None：不遮蔽
        mGate.softMask = (softMasks.empty() || softMasks.back().empty()) ? nullptr
                         : &softMasks.back();
        mGate.width = buf.width();
    };

    for (auto &cmd : list.items) {
        syncGate();
        if (auto c = dynamic_cast<const ClipPushCmd *>(cmd.get())) {
            rasterizeMask(c->path, pageMatrix * c->ctm, buf.width(), buf.height(), c->evenOdd,
                          tmpMask);
            clipMasks.push_back(std::move(tmpMask));
            tmpMask.clear();
            continue;
        }
        if (dynamic_cast<const ClipPopCmd *>(cmd.get())) {
            if (!clipMasks.empty())
                clipMasks.pop_back();
            continue;
        }
        if (auto c = dynamic_cast<const StrokeClipCmd *>(cmd.get())) {
            // 描边轮廓画到透明画布上，各像素的不透明度就是它被描边盖住的比例；作为一层剪裁。
            // 已有的剪裁照常约束这次描边；软蒙版留给随后的图案命令自己去乘，免得乘两遍
            PixelBuffer off;
            off.allocate(buf.width(), buf.height()); // 清零 = 透明
            StrokeCmd stroke = c->stroke;
            stroke.alpha = 1.f;
            stroke.blend = BlendMode::Normal;
            const std::vector<uint8_t> *soft = mGate.softMask;
            mGate.softMask = nullptr;
            drawStroke(stroke, pageMatrix * c->ctm, off);
            mGate.softMask = soft;
            std::vector<uint8_t> mask(static_cast<size_t>(buf.width()) * buf.height());
            const uint8_t *src = off.data();
            for (size_t i = 0; i < mask.size(); ++i, src += 4)
                mask[i] = src[3];
            clipMasks.push_back(std::move(mask));
            continue;
        }
        if (auto c = dynamic_cast<const ImageClipCmd *>(cmd.get())) {
            // 掩码画到透明画布上（不透明的白色），各像素的不透明度就是掩码；作为一层剪裁。
            // 软蒙版同样留给随后的图案命令
            PixelBuffer off;
            off.allocate(buf.width(), buf.height()); // 清零 = 透明
            ImageCmd image = c->image;
            image.stencilColor = Rgb8{255, 255, 255};
            image.alpha = 1.f;
            image.blend = BlendMode::Normal;
            const std::vector<uint8_t> *soft = mGate.softMask;
            mGate.softMask = nullptr;
            drawImage(image, pageMatrix * c->ctm, off);
            mGate.softMask = soft;
            std::vector<uint8_t> mask(static_cast<size_t>(buf.width()) * buf.height());
            const uint8_t *src = off.data();
            for (size_t i = 0; i < mask.size(); ++i, src += 4)
                mask[i] = src[3];
            clipMasks.push_back(std::move(mask));
            continue;
        }
        if (auto c = dynamic_cast<const SoftMaskPushCmd *>(cmd.get())) {
            std::vector<uint8_t> mask;
            if (c->group) {
                // 蒙版组画到透明离屏画布，再取亮度（× 不透明度）或不透明度
                PixelBuffer off;
                off.allocate(buf.width(), buf.height()); // 清零 = 透明
                RasterDevice groupDev;
                groupDev.render(*c->group, off, pageMatrix);
                mask.resize(static_cast<size_t>(buf.width()) * buf.height());
                const uint8_t *src = off.data();
                for (size_t i = 0; i < mask.size(); ++i, src += 4) {
                    const uint32_t a = src[3]; // 不透明度 0..255
                    uint32_t v = a;
                    if (c->luminosity) {
                        // 亮度蒙版 = 不透明度 × 亮度；亮度 = (30R + 59G + 11B) / 100 ∈ [0,255]。
                        // 被除数最大 255 × 25500，32 位无符号足够。
                        const uint32_t weighted = 30u * src[2] + 59u * src[1] + 11u * src[0];
                        v = (a * weighted + 12750u) / 25500u;
                    }
                    mask[i] = static_cast<uint8_t>(v > 255u ? 255u : v);
                }
            }
            softMasks.push_back(std::move(mask)); // 空掩码 = /SMask /None（不遮蔽）
            continue;
        }
        if (dynamic_cast<const SoftMaskPopCmd *>(cmd.get())) {
            if (!softMasks.empty())
                softMasks.pop_back();
            continue;
        }
        if (auto c = dynamic_cast<const GroupCmd *>(cmd.get())) {
            if (c->group) {
                // 非隔离组里的混合要看到底下的内容。整组不透明、混合模式为 Normal、外面也
                // 没有剪裁和蒙版时，直接画在页面上与规范的定义等价（高亮注释的外观都是这样）
                if (!c->isolated && c->alpha >= 1.f && c->blend == BlendMode::Normal
                    && clipMasks.empty() && !mGate.softMask) {
                    render(*c->group, buf, pageMatrix);
                } else {
                    compositeGroup(*c, buf, pageMatrix);
                }
            }
            continue;
        }

        Map2D full = pageMatrix * cmd->ctm;
        if (auto c = dynamic_cast<const FillCmd *>(cmd.get()))
            drawFill(*c, full, buf, c->blend, 1.f);
        else if (auto c = dynamic_cast<const StrokeCmd *>(cmd.get()))
            drawStroke(*c, full, buf);
        else if (auto c = dynamic_cast<const ImageCmd *>(cmd.get()))
            drawImage(*c, full, buf);
        else if (auto c = dynamic_cast<const TextCmd *>(cmd.get()))
            drawText(*c, pageMatrix, buf); // trm 已含 CTM，仅复合页面矩阵
        else if (auto c = dynamic_cast<const ShadeCmd *>(cmd.get()))
            drawShade(*c, full, buf);
        else if (auto c = dynamic_cast<const TileCmd *>(cmd.get()))
            drawTiles(*c, pageMatrix, buf);
    }
    mGate.clipMasks = nullptr;
    mGate.softMask = nullptr;
}

namespace {

// 轴对齐的平铺：两个步长向量在设备空间一个水平、一个竖直（图案矩阵只有伸缩和平移，
// 或旋转 90° 的整数倍）。给出贴图的尺寸、含几格、0 号格的左上角和两个方向每格的位移。
// 格子太小（一像素里超过两格）或太大（超过 6400 万像素）时不适用，返回 false
struct TileLayout {
    int width = 0, height = 0;   // 贴图的像素尺寸
    int nx = 1, ny = 1;          // 贴图沿 x、y 各含几格：步长不是整像素时多格合一，周期误差小得多
    int ss = 1;                  // 多格贴图按 ss×ss 超采样渲染，再平均成整像素（单格贴图为 1）
    float ox = 0, oy = 0;        // 0 号格左上角的设备坐标
    float dx = 0, dy = 0;        // x、y 方向每格的位移（像素，带符号）
    bool xFromXstep = true;      // x 方向的位移来自图案的 XStep（false：来自 YStep）
    float kx = 1.f, ky = 1.f;    // 设备像素 → 贴图像素的缩放（nx 格共 width 像素；相对真实比例的微调）
    int sx = 1, sy = 1;          // 沿 x、y 方向每前进一格，贴图像素坐标增减的符号
};

constexpr int kMaxTileCells = 16; // 多格贴图沿一个方向最多的格数
constexpr double kMaxTilePixels = 4.0 * 1024 * 1024; // 贴图的像素上限：超采样贴图不超过它；
                                                     // 一格就超过它的图案不做贴图，直接在页面上逐格画

// 沿一个轴取 k 格时贴图的尺寸误差与所需的超采样倍数
struct StepPlan {
    int px = 0;      // k 格共取的整像素数（0：过大，不可用）
    float err = 0.f; // |px − k·步长|：每张贴图的周期误差
    int ssMin = 1;   // 让每格占整数个超采样像素所需的最小超采样倍数
};

void planSteps(float step, StepPlan plans[kMaxTileCells + 1])
{
    plans[0].px = 0;
    for (int k = 1; k <= kMaxTileCells; ++k) {
        StepPlan &p = plans[k];
        const double extent = static_cast<double>(k) * step;
        p.px = k == 1 || extent <= 256.0 ? std::max(1, static_cast<int>(std::lround(extent))) : 0;
        if (!p.px)
            continue;
        p.err = static_cast<float>(std::fabs(static_cast<double>(p.px) - extent));
        p.ssMin = k / std::gcd(k, p.px);
    }
}

// 超采样 ss 倍的位图按 ss×ss 分块取平均，得到整像素的位图。颜色不预乘：按不透明度加权
void boxDownsample(const PixelBuffer &big, PixelBuffer &out, int ss)
{
    const int w = out.width(), h = out.height();
    const uint32_t n = static_cast<uint32_t>(ss) * ss;
    for (int y = 0; y < h; ++y) {
        uint8_t *dst = out.data() + static_cast<size_t>(y) * out.stride();
        for (int x = 0; x < w; ++x, dst += 4) {
            uint32_t pa = 0, pr = 0, pg = 0, pb = 0;
            for (int j = 0; j < ss; ++j) {
                const uint8_t *src = big.data() + static_cast<size_t>(y * ss + j) * big.stride()
                                     + static_cast<size_t>(x * ss) * 4;
                for (int i = 0; i < ss; ++i, src += 4) {
                    const uint32_t a = src[3];
                    pa += a;
                    pr += src[2] * a;
                    pg += src[1] * a;
                    pb += src[0] * a;
                }
            }
            if (!pa) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0;
                continue;
            }
            dst[3] = static_cast<uint8_t>((pa + n / 2) / n);
            dst[2] = static_cast<uint8_t>((pr + pa / 2) / pa);
            dst[1] = static_cast<uint8_t>((pg + pa / 2) / pa);
            dst[0] = static_cast<uint8_t>((pb + pa / 2) / pa);
        }
    }
}

// reachX、reachY：格子内容伸出自己步长时，贴图两侧各要多画的邻格数（不伸出为 0）
bool layoutAxisTiles(const Vec2 &stepX, const Vec2 &stepY, const Vec2 &origin, int reachX, int reachY,
                     TileLayout *t)
{
    const float eps = 1e-4f;
    if (std::fabs(stepX.y) <= eps * std::max(1.f, std::fabs(stepX.x))
        && std::fabs(stepY.x) <= eps * std::max(1.f, std::fabs(stepY.y)) && stepX.x != 0.f
        && stepY.y != 0.f) {
        t->dx = stepX.x;
        t->dy = stepY.y;
        t->xFromXstep = true;
    } else if (std::fabs(stepX.x) <= eps * std::max(1.f, std::fabs(stepX.y))
               && std::fabs(stepY.y) <= eps * std::max(1.f, std::fabs(stepY.x))
               && stepX.y != 0.f && stepY.x != 0.f) {
        t->dx = stepY.x;
        t->dy = stepX.y;
        t->xFromXstep = false;
    } else {
        return false;
    }
    const float sx = std::fabs(t->dx), sy = std::fabs(t->dy);
    if (sx < 0.5f || sy < 0.5f || static_cast<double>(sx) * sy > 64.0 * 1024 * 1024)
        return false;
    // 贴图取几格。只取一格时尺寸只能取整像素（最接近真实步长，误差至多半像素；曾一律向上
    // 取整，步长刚过整数像素的图案 4.02 px 被拉到 5 px，条纹周期差出两成）。多格合一取
    // round(k·步长) 像素，每格的误差随之减小。多格贴图要超采样渲染（见 drawTiles），所以
    // 只在误差降到足够小（半张贴图 0.02 px 之内）、贴图又不过大时采用
    StepPlan px[kMaxTileCells + 1], py[kMaxTileCells + 1];
    planSteps(sx, px);
    planSteps(sy, py);
    constexpr float kGoodErr = 0.02f;
    int kx = 1, ky = 1, ss = 1;
    float err = px[1].err + py[1].err;
    bool good = err <= kGoodErr;
    for (int cx = 1; cx <= kMaxTileCells; ++cx) {
        if (!px[cx].px)
            continue;
        for (int cy = 1; cy <= kMaxTileCells; ++cy) {
            if (!py[cy].px || cx + cy < 2)
                continue;
            int css = std::lcm(px[cx].ssMin, py[cy].ssMin);
            css *= (4 + css - 1) / css; // 不低于 4 倍：横向至少 4 个采样点，不比光栅器自己的抗锯齿粗
            const double area = static_cast<double>(css) * px[cx].px * (static_cast<double>(css) * py[cy].px);
            const double cells = static_cast<double>(cx + 2 * reachX) * (cy + 2 * reachY);
            if (css > 16 || area > kMaxTilePixels || area * cells > 16.0 * kMaxTilePixels)
                continue;
            const float cerr = px[cx].err + py[cy].err;
            const bool cgood = cerr <= kGoodErr;
            // 误差足够小的优先；都够小时取超采样倍数小、格数少的；否则取误差小的
            const bool take = cgood != good  ? cgood
                              : cgood         ? css < ss || (css == ss && cx + cy < kx + ky)
                                              : cerr < err - 1e-5f;
            if (!take)
                continue;
            kx = cx;
            ky = cy;
            ss = css;
            err = cerr;
            good = cgood;
        }
    }
    t->nx = kx;
    t->ny = ky;
    t->ss = ss;
    t->width = px[kx].px;
    t->height = py[ky].px;
    // 0 号格占 [origin, origin + 位移]：取靠原点的一端作左上角
    t->ox = t->dx > 0.f ? origin.x : origin.x + t->dx;
    t->oy = t->dy > 0.f ? origin.y : origin.y + t->dy;
    // 贴图取整像素，格子的内容按这个比例微缩放后恰好铺满它（至多差一个像素）：
    // 格子包围盒的边落在像素边界上，里面的图形照常吸附到像素网格，各格首尾相接
    t->kx = static_cast<float>(t->width) / (kx * sx);
    t->ky = static_cast<float>(t->height) / (ky * sy);
    t->sx = t->dx > 0.f ? 1 : -1; // 每格在像素网格上前进的方向
    t->sy = t->dy > 0.f ? 1 : -1;
    return true;
}

// 沿位移为 step（带符号）的轴从 origin 起铺满 [lo, hi] 所需的格子编号范围（闭区间），两端各多留
// margin 格：内容伸出自己步长的格子，要由邻格在边缘补上
void tileIndexRange(float origin, float step, float lo, float hi, long margin, long *first, long *last)
{
    const double a = (lo - origin) / step, b = (hi - origin) / step;
    const double low = std::min(a, b), high = std::max(a, b);
    constexpr long kLimit = 1 << 20;
    *first = std::max(-kLimit, static_cast<long>(std::floor(low)) - margin);
    *last = std::min(kLimit, static_cast<long>(std::ceil(high)) + margin);
}

} // namespace

void RasterDevice::drawTiles(const TileCmd &c, const Map2D &pageMatrix, PixelBuffer &buf)
{
    const int w = buf.width(), h = buf.height();
    if (!c.cell || w <= 0 || h <= 0 || c.xstep == 0.f || c.ystep == 0.f || c.alpha <= 0.f)
        return;
    const Map2D full = pageMatrix * c.ctm; // 图案空间 → 设备像素
    if (!full.invertible())
        return;
    const Map2D invUser = c.ctm.inverted();
    const float xstep = std::fabs(c.xstep), ystep = std::fabs(c.ystep);
    // 两个步长在设备空间的位移向量。直接用线性部分乘步长，不拿"步长端点 − 原点"相减：
    // 页面坐标有上千像素，相减的舍入误差能到 1e-4 量级，与下面"格子取整像素"的容差同量级，
    // 步长恰为整像素时会随舍入在 9 与 10 像素之间摇摆（整页与切片因此画得不一样）
    const Vec2 o(full.e, full.f);
    const Vec2 stepX(full.a * xstep, full.b * xstep);
    const Vec2 stepY(full.c * ystep, full.d * ystep);
    if (!std::isfinite(stepX.x) || !std::isfinite(stepX.y) || !std::isfinite(stepY.x)
        || !std::isfinite(stepY.y) || !std::isfinite(o.x) || !std::isfinite(o.y))
        return;

    // 被着色区域（页面用户空间的矩形）在设备空间的包围盒，与页面取交
    float rx0 = static_cast<float>(w), ry0 = static_cast<float>(h), rx1 = 0.f, ry1 = 0.f;
    for (Vec2 p : {Vec2(c.x0, c.y0), Vec2(c.x1, c.y0), Vec2(c.x1, c.y1), Vec2(c.x0, c.y1)}) {
        const Vec2 q = pageMatrix.apply(p);
        rx0 = std::min(rx0, q.x);
        rx1 = std::max(rx1, q.x);
        ry0 = std::min(ry0, q.y);
        ry1 = std::max(ry1, q.y);
    }
    rx0 = std::max(rx0, 0.f);
    ry0 = std::max(ry0, 0.f);
    rx1 = std::min(rx1, static_cast<float>(w));
    ry1 = std::min(ry1, static_cast<float>(h));
    if (!(rx1 > rx0) || !(ry1 > ry0))
        return;

    const uint8_t alpha255 = static_cast<uint8_t>(c.alpha >= 1.f ? 255 : c.alpha * 255);
    if (!alpha255)
        return;
    const bool needMask = masked();

    // 把一格的内容按平移 (tx, ty)（图案空间）画进位图：toBitmap 把“以 0 号格左上角为原点的
    // 设备坐标”映射到位图像素
    auto renderCellInto = [&](PixelBuffer &tile, float tx, float ty, const Map2D &toBitmap) {
        RasterDevice dev;
        dev.render(*c.cell, tile, toBitmap * full * Map2D::translating(tx, ty) * invUser);
    };

    // 格子内容伸出自己步长（包围盒比步长大）时，贴图外两侧要多画的邻格数
    const int reachX = c.spill ? std::max(1, c.spillX) : 0;
    const int reachY = c.spill ? std::max(1, c.spillY) : 0;

    // 格子过大（位图会超过 400 万像素，如整页只有一两格的大格子）：位图按可见范围放不下，
    // 直接在页面上逐格画——可见的至多 2×2 格，每格是一个透明度组，带着图案的不透明度与混合模式。
    // 门槛曾高到 1600 万像素：步长 3835 px、包围盒只有一页大的格子（tiling-pattern-box）照旧
    // 为每个图案分配 59 MB 的位图，格子里的每层剪裁再各分配一份，63 个图案要 43 秒
    const bool xAxisAligned = stepX.x != 0.f ? stepX.y == 0.f && stepY.x == 0.f
                                             : stepX.y != 0.f && stepY.y == 0.f;
    if (xAxisAligned) {
        const Vec2 ax = stepX.x != 0.f ? stepX : stepY; // 沿 x 的那个步长向量
        const Vec2 ay = stepX.x != 0.f ? stepY : stepX;
        if (static_cast<double>(std::fabs(ax.x)) * std::fabs(ay.y) > kMaxTilePixels) {
            const float originX = ax.x > 0.f ? o.x : o.x + ax.x;
            const float originY = ay.y > 0.f ? o.y : o.y + ay.y;
            long i0, i1, j0, j1;
            // 两端只多留格子内容实际伸出的格数（曾固定多留一两格：步长比页面大得多的格子每个
            // 图案白画十几格，每格是两次整页大小的离屏合成）
            tileIndexRange(originX, ax.x, rx0, rx1, reachX, &i0, &i1);
            tileIndexRange(originY, ay.y, ry0, ry1, reachY, &j0, &j1);
            for (long j = j0; j <= j1; ++j) {
                for (long i = i0; i <= i1; ++i) {
                    // x 方向的格号对应沿“横向那个步长向量”的图案空间平移
                    const float tx = static_cast<float>(stepX.x != 0.f ? i : j) * xstep;
                    const float ty = static_cast<float>(stepX.x != 0.f ? j : i) * ystep;
                    // 格子内容裁在自己的包围盒里：包围盒够不着着色区域的格子不用画
                    if (c.hasBox) {
                        float bx0 = rx1, bx1 = rx0, by0 = ry1, by1 = ry0;
                        for (Vec2 p : {Vec2(c.box[0], c.box[1]), Vec2(c.box[2], c.box[1]),
                                       Vec2(c.box[2], c.box[3]), Vec2(c.box[0], c.box[3])}) {
                            const Vec2 q = full.apply(Vec2(p.x + tx, p.y + ty));
                            bx0 = std::min(bx0, q.x);
                            bx1 = std::max(bx1, q.x);
                            by0 = std::min(by0, q.y);
                            by1 = std::max(by1, q.y);
                        }
                        if (!(bx1 > rx0 && bx0 < rx1 && by1 > ry0 && by0 < ry1))
                            continue;
                    }
                    GroupCmd group;
                    group.group = c.cell;
                    group.isolated = true;
                    group.alpha = c.alpha;
                    group.blend = c.blend;
                    compositeGroup(group, buf, full * Map2D::translating(tx, ty) * invUser);
                }
            }
            return;
        }
    }

    TileLayout layout;
    if (layoutAxisTiles(stepX, stepY, o, reachX, reachY, &layout)) {
        PixelBuffer tile;
        if (layout.nx == 1 && layout.ny == 1) {
            // 轴对齐：格子位图逐像素照搬，不重采样。位图比一格多出的部分由相邻格的内容补上，
            // 各格的像素范围首尾相接，格子之间不留缝
            tile.allocate(layout.width, layout.height);
            const Map2D toBitmap = Map2D::scaling(layout.kx, layout.ky)
                                   * Map2D::translating(-layout.ox, -layout.oy);
            // 内容伸出自己步长的格子（包围盒比步长大）：位图边缘的部分由邻格补上
            const int reach = c.spill ? 1 : 0;
            for (int j = -reach; j <= reach; ++j) {
                for (int i = -reach; i <= reach; ++i) {
                    if (layout.xFromXstep)
                        renderCellInto(tile, static_cast<float>(i) * xstep, static_cast<float>(j) * ystep,
                                       toBitmap);
                    else
                        renderCellInto(tile, static_cast<float>(j) * xstep, static_cast<float>(i) * ystep,
                                       toBitmap);
                }
            }
        } else {
            // 多格贴图：nx × ny 格画进一张 ss 倍超采样的位图。各格在这张位图上占整数个像素、
            // 首尾相接（ss 是各格像素数的公倍数），格间不留缝；最后按 ss×ss 取平均
            PixelBuffer big;
            big.allocate(layout.width * layout.ss, layout.height * layout.ss);
            const Map2D toBitmap = Map2D::scaling(layout.ss * layout.kx, layout.ss * layout.ky)
                                   * Map2D::translating(-layout.ox, -layout.oy);
            // 各格的先后与单格贴图相同：先按图案空间的 ty、再按 tx 的格号递增（旋转 90° 的图案
            // 按设备空间的行、列递增）。内容伸出步长的格子互相叠压时，后画的在上。
            // 贴图上从左上角数的第 m 格，图案空间的格号是 m·sx、m·sy（页面 y 轴向下，符号多为负）
            if (layout.xFromXstep) {
                const int loX = std::min(-reachX * layout.sx, (layout.nx - 1 + reachX) * layout.sx);
                const int hiX = std::max(-reachX * layout.sx, (layout.nx - 1 + reachX) * layout.sx);
                const int loY = std::min(-reachY * layout.sy, (layout.ny - 1 + reachY) * layout.sy);
                const int hiY = std::max(-reachY * layout.sy, (layout.ny - 1 + reachY) * layout.sy);
                for (int gy = loY; gy <= hiY; ++gy) {
                    for (int gx = loX; gx <= hiX; ++gx)
                        renderCellInto(big, static_cast<float>(gx) * xstep, static_cast<float>(gy) * ystep,
                                       toBitmap);
                }
            } else {
                for (int my = -reachY; my < layout.ny + reachY; ++my) {
                    for (int mx = -reachX; mx < layout.nx + reachX; ++mx) {
                        const float gx = static_cast<float>(mx) * layout.sx;
                        const float gy = static_cast<float>(my) * layout.sy;
                        renderCellInto(big, gy * xstep, gx * ystep, toBitmap);
                    }
                }
            }
            tile.allocate(layout.width, layout.height);
            boxDownsample(big, tile, layout.ss);
        }
        const int tw = layout.width, th = layout.height;
        // 各格在页面上占整像素的范围，首尾相接：0 号格的左上角吸附到最近的像素
        const int stepX = tw * layout.sx, stepY = th * layout.sy;
        const float originX = static_cast<float>(std::lround(layout.ox));
        const float originY = static_cast<float>(std::lround(layout.oy));
        long i0, i1, j0, j1;
        tileIndexRange(originX, static_cast<float>(stepX), rx0, rx1, 1, &i0, &i1);
        tileIndexRange(originY, static_cast<float>(stepY), ry0, ry1, 1, &j0, &j1);
        const int regionX0 = static_cast<int>(std::floor(rx0));
        const int regionX1 = static_cast<int>(std::ceil(rx1));
        const int regionY0 = static_cast<int>(std::floor(ry0));
        const int regionY1 = static_cast<int>(std::ceil(ry1));
        for (long j = j0; j <= j1; ++j) {
            const int a0 = static_cast<int>(originY) + static_cast<int>(j) * stepY;
            const int top = stepY > 0 ? a0 : a0 + stepY;
            const int py0 = std::max(top, regionY0), py1 = std::min(top + th, regionY1);
            if (py0 >= py1)
                continue;
            for (long i = i0; i <= i1; ++i) {
                const int b0 = static_cast<int>(originX) + static_cast<int>(i) * stepX;
                const int left = stepX > 0 ? b0 : b0 + stepX;
                const int px0 = std::max(left, regionX0), px1 = std::min(left + tw, regionX1);
                for (int py = py0; py < py1; ++py) {
                    const int ty = py - top;
                    if (ty < 0 || ty >= th)
                        continue;
                    const uint8_t *src = tile.data() + static_cast<size_t>(ty) * tile.stride();
                    uint8_t *dst = buf.data() + static_cast<size_t>(py) * buf.stride();
                    for (int px = px0; px < px1; ++px) {
                        const int tx = px - left;
                        if (tx < 0 || tx >= tw)
                            continue;
                        const uint8_t *s = src + static_cast<size_t>(tx) * 4;
                        if (!s[3])
                            continue;
                        uint32_t sa = mul255(s[3], alpha255);
                        if (needMask) {
                            const float cover = pixelCoverage(px, py);
                            if (cover <= 0.f)
                                continue;
                            sa = static_cast<uint32_t>(sa * cover + 0.5f);
                        }
                        if (sa)
                            blendPixel(dst + static_cast<size_t>(px) * 4, s[2], s[1], s[0],
                                       static_cast<uint8_t>(sa), c.blend);
                    }
                }
            }
        }
        return;
    }

    // 斜向的图案（旋转、斜切），或格子过大过小：格子按“设备像素 / 图案单位”的分辨率光栅化，
    // 再对每个像素按图案空间的坐标取样（双线性）
    const float scale = std::sqrt(std::fabs(full.a * full.d - full.b * full.c));
    if (!(scale > 1e-9f) || !std::isfinite(scale))
        return;
    constexpr int kMaxTileSide = 2048;
    const int tw = std::clamp(static_cast<int>(std::lround(static_cast<double>(xstep) * scale)), 1,
                              kMaxTileSide);
    const int th = std::clamp(static_cast<int>(std::lround(static_cast<double>(ystep) * scale)), 1,
                              kMaxTileSide);
    PixelBuffer tile;
    tile.allocate(tw, th);
    const float su = static_cast<float>(tw) / xstep, sv = static_cast<float>(th) / ystep;
    // 图案空间 → 格子位图（图案的 v 轴向上，位图的行向下）。与上面不同：这张位图的坐标是
    // 图案空间的，不经过页面矩阵
    {
        RasterDevice dev;
        dev.render(*c.cell, tile, Map2D(su, 0, 0, -sv, 0, static_cast<float>(th)) * invUser);
    }

    const Map2D inv = full.inverted();
    const int px0 = static_cast<int>(std::floor(rx0)), px1 = static_cast<int>(std::ceil(rx1));
    const int py0 = static_cast<int>(std::floor(ry0)), py1 = static_cast<int>(std::ceil(ry1));
    for (int py = py0; py < py1; ++py) {
        uint8_t *dst = buf.data() + static_cast<size_t>(py) * buf.stride();
        for (int px = px0; px < px1; ++px) {
            const Vec2 p = inv.apply(Vec2(px + 0.5f, py + 0.5f));
            if (!std::isfinite(p.x) || !std::isfinite(p.y))
                continue;
            float u = std::fmod(p.x, xstep), v = std::fmod(p.y, ystep);
            if (u < 0.f)
                u += xstep;
            if (v < 0.f)
                v += ystep;
            // 位图坐标：像素中心在半整数上
            const float fx = u * su - 0.5f, fy = (ystep - v) * sv - 0.5f;
            const int ix = static_cast<int>(std::floor(fx)), iy = static_cast<int>(std::floor(fy));
            const float wx = fx - ix, wy = fy - iy;
            // 预乘后按权重累加（边缘夹紧）
            float pr = 0.f, pg = 0.f, pb = 0.f, pa = 0.f;
            for (int k = 0; k < 4; ++k) {
                const int sx = std::clamp(ix + (k & 1), 0, tw - 1);
                const int sy = std::clamp(iy + (k >> 1), 0, th - 1);
                const uint8_t *s = tile.data() + static_cast<size_t>(sy) * tile.stride()
                                   + static_cast<size_t>(sx) * 4;
                const float weight = (k & 1 ? wx : 1.f - wx) * (k >> 1 ? wy : 1.f - wy);
                const float a = s[3] / 255.f * weight;
                pa += a;
                pr += s[2] * a;
                pg += s[1] * a;
                pb += s[0] * a;
            }
            if (pa <= 1e-6f)
                continue;
            uint32_t sa = static_cast<uint32_t>(pa * alpha255 + 0.5f);
            if (!sa)
                continue;
            if (needMask) {
                const float cover = pixelCoverage(px, py);
                if (cover <= 0.f)
                    continue;
                sa = static_cast<uint32_t>(sa * cover + 0.5f);
            }
            if (!sa)
                continue;
            const float k = 1.f / pa; // 预乘的颜色除回不透明度
            blendPixel(dst + static_cast<size_t>(px) * 4,
                       static_cast<uint8_t>(std::clamp(pr * k, 0.f, 255.f)),
                       static_cast<uint8_t>(std::clamp(pg * k, 0.f, 255.f)),
                       static_cast<uint8_t>(std::clamp(pb * k, 0.f, 255.f)),
                       static_cast<uint8_t>(std::min<uint32_t>(sa, 255)), c.blend);
        }
    }
}

void RasterDevice::compositeGroup(const GroupCmd &group, PixelBuffer &buf, const Map2D &pageMatrix)
{
    if (!group.group)
        return;
    const float alpha = group.alpha;
    const BlendMode blend = group.blend;
    const int w = buf.width();
    const int h = buf.height();
    // 非隔离组：离屏画布先铺一份底下的内容，组里的混合看到的是真正的背景
    const bool onBackdrop = !group.isolated;
    PixelBuffer off;
    off.allocate(w, h); // 清零 = 透明
    std::vector<uint8_t> touch;
    RasterDevice groupDev;
    if (onBackdrop) {
        for (int y = 0; y < h; ++y)
            std::memcpy(off.data() + static_cast<size_t>(y) * off.stride(),
                        buf.data() + static_cast<size_t>(y) * buf.stride(), static_cast<size_t>(w) * 4);
        // 记下组里画到的像素：合成回去时只动这些
        touch.assign(static_cast<size_t>(w) * h, 0);
        groupDev.mTouch = touch.data();
        groupDev.mTouchBase = off.data();
        groupDev.mTouchRow = static_cast<size_t>(off.stride()) / 4;
        groupDev.mTouchX0 = w;
        groupDev.mTouchY0 = h;
    }
    groupDev.render(*group.group, off, pageMatrix);

    // 组内容动过的像素包围盒（避免全画布扫描）
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    if (onBackdrop) {
        x0 = groupDev.mTouchX0;
        y0 = groupDev.mTouchY0;
        x1 = groupDev.mTouchX1;
        y1 = groupDev.mTouchY1;
    }
    for (int y = 0; !onBackdrop && y < h && y1 < 0; ++y) {
        const uint8_t *row = off.data() + static_cast<size_t>(y) * off.stride();
        for (int x = 0; x < w; ++x) {
            if (row[x * 4 + 3]) {
                y0 = y;
                y1 = y; // 首行
                break;
            }
        }
    }
    if (y1 < 0)
        return; // 组为空（什么都没画）
    if (!onBackdrop)
        y1 = y0;
    for (int y = h - 1; !onBackdrop && y > y0; --y) { // 末行
        const uint8_t *row = off.data() + static_cast<size_t>(y) * off.stride();
        for (int x = 0; x < w; ++x) {
            if (row[x * 4 + 3]) {
                y1 = y;
                break;
            }
        }
        if (y1 == y)
            break;
    }
    for (int y = y0; y <= y1; ++y) {
        const uint8_t *row = off.data() + static_cast<size_t>(y) * off.stride();
        int first = -1, last = -1;
        for (int x = 0; x < w; ++x) {
            if (row[x * 4 + 3]) {
                if (first < 0)
                    first = x;
                last = x;
            }
        }
        if (first >= 0) {
            x0 = std::min(x0, first);
            x1 = std::max(x1, last);
        }
    }
    if (x1 < x0)
        return;

    const uint8_t groupA = static_cast<uint8_t>(std::clamp(alpha, 0.f, 1.f) * 255.f + 0.5f);
    const bool needMask = masked();
    for (int y = y0; y <= y1; ++y) {
        const uint8_t *src = off.data() + static_cast<size_t>(y) * off.stride();
        uint8_t *dstRow = buf.data() + static_cast<size_t>(y) * buf.stride();
        for (int x = x0; x <= x1; ++x) {
            // 隔离组看组内容的不透明度；铺了背景的画布处处不透明，看像素是否被画过
            const uint32_t a = onBackdrop ? (touch[static_cast<size_t>(y) * w + x] ? 255u : 0u)
                                          : src[x * 4 + 3];
            if (!a)
                continue;
            const float mask = needMask ? pixelCoverage(x, y) : 1.f; // 组外的剪裁与软蒙版
            if (mask <= 0.f)
                continue;
            uint32_t sa = (a * groupA + 127) / 255;
            sa = static_cast<uint32_t>(sa * mask + 0.5f);
            if (!sa)
                continue;
            blendPixel(dstRow + static_cast<size_t>(x) * 4, src[x * 4 + 2], src[x * 4 + 1],
                       src[x * 4], static_cast<uint8_t>(sa), blend);
        }
    }
}

void RasterDevice::drawFill(const FillCmd &c, const Map2D &full, PixelBuffer &buf,
                            BlendMode blend, float extraAlpha)
{
    // 轴对齐矩形：先对齐到像素网格（见 snapRectFill）
    FillCmd snapped;
    const FillCmd *pc = &c;
    Map2D m = full;
    if (snapRectFill(c, full, &snapped)) {
        pc = &snapped;
        m = Map2D::identity();
    }

    std::vector<EdgeSpan> edges;
    Area bounds;
    if (!buildEdges(pc->path, m, edges, &bounds))
        return;

    int y0 = std::max(0, static_cast<int>(std::floor(bounds.b)) - 1);
    int y1 = std::min(buf.height() - 1, static_cast<int>(std::ceil(bounds.t)) + 1);
    int x0 = std::max(0, static_cast<int>(std::floor(bounds.l)) - 1);
    int x1 = std::min(buf.width() - 1, static_cast<int>(std::ceil(bounds.r)) + 1);
    if (y0 > y1 || x0 > x1)
        return;

    uint8_t sr = pc->color.r, sg = pc->color.g, sb = pc->color.b;
    float baseA = pc->alpha * extraAlpha;
    if (baseA <= 0)
        return;

    // 纵向 4 条子扫描线（覆盖率量化到 1/4）：细于 1 像素的填充矩形（表格线）
    // 不致因量化过粗而明显偏重或偏轻
    constexpr int kSub = 4;
    const float subY[kSub] = {0.125f, 0.375f, 0.625f, 0.875f};
    std::vector<std::pair<float, int>> crossings;
    std::vector<uint16_t> cov;


    const bool needMask = masked();
    for (int py = y0; py <= y1; ++py) {
        cov.assign((static_cast<size_t>(x1 - x0) + 1) * kSub, 0);
        for (int sub = 0; sub < kSub; ++sub) {
            float sy = py + subY[sub];
            crossings.clear();
            for (auto &e : edges) {
                if (sy >= e.y0 && sy < e.y1) {
                    float t = (sy - e.y0) / (e.y1 - e.y0);
                    crossings.emplace_back(e.x0 + t * (e.x1 - e.x0), e.dir);
                }
            }
            if (crossings.empty())
                continue;
            std::sort(crossings.begin(), crossings.end(),
                      [](auto &a, auto &b) { return a.first < b.first; });
            emitSpans(crossings, pc->evenOdd, static_cast<float>(x0), static_cast<float>(x1 + 1),
                      [&](float a, float b) {
                          for (int px = x0; px <= x1; ++px) {
                              float covF =
                                  std::min(b, px + 1.f) - std::max(a, static_cast<float>(px));
                              if (covF > 0)
                                  cov[static_cast<size_t>(px - x0) * kSub + sub] +=
                                      static_cast<uint16_t>(covF * 256);
                          }
                      });
        }
        for (int px = x0; px <= x1; ++px) {
            const float mask = needMask ? pixelCoverage(px, py) : 1.f;
            if (mask <= 0.f)
                continue;
            uint32_t cv = 0;
            for (int sub = 0; sub < kSub; ++sub)
                cv += cov[static_cast<size_t>(px - x0) * kSub + sub];
            if (cv == 0)
                continue;
            constexpr uint32_t kFull = 256u * kSub;
            if (cv > kFull)
                cv = kFull;
            float alphaF = (cv / static_cast<float>(kFull)) * baseA * mask;
            if (alphaF <= 0.f)
                continue;
            uint8_t sa = static_cast<uint8_t>(alphaF >= 1.f ? 255 : alphaF * 255);
            uint8_t *d = buf.data() + static_cast<size_t>(py) * buf.stride() + px * 4;
            blendPixel(d, sr, sg, sb, sa, blend);
        }
    }
}

namespace {

// 顶点按给定顺序围成的有向面积（鞋带公式）
float signedArea(const PathContour &p)
{
    float s = 0.f;
    for (size_t i = 0, n = p.size(); i < n; ++i) {
        const Vec2 &a = p[i], &b = p[(i + 1) % n];
        s += a.x * b.y - b.x * a.y;
    }
    return 0.5f * s;
}

} // namespace

// 描边：在设备空间展开为填充轮廓——每段一个四边形，拐角按连接样式（斜接/圆/斜切）
// 补楔形或圆盘，开放子路径的两端按线帽样式（方/圆）补方块或圆盘。
// 所有多边形统一为正绕向后以非零环绕填充：重叠处环绕数只增不减，结果即轮廓的并集。
void RasterDevice::drawStroke(const StrokeCmd &c, const Map2D &full, PixelBuffer &buf)
{
    const float sx = std::sqrt(full.a * full.a + full.b * full.b);
    const float sy = std::sqrt(full.c * full.c + full.d * full.d);
    if (sx < 1e-6f || sy < 1e-6f)
        return;
    // 线宽按两轴缩放的均值换算到设备空间。0 宽度表示设备分辨率下最细的线（1 像素）。
    const float deviceWidth = 0.5f * c.width * (sx + sy);
    float half = 0.5f; // 半宽（设备像素），按子路径类型在下面设定

    // 子路径变换到设备空间，去掉重合的相邻点（保留单点子路径：圆/方帽下描成点）
    auto toDevice = [&](const PathContour &contour) {
        PathContour pts;
        pts.reserve(contour.size());
        for (const Vec2 &p : contour) {
            const Vec2 q = full.apply(p);
            if (pts.empty() || (q.x - pts.back().x) * (q.x - pts.back().x)
                                       + (q.y - pts.back().y) * (q.y - pts.back().y)
                                   > 1e-6f)
                pts.push_back(q);
        }
        return pts;
    };

    // 子路径按类型设定线宽与不透明度：
    //  - 单段两点的水平/竖直直线（表格线、分隔线一类，最常见）：线宽取整像素、
    //    顶点对齐到像素中心，不透明度不折算——边缘恰好落在像素边界上，清晰而不发虚，
    //    不足 1 像素的细线也不致糊成两行；
    //  - 其余（折线、曲线、斜线）：按真实宽度画，不足 1 像素时不透明度按宽度折算以保持墨量。
    auto setupContour = [&](const PathContour &pts, bool &snap) {
        snap = pts.size() == 2 && (pts[0].x == pts[1].x || pts[0].y == pts[1].y);
        if (snap) {
            half = 0.5f * std::max(1.f, std::round(deviceWidth));
            return 1.f;
        }
        half = std::max(0.5f, 0.5f * deviceWidth);
        return (deviceWidth < 1.f && c.width > 0.f) ? deviceWidth : 1.f;
    };
    const int cap = c.cap, join = c.join;
    const float miterLimit = std::clamp(c.miterLimit, 1.f, 100.f);
    float thinAlpha = 1.f;

    FillCmd fc;
    fc.evenOdd = false;
    fc.color = c.color;
    fc.alpha = c.alpha;

    auto addPoly = [&](PathContour poly) {
        if (poly.size() < 3)
            return;
        const float area = signedArea(poly);
        if (std::fabs(area) < 1e-6f)
            return;
        if (area < 0.f)
            std::reverse(poly.begin(), poly.end());
        fc.path.push_back(std::move(poly));
    };
    // 圆帽 / 圆连接的圆盘：边数随半径增长的内接正多边形
    auto addDisc = [&](Vec2 ctr) {
        const int seg = std::clamp(static_cast<int>(4.f * std::sqrt(half)), 8, 48);
        PathContour disc;
        disc.reserve(static_cast<size_t>(seg));
        for (int k = 0; k < seg; ++k) {
            const float ang = 6.2831853f * static_cast<float>(k) / static_cast<float>(seg);
            disc.push_back(Vec2(ctr.x + half * std::cos(ang), ctr.y + half * std::sin(ang)));
        }
        addPoly(std::move(disc));
    };

    // 拐角：v 为顶点，n1/n2 为入段/出段的法向，cosT 为两段方向夹角的余弦。
    // 法向取 (d.y, −d.x)，故 v+n·half 一侧恒为拐角外侧。
    auto addJoin = [&](Vec2 v, Vec2 n1, Vec2 n2, float cosT) {
        if (cosT > 0.99995f)
            return; // 近共线：两段的四边形已覆盖
        if (join == 1) {
            addDisc(v);
            return;
        }
        // 斜接长度与半宽之比 = 1/cos(θ/2)；超出斜接限制退化为斜切
        const float ratio = std::sqrt(2.f / std::max(1e-3f, 1.f + cosT));
        if (join == 0 && ratio <= miterLimit) {
            const Vec2 apex = v + (n1 + n2) * (half / (1.f + cosT));
            addPoly(PathContour{v + n1 * half, apex, v + n2 * half, v});
        } else {
            addPoly(PathContour{v, v + n1 * half, v + n2 * half});
        }
    };

    for (size_t ci = 0; ci < c.path.size(); ++ci) {
        PathContour pts = toDevice(c.path[ci]);
        // 闭合与否取自解释器的记录（h / re / s / b）；闭合子路径的末点即首点，去掉重复
        const bool closed = ci < c.closed.size() && c.closed[ci] != 0;
        if (closed && pts.size() >= 2) {
            const Vec2 d = pts.back() - pts.front();
            if (d.x * d.x + d.y * d.y <= 1e-6f)
                pts.pop_back();
        }
        if (pts.empty())
            continue;
        // 折算不透明度随子路径类型变化：变化时先把已累积的轮廓画出去
        bool snap = false;
        const float contourAlpha = setupContour(pts, snap);
        if (contourAlpha != thinAlpha && !fc.path.empty()) {
            drawFill(fc, Map2D::identity(), buf, c.blend, thinAlpha);
            fc.path.clear();
        }
        thinAlpha = contourAlpha;
        if (snap) {
            // 两端点对齐到像素中心：水平线取所在像素行的中心，竖直线取所在像素列的中心。
            // 取整前加一个远小于像素的容差：恰好落在像素边界上的线（平铺图案里压在格子边上的
            // 线）不会因浮点误差落到相邻的行、列——那一侧归相邻的格子画
            if (pts[0].y == pts[1].y) {
                pts[0].y = pts[1].y = std::floor(pts[0].y + 1e-4f) + 0.5f;
            } else {
                pts[0].x = pts[1].x = std::floor(pts[0].x + 1e-4f) + 0.5f;
            }
        }
        if (pts.size() == 1) {
            // 单点子路径：开放路径仅圆帽 / 方帽画出点；闭合的退化子路径同理
            if (cap == 1)
                addDisc(pts[0]);
            else if (cap == 2)
                addPoly(PathContour{Vec2(pts[0].x - half, pts[0].y - half),
                                    Vec2(pts[0].x + half, pts[0].y - half),
                                    Vec2(pts[0].x + half, pts[0].y + half),
                                    Vec2(pts[0].x - half, pts[0].y + half)});
            continue;
        }

        // 闭合子路径有 n 条边（末点接回首点），开放子路径 n−1 条
        const size_t n = pts.size();
        const size_t segs = closed ? n : n - 1;
        std::vector<Vec2> nrm(segs);
        for (size_t i = 0; i < segs; ++i) {
            const Vec2 p0 = pts[i], p1 = pts[(i + 1) % n];
            const Vec2 d = p1 - p0;
            const float len = std::sqrt(d.x * d.x + d.y * d.y);
            nrm[i] = Vec2(d.y / len, -d.x / len);
            addPoly(PathContour{p0 + nrm[i] * half, p1 + nrm[i] * half, p1 - nrm[i] * half,
                                p0 - nrm[i] * half});
        }
        auto dirOf = [&](size_t i) { return Vec2(-nrm[i].y, nrm[i].x); };
        auto cosBetween = [&](size_t i, size_t k) {
            const Vec2 u = dirOf(i), w = dirOf(k);
            return std::clamp(u.x * w.x + u.y * w.y, -1.f, 1.f);
        };
        if (closed) {
            for (size_t i = 0; i < n; ++i)
                addJoin(pts[i], nrm[(i + segs - 1) % segs], nrm[i],
                        cosBetween((i + segs - 1) % segs, i));
            continue;
        }
        for (size_t i = 1; i < segs; ++i)
            addJoin(pts[i], nrm[i - 1], nrm[i], cosBetween(i - 1, i));
        if (cap != 0) {
            // 开放子路径两端的线帽：u 指向路径外侧
            for (int end = 0; end < 2; ++end) {
                const Vec2 p = end == 0 ? pts[0] : pts[segs];
                const Vec2 n = end == 0 ? nrm[0] : nrm[segs - 1];
                if (cap == 1) {
                    addDisc(p);
                    continue;
                }
                const Vec2 u = end == 0 ? dirOf(0) * -1.f : dirOf(segs - 1);
                addPoly(PathContour{p + n * half, p - n * half, p + u * half - n * half,
                                    p + u * half + n * half});
            }
        }
    }
    drawFill(fc, Map2D::identity(), buf, c.blend, thinAlpha);
}

namespace {

// 区间交叠长度（不交叠为 0）
inline float overlapLen(float a0, float a1, float b0, float b1)
{
    return std::max(0.f, std::min(a1, b1) - std::max(a0, b0));
}

// 把一份纹理像素按权重累入预乘域
inline void accumulateTexel(const uint8_t *p, float w, float &a, float *pa)
{
    float wa = w * p[3] / 255.f;
    a += wa;
    pa[0] += wa * p[0];
    pa[1] += wa * p[1];
    pa[2] += wa * p[2];
}

inline void storeRgba(uint8_t *rgba, float a, const float *pa)
{
    if (a < 1e-6f) {
        rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0;
        return;
    }
    // pa[k] ≤ 255·a 恒成立，商落在 [0, 255]
    rgba[0] = static_cast<uint8_t>(std::lround(pa[0] / a));
    rgba[1] = static_cast<uint8_t>(std::lround(pa[1] / a));
    rgba[2] = static_cast<uint8_t>(std::lround(pa[2] / a));
    rgba[3] = static_cast<uint8_t>(std::lround(a * 255.f));
}

// RGBA 源图采样。(sx, sy) 为目标像素中心在"源像素中心坐标系"中的位置；
// ex/ey 为目标像素足迹的半宽/半高（单位：源像素）。
// 放大或近似 1:1：最近邻（缺省）或双线性（/Interpolate）；缩小：足迹内面积平均。
void sampleImage(const uint8_t *pd, int iw, int ih, float sx, float sy, float ex, float ey,
                 bool interpolate, uint8_t *rgba)
{
    auto texel = [&](int x, int y) -> const uint8_t * {
        x = std::clamp(x, 0, iw - 1);
        y = std::clamp(y, 0, ih - 1);
        return pd + (static_cast<size_t>(y) * iw + x) * 4;
    };

    if (ex <= 0.5f && ey <= 0.5f) {
        if (!interpolate) {
            const uint8_t *p = texel(static_cast<int>(std::lround(sx)),
                                     static_cast<int>(std::lround(sy)));
            rgba[0] = p[0];
            rgba[1] = p[1];
            rgba[2] = p[2];
            rgba[3] = p[3];
            return;
        }
        int x0 = static_cast<int>(std::floor(sx));
        int y0 = static_cast<int>(std::floor(sy));
        float fx = sx - x0, fy = sy - y0;
        float a = 0.f, pa[3] = {0.f, 0.f, 0.f};
        accumulateTexel(texel(x0, y0), (1.f - fx) * (1.f - fy), a, pa);
        accumulateTexel(texel(x0 + 1, y0), fx * (1.f - fy), a, pa);
        accumulateTexel(texel(x0, y0 + 1), (1.f - fx) * fy, a, pa);
        accumulateTexel(texel(x0 + 1, y0 + 1), fx * fy, a, pa);
        storeRgba(rgba, a, pa);
        return;
    }

    // 缩小：足迹盖到的源像素按覆盖面积加权平均。
    // 源像素 x 占 [x − 0.5, x + 0.5]，与足迹 [x0, x1] 有交的都要算上——只取中心落在足迹内的像素，
    // 足迹不足两个像素宽时会漏掉边缘那一部分，归一之后颜色就偏了
    float x0 = sx - ex, x1 = sx + ex, y0 = sy - ey, y1 = sy + ey;
    int ix0 = static_cast<int>(std::floor(x0 - 0.5f)) + 1;
    int ix1 = static_cast<int>(std::ceil(x1 + 0.5f)) - 1;
    int iy0 = static_cast<int>(std::floor(y0 - 0.5f)) + 1;
    int iy1 = static_cast<int>(std::ceil(y1 + 0.5f)) - 1;
    if (ix1 < ix0 || iy1 < iy0) {
        const uint8_t *p = texel(static_cast<int>(std::lround(sx)),
                                 static_cast<int>(std::lround(sy)));
        rgba[0] = p[0];
        rgba[1] = p[1];
        rgba[2] = p[2];
        rgba[3] = p[3];
        return;
    }
    // 采样数上限：每轴至多 16 个。超出就隔 step 个取一个，每个代表 step 个像素
    int step = 1;
    while ((ix1 - ix0 + 1) / step > 16 || (iy1 - iy0 + 1) / step > 16)
        step *= 2;
    float a = 0.f, pa[3] = {0.f, 0.f, 0.f}, wsum = 0.f;
    for (int y = iy0; y <= iy1; y += step) {
        float wy = overlapLen(y - 0.5f, y + 0.5f, y0, y1) * step;
        for (int x = ix0; x <= ix1; x += step) {
            float wx = overlapLen(x - 0.5f, x + 0.5f, x0, x1) * step;
            float w = wx * wy;
            if (w <= 0.f)
                continue;
            wsum += w;
            accumulateTexel(texel(x, y), w, a, pa);
        }
    }
    if (wsum <= 0.f) {
        rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0;
        return;
    }
    a /= wsum;
    pa[0] /= wsum;
    pa[1] /= wsum;
    pa[2] /= wsum;
    storeRgba(rgba, a, pa);
}

} // namespace

const DecodedImage *imageRgba(const ImageCmd &c)
{
    if (c.rgba)
        return c.rgba.get();
    if (!c.pixels || c.pixels->width <= 0 || c.pixels->height <= 0)
        return nullptr;

    const int w = c.pixels->width;
    const int h = c.pixels->height;
    const int nc = std::max(1, c.pixels->comps);
    const size_t count = static_cast<size_t>(w) * h;
    const size_t srcN = std::min(count, c.pixels->data.size() / static_cast<size_t>(nc));

    auto out = std::make_shared<DecodedImage>();
    out->width = w;
    out->height = h;
    out->comps = 4;
    out->data.assign(count * 4, 0);

    const uint8_t *src = c.pixels->data.data();
    const uint8_t *smask = c.smask && c.smask->data.size() >= srcN ? c.smask->data.data()
                                                                  : nullptr;

    // 颜色整块经色彩空间转换（ICC 为 lcms 批量变换）；模板图像的颜色取填充色
    std::vector<uint8_t> rgb(srcN * 3, 0);
    if (!c.stencil && c.space)
        c.space->samplesToRgb(src, srcN, rgb);

    // 颜色键掩码：各分量样本字节均落入 [min max] 的像素透明
    const bool keyed = c.colorKey.size() == static_cast<size_t>(nc) * 2;
    for (size_t px = 0; px < srcN; ++px) {
        uint8_t a = 255;
        if (c.stencil) {
            rgb[px * 3] = c.stencilColor.r;
            rgb[px * 3 + 1] = c.stencilColor.g;
            rgb[px * 3 + 2] = c.stencilColor.b;
            a = src[px];
        } else {
            if (keyed) {
                bool masked = true;
                for (int k = 0; k < nc; ++k) {
                    const uint8_t v = src[px * static_cast<size_t>(nc) + k];
                    if (v < c.colorKey[2 * k] || v > c.colorKey[2 * k + 1]) {
                        masked = false;
                        break;
                    }
                }
                if (masked)
                    a = 0;
            }
            if (smask)
                a = smask[px];
        }
        out->data[px * 4] = rgb[px * 3];
        out->data[px * 4 + 1] = rgb[px * 3 + 1];
        out->data[px * 4 + 2] = rgb[px * 3 + 2];
        out->data[px * 4 + 3] = a;
    }
    c.rgba = out;
    return out.get();
}

void RasterDevice::drawImage(const ImageCmd &c, const Map2D &full, PixelBuffer &buf)
{
    const DecodedImage *img = imageRgba(c);
    if (!img || !full.invertible())
        return;
    const int iw = img->width;
    const int ih = img->height;
    const uint8_t *pd = img->data.data();

    // 图像占用户空间单位方形 [0,1]²（y 向上，图像首行在 y=1）
    Area box = mapArea(full, Area(0, 1, 1, 0));
    int x0 = std::max(0, static_cast<int>(std::floor(box.l)));
    int x1 = std::min(buf.width() - 1, static_cast<int>(std::ceil(box.r)) - 1);
    int y0 = std::max(0, static_cast<int>(std::floor(box.b)));
    int y1 = std::min(buf.height() - 1, static_cast<int>(std::ceil(box.t)) - 1);
    if (x0 > x1 || y0 > y1)
        return;

    Map2D inv = full.inverted();
    // 目标像素在单位方形上的足迹（半宽/半高）
    Vec2 o = inv.apply(Vec2(0.f, 0.f));
    Vec2 ux = inv.apply(Vec2(1.f, 0.f)) - o;
    Vec2 uy = inv.apply(Vec2(0.f, 1.f)) - o;
    float halfU = 0.5f * (std::fabs(ux.x) + std::fabs(uy.x));
    float halfV = 0.5f * (std::fabs(ux.y) + std::fabs(uy.y));
    float ex = halfU * iw;
    float ey = halfV * ih;
    uint8_t alpha255 = static_cast<uint8_t>(c.alpha >= 1.f ? 255 : c.alpha * 255);

    const bool needMask = masked();
    uint8_t rgba[4];
    for (int py = y0; py <= y1; ++py) {
        uint8_t *row = buf.data() + static_cast<size_t>(py) * buf.stride();
        for (int px = x0; px <= x1; ++px) {
            Vec2 uv = inv.apply(Vec2(px + 0.5f, py + 0.5f));
            // 边缘覆盖率：目标像素方块与单位方形的交面积 / 像素方块面积
            // （内部像素恒为 1，仅边缘像素取部分值）
            float cov = (overlapLen(uv.x - halfU, uv.x + halfU, 0.f, 1.f) / (2.f * halfU))
                        * (overlapLen(uv.y - halfV, uv.y + halfV, 0.f, 1.f) / (2.f * halfV));
            if (cov <= 0.f)
                continue;
            if (needMask)
                cov *= pixelCoverage(px, py); // 边缘覆盖率 × 剪裁/软蒙版
            if (cov <= 0.f)
                continue;
            float sx = uv.x * iw - 0.5f;
            float sy = (1.f - uv.y) * ih - 0.5f;
            sampleImage(pd, iw, ih, sx, sy, ex, ey, c.interpolate, rgba);
            uint8_t a = mul255(mul255(rgba[3], alpha255),
                               static_cast<uint8_t>(std::lround(cov * 255.f)));
            blendPixel(row + static_cast<size_t>(px) * 4, rgba[0], rgba[1], rgba[2], a,
                       c.blend);
        }
    }
}

// 文字：每个字形在设备空间直接光栅化（FontFace::glyphBitmap 已处理旋转、缩放与
// 子像素相位），位图与目标像素一一对应，按 1:1 贴图——不做任何重采样，
// 斜排文字（如 45° 的水印）与缩放后的文字都保持清晰
void RasterDevice::drawText(const TextCmd &c, const Map2D &pageMatrix, PixelBuffer &buf)
{
    // 渲染模式：3 不画；1 只描边；0 填充；2 先填充后描边
    if (c.render == 3)
        return;
    const bool fill = c.render == 0 || c.render == 2;
    const uint8_t alpha255 = static_cast<uint8_t>(c.alpha >= 1.f ? 255 : c.alpha * 255);
    const bool needMask = masked();
    for (const auto &g : c.glyphs) {
        if (!fill || !g.font || !g.font->valid() || g.font->isType3())
            continue; // Type3 的字形过程已由解释器展开成普通绘制命令
        // 字形空间（1 单位 = 字号）→ 设备像素
        const Map2D dev = pageMatrix * g.trm;
        const Vec2 origin = dev.apply(Vec2(0, 0));
        if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || std::fabs(origin.x) > 1e8f
            || std::fabs(origin.y) > 1e8f)
            continue;
        int orgX = 0, orgY = 0;
        const FontFace::GlyphBitmap *bm =
            g.font->glyphBitmap(g.gid, dev, origin, &orgX, &orgY);
        if (!bm || bm->width <= 0 || bm->height <= 0)
            continue;

        // 位图左上角所在的设备像素（参考原点与相位折算见 FontFace::originPhase）
        const int bx = orgX + bm->left;
        const int by = orgY - bm->top;
        const int x0 = std::max(0, bx);
        const int x1 = std::min(buf.width() - 1, bx + bm->width - 1);
        const int y0 = std::max(0, by);
        const int y1 = std::min(buf.height() - 1, by + bm->height - 1);
        for (int py = y0; py <= y1; ++py) {
            const uint8_t *src = bm->gray.data()
                                 + static_cast<size_t>(py - by) * static_cast<size_t>(bm->width)
                                 + static_cast<size_t>(x0 - bx);
            uint8_t *d = buf.data() + static_cast<size_t>(py) * buf.stride()
                         + static_cast<size_t>(x0) * 4;
            for (int px = x0; px <= x1; ++px, ++src, d += 4) {
                const uint8_t gray = *src;
                if (!gray)
                    continue;
                uint32_t sa = mul255(gray, alpha255);
                if (needMask) {
                    const float mask = pixelCoverage(px, py);
                    if (mask <= 0.f)
                        continue;
                    sa = static_cast<uint32_t>(sa * mask + 0.5f);
                }
                if (!sa)
                    continue;
                blendPixel(d, c.color.r, c.color.g, c.color.b, static_cast<uint8_t>(sa), c.blend);
            }
        }
    }
    // 描边：字形轮廓按普通路径的描边画法处理（线宽、线帽、线连接、斜接限制）
    if (c.stroke)
        drawStroke(*c.stroke, pageMatrix, buf);
}

// 网格渐变：逐三角形把顶点颜色（连同不透明度）按重心坐标插值。三角形之间是硬边界，
// 相邻三角形颜色连续，看不出缝；网格之外的剪裁区域不动（有 /Background 时先铺底色）
void RasterDevice::drawMeshShade(const ShadeCmd &c, const Map2D &full, PixelBuffer &buf)
{
    const int w = buf.width();
    const int h = buf.height();
    if (w <= 0 || h <= 0 || !c.mesh)
        return;
    const uint8_t alpha255 =
        static_cast<uint8_t>(c.alpha >= 1.f ? 255 : std::clamp(c.alpha, 0.f, 1.f) * 255);
    if (!alpha255)
        return;
    const bool needMask = masked();
    if (c.hasBackground) {
        for (int py = 0; py < h; ++py) {
            uint8_t *row = buf.data() + static_cast<size_t>(py) * buf.stride();
            for (int px = 0; px < w; ++px) {
                uint32_t sa = alpha255;
                if (needMask) {
                    sa = static_cast<uint32_t>(sa * pixelCoverage(px, py) + 0.5f);
                    if (!sa)
                        continue;
                }
                blendPixel(row + static_cast<size_t>(px) * 4, c.background.r, c.background.g, c.background.b,
                           static_cast<uint8_t>(sa), c.blend);
            }
        }
    }
    for (const ShadeMesh::Tri &t : c.mesh->tris) {
        const Vec2 a = full.apply(t.p[0]), b = full.apply(t.p[1]), e = full.apply(t.p[2]);
        if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)
            || !std::isfinite(e.x) || !std::isfinite(e.y))
            continue;
        const float det = (b.x - a.x) * (e.y - a.y) - (e.x - a.x) * (b.y - a.y);
        if (std::fabs(det) < 1e-9f)
            continue;
        const float inv = 1.f / det;
        const int x0 = std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, e.x}))));
        const int y0 = std::max(0, static_cast<int>(std::floor(std::min({a.y, b.y, e.y}))));
        const int x1 = std::min(w - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, e.x}))));
        const int y1 = std::min(h - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, e.y}))));
        // 顶点处的预乘颜色
        const float pr[3] = {t.c[0].r * t.a[0], t.c[1].r * t.a[1], t.c[2].r * t.a[2]};
        const float pg[3] = {t.c[0].g * t.a[0], t.c[1].g * t.a[1], t.c[2].g * t.a[2]};
        const float pb[3] = {t.c[0].b * t.a[0], t.c[1].b * t.a[1], t.c[2].b * t.a[2]};
        const float pa[3] = {t.a[0], t.a[1], t.a[2]};
        for (int py = y0; py <= y1; ++py) {
            uint8_t *row = buf.data() + static_cast<size_t>(py) * buf.stride();
            const float dy = py + 0.5f - a.y;
            for (int px = x0; px <= x1; ++px) {
                const float dx = px + 0.5f - a.x;
                const float l1 = ((e.y - a.y) * dx - (e.x - a.x) * dy) * inv;
                const float l2 = (-(b.y - a.y) * dx + (b.x - a.x) * dy) * inv;
                const float l0 = 1.f - l1 - l2;
                if (l0 < 0.f || l1 < 0.f || l2 < 0.f)
                    continue;
                const float sa = pa[0] * l0 + pa[1] * l1 + pa[2] * l2;
                uint32_t a8 = static_cast<uint32_t>(sa * alpha255 + 0.5f);
                if (!a8)
                    continue;
                if (needMask) {
                    a8 = static_cast<uint32_t>(a8 * pixelCoverage(px, py) + 0.5f);
                    if (!a8)
                        continue;
                }
                const float invSa = sa > 1e-6f ? 1.f / sa : 0.f; // 预乘的颜色除回不透明度
                const float sr = pr[0] * l0 + pr[1] * l1 + pr[2] * l2;
                const float sg = pg[0] * l0 + pg[1] * l1 + pg[2] * l2;
                const float sb = pb[0] * l0 + pb[1] * l1 + pb[2] * l2;
                blendPixel(row + static_cast<size_t>(px) * 4,
                           static_cast<uint8_t>(std::clamp(sr * invSa, 0.f, 255.f)),
                           static_cast<uint8_t>(std::clamp(sg * invSa, 0.f, 255.f)),
                           static_cast<uint8_t>(std::clamp(sb * invSa, 0.f, 255.f)),
                           static_cast<uint8_t>(std::min<uint32_t>(a8, 255)), c.blend);
            }
        }
    }
}

void RasterDevice::drawShade(const ShadeCmd &c, const Map2D &full, PixelBuffer &buf)
{
    if (c.kind == ShadeCmd::Kind::Mesh) {
        drawMeshShade(c, full, buf);
        return;
    }
    if (!c.space)
        return;
    if (c.kind == ShadeCmd::Kind::Radial && !full.invertible())
        return;
    const int w = buf.width();
    const int h = buf.height();
    if (w <= 0 || h <= 0)
        return;

    // 颜色与不透明度只随一维参数 t 变化：预计算查找表，避免逐像素求值函数。
    // 函数输出比色彩空间分量多一个时，多出的是不透明度
    // （透明度扩展对渐变函数的规定，"黑→透明"一类的渐变阴影依赖它）。
    constexpr int kLut = 1024;
    struct LutEntry {
        uint8_t r, g, b, a;
    };
    std::vector<LutEntry> lut(static_cast<size_t>(kLut) + 1);
    const int nComps = c.space->components();
    const bool withAlpha = c.func && c.func->outputCount() >= nComps + 1;
    if (c.func) {
        float in[1] = {0.f};
        std::vector<float> out(static_cast<size_t>(std::max(4, c.func->outputCount())), 0.f);
        for (int i = 0; i <= kLut; ++i) {
            in[0] = c.dom0 + (c.dom1 - c.dom0) * (static_cast<float>(i) / kLut);
            c.func->evaluate(in, out.data());
            const Rgb8 rgb = c.space->toRgb(out.data());
            const uint8_t a =
                withAlpha
                    ? static_cast<uint8_t>(std::lround(
                          std::clamp(out[static_cast<size_t>(nComps)], 0.f, 1.f) * 255.f))
                    : 255;
            lut[static_cast<size_t>(i)] = LutEntry{rgb.r, rgb.g, rgb.b, a};
        }
    } else {
        std::fill(lut.begin(), lut.end(), LutEntry{c.color.r, c.color.g, c.color.b, 255});
    }
    const bool fillOutside = c.hasBackground;

    // 设备空间的渐变几何
    const Vec2 a = full.apply(c.p0);
    const Vec2 b = full.apply(c.p1);
    const Vec2 d = b - a;
    // 渐变空间 → 设备空间的线性部分的最大伸缩：圆经它变成椭圆，最大半轴 = 半径 × 它
    const float aa = full.a * full.a + full.b * full.b, cc = full.c * full.c + full.d * full.d;
    const float det2 = full.a * full.d - full.b * full.c;
    const float grow = std::sqrt(std::max(0.f, 0.5f * (aa + cc)
                                          + std::sqrt(std::max(0.f, 0.25f * (aa + cc) * (aa + cc)
                                                               - det2 * det2))));
    // 需要遍历的设备包围盒。带 /Background 时带状区之外也要铺背景色：渐变的轴、圆在哪里无关，
    // 整幅画布都扫（实际范围由剪裁决定）
    int x0 = 0, y0 = 0, x1 = w - 1, y1 = h - 1;
    const float len = std::sqrt(d.x * d.x + d.y * d.y);
    if (c.kind == ShadeCmd::Kind::Axial && len > 1e-6f && !fillOutside) {
        // 带状区：沿轴自起点到终点（/Extend 的一端无限延伸），垂直于轴的方向没有尽头。
        // 包围盒只在与轴平行的坐标上受限：轴水平时限制 x，轴竖直时限制 y——不能拿"轴两端点
        // 向外各伸一个画布对角线"来估，轴离画布比这更远时（如轴定义在页面底边、只渲染
        // 页面上部的切片）会漏掉带状区靠近画布边缘的部分。轴斜向时整幅画布都可能被扫到，
        // 按画布四角的参数判断带状区是否覆盖画布
        const Vec2 u(d.x / len, d.y / len);
        if (std::fabs(u.y) < 1e-6f || std::fabs(u.x) < 1e-6f) {
            const bool alongX = std::fabs(u.y) < 1e-6f;
            const float av = alongX ? a.x : a.y, bv = alongX ? b.x : b.y;
            float lo = std::min(av, bv), hi = std::max(av, bv);
            if (c.extend0) { // 越过起点 a 向外
                if (av <= bv)
                    lo = -1e30f;
                else
                    hi = 1e30f;
            }
            if (c.extend1) { // 越过终点 b 向外
                if (av <= bv)
                    hi = 1e30f;
                else
                    lo = -1e30f;
            }
            if (alongX) {
                x0 = std::max(x0, static_cast<int>(std::floor(lo)));
                x1 = std::min(x1, static_cast<int>(std::ceil(hi)));
            } else {
                y0 = std::max(y0, static_cast<int>(std::floor(lo)));
                y1 = std::min(y1, static_cast<int>(std::ceil(hi)));
            }
        } else {
            float tMin = 1e30f, tMax = -1e30f;
            for (Vec2 p : {Vec2(0.f, 0.f), Vec2(static_cast<float>(w), 0.f), Vec2(0.f, static_cast<float>(h)),
                           Vec2(static_cast<float>(w), static_cast<float>(h))}) {
                const Vec2 dp = p - a;
                const float t = (dp.x * d.x + dp.y * d.y) / (len * len);
                tMin = std::min(tMin, t);
                tMax = std::max(tMax, t);
            }
            if (!((c.extend0 || tMax >= 0.f) && (c.extend1 || tMin <= 1.f)))
                return;
        }
    } else if (c.kind == ShadeCmd::Kind::Radial && !fillOutside && !c.extend0 && !c.extend1) {
        // 两端都不延伸：渐变只在两个端圆所定的范围里（圆心沿连线从 c0 到 c1、半径从 r0 到 r1，
        // 整个圆族的包围盒不超过两个端圆的并）。带 /Extend 时圆族向外无界，不能拿"圆心向外伸一个
        // 画布对角线"来估——圆心在画布外很远时（切片）会漏掉整块区域：直接扫整幅画布
        const float ra = std::fabs(c.r0) * grow;
        const float rb = std::fabs(c.r1) * grow;
        Area box = Area::invalid();
        box.expandTo(Vec2(a.x - ra, a.y - ra));
        box.expandTo(Vec2(a.x + ra, a.y + ra));
        box.expandTo(Vec2(b.x - rb, b.y - rb));
        box.expandTo(Vec2(b.x + rb, b.y + rb));
        x0 = std::max(0, static_cast<int>(std::floor(box.l)));
        y0 = std::max(0, static_cast<int>(std::floor(box.b)));
        x1 = std::min(w - 1, static_cast<int>(std::ceil(box.r)));
        y1 = std::min(h - 1, static_cast<int>(std::ceil(box.t)));
    }

    const float invLen2 = len > 1e-6f ? 1.f / (len * len) : 0.f;
    // 径向的参数在渐变自己的坐标空间里求：那里的圆族才是圆（设备空间里是椭圆）
    const Map2D toShading = full.inverted();
    const Vec2 dc = c.p1 - c.p0;
    const float r0 = c.r0;
    const float dr = c.r1 - c.r0;
    const float qa = dc.x * dc.x + dc.y * dc.y - dr * dr;
    const uint8_t alpha255 =
        static_cast<uint8_t>(c.alpha >= 1.f ? 255 : std::clamp(c.alpha, 0.f, 1.f) * 255);

    const bool needMask = masked();
    for (int py = y0; py <= y1; ++py) {
        uint8_t *row = buf.data() + static_cast<size_t>(py) * buf.stride();
        for (int px = x0; px <= x1; ++px) {
            // 参数 t：轴向为轴上的投影；径向为经过该点的圆在圆族中的序号
            float t = 0.f;
            if (c.kind == ShadeCmd::Kind::Axial) {
                const Vec2 dp(px + 0.5f - a.x, py + 0.5f - a.y);
                t = (dp.x * d.x + dp.y * d.y) * invLen2;
            } else {
                const Vec2 dp = toShading.apply(Vec2(px + 0.5f, py + 0.5f)) - c.p0;
                // |p - (c0 + t dc)| = r0 + t dr
                float cc = dp.x * dp.x + dp.y * dp.y - r0 * r0;
                if (cc < 0.f) {
                    t = -1.f; // 起始圆内部
                } else {
                    float bb = -(dp.x * dc.x + dp.y * dc.y + r0 * dr);
                    if (std::fabs(qa) < 1e-6f) {
                        t = std::fabs(bb) < 1e-6f ? 0.f : -cc / (2.f * bb);
                    } else {
                        float disc = bb * bb - qa * cc;
                        if (disc < 0.f) {
                            t = 2.f; // 不在任何圆周上：圆族之外
                        } else {
                            float sq = std::sqrt(disc);
                            float t1 = (-bb - sq) / qa;
                            float t2 = (-bb + sq) / qa;
                            t = std::max(t1, t2);
                        }
                    }
                }
            }

            // /BBox 之外不画（连 /Background 也不铺）
            if (c.hasBox) {
                const Vec2 q = toShading.apply(Vec2(px + 0.5f, py + 0.5f));
                if (q.x < c.boxMin.x || q.x > c.boxMax.x || q.y < c.boxMin.y || q.y > c.boxMax.y)
                    continue;
            }
            LutEntry e;
            if ((t < 0.f && !c.extend0) || (t > 1.f && !c.extend1)) {
                if (!fillOutside)
                    continue;
                e = LutEntry{c.background.r, c.background.g, c.background.b, 255};
            } else {
                t = std::clamp(t, 0.f, 1.f);
                e = lut[static_cast<size_t>(t * kLut + 0.5f)];
            }
            // 源不透明度 = 渐变自身不透明度 × 命令常量不透明度 × 剪裁/软蒙版
            uint32_t sa = (e.a * alpha255 + 127) / 255;
            if (!sa)
                continue;
            if (needMask) {
                sa = static_cast<uint32_t>(sa * pixelCoverage(px, py) + 0.5f);
                if (!sa)
                    continue;
            }
            blendPixel(row + static_cast<size_t>(px) * 4, e.r, e.g, e.b, static_cast<uint8_t>(sa),
                       c.blend);
        }
    }
}

} // namespace dpeng
