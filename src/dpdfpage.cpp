// SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dpdfdoc.h"
#include "dpdfpage.h"
#include "dpdfannot.h"
#include "dpdflog.h"

#include "dpdf_p.h"

#include "engine/base/geom.h"
#include "engine/markup/annottab.h"
#include "engine/render/pagerender.h"
#include "engine/text/textflow.h"
#include "engine/writer/pdfwriter.h"

#include <QFile>
#include <QTemporaryDir>
#include <QUuid>
#include <unistd.h>

#include <algorithm>

Q_DECLARE_LOGGING_CATEGORY(dpfLog)

using dpeng::PageSnapshot;
using dpeng::PdfArray;
using dpeng::PdfDict;
using dpeng::PdfVar;
using dpeng::dictGet;
using dpeng::varAsArray;
using dpeng::varNumber;

namespace {

// 解析 [llx lly urx ury] 数组；失败返回 false
bool parseBoxArray(const PdfVar &v, dpeng::Area *out)
{
    if (const PdfArray *arr = varAsArray(v)) {
        if (arr->items.size() != 4)
            return false;
        double x1 = varNumber(arr->items[0], 0);
        double y1 = varNumber(arr->items[1], 0);
        double x2 = varNumber(arr->items[2], 0);
        double y2 = varNumber(arr->items[3], 0);
        if (out) {
            out->l = static_cast<float>(std::min(x1, x2));
            out->b = static_cast<float>(std::min(y1, y2));
            out->r = static_cast<float>(std::max(x1, x2));
            out->t = static_cast<float>(std::max(y1, y2));
        }
        return true;
    }
    return false;
}

} // namespace

class DPdfPagePrivate
{
public:
    DPdfPagePrivate(DPdfDocHandler *handler, int index, qreal xRes, qreal yRes);
    ~DPdfPagePrivate();

    QSizeF sizeF() const
    {
        return QSizeF(m_widthPt * m_xRes / 72.0, m_heightPt * m_yRes / 72.0);
    }

    // pt → 目标像素（DPI 缩放）
    QRectF transPointToPixel(const QRectF &rect) const
    {
        return QRectF(rect.x() * m_xRes / 72.0, rect.y() * m_yRes / 72.0,
                      rect.width() * m_xRes / 72.0, rect.height() * m_yRes / 72.0);
    }
    QPointF transPixelToPoint(const QPointF &pos) const
    {
        return QPointF(pos.x() * 72.0 / m_xRes, pos.y() * 72.0 / m_yRes);
    }
    QRectF transPixelToPoint(const QRectF &rect) const
    {
        return QRectF(rect.x() * 72.0 / m_xRes, rect.y() * 72.0 / m_yRes,
                      rect.width() * 72.0 / m_xRes, rect.height() * 72.0 / m_yRes);
    }

    bool m_valid = false;
    DPdfDocHandler *m_handler = nullptr;
    int m_index = -1;
    qreal m_xRes = 72;
    qreal m_yRes = 72;

    dpeng::Area m_cropPt;    // CropBox（pt，PDF 坐标 y 向上）
    int m_rotation = 0;      // /Rotate（0/90/180/270）
    double m_widthPt = 0;    // 旋转后视图宽
    double m_heightPt = 0;   // 旋转后视图高

    // 渲染器（懒构建）。mutable：只读接口按需取页面几何，不改变页面的可观察状态
    mutable std::unique_ptr<dpeng::PageRenderer> m_renderer;
    std::unique_ptr<dpeng::AnnotTable> m_annots;     // M3 注释表（懒加载）
    QList<DPdfAnnot *> m_dAnnots;                    // 与注释表条目一一对应

    // 注释表懒加载 + 包装对象同步（保持索引一一对应，Unknown 占位）
    dpeng::AnnotTable *annotTable()
    {
        if (!m_annots && m_handler && m_handler->ctx) {
            const dpeng::PageSnapshot *snap = m_handler->ctx->pageSnapshotAt(m_index);
            if (!snap)
                return nullptr;
            m_annots = dpeng::AnnotTable::load(m_handler->ctx, snap);
            loadAnnotWrappers();
        }
        return m_annots.get();
    }

