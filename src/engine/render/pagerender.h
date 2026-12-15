// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_PAGERENDER_H
#define DPENG_PAGERENDER_H

#include <memory>

#include "base/geom.h"
#include "content/drawlist.h"
#include "format/docctx.h"
#include "raster/pixbuf.h"

namespace dpeng {

class TextFlow;

// 页面渲染器：解释内容流构建 DrawList（懒构建缓存），并按
// "完整尺寸 + 切片" 契约光栅化（对齐旧实现的 FPDF_RenderPageBitmap 语义）。
class PageRenderer {
public:
    PageRenderer(DocumentCtx *ctx, const PageSnapshot *snap);
    ~PageRenderer(); // TextFlow 前置类型：析构需在实现侧

    // 页面几何（旋转后视图尺寸，pt）
    double viewWidthPt() const { return mWidthPt; }
    double viewHeightPt() const { return mHeightPt; }
    int rotation() const { return mRotation; }

    DrawList *drawList();
    class TextFlow *textFlow(); // M2：字符链（懒构建）

    // 光栅化到 buf。
    // srcW/srcH：完整目标位图尺寸（切片矩阵按此缩放）；
    // sx/sy：切片在完整位图中的起点；buf 的宽高即切片尺寸。
    void render(PixelBuffer &buf, int srcW, int srcH, int sx, int sy);

    // ---- 用户空间 ↔ 视图坐标 ----
    // 视图坐标：左上原点、y 向下、未旋转（/Rotate 已折算），单位由 sx/sy 给出
    // （每 pt 对应的视图单位数，如 xRes/72）。与 render() 共用同一页面矩阵
    // （含 CropBox 平移与 /Rotate），故文字框、搜索框、注释框与渲染输出天然对齐。

    // 用户空间矩形（y 向上）→ 视图包围盒（返回值 t < b）
    Area userToView(const Area &user, float sx, float sy) const;
    // 视图矩形（t < b）→ 用户空间包围盒（y 向上）；矩阵不可逆时返回空盒
    Area viewToUser(const Area &view, float sx, float sy) const;

    // 图片对象的包围盒：与 render(buf, viewW, viewH) 整页输出对齐的视图矩形
    // （t < b，已裁到视图范围内）。含透明度组内的图片；软蒙版组的内容不可见，不计。
    // 需要构建绘制列表，故非 const（与 drawList() 一致）。
    std::vector<Area> imageBounds(int viewW, int viewH);

private:
    void loadGeometry();
    // 用户空间 → 视图的仿射：kx/ky 为每 pt 的视图单位数，视图原点在 CropBox 旋转后的左上角
    Map2D viewMatrix(float kx, float ky) const;
    Map2D pageMatrix(int srcW, int srcH, int sx, int sy) const;

    DocumentCtx *mCtx;
    PageSnapshot mSnap;
    bool mGeometryReady = false;
    Area mCrop = Area(0, 792, 612, 0);
    int mRotation = 0;
    double mWidthPt = 0, mHeightPt = 0;

    std::shared_ptr<DrawList> mList;
    bool mListTried = false;
    std::unique_ptr<class TextFlow> mFlow; // 前置类型不完整，指针持有
};

} // namespace dpeng

#endif // DPENG_PAGERENDER_H
