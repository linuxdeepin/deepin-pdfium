// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// PDFium C 接口的兼容子集。
//
// 阅读器直接链接这组 C 接口来枚举页面上的图片对象（夜间模式给照片加蒙版）。
// 接口的形状、不透明句柄、对象类型编号与返回约定沿用 PDFium 公开 C API 的定义，
// 实现是本引擎自己的：
//  - 页面对象即页面绘制列表里的绘制命令（路径、文字、图像、渐变），表单（Form XObject）
//    里的对象一并展开，所以表单内的图片同样能被枚举到；
//  - 坐标是页面用户空间（pt，y 向上），原点取页面显示区域（/CropBox）的左下角，
//    与 DPdfPage::image() 的整页渲染一一对齐；页面尺寸为应用旋转之后的尺寸。

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#include "dpdfglobal.h"

#include "engine/content/drawlist.h"
#include "engine/format/docctx.h"
#include "engine/render/pagerender.h"

extern "C" {

typedef void *FPDF_DOCUMENT;
typedef void *FPDF_PAGE;
typedef void *FPDF_PAGEOBJECT;

FPDF_DOCUMENT FPDF_LoadDocument(const char *file_path, const char *password);
void FPDF_CloseDocument(FPDF_DOCUMENT document);
FPDF_PAGE FPDF_LoadPage(FPDF_DOCUMENT document, int page_index);
void FPDF_ClosePage(FPDF_PAGE page);
int FPDFPage_CountObjects(FPDF_PAGE page);
FPDF_PAGEOBJECT FPDFPage_GetObject(FPDF_PAGE page, int index);
int FPDFPageObj_GetType(FPDF_PAGEOBJECT page_object);
int FPDFPageObj_GetBounds(FPDF_PAGEOBJECT page_object, float *left, float *bottom,
                          float *right, float *top);
int FPDFPage_GetRotation(FPDF_PAGE page);
float FPDF_GetPageWidthF(FPDF_PAGE page);
float FPDF_GetPageHeightF(FPDF_PAGE page);
}

namespace {

// PDFium 的页面对象类型编号
enum PageObjectType {
    kPageObjText = 1,
    kPageObjPath = 2,
    kPageObjImage = 3,
    kPageObjShading = 4,
};

struct CapiDocument {
    std::unique_ptr<dpeng::DocumentCtx> ctx;
};

// 一个页面对象：绘制命令，加上算包围盒要用的页面信息
struct CapiObject {
    const dpeng::DrawCmd *cmd = nullptr;
    dpeng::Vec2 origin;   // 显示区域左下角在用户空间的位置（坐标原点）
    dpeng::Area pageBox;  // 显示区域（用户空间）
};

struct CapiPage {
    // 页面的绘制列表由它持有，页面对象指向其中的命令
    std::unique_ptr<dpeng::PageRenderer> renderer;
    std::vector<std::unique_ptr<CapiObject>> objects; // 按绘制顺序展开后的页面对象
    dpeng::Area crop;                                // 显示区域（用户空间）
    int rotation = 0;                                // 度（0/90/180/270）
};

// 把绘制列表里的页面对象按顺序收进表里（剪裁、软蒙版的进出不算对象；表单展开）
void collectObjects(const dpeng::DrawList &list, const dpeng::Vec2 &origin,
                    const dpeng::Area &pageBox, std::vector<std::unique_ptr<CapiObject>> *out)
{
    for (const auto &item : list.items) {
        const dpeng::DrawCmd *cmd = item.get();
        if (dynamic_cast<const dpeng::ClipPushCmd *>(cmd) || dynamic_cast<const dpeng::ClipPopCmd *>(cmd)
            || dynamic_cast<const dpeng::SoftMaskPushCmd *>(cmd)
            || dynamic_cast<const dpeng::SoftMaskPopCmd *>(cmd)) {
            continue;
        }
        if (auto *group = dynamic_cast<const dpeng::GroupCmd *>(cmd)) {
            if (group->group)
                collectObjects(*group->group, origin, pageBox, out);
            continue;
        }
        out->push_back(std::unique_ptr<CapiObject>(new CapiObject{cmd, origin, pageBox}));
    }
}

struct Bounds {
    float l = 0, b = 0, r = 0, t = 0;
    bool valid = false;