    // 包装对象与注释表条目一一对应（对齐旧实现的 m_dAnnots 索引语义）。
    // 只在首次加载时整体建立：调用方长期持有这些指针，之后的新增只追加、更新原地刷新、
    // 删除只动对应的那一个——指针在注释被删除前必须保持有效且稳定
    void loadAnnotWrappers();
    DPdfAnnot *wrapEntry(const dpeng::AnnotTable::Entry &e);
    void syncWrapper(DPdfAnnot *wrap, const dpeng::AnnotTable::Entry &e);

    // Entry → 视图像素矩形
    QRectF entryRectToPixel(const dpeng::AnnotTable::Entry &e) const
    {
        return areaToPixel(e.rect);
    }
    // 高亮的一组四边形 → 视图像素矩形
    QList<QRectF> quadsToPixel(const dpeng::AnnotTable::Entry &e) const;

    // 渲染器懒构建
    dpeng::PageRenderer *renderer() const
    {
        if (!m_renderer && m_handler && m_handler->ctx) {
            const dpeng::PageSnapshot *snap = m_handler->ctx->pageSnapshotAt(m_index);
            if (snap)
                m_renderer = std::make_unique<dpeng::PageRenderer>(m_handler->ctx, snap);
        }
        return m_renderer.get();
    }

    // 每一 pt 对应的页面逻辑像素数
    float unitsPerPtX() const { return static_cast<float>(m_xRes / 72.0); }
    float unitsPerPtY() const { return static_cast<float>(m_yRes / 72.0); }

    // 用户空间矩形 → 页面逻辑像素（左上原点、y 向下；已折算 CropBox 与页面 /Rotate，
    // 与 image() 的输出对齐）
    QRectF areaToPixel(const dpeng::Area &a) const
    {
        dpeng::PageRenderer *r = renderer();
        if (!r)
            return QRectF();
        dpeng::Area v = r->userToView(a, unitsPerPtX(), unitsPerPtY());
        return QRectF(v.l, v.t, v.r - v.l, v.b - v.t);
    }
    // 页面逻辑像素 → 用户空间包围盒
    dpeng::Area pixelToArea(const QRectF &r) const
    {
        dpeng::PageRenderer *ren = renderer();
        if (!ren)
            return dpeng::Area();
        return ren->viewToUser(
            dpeng::Area(static_cast<float>(r.left()), static_cast<float>(r.top()),
                        static_cast<float>(r.right()), static_cast<float>(r.bottom())),
            unitsPerPtX(), unitsPerPtY());
    }
    // 页面逻辑像素点 → 用户空间点
    QPointF pixelToPoint(const QPointF &p) const
    {
        dpeng::Area a = pixelToArea(QRectF(p, QSizeF(0, 0)));
        return QPointF((a.l + a.r) * 0.5, (a.t + a.b) * 0.5);
    }
    // 以用户空间某点为中心的正方形（边长 sidePt，单位 pt）
    static dpeng::Area squareAround(const QPointF &centerPt, double sidePt)
    {
        double half = sidePt * 0.5;
        dpeng::Area rect(static_cast<float>(centerPt.x() - half),
                         static_cast<float>(centerPt.y() + half),
                         static_cast<float>(centerPt.x() + half),
                         static_cast<float>(centerPt.y() - half));
        rect.unset = false;
        return rect;
    }
};

