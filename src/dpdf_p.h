// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPDF_P_H
#define DPDF_P_H

// 适配层私有公共头：dpdf*.h 对外 API 不变，内部经此桥接自研引擎 dpeng。

#include <QString>

#include "dpdfglobal.h"
#include "engine/format/docctx.h"

// 引擎共享上下文：DPdfDoc 持有所有权，DPdfPage 借用裸指针。
// 生命周期约束与旧实现一致：页面对象由文档析构统一释放（qDeleteAll(m_pages)）。
class DPdfDocHandler
{
public:
    virtual ~DPdfDocHandler() = default;

    dpeng::DocumentCtx *ctx = nullptr;
    QString path;
};

// PDF 字节串 → QString：BOM 引导的 UTF-16BE 优先，否则交给编码嗅探
// （与旧实现对齐：Title 走 chardet 嗅探，其余按 UTF-16/PDFDocEncoding）
QString pdfStringToText(const std::string &bytes);

#endif // DPDF_P_H
