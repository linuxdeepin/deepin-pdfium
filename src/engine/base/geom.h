// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_GEOM_H
#define DPENG_GEOM_H

#include <cmath>
#include <cstdint>

namespace dpeng {

// 二维向量（PDF 用户空间点）
struct Vec2 {
    float x = 0.f;
    float y = 0.f;

    Vec2() = default;
    Vec2(float px, float py) : x(px), y(py) {}

    Vec2 operator+(const Vec2 &o) const { return Vec2(x + o.x, y + o.y); }
    Vec2 operator-(const Vec2 &o) const { return Vec2(x - o.x, y - o.y); }
    Vec2 operator*(float s) const { return Vec2(x * s, y * s); }
    bool operator==(const Vec2 &o) const { return x == o.x && y == o.y; }
};

// 浮点矩形：存储为 (left, top, right, bottom) 数对。
// 约定：在 PDF 用户空间中 top > bottom（y 向上）；在视图空间中 top < bottom（y 向下）。
// 本结构只做数值容器，方向语义由使用方保证。
struct Area {
    float l = 0.f;
    float t = 0.f;
    float r = 0.f;
    float b = 0.f;

    Area() = default;
    Area(float pl, float pt, float pr, float pb) : l(pl), t(pt), r(pr), b(pb) {}

    float width() const { return r - l; }
    float height() const { return t - b; }
    bool empty() const { return r <= l || t <= b; }
    bool isFinite() const
    {
        return std::isfinite(l) && std::isfinite(t) && std::isfinite(r) && std::isfinite(b);
    }

    // 累积未初始化标记：expandTo 首个点之前的空状态
    bool unset = true;

    // 无效/空盒的规范表示
    static Area invalid() { return Area(1e30f, -1e30f, -1e30f, 1e30f); }

    void unite(const Area &o)
    {
        if (!o.isFinite() || o.unset)
            return;
        if (unset || !isFinite()) {
            *this = o;
            return;
        }
        if (o.l < l) l = o.l;
        if (o.t > t) t = o.t;
        if (o.r > r) r = o.r;
        if (o.b < b) b = o.b;
        unset = false;
    }

    Area united(const Area &o) const
    {
        Area a = *this;
        a.unite(o);
        return a;
    }

    bool intersects(const Area &o) const
    {
        return !(o.l >= r || o.r <= l || o.b >= t || o.t <= b);
    }

    void expandTo(Vec2 p)
    {
        if (!std::isfinite(p.x) || !std::isfinite(p.y))
            return;
        if (unset) {
            l = r = p.x;
            t = b = p.y;
            unset = false;
            return;
        }
        if (p.x < l) l = p.x;
        if (p.x > r) r = p.x;
        if (p.y > t) t = p.y;
        if (p.y < b) b = p.y;
    }

    bool contains(Vec2 p) const { return p.x >= l && p.x <= r && p.y <= t && p.y >= b; }
};

// 整数像素矩形（y 向下视图空间）
struct Tile {
    int l = 0;
    int t = 0;
    int r = 0;
    int b = 0;

    Tile() = default;
    Tile(int pl, int pt, int pr, int pb) : l(pl), t(pt), r(pr), b(pb) {}

    int width() const { return r - l; }
    int height() const { return b - t; }
    bool empty() const { return r <= l || b <= t; }
    bool valid() const { return !empty(); }

    void intersectWith(const Tile &o)
    {
        if (o.l > l) l = o.l;
        if (o.t > t) t = o.t;
        if (o.r < r) r = o.r;
        if (o.b < b) b = o.b;
        if (empty())
            l = t = r = b = 0;
    }
};

// 2x3 仿射映射：x' = a*x + c*y + e ; y' = b*x + d*y + f
struct Map2D {
    float a = 1.f, b = 0.f, c = 0.f, d = 1.f, e = 0.f, f = 0.f;

    Map2D() = default;
    Map2D(float pa, float pb, float pc, float pd, float pe, float pf)
        : a(pa), b(pb), c(pc), d(pd), e(pe), f(pf)
    {
    }

    static Map2D identity() { return Map2D(); }
    static Map2D translating(float tx, float ty)
    {
        Map2D m;
        m.e = tx;
        m.f = ty;
        return m;
    }
    static Map2D scaling(float sx, float sy)
    {
        Map2D m;
        m.a = sx;
        m.d = sy;
        return m;
    }
    // 逆时针旋转（数学正方向），qtr 为 90 度的倍数
    static Map2D rotatingQuarter(int qtr)
    {
        Map2D m;
        switch (((qtr % 4) + 4) % 4) {
        case 1: m.a = 0; m.b = 1; m.c = -1; m.d = 0; break;
        case 2: m.a = -1; m.b = 0; m.c = 0; m.d = -1; break;
        case 3: m.a = 0; m.b = -1; m.c = 1; m.d = 0; break;
        default: break;
        }
        return m;
    }

    // 复合：结果先应用 rhs 再应用 this（与矩阵乘法 this * rhs 一致）
    Map2D operator*(const Map2D &rhs) const
    {
        Map2D o;
        o.a = a * rhs.a + c * rhs.b;
        o.b = b * rhs.a + d * rhs.b;
        o.c = a * rhs.c + c * rhs.d;
        o.d = b * rhs.c + d * rhs.d;
        o.e = a * rhs.e + c * rhs.f + e;
        o.f = b * rhs.e + d * rhs.f + f;
        return o;
    }

    Vec2 apply(Vec2 p) const { return Vec2(a * p.x + c * p.y + e, b * p.x + d * p.y + f); }

    float determinant() const { return a * d - b * c; }

    bool invertible() const
    {
        float det = determinant();
        return std::isfinite(det) && std::fabs(det) > 1e-12f;
    }

    bool invertTo(Map2D &out) const
    {
        float det = determinant();
        if (!std::isfinite(det) || std::fabs(det) < 1e-12f)
            return false;
        float inv = 1.f / det;
        Map2D o;
        o.a = d * inv;
        o.b = -b * inv;
        o.c = -c * inv;
        o.d = a * inv;
        o.e = (c * f - d * e) * inv;
        o.f = (b * e - a * f) * inv;
        out = o;
        return true;
    }

    Map2D inverted() const
    {
        Map2D o = identity();
        invertTo(o);
        return o;
    }
};

// 矩形经仿射映射后的包围盒（变换四角取并）
inline Area mapArea(const Map2D &m, const Area &box)
{
    Vec2 c0 = m.apply(Vec2(box.l, box.b));
    Vec2 c1 = m.apply(Vec2(box.r, box.b));
    Vec2 c2 = m.apply(Vec2(box.l, box.t));
    Vec2 c3 = m.apply(Vec2(box.r, box.t));
    Area out = Area::invalid();
    out.expandTo(c0);
    out.expandTo(c1);
    out.expandTo(c2);
    out.expandTo(c3);
    return out;
}

} // namespace dpeng

#endif // DPENG_GEOM_H