    void add(float x, float y)
    {
        if (!std::isfinite(x) || !std::isfinite(y))
            return;
        if (!valid) {
            l = r = x;
            b = t = y;
            valid = true;
            return;
        }
        l = std::min(l, x);
        r = std::max(r, x);
        b = std::min(b, y);
        t = std::max(t, y);
    }
    void expand(float d)
    {
        l -= d;
        r += d;
        b -= d;
        t += d;
    }
};

// 对象在页面用户空间里的包围盒
Bounds objectBounds(const CapiObject &object)
{
    const dpeng::DrawCmd *cmd = object.cmd;
    Bounds out;
    if (auto *img = dynamic_cast<const dpeng::ImageCmd *>(cmd)) {
        // 图像占单位方形 [0,1]²
        for (dpeng::Vec2 p : {dpeng::Vec2(0.f, 0.f), dpeng::Vec2(1.f, 0.f), dpeng::Vec2(0.f, 1.f),
                              dpeng::Vec2(1.f, 1.f)}) {
            const dpeng::Vec2 q = img->ctm.apply(p);
            out.add(q.x, q.y);
        }
    } else if (auto *fill = dynamic_cast<const dpeng::FillCmd *>(cmd)) {
        for (const auto &contour : fill->path)
            for (const dpeng::Vec2 p : contour) {
                const dpeng::Vec2 q = fill->ctm.apply(p);
                out.add(q.x, q.y);
            }
    } else if (auto *stroke = dynamic_cast<const dpeng::StrokeCmd *>(cmd)) {
        for (const auto &contour : stroke->path)
            for (const dpeng::Vec2 p : contour) {
                const dpeng::Vec2 q = stroke->ctm.apply(p);
                out.add(q.x, q.y);
            }
        // 线宽按变换两个方向上缩放里较大的那个折算，包围盒向四周扩半个线宽
        const float scale = std::max(std::hypot(stroke->ctm.a, stroke->ctm.b),
                                     std::hypot(stroke->ctm.c, stroke->ctm.d));
        out.expand(0.5f * stroke->width * scale);
    } else if (auto *text = dynamic_cast<const dpeng::TextCmd *>(cmd)) {
        // 文字：各字形的行框（基线上方 0.8 个字号、下方 0.25 个字号，宽取推进量）的并集
        for (const dpeng::GlyphItem &g : text->glyphs) {
            for (dpeng::Vec2 p : {dpeng::Vec2(0.f, -0.25f), dpeng::Vec2(0.f, 0.8f),
                                  dpeng::Vec2(g.advanceEm, -0.25f), dpeng::Vec2(g.advanceEm, 0.8f)}) {
                const dpeng::Vec2 q = g.trm.apply(p);
                out.add(q.x, q.y);
            }
        }
    } else if (dynamic_cast<const dpeng::ShadeCmd *>(cmd)) {
        // 渐变铺满当时的剪裁区域，取整个显示区域
        out.l = object.pageBox.l;
        out.r = object.pageBox.r;
        out.b = object.pageBox.b;
        out.t = object.pageBox.t;
        out.valid = true;
    }
    return out;
}

} // namespace

FPDF_DOCUMENT FPDF_LoadDocument(const char *file_path, const char *password)
{
    if (!file_path || !*file_path)
        return nullptr;
    // 口令不对（含没给口令的加密文档）、加密方案不支持时都返回空，与 PDFium 一致
    DPdfMutexLocker locker(QString::fromLatin1("FPDF_LoadDocument"));
    dpeng::OpenStatus st;
    std::unique_ptr<dpeng::DocumentCtx> ctx = dpeng::DocumentCtx::loadFile(
        file_path, password ? std::string(password) : std::string(), st);
    if (!ctx)
        return nullptr;
    return new CapiDocument{std::move(ctx)};
}

void FPDF_CloseDocument(FPDF_DOCUMENT document)
{
    if (!document)
        return;
    DPdfMutexLocker locker(QString::fromLatin1("FPDF_CloseDocument"));
    delete static_cast<CapiDocument *>(document);
}