DPdfPagePrivate::DPdfPagePrivate(DPdfDocHandler *handler, int index, qreal xRes, qreal yRes)
    : m_handler(handler), m_index(index), m_xRes(xRes), m_yRes(yRes)
{
    DPdfMutexLocker locker("DPdfPagePrivate ctor index = " + QString::number(index));
    if (!m_handler || !m_handler->ctx)
        return;

    const PageSnapshot *snap = m_handler->ctx->pageSnapshotAt(index);
    // 占位页（页树里这一项坏了）是无效页，与旧实现取不到页对象时一致
    if (!snap || snap->unresolved)
        return;

    // CropBox 优先，缺省 MediaBox，再缺省 A4（对齐 pdfium 行为）
    dpeng::Area box;
    // 页面框可以是间接引用，先穿透
    bool haveBox = parseBoxArray(m_handler->ctx->resolve(snap->cropBox), &box)
                   || parseBoxArray(m_handler->ctx->resolve(snap->mediaBox), &box);
    if (!haveBox)
        box = dpeng::Area(0, 792, 612, 0); // US Letter，pdfium 缺省页盒

    int rot = ((snap->rotate % 360) + 360) % 360;
    m_rotation = rot;
    double w = box.width();
    double h = box.height();
    if (rot == 90 || rot == 270) {
        m_widthPt = h;
        m_heightPt = w;
    } else {
        m_widthPt = w;
        m_heightPt = h;
    }
    m_cropPt = box;
    m_valid = true;
}

DPdfPagePrivate::~DPdfPagePrivate()
{
}

// ---------- DPdfPage ----------

DPdfPage::DPdfPage(DPdfDocHandler *handler, int pageIndex, qreal xRes, qreal yRes)
    : d_ptr(new DPdfPagePrivate(handler, pageIndex, xRes, yRes))
{
}

DPdfPage::~DPdfPage()
{
    qDeleteAll(d_ptr->m_dAnnots);
}

// 为注释表条目建立包装对象
DPdfAnnot *DPdfPagePrivate::wrapEntry(const dpeng::AnnotTable::Entry &e)
{
    QString text = QString::fromUtf8(e.contents.data(), static_cast<int>(e.contents.size()));
    DPdfAnnot *wrap = nullptr;
    switch (e.mapped) {
    case 1: {
        auto *t = new DPdfTextAnnot();
        t->setRectF(entryRectToPixel(e));
        t->setText(text);
        wrap = t;
        break;
    }
    case 2: {
        auto *h = new DPdfHightLightAnnot();
        h->setBoundaries(quadsToPixel(e));
        h->setText(text);
        if (e.hasColor)
            h->setColor(QColor(qRound(e.color[0] * 255), qRound(e.color[1] * 255),
                               qRound(e.color[2] * 255)));
        wrap = h;
        break;
    }
    case 3: {
        auto *l = new DPdfLinkAnnot();
        l->setRectF(entryRectToPixel(e));
        if (e.linkKind == 1) {
            l->setUrl(QString::fromStdString(e.uri));
            l->setLinkType(DPdfLinkAnnot::Uri);
        } else if (e.linkKind == 2) {
            l->setFilePath(QString::fromStdString(e.filePath));
            l->setLinkType(DPdfLinkAnnot::RemoteGoTo);
        } else if (e.linkKind == 3) {
            l->setLinkType(DPdfLinkAnnot::Goto);
        }
        wrap = l;
        break;
    }
    case 6: {
        auto *c = new DPdfCIRCLEAnnot();
        c->setRectF(entryRectToPixel(e));
        wrap = c;
        break;
    }
    case 7:
        wrap = new DPdfWidgetAnnot();
        break;
    default:
        wrap = new DPdfUnknownAnnot();
        break;
    }
    return wrap;
}

QList<QRectF> DPdfPagePrivate::quadsToPixel(const dpeng::AnnotTable::Entry &e) const
{
    QList<QRectF> rects;
    for (size_t k = 0; k + 3 < e.quads.size(); k += 4) {
        dpeng::Area a;
        a.l = std::min(e.quads[k].x, e.quads[k + 3].x);
        a.r = std::max(e.quads[k + 1].x, e.quads[k + 2].x);
        a.t = std::max(e.quads[k].y, e.quads[k + 1].y);
        a.b = std::min(e.quads[k + 2].y, e.quads[k + 3].y);
        a.unset = false;
        rects.append(areaToPixel(a));
    }
    return rects;
}

