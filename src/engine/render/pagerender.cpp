// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "pagerender.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "content/interpret.h"
#include "markup/annottab.h"
#include "raster/rasterdev.h"
#include "text/textflow.h"

namespace dpeng {

PageRenderer::PageRenderer(DocumentCtx *ctx, const PageSnapshot *snap)
    : mCtx(ctx), mSnap(*snap)
{
    loadGeometry();
}

PageRenderer::~PageRenderer() = default;

namespace {

bool parseBox(const PdfVar &v, Area *out)
{
    if (const PdfArray *arr = varAsArray(v)) {
        if (arr->items.size() != 4)
            return false;
        double x1 = varNumber(arr->items[0], 0), y1 = varNumber(arr->items[1], 0);
        double x2 = varNumber(arr->items[2], 0), y2 = varNumber(arr->items[3], 0);
        *out = Area(static_cast<float>(std::min(x1, x2)), static_cast<float>(std::max(y1, y2)),
                    static_cast<float>(std::max(x1, x2)), static_cast<float>(std::min(y1, y2)));
        return true;
    }
    return false;
}

// 绘制列表中图片对象的用户空间包围盒（图像占单位方形 [0,1]²，命令 ctm 将其映射
// 到页面用户空间）。递归进入透明度组；软蒙版组只用于求遮罩，其内容不可见，不计。
void collectImageBoxes(const DrawList &list, std::vector<Area> *out)
{
    for (const auto &c : list.items) {
        if (auto *img = dynamic_cast<const ImageCmd *>(c.get())) {
            out->push_back(mapArea(img->ctm, Area(0, 1, 1, 0)));
        } else if (auto *grp = dynamic_cast<const GroupCmd *>(c.get())) {
            if (grp->group)
                collectImageBoxes(*grp->group, out);
        }
    }
}

} // namespace

void PageRenderer::loadGeometry()
{
    if (mGeometryReady)
        return;
    mGeometryReady = true;

    Area box;
    // 页面框可能是间接引用（同一次表达式内解析并取用，不留悬空指针）
    const bool ok = parseBox(mCtx->resolve(mSnap.cropBox), &box)
                    || parseBox(mCtx->resolve(mSnap.mediaBox), &box);
    if (!ok || box.empty())
        box = Area(0, 792, 612, 0); // 缺省 US Letter

    mCrop = box;
    mRotation = ((mSnap.rotate % 360) + 360) % 360;
    if (mRotation == 90 || mRotation == 270) {
        mWidthPt = box.height();
        mHeightPt = box.width();
    } else {
        mWidthPt = box.width();
        mHeightPt = box.height();
    }
}

DrawList *PageRenderer::drawList()
{
    if (!mList && !mListTried) {
        mListTried = true;
        const PdfDict *d = mSnap.dict.get();
        const PdfVar *content = d ? dictGet(d, "Contents") : nullptr;
        PdfVar resVar;
        if (mSnap.resources.index() != 0)
            resVar = mSnap.resources;
        else
            resVar = makeNull();
        if (content)
            mList = interpretContent(mCtx, *content, resVar, {});
    }
    return mList.get();
}

TextFlow *PageRenderer::textFlow()
{
    if (!mFlow) {
        // 文本层的"同一行"按显示方向判断：给出用户空间 → 视图的线性部分与视图尺寸
        const DrawList *list = drawList(); // 同时载入页面框与旋转
        const bool sideways = mRotation == 90 || mRotation == 270;
        mFlow = TextFlow::build(list, viewMatrix(1.f, 1.f),
                                sideways ? mCrop.height() : mCrop.width(),
                                sideways ? mCrop.width() : mCrop.height());
    }
    return mFlow.get();
}

// 用户空间 → 视图的仿射。视图左上角对应 CropBox 按 /Rotate 旋转后的左上角。
Map2D PageRenderer::viewMatrix(float kx, float ky) const
{
    const float l = mCrop.l, r = mCrop.r, b = mCrop.b, t = mCrop.t;
    const float w = mCrop.width(), h = mCrop.height();
    if (w <= 0 || h <= 0)
        return Map2D::identity();

    // 用户空间中与视图 左上(v0) / 右上(v1) / 左下(v3) 对应的角点
    Vec2 u0, u1, u3;
    switch (mRotation) {
    case 90: // 顺时针 90°：用户左下 → 视图左上
        u0 = Vec2(l, b);
        u1 = Vec2(l, t);
        u3 = Vec2(r, b);
        break;
    case 180:
        u0 = Vec2(r, b);
        u1 = Vec2(l, b);
        u3 = Vec2(r, t);
        break;
    case 270:
        u0 = Vec2(r, t);
        u1 = Vec2(r, b);
        u3 = Vec2(l, t);
        break;
    case 0:
    default:
        u0 = Vec2(l, t);
        u1 = Vec2(r, t);
        u3 = Vec2(l, b);
        break;
    }

    // 轴基向量：视图 x 轴 = (u1−u0)/视图宽，视图 y 轴 = (u3−u0)/视图高
    // （均为单位化方向，再乘每 pt 的视图单位数）。
    // 注意除数是旋转后的视图尺寸：转 90°/270° 时视图宽对应页面的高。
    const float viewW = static_cast<float>(mWidthPt);
    const float viewH = static_cast<float>(mHeightPt);
    if (!(viewW > 0.f) || !(viewH > 0.f))
        return Map2D::identity();
    Vec2 xAxis((u1.x - u0.x) / viewW, (u1.y - u0.y) / viewW);
    Vec2 yAxis((u3.x - u0.x) / viewH, (u3.y - u0.y) / viewH);
    Map2D m(xAxis.x * kx, xAxis.y * kx, yAxis.x * ky, yAxis.y * ky, 0, 0);
    // 原点：u0 映射到视图 (0,0)
    m.e = -m.a * u0.x - m.c * u0.y;
    m.f = -m.b * u0.x - m.d * u0.y;
    return m;
}

Area PageRenderer::userToView(const Area &user, float sx, float sy) const
{
    // mapArea 给出的是各方向上的数值极值（t = 最大 y）。视图 y 向下，最大 y 是底边：
    // 这里换回视图约定——t 为上沿、b 为下沿（t < b），与说明及适配层构造 QRectF 的方式一致
    Area v = mapArea(viewMatrix(sx, sy), user);
    std::swap(v.t, v.b);
    return v;
}

Area PageRenderer::viewToUser(const Area &view, float sx, float sy) const
{
    Map2D m = viewMatrix(sx, sy);
    if (!m.invertible())
        return Area();
    return mapArea(m.inverted(), view);
}

Map2D PageRenderer::pageMatrix(int srcW, int srcH, int sx, int sy) const
{
    if (!(mWidthPt > 0.0) || !(mHeightPt > 0.0))
        return Map2D::identity();
    // 每 pt 的像素数按旋转后的视图尺寸计算（srcW×srcH 即视图尺寸）
    Map2D m = viewMatrix(static_cast<float>(srcW) / static_cast<float>(mWidthPt),
                         static_cast<float>(srcH) / static_cast<float>(mHeightPt));
    if (sx == 0 && sy == 0)
        return m;
    // 切片平移：先按整页尺寸映射，再平移到切片位图坐标
    // （切片的 (0,0) 对应整页位图的 (sx, sy)）
    return Map2D::translating(static_cast<float>(-sx), static_cast<float>(-sy)) * m;
}

std::vector<Area> PageRenderer::imageBounds(int viewW, int viewH)
{
    std::vector<Area> out;
    if (viewW <= 0 || viewH <= 0 || !(mWidthPt > 0.0) || !(mHeightPt > 0.0))
        return out;
    DrawList *list = drawList();
    if (!list)
        return out;

    std::vector<Area> boxes;
    collectImageBoxes(*list, &boxes);

    // 与 pageMatrix(viewW, viewH) 的整页渲染同一映射
    const Map2D m = viewMatrix(static_cast<float>(viewW) / static_cast<float>(mWidthPt),
                               static_cast<float>(viewH) / static_cast<float>(mHeightPt));
    // 视图范围（左上原点，t < b）：伸出页面的部分裁掉
    const Area page(0.f, 0.f, static_cast<float>(viewW), static_cast<float>(viewH));
    for (const Area &u : boxes) {
        if (u.unset)
            continue;
        Area v = mapArea(m, u);
        if (!v.isFinite())
            continue;
        std::swap(v.t, v.b); // 数值极值 → 视图约定（t = 上沿、b = 下沿）
        const float left = std::max(v.l, page.l), right = std::min(v.r, page.r);
        const float top = std::max(v.t, page.t), bottom = std::min(v.b, page.b);
        // 视图约定下 t < b，不能用 Area::empty()（它按用户空间的 t > b 判断）
        if (!(right > left) || !(bottom > top))
            continue;
        Area c(left, top, right, bottom);
        c.unset = false;
        out.push_back(c);
    }
    return out;
}

void PageRenderer::render(PixelBuffer &buf, int srcW, int srcH, int sx, int sy)
{
    buf.fillWhite();
    RasterDevice dev;
    Map2D m = pageMatrix(srcW, srcH, sx, sy);

    DrawList *list = drawList();
    if (list)
        dev.render(*list, buf, m);

    // 注释外观叠加：内容之后按 /Annots 顺序绘制。每次渲染重新加载注释表，
    // 新增 / 修改 / 删除注释后的下一次渲染即可反映出来。
    // 整页渲染才带表单域注释（签章等），切片不带
    const bool fullPage = sx == 0 && sy == 0 && buf.width() == srcW && buf.height() == srcH;
    auto table = AnnotTable::load(mCtx, &mSnap);
    if (table && !table->entries().empty()) {
        DrawList overlay;
        appendAnnotOverlay(mCtx, &mSnap, *table, &overlay, fullPage);
        if (!overlay.items.empty())
            dev.render(overlay, buf, m);
    }
}

} // namespace dpeng