FPDF_PAGE FPDF_LoadPage(FPDF_DOCUMENT document, int page_index)
{
    if (!document)
        return nullptr;
    DPdfMutexLocker locker(QString::fromLatin1("FPDF_LoadPage"));
    CapiDocument *doc = static_cast<CapiDocument *>(document);
    const dpeng::PageSnapshot *snap = doc->ctx->pageSnapshotAt(page_index);
    if (!snap || snap->unresolved) // 占位页：页面对象读不出，与 PDFium 一样返回空
        return nullptr;
    std::unique_ptr<CapiPage> page(new CapiPage());
    page->renderer = std::make_unique<dpeng::PageRenderer>(doc->ctx.get(), snap);
    // 解析页面内容；没有内容（或内容读不出）的页面对象表为空
    const dpeng::DrawList *list = page->renderer->drawList();
    page->rotation = page->renderer->rotation();
    // 视图整幅对应回用户空间就是显示区域
    page->crop = page->renderer->viewToUser(
        dpeng::Area(0.f, 0.f, page->renderer->viewWidthPt(), page->renderer->viewHeightPt()), 1.f, 1.f);
    if (list)
        collectObjects(*list, dpeng::Vec2(page->crop.l, page->crop.b), page->crop, &page->objects);
    return page.release();
}

void FPDF_ClosePage(FPDF_PAGE page)
{
    if (!page)
        return;
    DPdfMutexLocker locker(QString::fromLatin1("FPDF_ClosePage"));
    delete static_cast<CapiPage *>(page);
}

int FPDFPage_CountObjects(FPDF_PAGE page)
{
    if (!page)
        return -1; // 与 PDFium 一致：空句柄返回 -1
    DPdfMutexLocker locker(QString::fromLatin1("FPDFPage_CountObjects"));
    return static_cast<int>(static_cast<CapiPage *>(page)->objects.size());
}

FPDF_PAGEOBJECT FPDFPage_GetObject(FPDF_PAGE page, int index)
{
    if (!page)
        return nullptr;
    DPdfMutexLocker locker(QString::fromLatin1("FPDFPage_GetObject"));
    const auto &objects = static_cast<CapiPage *>(page)->objects;
    if (index < 0 || static_cast<size_t>(index) >= objects.size())
        return nullptr;
    return objects[static_cast<size_t>(index)].get();
}

int FPDFPageObj_GetType(FPDF_PAGEOBJECT page_object)
{
    const dpeng::DrawCmd *cmd = page_object ? static_cast<CapiObject *>(page_object)->cmd : nullptr;
    if (!cmd)
        return 0;
    if (dynamic_cast<const dpeng::TextCmd *>(cmd))
        return kPageObjText;
    if (dynamic_cast<const dpeng::FillCmd *>(cmd) || dynamic_cast<const dpeng::StrokeCmd *>(cmd))
        return kPageObjPath;
    if (dynamic_cast<const dpeng::ImageCmd *>(cmd))
        return kPageObjImage;
    if (dynamic_cast<const dpeng::ShadeCmd *>(cmd))
        return kPageObjShading;
    return 0;
}

int FPDFPageObj_GetBounds(FPDF_PAGEOBJECT page_object, float *left, float *bottom, float *right,
                          float *top)
{
    if (!page_object)
        return 0;
    const CapiObject &object = *static_cast<CapiObject *>(page_object);
    const Bounds b = objectBounds(object);
    if (!b.valid)
        return 0;
    if (left)
        *left = b.l - object.origin.x;
    if (bottom)
        *bottom = b.b - object.origin.y;
    if (right)
        *right = b.r - object.origin.x;
    if (top)
        *top = b.t - object.origin.y;
    return 1;
}

int FPDFPage_GetRotation(FPDF_PAGE page)
{
    if (!page)
        return -1;
    DPdfMutexLocker locker(QString::fromLatin1("FPDFPage_GetRotation"));
    const int degrees = static_cast<CapiPage *>(page)->rotation;
    return ((degrees % 360) + 360) % 360 / 90;
}

float FPDF_GetPageWidthF(FPDF_PAGE page)
{
    if (!page)
        return 0.f;
    DPdfMutexLocker locker(QString::fromLatin1("FPDF_GetPageWidthF"));
    CapiPage *p = static_cast<CapiPage *>(page);
    return p->rotation == 90 || p->rotation == 270 ? p->crop.height() : p->crop.width();
}

float FPDF_GetPageHeightF(FPDF_PAGE page)
{
    if (!page)
        return 0.f;
    DPdfMutexLocker locker(QString::fromLatin1("FPDF_GetPageHeightF"));
    CapiPage *p = static_cast<CapiPage *>(page);
    return p->rotation == 90 || p->rotation == 270 ? p->crop.width() : p->crop.height();
}