// 首次加载：与注释表条目一一对应地建立包装对象（Unknown 占位保持索引对齐）
void DPdfPagePrivate::loadAnnotWrappers()
{
    qDeleteAll(m_dAnnots);
    m_dAnnots.clear();
    if (!m_annots)
        return;
    for (const auto &e : m_annots->entries())
        m_dAnnots.append(wrapEntry(e));
}

// 更新注释后原地刷新它的包装对象（地址不变）
void DPdfPagePrivate::syncWrapper(DPdfAnnot *wrap, const dpeng::AnnotTable::Entry &e)
{
    if (!wrap)
        return;
    const QString text = QString::fromUtf8(e.contents.data(), static_cast<int>(e.contents.size()));
    if (auto *t = dynamic_cast<DPdfTextAnnot *>(wrap)) {
        if (e.mapped == 1) {
            t->setRectF(entryRectToPixel(e));
            t->setText(text);
        }
    } else if (auto *h = dynamic_cast<DPdfHightLightAnnot *>(wrap)) {
        if (e.mapped == 2) {
            h->setBoundaries(quadsToPixel(e));
            h->setText(text);
            if (e.hasColor)
                h->setColor(QColor(qRound(e.color[0] * 255), qRound(e.color[1] * 255),
                                   qRound(e.color[2] * 255)));
        }
    }
}

bool DPdfPage::isValid() const
{
    return d_ptr->m_valid;
}

int DPdfPage::index() const
{
    return d_ptr->m_index;
}

QSizeF DPdfPage::sizeF() const
{
    return d_ptr->sizeF();
}

QImage DPdfPage::image(int width, int height, QRect slice)
{
    if (!isValid())
        return QImage();

    DPdfMutexLocker locker("DPdfPage::image index = " + QString::number(d_ptr->m_index));

    if (slice.width() <= 0 || slice.height() <= 0)
        slice = QRect(0, 0, width, height);

    dpeng::PageRenderer *renderer = d_ptr->renderer();
    if (!renderer)
        return QImage();

    // 外部缓冲模式：QImage 直写（对齐旧实现的 FPDFBitmap_CreateEx 包装语义）
    QImage out(slice.width(), slice.height(), QImage::Format_ARGB32);
    out.fill(Qt::white);
    dpeng::PixelBuffer buf(out.scanLine(0), out.width(), out.height(), out.bytesPerLine());
    renderer->render(buf, width, height, slice.x(), slice.y());
    return out;
}

QVector<QRectF> DPdfPage::imageObjectRects(int width, int height)
{
    // 图片对象包围盒：与 image(width, height) 整页输出对齐的像素矩形
    // （reader 夜间模式据此在反色时跳过图片区域）
    QVector<QRectF> out;
    if (!isValid() || width <= 0 || height <= 0)
        return out;

    DPdfMutexLocker locker("DPdfPage::imageObjectRects index = " + QString::number(d_ptr->m_index));

    dpeng::PageRenderer *renderer = d_ptr->renderer();
    if (!renderer)
        return out;
    for (const dpeng::Area &a : renderer->imageBounds(width, height))
        out.append(QRectF(a.l, a.t, a.r - a.l, a.b - a.t));
    return out;
}

int DPdfPage::countChars()
{
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    return flow ? static_cast<int>(flow->chars().size()) : 0;
}

bool DPdfPage::textRect(int index, QRectF &textrect)
{
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    if (!flow || index < 0 || index >= static_cast<int>(flow->chars().size()))
        return false;
    const auto &ci = flow->chars()[static_cast<size_t>(index)];
    // 对齐旧行为：空格给出空矩形并返回 true
    if (ci.unicode == U' ') {
        textrect = QRectF();
        return true;
    }
    textrect = d_ptr->areaToPixel(ci.looseBox);
    return true;
}

QVector<QRectF> DPdfPage::textRects(int index, int charCount)
{
    QVector<QRectF> out;
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    if (!flow)
        return out;
    for (const auto &a : flow->charRects(index, charCount, true))
        out.append(d_ptr->areaToPixel(a));
    return out;
}

