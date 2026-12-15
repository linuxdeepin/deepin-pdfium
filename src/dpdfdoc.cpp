// SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dpdfdoc.h"
#include "dpdflog.h"
#include "dpdfpage.h"

#include "dpdf_p.h"

#include "engine/base/textstr.h"
#include "engine/writer/pdfwriter.h"

#include <QFile>

#include <cstdint>
#include <QTemporaryDir>
#include <QUuid>

Q_DECLARE_LOGGING_CATEGORY(dpfLog)

using dpeng::OpenStatus;
using dpeng::PdfArray;
using dpeng::PdfDict;
using dpeng::PdfVar;
using dpeng::dictGet;
using dpeng::dictInteger;
using dpeng::dictNameText;
using dpeng::dictStrBytes;
using dpeng::makeNull;
using dpeng::varAsArray;
using dpeng::varAsDict;
using dpeng::varAsName;
using dpeng::varAsStr;
using dpeng::varInteger;
using dpeng::varIsNull;
using dpeng::varNumber;

namespace {

DPdfDoc::Status mapStatus(OpenStatus st)
{
    switch (st) {
    case OpenStatus::Ok:
        return DPdfDoc::SUCCESS;
    case OpenStatus::FileNotFound:
        return DPdfDoc::FILE_NOT_FOUND_ERROR;
    case OpenStatus::FileError:
        return DPdfDoc::FILE_ERROR;
    case OpenStatus::FormatError:
        return DPdfDoc::FORMAT_ERROR;
    case OpenStatus::NeedPassword:
    case OpenStatus::WrongPassword:
        return DPdfDoc::PASSWORD_ERROR;
    case OpenStatus::SecurityError:
        return DPdfDoc::HANDLER_ERROR;
    default:
        return DPdfDoc::FORMAT_ERROR;
    }
}

// PDF 字节串转 QString：BOM UTF-16BE 优先，可选 UTF-8 嗅探，回退 Latin-1
QString decodePdfString(const std::string &bytes, bool sniffUtf8)
{
    if (bytes.empty())
        return QString();
    if (sniffUtf8) {
        // 旧实现对 Title 的处理：原始字节既非 UTF-16（无 BOM）又嗅探为 UTF-8 时按 UTF-8 读
        // （部分制作工具直接写 UTF-8）；其余情况走标准解码
        const unsigned char *u = reinterpret_cast<const unsigned char *>(bytes.data());
        const bool hasBom = bytes.size() >= 2 && ((u[0] == 0xFE && u[1] == 0xFF) || (u[0] == 0xFF && u[1] == 0xFE));
        if (!hasBom && DPdfGlobal::textCodeType(bytes.c_str()) == QLatin1String("utf-8"))
            return QString::fromUtf8(bytes.data(), static_cast<int>(bytes.size()));
    }
    return QString::fromStdString(dpeng::textStringToUtf8(bytes));
}

// 取字典成员的文本串（成员允许是间接引用）；不是字符串返回 nullptr 指向的空结果
QString dictText(DPdfDocHandler *h, const PdfDict *d, const char *key, bool sniffUtf8 = false)
{
    const PdfVar *v = dpeng::dictGet(d, key);
    if (!v)
        return QString();
    PdfVar r = h->ctx->resolve(*v);
    if (const dpeng::ByteStr *bs = dpeng::varAsStr(r))
        return decodePdfString(bs->bytes, sniffUtf8);
    return QString();
}

// 取书签目标：/Dest 或 /A(GoTo)/D；支持数组与名称（Root/Dests 查找）
PdfVar bookmarkDest(DPdfDocHandler *h, const PdfDict *item)
{
    PdfVar destVal;
    const PdfVar *direct = dpeng::dictGet(item, "Dest");
    if (direct)
        destVal = h->ctx->resolve(*direct);
    if (varIsNull(destVal)) {
        const PdfVar *action = dpeng::dictGet(item, "A");
        if (action) {
            PdfVar av = h->ctx->resolve(*action);
            const PdfDict *ad = varAsDict(av);
            const std::string *stype = ad ? dpeng::dictNameText(ad, "S") : nullptr;
            const PdfVar *dv = ad ? dpeng::dictGet(ad, "D") : nullptr;
            if (stype && (*stype == "GoTo" || *stype == "GoToR") && dv)
                destVal = h->ctx->resolve(*dv);
        }
    }
    // 名称型目标：目录 /Dests 字典（PDF-1.1 风格）或 /Names 下的名称树
    if (const dpeng::ByteStr *name = varAsStr(destVal))
        destVal = h->ctx->namedDestination(name->bytes);
    else if (auto name = dpeng::varAsName(destVal))
        destVal = h->ctx->namedDestination(name->text);
    // 名称树里有的目标值是字典，真正的目标数组在它的 /D（或 /Dest）里
    if (const PdfDict *wrapped = varAsDict(destVal)) {
        const PdfVar *inner = dpeng::dictGet(wrapped, "D");
        if (!inner)
            inner = dpeng::dictGet(wrapped, "Dest");
        if (inner && (varAsArray(*inner) || varAsRef(*inner)))
            destVal = h->ctx->resolve(*inner);
    }
    return destVal;
}

// 深度优先收集书签（对齐旧实现顺序：先子、再本层、后同级）
// 书签标题：换行换成空格（排成多行的目录标题里带着它，直接显示在侧栏里会断行，
// 直接去掉又会把前后两个词粘在一起），再去掉首尾空白
QString bookmarkTitle(const QString &raw)
{
    QString out;
    out.reserve(raw.size());
    bool atBreak = false;
    for (QChar c : raw) {
        if (c == '\r' || c == '\n') {
            atBreak = true; // 连续的 CR LF 算一个换行
            continue;
        }
        if (atBreak && c != ' ')
            out += ' ';
        atBreak = false;
        out += c;
    }
    return out.trimmed();
}

void collectBookmarks(DPdfDocHandler *h, const PdfDict *item, qreal xRes, qreal yRes,
                      DPdfDoc::Outline &out)
{
    DPdfDoc::Section section;
    section.nIndex = -1;
    section.title = bookmarkTitle(dictText(h, item, "Title"));

    PdfVar dest = bookmarkDest(h, item);
    if (const PdfArray *arr = varAsArray(dest)) {
        if (!arr->items.empty()) {
            int page = h->ctx->indexOfPage(arr->items[0]);
            if (page >= 0)
                section.nIndex = page;
            const std::string *fit = nullptr;
            if (arr->items.size() >= 2) {
                if (auto n = varAsName(arr->items[1]))
                    fit = &n->text;
            }
            double x = 0, y = 0;
            if (fit && *fit == "XYZ" && arr->items.size() >= 4) {
                // 缺失坐标按 0 输出（对齐旧实现的既定行为）
                x = varNumber(arr->items[2], 0);
                y = varNumber(arr->items[3], 0);
            }
            section.offsetPointF = QPointF(x * xRes / 72.0, y * yRes / 72.0);
        }
    }

    const PdfVar *first = dpeng::dictGet(item, "First");
    if (first) {
        PdfVar childVar = h->ctx->resolve(*first);
        if (const PdfDict *child = varAsDict(childVar))
            collectBookmarks(h, child, xRes, yRes, section.children);
    }
    out.push_back(section);

    const PdfVar *next = dpeng::dictGet(item, "Next");
    if (next) {
        PdfVar sibVar = h->ctx->resolve(*next);
        if (const PdfDict *sib = varAsDict(sibVar))
            collectBookmarks(h, sib, xRes, yRes, out);
    }
}

QString toRoman(int value, bool upper)
{
    if (value <= 0)
        return QString::number(value);
    static const struct { int v; const char *s; } table[] = {
        {1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"},
        {50, "l"}, {40, "xl"}, {10, "x"}, {9, "ix"}, {5, "v"}, {4, "iv"}, {1, "i"}};
    QString out;
    for (auto &e : table) {
        while (value >= e.v) {
            out += QLatin1String(e.s);
            value -= e.v;
        }
    }
    return upper ? out.toUpper() : out;
}

QString toLetters(int value, bool upper)
{
    if (value <= 0)
        return QString::number(value);
    QString out;
    while (value > 0) {
        int rem = (value - 1) % 26;
        out.prepend(QChar(upper ? 'A' + rem : 'a' + rem));
        value = (value - 1) / 26;
    }
    return out;
}

// 收集页码标签数字树（/Nums 叶节点、/Kids 子树）里的全部区段：起始页 → 标签字典
void collectLabelNodes(DPdfDocHandler *h, const PdfVar &nodeVar,
                       std::vector<std::pair<int, const PdfDict *>> &out, int depth)
{
    if (depth > 64)
        return;
    PdfVar node = h->ctx->resolve(nodeVar);
    const PdfDict *d = varAsDict(node);
    if (!d)
        return;
    if (const PdfVar *nums = dpeng::dictGet(d, "Nums")) {
        PdfVar nv = h->ctx->resolve(*nums);
        if (const PdfArray *arr = varAsArray(nv)) {
            for (size_t i = 0; i + 1 < arr->items.size(); i += 2) {
                const int64_t k = dpeng::varInteger(arr->items[i], -1);
                PdfVar lv = h->ctx->resolve(arr->items[i + 1]);
                const PdfDict *ld = varAsDict(lv);
                if (k >= 0 && k <= INT32_MAX && ld)
                    out.emplace_back(static_cast<int>(k), ld);
            }
        }
    }
    if (const PdfVar *kids = dpeng::dictGet(d, "Kids")) {
        PdfVar kv = h->ctx->resolve(*kids);
        if (const PdfArray *arr = varAsArray(kv)) {
            for (const PdfVar &kid : arr->items)
                collectLabelNodes(h, kid, out, depth + 1);
        }
    }
}

} // namespace

QString pdfStringToText(const std::string &bytes)
{
    return decodePdfString(bytes, true);
}

class DPdfDocPrivate : public DPdfDocHandler
{
public:
    ~DPdfDocPrivate() override
    {
        DPdfMutexLocker locker("DPdfDocPrivate::~DPdfDocPrivate()");
        qDeleteAll(m_pages);
        delete ctx;
        ctx = nullptr;
    }

