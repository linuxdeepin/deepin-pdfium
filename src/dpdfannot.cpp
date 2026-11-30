// SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dpdfannot.h"

// 纯数据注释对象：几何与文本的内存载体，与引擎对象树无耦合。
// 写回 PDF 的部分由 DPdfPage（经 markup 模块）完成。

DPdfAnnot::~DPdfAnnot()
{
}

DPdfAnnot::AnnotType DPdfAnnot::type()
{
    return m_type;
}

void DPdfAnnot::setText(QString text)
{
    m_text = text;
}

QString DPdfAnnot::text()
{
    return m_text;
}

// ---------- Text ----------
DPdfTextAnnot::DPdfTextAnnot()
{
    m_type = AText;
}

bool DPdfTextAnnot::pointIn(QPointF pos)
{
    return m_rect.contains(pos);
}

QList<QRectF> DPdfTextAnnot::boundaries()
{
    QList<QRectF> list;
    list << m_rect;
    return list;
}

void DPdfTextAnnot::setRectF(const QRectF &rectf)
{
    m_rect = rectf;
}

// ---------- Square ----------
DPdfSquareAnnot::DPdfSquareAnnot()
{
    m_type = ASQUARE;
}

bool DPdfSquareAnnot::pointIn(QPointF pos)
{
    return m_rect.contains(pos);
}

QList<QRectF> DPdfSquareAnnot::boundaries()
{
    return QList<QRectF>() << m_rect;
}

void DPdfSquareAnnot::setRectF(const QRectF &rectf)
{
    m_rect = rectf;
}

// ---------- Circle ----------
DPdfCIRCLEAnnot::DPdfCIRCLEAnnot()
{
    m_type = ACIRCLE;
}

bool DPdfCIRCLEAnnot::pointIn(QPointF pos)
{
    return m_rect.contains(pos);
}

QList<QRectF> DPdfCIRCLEAnnot::boundaries()
{
    return m_rectList;
}

void DPdfCIRCLEAnnot::setRectF(const QRectF &rectf)
{
    m_rect = rectf;
}

void DPdfCIRCLEAnnot::setBoundaries(QList<QRectF> rectList)
{
    m_rectList = rectList;
}

// ---------- Highlight ----------
DPdfHightLightAnnot::DPdfHightLightAnnot()
{
    m_type = AHighlight;
}

bool DPdfHightLightAnnot::pointIn(QPointF pos)
{
    for (const QRectF &rect : m_rectList) {
        if (rect.contains(pos))
            return true;
    }
    return false;
}

void DPdfHightLightAnnot::setColor(QColor color)
{
    m_color = color;
}

QColor DPdfHightLightAnnot::color()
{
    return m_color;
}

void DPdfHightLightAnnot::setBoundaries(QList<QRectF> rectList)
{
    m_rectList = rectList;
}

QList<QRectF> DPdfHightLightAnnot::boundaries()
{
    return m_rectList;
}

// ---------- Link ----------
DPdfLinkAnnot::DPdfLinkAnnot()
{
    m_type = ALink;
}

bool DPdfLinkAnnot::pointIn(QPointF pos)
{
    return m_rect.contains(pos);
}

QList<QRectF> DPdfLinkAnnot::boundaries()
{
    return QList<QRectF>() << m_rect;
}

void DPdfLinkAnnot::setRectF(const QRectF &rect)
{
    m_rect = rect;
}

void DPdfLinkAnnot::setUrl(QString url)
{
    // 无协议前缀的 URL 补 http://（沿用旧实现行为）
    if (!url.startsWith("http://") && !url.startsWith("https://"))
        url = "http://" + url;
    m_url = url;
}

QString DPdfLinkAnnot::url() const
{
    return m_url;
}

void DPdfLinkAnnot::setFilePath(QString filePath)
{
    m_filePath = filePath;
}

QString DPdfLinkAnnot::filePath() const
{
    return m_filePath;
}

void DPdfLinkAnnot::setPage(int index, float left, float top)
{
    m_index = index;
    m_left = left;
    m_top = top;
}

int DPdfLinkAnnot::pageIndex() const
{
    return m_index;
}

QPointF DPdfLinkAnnot::offset() const
{
    return QPointF(m_left, m_top);
}

void DPdfLinkAnnot::setLinkType(int type)
{
    m_linkType = type;
}

int DPdfLinkAnnot::linkType() const
{
    return m_linkType;
}

bool DPdfLinkAnnot::isValid() const
{
    return m_index >= 0 || !m_url.isEmpty() || !m_filePath.isEmpty();
}

// ---------- Widget ----------
DPdfWidgetAnnot::DPdfWidgetAnnot()
{
    m_type = AWIDGET;
}

bool DPdfWidgetAnnot::pointIn(QPointF pos)
{
    Q_UNUSED(pos)
    return false;
}

QList<QRectF> DPdfWidgetAnnot::boundaries()
{
    return QList<QRectF>();
}

// ---------- Unknown ----------
DPdfUnknownAnnot::DPdfUnknownAnnot()
{
    m_type = AUnknown;
}

bool DPdfUnknownAnnot::pointIn(QPointF pos)
{
    Q_UNUSED(pos)
    return false;
}

QList<QRectF> DPdfUnknownAnnot::boundaries()
{
    return QList<QRectF>();
}

// ---------- Underline ----------
DPdfUnderlineAnnot::DPdfUnderlineAnnot()
{
    m_type = AUNDERLINE;
}

bool DPdfUnderlineAnnot::pointIn(QPointF pos)
{
    return m_rect.contains(pos);
}

QList<QRectF> DPdfUnderlineAnnot::boundaries()
{
    return QList<QRectF>() << m_rect;
}

void DPdfUnderlineAnnot::setRectF(const QRectF &rectf)
{
    m_rect = rectf;
}