static QString u32ToQString(const std::u32string &s)
{
    return QString::fromUcs4(reinterpret_cast<const char32_t *>(s.data()),
                             static_cast<int>(s.size()));
}

// 一个字符在字符链里的文字：按旧实现的取法（以该处为起点取 1 个字）。
// 落在行尾连字符这类不取词的字符上、或字符没有 Unicode 时得到空串
static QString charTextAt(const dpeng::TextFlow *flow, int index)
{
    const std::u32string s = flow->textFrom(index, 1);
    return QString::fromUcs4(s.data(), s.empty() ? 0 : 1);
}

void DPdfPage::allTextLooseRects(int &charCount, QStringList &texts, QVector<QRectF> &rects)
{
    charCount = 0;
    texts.clear();
    rects.clear();
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    if (!flow)
        return;
    DPdfMutexLocker locker("DPdfPage::allTextLooseRects index = " + QString::number(d_ptr->m_index));
    const auto &chars = flow->chars();
    texts.reserve(static_cast<int>(chars.size()));
    rects.reserve(static_cast<int>(chars.size()));
    for (size_t i = 0; i < chars.size(); ++i) {
        texts.append(charTextAt(flow, static_cast<int>(i)));
        rects.append(d_ptr->areaToPixel(chars[i].looseBox));
    }
    charCount = static_cast<int>(chars.size());
}

void DPdfPage::allTextRects(int &charCount, QStringList &texts, QVector<QRectF> &rects)
{
    charCount = 0;
    texts.clear();
    rects.clear();
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    if (!flow)
        return;
    DPdfMutexLocker locker("DPdfPage::allTextRects index = " + QString::number(d_ptr->m_index));
    const auto &chars = flow->chars();
    texts.reserve(static_cast<int>(chars.size()));
    rects.reserve(static_cast<int>(chars.size()));
    for (size_t i = 0; i < chars.size(); ++i) {
        texts.append(charTextAt(flow, static_cast<int>(i)));
        rects.append(d_ptr->areaToPixel(chars[i].box));
    }
    charCount = static_cast<int>(chars.size());
}

QString DPdfPage::text(const QRectF &rect)
{
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    if (!flow)
        return QString();
    return u32ToQString(flow->textInArea(d_ptr->pixelToArea(rect)));
}

QString DPdfPage::text(int index, int charCount)
{
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    if (!flow || index < 0)
        return QString();
    return u32ToQString(flow->textFrom(index, charCount));
}

DPdfAnnot *DPdfPage::createTextAnnot(QPointF pos, QString text)
{
    if (!isValid())
        return nullptr;
    DPdfMutexLocker locker("DPdfPage::createTextAnnot index = " + QString::number(d_ptr->m_index));
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return nullptr;

    // 便签：以点击点为中心的 20×20pt 方框（与旧实现相同的固定尺寸）。
    // 点击点为页面逻辑像素，经页面矩阵逆变换到用户空间，旋转页同样成立。
    dpeng::Area rect = DPdfPagePrivate::squareAround(d_ptr->pixelToPoint(pos), 20.0);

    const dpeng::PageSnapshot *snap =
        d_ptr->m_handler->ctx->pageSnapshotAt(d_ptr->m_index);
    const int idx = table->addTextNote(d_ptr->m_handler->ctx, snap, rect, text.toStdString());
    if (idx < 0)
        return nullptr;
    // 只追加新的包装对象；已有的（调用方可能正持有）原样保留
    DPdfAnnot *wrap = d_ptr->wrapEntry(table->entries()[static_cast<size_t>(idx)]);
    d_ptr->m_dAnnots.append(wrap);
    emit annotAdded(wrap);
    return wrap;
}