    DPdfDoc::Status status = DPdfDoc::NOT_LOADED;
    QVector<DPdfPage *> m_pages;
};

DPdfDoc::DPdfDoc(QString filename, QString password) : d_ptr(new DPdfDocPrivate())
{
    DPdfMutexLocker locker("DPdfDoc::DPdfDoc " + filename);

    d_ptr->path = filename;
    OpenStatus st = OpenStatus::Ok;
    std::string note;
    d_ptr->ctx = dpeng::DocumentCtx::loadFile(filename.toStdString(), password.toStdString(), st, &note)
                     .release();
    if (!d_ptr->ctx) {
        d_ptr->status = mapStatus(st);
        qCDebug(dpfLog) << "DPdfDoc open failed:" << note.c_str() << "status:" << d_ptr->status;
    } else {
        d_ptr->status = SUCCESS;
    }
}

DPdfDoc::~DPdfDoc()
{
}

bool DPdfDoc::isValid() const
{
    return d_ptr->status == SUCCESS;
}

bool DPdfDoc::isEncrypted() const
{
    // 带加密字典且口令已校验通过的文档才算；口令不对的文档 status 不是 SUCCESS
    return d_ptr->status == SUCCESS && d_ptr->ctx->encrypted();
}

QString DPdfDoc::filePath() const
{
    return d_ptr->path;
}

int DPdfDoc::pageCount() const
{
    if (!isValid())
        return 0;
    DPdfMutexLocker locker("DPdfDoc::pageCount");
    return d_ptr->ctx->pageCount();
}

DPdfDoc::Status DPdfDoc::status() const
{
    return d_ptr->status;
}

DPdfPage *DPdfDoc::page(int i, qreal xRes, qreal yRes)
{
    if (!isValid() || i < 0 || i >= pageCount())
        return nullptr;

    DPdfMutexLocker locker("DPdfDoc::page index = " + QString::number(i));
    if (i < d_ptr->m_pages.size() && d_ptr->m_pages.at(i))
        return d_ptr->m_pages.at(i);

    while (d_ptr->m_pages.size() <= i)
        d_ptr->m_pages.append(nullptr);

    DPdfPage *page = new DPdfPage(d_ptr.data(), i, xRes, yRes);
    d_ptr->m_pages[i] = page;
    return page;
}

DPdfDoc::Outline DPdfDoc::outline(qreal xRes, qreal yRes)
{
    Outline outline;
    if (!isValid())
        return outline;

    DPdfMutexLocker locker("DPdfDoc::outline");
    const PdfDict *cat = d_ptr->ctx->catalog();
    const PdfVar *outlines = cat ? dpeng::dictGet(cat, "Outlines") : nullptr;
    if (!outlines)
        return outline;

    PdfVar rootVar = d_ptr->ctx->resolve(*outlines);
    const PdfDict *root = varAsDict(rootVar);
    const PdfVar *first = root ? dpeng::dictGet(root, "First") : nullptr;
    if (!first)
        return outline;

    PdfVar firstVar = d_ptr->ctx->resolve(*first);
    if (const PdfDict *item = varAsDict(firstVar))
        collectBookmarks(d_ptr.data(), item, xRes, yRes, outline);
    return outline;
}

DPdfDoc::Properies DPdfDoc::proeries()
{
    Properies p;
    if (!isValid())
        return p;

    DPdfMutexLocker locker("DPdfDoc::proeries");

    // 键集固定（与旧实现一致）：文档没有 /Info 或缺某一项时给空值
    const dpeng::DocumentCtx::Metrics &mx = d_ptr->ctx->metrics();
    if (mx.majorVer > 0)
        p.insert("Version", QString("%1.%2").arg(mx.majorVer).arg(mx.minorVer));
    else
        p.insert("Version", QString("1"));
    p.insert("Encrypted", isEncrypted());
    p.insert("Linearized", mx.linearized ? 1 : 0);
    p.insert("KeyWords", QString());
    p.insert("Title", QString());
    p.insert("Creator", QString());
    p.insert("Producer", QString());

    // /Info 的各成员可以是间接引用；Title 另做一次 UTF-8 嗅探（见 decodePdfString）
    if (const PdfDict *info = d_ptr->ctx->infoDict()) {
        p.insert("KeyWords", dictText(d_ptr.data(), info, "KeyWords"));
        p.insert("Title", dictText(d_ptr.data(), info, "Title", true));
        p.insert("Creator", dictText(d_ptr.data(), info, "Creator"));
        p.insert("Producer", dictText(d_ptr.data(), info, "Producer"));
    }
    return p;
}

QString DPdfDoc::label(int index) const
{
    if (!isValid() || index < 0)
        return QString();

    DPdfMutexLocker locker("DPdfDoc::label index = " + QString::number(index));
    // 页号超出范围不给标签（与旧实现一致）
    if (index >= d_ptr->ctx->pageCount())
        return QString();
    const PdfDict *cat = d_ptr->ctx->catalog();
    const PdfVar *plv = cat ? dpeng::dictGet(cat, "PageLabels") : nullptr;
    // 没有页码标签树、或该页不在任何标签区段内时不给标签（与旧实现一致；阅读器对空标签按页号显示）
    if (!plv)
        return QString();

    std::vector<std::pair<int, const PdfDict *>> nodes;
    collectLabelNodes(d_ptr.data(), *plv, nodes, 0);

    // 取起始页 ≤ index 的那个区段
    int bestKey = -1;
    const PdfDict *bestNode = nullptr;
    for (const auto &n : nodes) {
        if (n.first <= index && n.first >= bestKey) {
            bestKey = n.first;
            bestNode = n.second;
        }
    }
    if (!bestNode)
        return QString();

    QString prefix = dictText(d_ptr.data(), bestNode, "P");

    std::string style;
    if (const PdfVar *sv = dpeng::dictGet(bestNode, "S")) {
        PdfVar r = d_ptr->ctx->resolve(*sv);
        if (auto n = dpeng::varAsName(r))
            style = n->text;
    }
    if (style.empty())
        return prefix; // 无编号样式：仅前缀

    PdfVar stVar = dpeng::dictGet(bestNode, "St") ? d_ptr->ctx->resolve(*dpeng::dictGet(bestNode, "St")) : makeNull();
    int number = index - bestKey + static_cast<int>(dpeng::varInteger(stVar, 1));
    if (number < 1)
        return prefix;

    QString digits;
    if (style == "D" || style == "d")
        digits = QString::number(number);
    else if (style == "R")
        digits = toRoman(number, true);
    else if (style == "r")
        digits = toRoman(number, false);
    else if (style == "A")
        digits = toLetters(number, true);
    else if (style == "a")
        digits = toLetters(number, false);
    else
        digits = QString::number(number);
    return prefix + digits;
}

QString DPdfDoc::fileIdentifier() const
{
    if (!isValid())
        return QString();
    DPdfMutexLocker locker("DPdfDoc::fileIdentifier");
    return QString::fromStdString(d_ptr->ctx->permanentFileId());
}

bool DPdfDoc::save()
{
    if (!isValid())
        return false;
    DPdfMutexLocker locker("DPdfDoc::save");

    // 临时目录写新文件 → 目标原子替换（保留旧实现备份/回滚语义）
    QTemporaryDir tmp;
    if (!tmp.isValid())
        return false;
    QString tmpPath = tmp.filePath(QUuid::createUuid().toString(QUuid::Id128) + ".pdf");
    {
        DPdfMutexLocker unlockGuard("DPdfDoc::save-writer");
        if (!dpeng::saveDocument(d_ptr->ctx, tmpPath.toStdString())) {
            qCWarning(dpfLog) << "DPdfDoc::save: writer failed";
            return false;
        }
    }

    QString target = d_ptr->path;
    QString backup = target + "." + QUuid::createUuid().toString(QUuid::Id128);
    if (QFile::exists(target)) {
        if (!QFile::rename(target, backup)) {
            qCWarning(dpfLog) << "DPdfDoc::save: backup rename failed";
            return false;
        }
    }
    if (!QFile::rename(tmpPath, target)) {
        if (!backup.isEmpty() && !QFile::rename(backup, target))
            qCCritical(dpfLog) << "DPdfDoc::save: rollback failed";
        return false;
    }
    QFile::remove(backup);
    return true;
}

bool DPdfDoc::saveAs(const QString &filePath)
{
    if (!isValid() || filePath.isEmpty())
        return false;
    DPdfMutexLocker locker("DPdfDoc::saveAs " + filePath);
    if (!dpeng::saveDocument(d_ptr->ctx, filePath.toStdString())) {
        qCWarning(dpfLog) << "DPdfDoc::saveAs: writer failed";
        return false;
    }
    d_ptr->path = filePath;
    return true;
}

DPdfDoc::Status DPdfDoc::tryLoadFile(const QString &filename, const QString &password)
{
    if (!QFile::exists(filename))
        return FILE_NOT_FOUND_ERROR;

    DPdfMutexLocker locker("DPdfDoc::tryLoadFile " + filename);
    OpenStatus st = OpenStatus::Ok;
    std::string note;
    auto ctx = dpeng::DocumentCtx::loadFile(filename.toStdString(), password.toStdString(), st, &note);
    Q_UNUSED(ctx)
    return mapStatus(st);
}

bool DPdfDoc::isLinearized(const QString &fileName)
{
    Q_UNUSED(fileName)
    if (!isValid())
        return false;
    return d_ptr->ctx->metrics().linearized;
}
