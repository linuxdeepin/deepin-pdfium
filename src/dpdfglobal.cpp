// SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <QtCore>
#include <QString>
#include <QDebug>
#include "dpdfglobal.h"
#include "dpdflog.h"

#include <chardet.h>

Q_LOGGING_CATEGORY(dpfLog, "org.deepin.reader.pdfium")

// 自研引擎为无全局状态的纯 C++ 库，无需 pdfium 式的 InitLibrary/DestroyLibrary；
// DPdfGlobal 保留以维持对外 ABI 兼容。
DPdfGlobal::DPdfGlobal()
{
}

DPdfGlobal::~DPdfGlobal()
{
}

QString DPdfGlobal::textCodeType(const char *text)
{
    if (!text || !*text)
        return QString();

    DetectObj *obj = detect_obj_init();
    if (!obj)
        return QString();
    detect(text, &obj);
    const QString &encoding = QString(obj->encoding).toLower();
    detect_obj_free(&obj);
    return encoding;
}

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
Q_GLOBAL_STATIC_WITH_ARGS(QMutex, pdfMutex, (QMutex::Recursive));

DPdfMutexLocker::DPdfMutexLocker(const QString &tmpLog): QMutexLocker(pdfMutex())
#else
Q_GLOBAL_STATIC(QRecursiveMutex, pdfMutex);

DPdfMutexLocker::DPdfMutexLocker(const QString &tmpLog): QMutexLocker<QRecursiveMutex>(pdfMutex())
#endif
{
    m_log = tmpLog;
    qCInfo(dpfLog) << m_log + " begin ";
    m_timer.start();
}

DPdfMutexLocker::~DPdfMutexLocker()
{
    qCInfo(dpfLog) << m_log + " end time = " << m_timer.elapsed();
}