bool DPdfPage::updateTextAnnot(DPdfAnnot *dAnnot, QString text, QPointF pos)
{
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return false;
    const int idx = d_ptr->m_dAnnots.indexOf(dAnnot);
    if (idx < 0)
        return false;

    DPdfMutexLocker locker("DPdfPage::updateTextAnnot index = " + QString::number(d_ptr->m_index));
    std::string contents = text.toStdString();
    bool ok;
    if (!pos.isNull()) {
        // 移动到新位置（保持 20×20pt）
        dpeng::Area rect = DPdfPagePrivate::squareAround(d_ptr->pixelToPoint(pos), 20.0);
        ok = table->updateEntry(d_ptr->m_handler->ctx, static_cast<size_t>(idx), &contents, nullptr,
                                -1, &rect);
    } else {
        ok = table->updateEntry(d_ptr->m_handler->ctx, static_cast<size_t>(idx), &contents, nullptr,
                                -1, nullptr);
    }
    if (!ok)
        return false;
    d_ptr->syncWrapper(dAnnot, table->entries()[static_cast<size_t>(idx)]);
    emit annotUpdated(dAnnot);
    return true;
}

DPdfAnnot *DPdfPage::createHightLightAnnot(const QList<QRectF> &rects, QString text, QColor color)
{
    if (!isValid() || rects.isEmpty())
        return nullptr;
    DPdfMutexLocker locker("DPdfPage::createHightLightAnnot index = "
                           + QString::number(d_ptr->m_index));
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return nullptr;

    std::vector<dpeng::Area> lines;
    for (const QRectF &r : rects)
        lines.push_back(d_ptr->pixelToArea(r));

    // 缺省为黄色；不透明度取颜色的 alpha（一般为 1，即与旧实现相同的饱满高亮）
    float r = 1, g = 1, b = 0, ca = 1.f;
    if (color.isValid()) {
        r = color.redF();
        g = color.greenF();
        b = color.blueF();
        ca = color.alphaF();
    }
    const dpeng::PageSnapshot *snap =
        d_ptr->m_handler->ctx->pageSnapshotAt(d_ptr->m_index);
    const int idx = table->addHighlight(d_ptr->m_handler->ctx, snap, lines, text.toStdString(), r, g,
                                        b, ca);
    if (idx < 0)
        return nullptr;
    DPdfAnnot *wrap = d_ptr->wrapEntry(table->entries()[static_cast<size_t>(idx)]);
    d_ptr->m_dAnnots.append(wrap);
    emit annotAdded(wrap);
    return wrap;
}

bool DPdfPage::updateHightLightAnnot(DPdfAnnot *dAnnot, QColor color, QString text)
{
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return false;
    const int idx = d_ptr->m_dAnnots.indexOf(dAnnot);
    if (idx < 0)
        return false;

    DPdfMutexLocker locker("DPdfPage::updateHightLightAnnot index = "
                           + QString::number(d_ptr->m_index));
    // 与旧实现一致：颜色无效时不改颜色（表里保持原色），文字总是写入
    const dpeng::AnnotTable::Entry &cur = table->entries()[static_cast<size_t>(idx)];
    float rgb[3] = {cur.color[0], cur.color[1], cur.color[2]};
    const float *rgbPtr = nullptr;
    if (color.isValid()) {
        rgb[0] = color.redF();
        rgb[1] = color.greenF();
        rgb[2] = color.blueF();
        rgbPtr = rgb;
    }
    std::string s = text.toStdString();
    const bool ok = table->updateEntry(d_ptr->m_handler->ctx, static_cast<size_t>(idx), &s, rgbPtr,
                                       color.isValid() ? color.alphaF() : -1.f, nullptr);
    if (!ok)
        return false;
    d_ptr->syncWrapper(dAnnot, table->entries()[static_cast<size_t>(idx)]);
    emit annotUpdated(dAnnot);
    return true;
}

bool DPdfPage::removeAnnot(DPdfAnnot *dAnnot)
{
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return false;
    const int idx = d_ptr->m_dAnnots.indexOf(dAnnot);
    if (idx < 0)
        return false;

    DPdfMutexLocker locker("DPdfPage::removeAnnot index = " + QString::number(d_ptr->m_index));
    const dpeng::PageSnapshot *snap =
        d_ptr->m_handler->ctx->pageSnapshotAt(d_ptr->m_index);
    if (!table->removeAt(d_ptr->m_handler->ctx, snap, static_cast<size_t>(idx)))
        return false;
    // 只摘掉这一个；其余包装对象不动。对齐旧实现：先广播待析构地址（调用方仅作匹配移除），
    // 再 delete
    d_ptr->m_dAnnots.removeAt(idx);
    emit annotRemoved(dAnnot);
    delete dAnnot;
    return true;
}

QVector<DPdfGlobal::PageSection> DPdfPage::search(const QString &text, bool matchCase,
                                                  bool wholeWords)
{
    QVector<DPdfGlobal::PageSection> out;
    if (text.isEmpty())
        return out;
    dpeng::PageRenderer *r = d_ptr->renderer();
    dpeng::TextFlow *flow = r ? r->textFlow() : nullptr;
    if (!flow)
        return out;

    DPdfMutexLocker locker("DPdfPage::search index = " + QString::number(d_ptr->m_index));
    std::u32string needle = text.toStdU32String();
    for (const auto &hit : flow->search(needle, matchCase, wholeWords)) {
        DPdfGlobal::PageSection section;
        // 一次命中跨多个文本对象时有多个矩形：同一行上从左到右依次排列的合并成一个
        // （对齐旧实现的显示效果）
        std::vector<dpeng::Area> merged;
        for (const auto &a : flow->charRects(hit.start, hit.count, false)) {
            if (!merged.empty() && merged.back().l < a.l) {
                const dpeng::Area &p = merged.back();
                merged.back() = dpeng::Area(std::min(p.l, a.l), std::max(p.t, a.t),
                                            std::max(p.r, a.r), std::min(p.b, a.b));
            } else {
                merged.push_back(a);
            }
        }
        for (const auto &a : merged) {
            DPdfGlobal::PageLine line;
            line.rect = d_ptr->areaToPixel(a);
            section.append(line);
        }
        out.append(section);
    }
    return out;
}

QList<DPdfAnnot *> DPdfPage::annots()
{
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return QList<DPdfAnnot *>();
    QList<DPdfAnnot *> out;
    for (DPdfAnnot *a : d_ptr->m_dAnnots) {
        if (a && (a->type() == DPdfAnnot::AText || a->type() == DPdfAnnot::AHighlight))
            out.append(a);
    }
    return out;
}

QList<DPdfAnnot *> DPdfPage::links()
{
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return QList<DPdfAnnot *>();
    QList<DPdfAnnot *> out;
    for (DPdfAnnot *a : d_ptr->m_dAnnots) {
        if (a && a->type() == DPdfAnnot::ALink)
            out.append(a);
    }
    return out;
}

QList<DPdfAnnot *> DPdfPage::widgets()
{
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return QList<DPdfAnnot *>();
    QList<DPdfAnnot *> out;
    for (DPdfAnnot *a : d_ptr->m_dAnnots) {
        if (a && a->type() == DPdfAnnot::AWIDGET)
            out.append(a);
    }
    return out;
}

bool DPdfPage::initAnnot(DPdfAnnot *dAnnot)
{
    dpeng::AnnotTable *table = d_ptr->annotTable();
    if (!table)
        return true;
    int idx = d_ptr->m_dAnnots.indexOf(dAnnot);
    if (idx < 0)
        return true;
    auto &entries = const_cast<std::vector<dpeng::AnnotTable::Entry> &>(table->entries());
    if (static_cast<size_t>(idx) >= entries.size())
        return true;
    auto &e = entries[static_cast<size_t>(idx)];
    if (e.mapped != 3)
        return true;
    DPdfMutexLocker locker("DPdfPage::initAnnot index = " + QString::number(d_ptr->m_index));
    table->resolveGoto(d_ptr->m_handler->ctx, e);
    if (e.linkKind == 3 && e.destPage >= 0) {
        auto *link = dynamic_cast<DPdfLinkAnnot *>(dAnnot);
        if (link)
            link->setPage(e.destPage, e.destX * d_ptr->m_xRes / 72.0,
                          e.destY * d_ptr->m_yRes / 72.0);
    }
    return true;
}
