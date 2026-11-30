// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// 引擎自测：
//   - 解析层与文档级查询（本文件前半）：手工构造最小 PDF（经典 xref / xref 流 / 损坏回退）
//   - 渲染链路回归（render_regress.cpp）
//   - 针对真实文件的诊断子命令（render / boxes / text / res / obj / stream / fonts / xobj / catalog）
// 断言式输出，供快速迭代。

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <zlib.h>

#include "engine/base/textstr.h"
#include "engine/filters/streamdec.h"
#include "engine/fonts/cmaptab.h"
#include "engine/fonts/gsubvert.h"
#include "engine/security/crypto.h"
#include "engine/format/docctx.h"
#include "engine/markup/annottab.h"
#include "engine/render/pagerender.h"
#include "engine/raster/pixbuf.h"
#include "engine/text/textflow.h"
#include "engine/writer/pdfwriter.h"
#include "selftest_common.h"

#include <jpeglib.h>
#include <png.h>

#include <csignal>
#include <cstdio>
#include <execinfo.h>
#include <unistd.h>

using namespace dpeng;
using namespace selftest;

// 崩溃现场回溯（无 gdb 环境的定位手段）
static void crashHandler(int sig)
{
    void *frames[48];
    int n = backtrace(frames, 48);
    std::fprintf(stderr, "signal %d, backtrace (%d frames):\n", sig, n);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    _exit(99);
}

namespace {

// 组装一个经典 xref 的小 PDF；返回文件字节与关键对象号
std::string buildClassicPdf()
{
    std::string out = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
    std::vector<std::pair<int, std::string>> objs;

    objs.emplace_back(1, "<< /Type /Catalog /Pages 2 0 R /Outlines 5 0 R >>");
    objs.emplace_back(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    objs.emplace_back(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
                         "/Contents 4 0 R /Resources << >> >>");
    std::string content = "BT /F1 24 Tf 72 700 Td (Hello engine) Tj ET\n";
    objs.emplace_back(4, "<< /Length " + std::to_string(content.size()) + " >>\nstream\n"
                             + content + "endstream");
    objs.emplace_back(5, "<< /Type /Outlines /First 6 0 R /Count 1 >>");
    objs.emplace_back(6, "<< /Title (Chapter One) /Parent 5 0 R /Dest [3 0 R /XYZ 100 200 1] >>");
    objs.emplace_back(7, "<< /Title (dpeng selftest) /Producer (engine-test) >>");

    std::vector<size_t> offsets(8, 0);
    for (auto &kv : objs) {
        offsets[kv.first] = out.size();
        out += std::to_string(kv.first) + " 0 obj\n" + kv.second + "\nendobj\n";
    }

    size_t xrefPos = out.size();
    out += "xref\n0 8\n";
    char row[32];
    std::snprintf(row, sizeof(row), "%010zu 65535 f \n", static_cast<size_t>(0));
    out += row;
    for (int i = 1; i <= 7; ++i) {
        std::snprintf(row, sizeof(row), "%010zu 00000 n \n", offsets[i]);
        out += row;
    }
    out += "trailer << /Size 8 /Root 1 0 R /Info 7 0 R /ID [<0123456789abcdef0123456789abcdef> "
           "<ffffffffffffffffffffffffffffffff>] >>\nstartxref\n"
           + std::to_string(xrefPos) + "\n%%EOF\n";
    return out;
}

bool writeTemp(const std::string &path, const std::string &data)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f)
        return false;
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return true;
}

void testClassic()
{
    const std::string path = "/tmp/dpeng_selftest_classic.pdf";
    CHECK(writeTemp(path, buildClassicPdf()), "write classic pdf");

    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok, "classic open ok");
    if (!ctx)
        return;

    CHECK(ctx->pageCount() == 1, "page count");
    const PdfDict *page = ctx->pageDictAt(0);
    CHECK(page != nullptr, "page dict");
    const PdfArray *mb = page ? varAsArray(*dictGet(page, "MediaBox")) : nullptr;
    CHECK(mb && mb->items.size() == 4 && varNumber(mb->items[2], 0) == 612, "mediabox");

    CHECK(!ctx->xref().repaired(), "classic: loaded through the xref table, not by scanning");
    CHECK(ctx->catalog() != nullptr, "catalog");
    CHECK(ctx->infoDict() != nullptr, "info");
    CHECK(ctx->permanentFileId() == "0123456789abcdef0123456789abcdef", "file id");
    CHECK(ctx->metrics().majorVer == 1 && ctx->metrics().minorVer == 5, "version");

    // 书签：dest 解析到第 0 页
    PdfVar outlines = ctx->resolve(*dictGet(ctx->catalog(), "Outlines"));
    const PdfDict *od = varAsDict(outlines);
    PdfVar first = ctx->resolve(*dictGet(od, "First"));
    const PdfDict *item = varAsDict(first);
    const std::string *title = dictStrBytes(item, "Title");
    CHECK(title && *title == "Chapter One", "outline title");
    PdfVar dest = ctx->resolve(*dictGet(item, "Dest"));
    const PdfArray *darr = varAsArray(dest);
    CHECK(darr && ctx->indexOfPage(darr->items[0]) == 0, "outline dest page");
}

void testRepair()
{
    std::string data = buildClassicPdf();
    // 破坏 startxref：偏移改成一个无效位置
    size_t pos = data.rfind("startxref");
    CHECK(pos != std::string::npos, "locate startxref");
    data.replace(pos + 9, 2, "99"); // 99xx 非法偏移

    const std::string path = "/tmp/dpeng_selftest_repair.pdf";
    CHECK(writeTemp(path, data), "write repair pdf");

    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok, "repair open ok");
    if (ctx) {
        CHECK(ctx->pageCount() == 1, "repair page count");
        CHECK(ctx->permanentFileId() == "0123456789abcdef0123456789abcdef", "repair file id");
    }
}

// 经典交叉引用表的几种真实情形：增量更新（同一对象号有多份定义）、文件前面被塞了
// 东西（偏移整体错位）、表里漏了条目；以及保存增量更新过的文档后注释不丢
void testXrefRobustness()
{
    auto row = [](size_t offset) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offset);
        return std::string(buf);
    };

    // 两个修订的文档。修订 1：目录、页树、页面、信息字典
    std::string pdf = "%PDF-1.5\n";
    std::map<int, size_t> at;
    auto add = [&](int num, const std::string &body) {
        at[num] = pdf.size();
        pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    };
    add(1, "<< /Type /Catalog /Pages 2 0 R >>");
    add(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] >>");
    add(4, "<< /Title (v1) >>");
    const size_t xref1 = pdf.size();
    pdf += "xref\n0 5\n0000000000 65535 f \n" + row(at[1]) + row(at[2]) + row(at[3]) + row(at[4]);
    pdf += "trailer\n<< /Size 5 /Root 1 0 R /Info 4 0 R /ID [<0123456789abcdef0123456789abcdef>"
           " <0123456789abcdef0123456789abcdef>] >>\nstartxref\n" + std::to_string(xref1) + "\n%%EOF\n";
    const std::string firstRevision = pdf;

    // 修订 2：页面加了注释，信息字典改了
    add(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Annots [5 0 R] >>");
    add(5, "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (note) >>");
    add(4, "<< /Title (v2) >>");
    const size_t xref2 = pdf.size();
    pdf += "xref\n3 1\n" + row(at[3]) + "4 1\n" + row(at[4]) + "5 1\n" + row(at[5]);
    pdf += "trailer\n<< /Size 6 /Root 1 0 R /Info 4 0 R /Prev " + std::to_string(xref1) + " >>\nstartxref\n"
           + std::to_string(xref2) + "\n%%EOF\n";

    const std::string path = "/tmp/dpeng_selftest_revisions.pdf";
    CHECK(writeTemp(path, pdf), "revisions: write");
    OpenStatus st = OpenStatus::Internal;
    std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok && ctx != nullptr, "revisions: open");
    if (!ctx)
        return;
    CHECK(!ctx->xref().repaired(), "revisions: xref chain parsed (no scan)");
    CHECK(ctx->pageCount() == 1, "revisions: page count");
    // 各对象取最新修订里的版本；/ID 只在旧修订的 trailer 里，回退取得
    const PdfDict *page = ctx->pageDictAt(0);
    CHECK(page && dictGet(page, "Annots") != nullptr, "revisions: page from the latest revision");
    CHECK(dictStrBytes(ctx->infoDict(), "Title") && *dictStrBytes(ctx->infoDict(), "Title") == "v2",
          "revisions: info from the latest revision");
    CHECK(ctx->permanentFileId() == "0123456789abcdef0123456789abcdef", "revisions: /ID taken from the older trailer");
    std::unique_ptr<AnnotTable> table = AnnotTable::load(ctx.get(), ctx->pageSnapshotAt(0));
    CHECK(table && table->entries().size() == 1 && table->entries()[0].contents == "note",
          "revisions: annotation of the latest revision");

    // 加一条便签、保存、重开：原有注释和新便签都在
    CHECK(table->addTextNote(ctx.get(), ctx->pageSnapshotAt(0), Area(40.f, 160.f, 60.f, 180.f), "added") == 1,
          "revisions: note added");
    const std::string out = "/tmp/dpeng_selftest_revisions_saved.pdf";
    CHECK(saveDocument(ctx.get(), out), "revisions: saved");
    OpenStatus st2 = OpenStatus::Internal;
    std::unique_ptr<DocumentCtx> reopened = DocumentCtx::loadFile(out, st2);
    CHECK(st2 == OpenStatus::Ok && reopened != nullptr, "revisions: reopened");
    if (!reopened)
        return;
    CHECK(!reopened->xref().repaired(), "revisions: saved file read through its xref table");
    std::unique_ptr<AnnotTable> again = AnnotTable::load(reopened.get(), reopened->pageSnapshotAt(0));
    CHECK(again && again->entries().size() == 2
              && again->entries()[0].contents == "note" && again->entries()[1].contents == "added",
          "revisions: annotations survive saving an incrementally updated document");
    // 新文件里每个对象、trailer、startxref 都只有一份（不把旧修订的表和对象一并抄进去）
    std::string saved;
    if (FILE *f = std::fopen(out.c_str(), "rb")) {
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
            saved.append(buf, n);
        std::fclose(f);
    }
    auto count = [&saved](const std::string &needle) {
        size_t n = 0;
        for (size_t p = saved.find(needle); p != std::string::npos; p = saved.find(needle, p + 1))
            ++n;
        return n;
    };
    bool single = true;
    for (int num = 1; num <= 6; ++num)
        single = single && count("\n" + std::to_string(num) + " 0 obj") == 1;
    CHECK(single && count("trailer") == 1 && count("startxref") == 1 && count("%%EOF") == 1,
          "revisions: saved file carries one copy of everything");
    CHECK(saved.size() < firstRevision.size() + 400, "revisions: saved file carries no stale bytes");

    // 文件前面被塞了一段：交叉引用表给的偏移整体错位，靠扫描重建读出来
    const std::string shifted = "%\xE2\xE3\xCF\xD3\n" + std::string(37, 'x') + "\n" + firstRevision;
    CHECK(writeTemp(path, shifted), "shifted: write");
    st = OpenStatus::Internal;
    ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok && ctx && ctx->pageCount() == 1, "shifted: open");
    CHECK(ctx && ctx->infoDict() && dictStrBytes(ctx->infoDict(), "Title")
              && *dictStrBytes(ctx->infoDict(), "Title") == "v1",
          "shifted: objects found after rebuilding the xref by scanning");

    // 表里漏了一个对象的条目：扫描补上，其余条目不动
    std::string truncated = firstRevision;
    const size_t tableAt = truncated.find("xref\n0 5\n");
    CHECK(tableAt != std::string::npos, "missing entry: locate table");
    truncated.replace(tableAt, 8, "xref\n0 4\n");
    truncated.erase(tableAt + 8 + 20 + 20 + 20 + 20, 20); // 去掉 4 号对象那一行
    CHECK(writeTemp(path, truncated), "missing entry: write");
    st = OpenStatus::Internal;
    ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok && ctx && ctx->pageCount() == 1, "missing entry: open");
    CHECK(ctx && ctx->infoDict() && dictStrBytes(ctx->infoDict(), "Title")
              && *dictStrBytes(ctx->infoDict(), "Title") == "v1",
          "missing entry: object without xref entry found by scanning");
}

// "线性化"标志：文件头后的第一个对象是带 /Linearized 的字典、且 /L 等于文件长度才算
// 对象流里的"邻居"：增量更新后，对象的现行版本换到了别的对象流里，旧对象流里还留着它的一份。
// 展开旧对象流时不能把那份过期的也收进缓存，否则读到哪一版取决于谁先被访问
void testObjStmRevision()
{
    auto flateRaw = [](const std::string &in) {
        uLongf n = compressBound(static_cast<uLong>(in.size()));
        std::string out(n, '\0');
        compress2(reinterpret_cast<Bytef *>(&out[0]), &n, reinterpret_cast<const Bytef *>(in.data()),
                  static_cast<uLong>(in.size()), 6);
        out.resize(n);
        return out;
    };
    auto objStm = [&](const std::vector<std::pair<int, std::string>> &objs, std::string *data, size_t *first) {
        std::string head, body;
        for (const auto &o : objs) {
            head += std::to_string(o.first) + " " + std::to_string(body.size()) + " ";
            body += o.second;
        }
        *first = head.size();
        *data = head + body;
        const std::string comp = flateRaw(*data);
        return "<< /Type /ObjStm /N " + std::to_string(objs.size()) + " /First " + std::to_string(*first)
               + " /Filter /FlateDecode /Length " + std::to_string(comp.size()) + " >>\nstream\n" + comp
               + "\nendstream";
    };
    // 行：类型、字段 2、字段 3。fieldWidths 为 W 的后两项，[0] 时该字段不写进表里
    auto xrefStream = [&](const std::string &dict, const std::vector<std::array<uint32_t, 3>> &rows,
                          int f2w, int f3w) {
        std::string data;
        for (const auto &r : rows) {
            data.push_back(static_cast<char>(r[0]));
            for (int k = f2w - 1; k >= 0; --k)
                data.push_back(static_cast<char>((r[1] >> (8 * k)) & 0xff));
            for (int k = f3w - 1; k >= 0; --k)
                data.push_back(static_cast<char>((r[2] >> (8 * k)) & 0xff));
        }
        const std::string comp = flateRaw(data);
        return "<< /Type /XRef /W [1 " + std::to_string(f2w) + " " + std::to_string(f3w) + "] " + dict
               + " /Filter /FlateDecode /Length " + std::to_string(comp.size()) + " >>\nstream\n" + comp
               + "\nendstream\nendobj\n";
    };

    std::string pdf = "%PDF-1.5\n";
    std::vector<size_t> off(12, 0);
    auto put = [&](int num, const std::string &body) {
        off[static_cast<size_t>(num)] = pdf.size();
        pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    };
    put(1, "<< /Type /Catalog /Pages 2 0 R >>");
    put(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    put(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 144] >>");
    std::string data;
    size_t first = 0;
    put(4, objStm({{5, "(old five)"}, {6, "(old six)"}, {7, "(old seven)"}}, &data, &first));
    const size_t xref1Pos = pdf.size();
    pdf += "8 0 obj\n" + xrefStream("/Size 9 /Root 1 0 R",
                                     {{0, 0, 0}, {1, static_cast<uint32_t>(off[1]), 0}, {1, static_cast<uint32_t>(off[2]), 0},
                                      {1, static_cast<uint32_t>(off[3]), 0}, {1, static_cast<uint32_t>(off[4]), 0},
                                      {2, 4, 0}, {2, 4, 1}, {2, 4, 2}, {1, static_cast<uint32_t>(xref1Pos), 0}},
                                     4, 2);
    pdf += "startxref\n" + std::to_string(xref1Pos) + "\n%%EOF\n";

    // 增量修订：6 号对象的现行版本挪进新的对象流 9；新 xref 流的 W 是 [1 4 0]，序号一栏不写
    std::string data2;
    size_t first2 = 0;
    put(9, objStm({{6, "(new six)"}}, &data2, &first2));
    const size_t xref2Pos = pdf.size();
    pdf += "10 0 obj\n" + xrefStream("/Size 11 /Root 1 0 R /Index [6 1 9 2] /Prev " + std::to_string(xref1Pos),
                                      {{2, 9, 0}, {1, static_cast<uint32_t>(off[9]), 0}, {1, static_cast<uint32_t>(xref2Pos), 0}},
                                      4, 0);
    pdf += "startxref\n" + std::to_string(xref2Pos) + "\n%%EOF\n";

    const std::string path = "/tmp/dpeng_selftest_objstmrev.pdf";
    CHECK(writeTemp(path, pdf), "objstm revision: write");
    auto textOf = [](DocumentCtx *c, uint32_t num) {
        PdfVar v = c->resolve(RawRef{num, 0});
        const ByteStr *bs = varAsStr(v);
        return bs ? bs->bytes : std::string("<none>");
    };
    // 先访问旧对象流里的邻居，再读被更新过的对象
    OpenStatus st = OpenStatus::Internal;
    std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok && ctx, "objstm revision: open");
    if (!ctx)
        return;
    CHECK(textOf(ctx.get(), 5) == "old five" && textOf(ctx.get(), 7) == "old seven", "objstm revision: untouched neighbours");
    CHECK(textOf(ctx.get(), 6) == "new six", "objstm revision: updated object read after its old stream was expanded");
    CHECK(!ctx->xref().repaired(), "objstm revision: no repair");
    // 顺序反过来
    std::unique_ptr<DocumentCtx> ctx2 = DocumentCtx::loadFile(path, st);
    CHECK(ctx2 && textOf(ctx2.get(), 6) == "new six" && textOf(ctx2.get(), 7) == "old seven", "objstm revision: updated object read first");
}

// 页树被改坏的文件（fuzz 样本 poppler-937 的样子）：/Type 缺失或被改坏、/Kids 里混进杂字节。
// 节点没有 /Kids 就当页；树根没有 /Kids 才是真的没有页
void testDamagedPageTree()
{
    auto make = [](const std::vector<std::string> &objs) {
        std::string pdf = "%PDF-1.4\n";
        std::vector<size_t> off;
        for (const std::string &o : objs) {
            off.push_back(pdf.size());
            pdf += std::to_string(off.size()) + " 0 obj\n" + o + "\nendobj\n";
        }
        const size_t xref = pdf.size();
        pdf += "xref\n0 " + std::to_string(objs.size() + 1) + "\n0000000000 65535 f \n";
        char row[32];
        for (size_t o : off) {
            std::snprintf(row, sizeof(row), "%010zu 00000 n \n", o);
            pdf += row;
        }
        pdf += "trailer\n<< /Size " + std::to_string(objs.size() + 1) + " /Root 1 0 R >>\nstartxref\n"
               + std::to_string(xref) + "\n%%EOF\n";
        return pdf;
    };
    const std::string content = "<< /Length 0 >>\nstream\n\nendstream";
    {
        // 页树节点没有 /Type；页的 /Type 被改坏；/Kids 的方括号后混进一个 NUL
        static const char kids[] = "<< /Kids [\0 4 0 R] /Count 1 >>"; // 带一个 NUL，不能按 C 字符串截断
        std::string pdf = make({"<< /Type /Catalog /Pages 2 0 R >>", std::string(kids, sizeof kids - 1), content,
                                "<< /Tpe /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 3 0 R >>"});
        CHECK(writeTemp("/tmp/dpeng_selftest_badtabs.pdf", pdf), "damaged page tree: write");
        OpenStatus st = OpenStatus::Internal;
        std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile("/tmp/dpeng_selftest_badtabs.pdf", st);
        CHECK(st == OpenStatus::Ok && ctx && ctx->pageCount() == 1, "damaged page tree: page without a valid /Type is still a page");
        if (ctx) {
            if (ctx->pageCount() == 1) {
                PageRenderer r(ctx.get(), ctx->pageSnapshotAt(0));
                CHECK(std::fabs(r.viewWidthPt() - 300.f) < 1e-3 && std::fabs(r.viewHeightPt() - 200.f) < 1e-3,
                      "damaged page tree: page size read");
            }
        }
    }
    {
        // 树根只有 /Count、没有 /Kids：树根自己算那一页（与 PDFium 一致），是没有页面框的
        // 空白页，缺省 US Letter；它是有效页
        std::string pdf = make({"<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Count 1 >>", content});
        CHECK(writeTemp("/tmp/dpeng_selftest_nopages.pdf", pdf), "no pages: write");
        OpenStatus st = OpenStatus::Internal;
        std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile("/tmp/dpeng_selftest_nopages.pdf", st);
        CHECK(ctx && ctx->pageCount() == 1 && ctx->pageSnapshotAt(0) && ctx->pageDictAt(0)
                  && !ctx->pageSnapshotAt(0)->unresolved,
              "no pages: root with /Count only is the one blank page");
        if (ctx && ctx->pageCount() == 1) {
            PageRenderer r(ctx.get(), ctx->pageSnapshotAt(0));
            CHECK(std::fabs(r.viewWidthPt() - 612.f) < 1e-3 && std::fabs(r.viewHeightPt() - 792.f) < 1e-3,
                  "no pages: blank page has the default size");
        }
        // /Count 也没有：没有页
        pdf = make({"<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages >>", content});
        CHECK(writeTemp("/tmp/dpeng_selftest_nopages.pdf", pdf), "no pages: write 2");
        ctx = DocumentCtx::loadFile("/tmp/dpeng_selftest_nopages.pdf", st);
        CHECK(ctx && ctx->pageCount() == 0 && !ctx->pageSnapshotAt(0), "no pages: root without /Kids or /Count has no pages");
    }
    {
        // fuzz 样本 poppler-937 的样子：/Kids 的方括号被换成 NUL（整个不是数组了），页的 /Type、
        // /MediaBox 也坏了。按 /Count 给出一张空白页，而不是打不开
        static const char kids[] = "<< /Kids \0003 0 R] /Count 1 >>"; // 带一个 NUL，不能按 C 字符串截断
        std::string pdf = make({"<< /Type /Catalog /Pages 2 0 R >>", std::string(kids, sizeof kids - 1),
                                "<< /T\xecpe /Page /Parent 2 0 R /MediaBox [0 0 300 200 >>"});
        CHECK(writeTemp("/tmp/dpeng_selftest_badkids.pdf", pdf), "damaged page tree: write kids");
        OpenStatus st = OpenStatus::Internal;
        std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile("/tmp/dpeng_selftest_badkids.pdf", st);
        CHECK(ctx && ctx->pageCount() == 1 && ctx->pageDictAt(0) && !ctx->pageSnapshotAt(0)->unresolved,
              "damaged page tree: /Kids that is not an array yields the declared number of blank pages");
    }
    {
        // /Kids 中间一项的引用不存在：它占一个页位（对上层是无效页），后面的页码不错位
        std::string pdf = make({"<< /Type /Catalog /Pages 2 0 R >>",
                                "<< /Type /Pages /Kids [3 0 R 99 0 R 5 0 R] /Count 3 >>", content,
                                "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 3 0 R >>",
                                "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 300] >>"});
        CHECK(writeTemp("/tmp/dpeng_selftest_badkid.pdf", pdf), "damaged page tree: write kid");
        OpenStatus st = OpenStatus::Internal;
        std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile("/tmp/dpeng_selftest_badkid.pdf", st);
        CHECK(ctx && ctx->pageCount() == 3, "damaged page tree: missing kid keeps its page slot");
        if (ctx && ctx->pageCount() == 3) {
            PageRenderer middle(ctx.get(), ctx->pageSnapshotAt(1));
            PageRenderer last(ctx.get(), ctx->pageSnapshotAt(2));
            CHECK(!ctx->pageDictAt(1) && ctx->pageSnapshotAt(1)->unresolved
                      && std::fabs(middle.viewWidthPt() - 612.f) < 1e-3,
                  "damaged page tree: missing kid is an unresolved placeholder");
            CHECK(ctx->pageDictAt(2) && !ctx->pageSnapshotAt(2)->unresolved
                      && std::fabs(last.viewWidthPt() - 400.f) < 1e-3,
                  "damaged page tree: page after the missing kid keeps its index");
        }
    }
    {
        // 声明的页数比 /Kids 多：多出来的占住页号，是无效页（与 PDFium 的空洞一致）
        std::string pdf = make({"<< /Type /Catalog /Pages 2 0 R >>",
                                "<< /Type /Pages /Kids [3 0 R] /Count 3 >>",
                                "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] >>"});
        CHECK(writeTemp("/tmp/dpeng_selftest_padded.pdf", pdf), "padded pages: write");
        OpenStatus st = OpenStatus::Internal;
        std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile("/tmp/dpeng_selftest_padded.pdf", st);
        CHECK(ctx && ctx->pageCount() == 3 && ctx->pageDictAt(0) && !ctx->pageSnapshotAt(0)->unresolved
                  && ctx->pageSnapshotAt(1)->unresolved && ctx->pageSnapshotAt(2)->unresolved,
              "padded pages: pages beyond /Kids are unresolved placeholders");
    }
    {
        // /MediaBox 的数组没闭合：到外层的 >> 为止收住，框照常读出
        std::string pdf = make({"<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                                "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200 >>"});
        CHECK(writeTemp("/tmp/dpeng_selftest_openbox.pdf", pdf), "damaged page tree: write box");
        OpenStatus st = OpenStatus::Internal;
        std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile("/tmp/dpeng_selftest_openbox.pdf", st);
        CHECK(ctx && ctx->pageCount() == 1, "damaged page tree: unclosed /MediaBox opens");
        if (ctx && ctx->pageCount() == 1) {
            PageRenderer r(ctx.get(), ctx->pageSnapshotAt(0));
            CHECK(std::fabs(r.viewWidthPt() - 300.f) < 1e-3 && std::fabs(r.viewHeightPt() - 200.f) < 1e-3,
                  "damaged page tree: unclosed /MediaBox read");
        }
    }
}

// 竖排的两块基石：预置 CMap 的 X-V 版本（映射同 X-H，并标成竖排）；字体程序 GSUB 表里
// vert / vrt2 特性的单替换（竖排字形变体）
void testVerticalCmapAndGsub()
{
    CidMap v, h;
    CHECK(CidMap::predefined("UniJIS-UTF16-V", &v) && v.valid() && v.vertical(),
          "vertical cmap: UniJIS-UTF16-V resolves and is vertical");
    CHECK(CidMap::predefined("UniJIS-UTF16-H", &h) && h.valid() && !h.vertical(),
          "vertical cmap: UniJIS-UTF16-H is horizontal");
    const uint8_t a[2] = {0x30, 0x42}; // あ（UTF-16BE）
    uint32_t cv = 0, ch = 0;
    CHECK(v.nextCode(a, 2, &cv) == 2 && h.nextCode(a, 2, &ch) == 2 && cv == ch && cv != 0,
          "vertical cmap: maps characters like the horizontal CMap");
    CHECK(CidMap::predefined("UniJIS-UCS2-V", &v) && v.vertical(), "vertical cmap: UniJIS-UCS2-V");
    CHECK(CidMap::predefined("Identity-V", &v) && v.vertical(), "vertical cmap: Identity-V");
    CHECK(!CidMap::predefined("No-Such-CMap-V", &v), "vertical cmap: unknown name still fails");

    // 合成的 GSUB 表（大端）：
    //   头 1.0：空的脚本表、特性表、查找表
    //   特性：vrt2 → 查找 1，vert → 查找 0
    //   查找 0：单替换格式 1（差值 5），覆盖表格式 1 列了 10 11 12
    //   查找 1：扩展子表（类型 7）包着的单替换格式 2，覆盖表格式 2 的区间 [20, 21] → 99 98
    std::vector<uint8_t> t;
    auto u16 = [&](uint32_t x) {
        t.push_back(static_cast<uint8_t>(x >> 8));
        t.push_back(static_cast<uint8_t>(x));
    };
    auto u32 = [&](uint32_t x) {
        u16(x >> 16);
        u16(x & 0xffff);
    };
    auto patch16 = [&](size_t at, uint32_t x) {
        t[at] = static_cast<uint8_t>(x >> 8);
        t[at + 1] = static_cast<uint8_t>(x);
    };
    auto patch32 = [&](size_t at, uint32_t x) {
        patch16(at, x >> 16);
        patch16(at + 2, x & 0xffff);
    };
    u32(0x00010000);
    const size_t offScript = t.size();
    u16(0);
    const size_t offFeature = t.size();
    u16(0);
    const size_t offLookup = t.size();
    u16(0);
    const size_t scriptList = t.size();
    patch16(offScript, static_cast<uint32_t>(scriptList));
    patch16(offFeature, static_cast<uint32_t>(scriptList + 2));
    u16(0); // 脚本个数
    const size_t featureList = scriptList + 2;
    u16(2);
    u32(0x76727432); // vrt2
    const size_t featVrt2 = t.size();
    u16(0);
    u32(0x76657274); // vert
    const size_t featVert = t.size();
    u16(0);
    const size_t feature1 = t.size();
    patch16(featVrt2, static_cast<uint32_t>(feature1 - featureList));
    u16(0);
    u16(1);
    u16(1); // 参数、查找个数、查找 1
    const size_t feature0 = t.size();
    patch16(featVert, static_cast<uint32_t>(feature0 - featureList));
    u16(0);
    u16(1);
    u16(0);
    const size_t lookupList = t.size();
    patch16(offLookup, static_cast<uint32_t>(lookupList));
    u16(2);
    const size_t lookupRef0 = t.size();
    u16(0);
    const size_t lookupRef1 = t.size();
    u16(0);
    const size_t lookup0 = t.size();
    patch16(lookupRef0, static_cast<uint32_t>(lookup0 - lookupList));
    u16(1);
    u16(0);
    u16(1);
    const size_t subRef0 = t.size();
    u16(0);
    const size_t sub0 = t.size();
    patch16(subRef0, static_cast<uint32_t>(sub0 - lookup0));
    u16(1);
    const size_t covRef0 = t.size();
    u16(0);
    u16(5);
    const size_t cov0 = t.size();
    patch16(covRef0, static_cast<uint32_t>(cov0 - sub0));
    u16(1);
    u16(3);
    u16(10);
    u16(11);
    u16(12);
    const size_t lookup1 = t.size();
    patch16(lookupRef1, static_cast<uint32_t>(lookup1 - lookupList));
    u16(7);
    u16(0);
    u16(1);
    const size_t subRef1 = t.size();
    u16(0);
    const size_t ext = t.size();
    patch16(subRef1, static_cast<uint32_t>(ext - lookup1));
    u16(1);
    u16(1);
    const size_t innerRef = t.size();
    u32(0);
    const size_t inner = t.size();
    patch32(innerRef, static_cast<uint32_t>(inner - ext));
    u16(2);
    const size_t covRef1 = t.size();
    u16(0);
    u16(2);
    u16(99);
    u16(98);
    const size_t cov1 = t.size();
    patch16(covRef1, static_cast<uint32_t>(cov1 - inner));
    u16(2);
    u16(1);
    u16(20);
    u16(21);
    u16(0);

    VertSubstitutions subs;
    CHECK(subs.load(t.data(), t.size()) && !subs.empty(), "gsub: synthetic table loads");
    CHECK(subs.substitute(10) == 15 && subs.substitute(12) == 17, "gsub: single substitution format 1");
    CHECK(subs.substitute(20) == 99 && subs.substitute(21) == 98,
          "gsub: single substitution format 2 behind an extension subtable");
    CHECK(subs.substitute(13) == 13 && subs.substitute(0) == 0 && subs.substitute(70000) == 70000,
          "gsub: glyphs outside the coverage keep their id");
    VertSubstitutions bad;
    CHECK(!bad.load(t.data(), 9) && bad.empty(), "gsub: truncated header rejected");
    CHECK(!bad.load(t.data(), 20) && bad.empty(), "gsub: truncated feature list rejected");
    CHECK(!bad.load(nullptr, 100) && bad.empty(), "gsub: null table rejected");
}

void testLinearizedFlag()
{
    const std::string path = "/tmp/dpeng_selftest_linearized.pdf";
    // 前四个对象：目录、页树、页、内容
    const std::string body = "2 0 obj\n<< /Type /Catalog /Pages 3 0 R /OpenAction 4 0 R >>\nendobj\n"
                             "3 0 obj\n<< /Type /Pages /Kids [4 0 R] /Count 1 >>\nendobj\n"
                             "4 0 obj\n<< /Type /Page /Parent 3 0 R /MediaBox [0 0 200 100] >>\nendobj\n";
    auto open = [&](const std::string &data) {
        CHECK(writeTemp(path, data), "linearized: write");
        OpenStatus st = OpenStatus::Internal;
        return DocumentCtx::loadFile(path, st);
    };
    auto header = [](const std::string &first) {
        return "%PDF-1.4\n%" + std::string(1, '\xE2') + "\xE3\xCF\xD3\n" + first;
    };
    {
        // 普通文件
        CHECK(writeTemp(path, buildClassicPdf()), "linearized: write classic");
        OpenStatus st = OpenStatus::Internal;
        std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile(path, st);
        CHECK(ctx && !ctx->metrics().linearized, "linearized: ordinary file is not linearized");
    }
    const std::string tail = "trailer\n<< /Size 5 /Root 2 0 R >>\nstartxref\n9\n%%EOF\n";
    {
        // 线性化字典的 /L 与文件长度一致
        std::string first = "1 0 obj\n<< /Linearized 1 /L 0000000000 /H [1000 200] >>\nendobj\n";
        const size_t total = header(first).size() + body.size() + tail.size();
        char len[40];
        std::snprintf(len, sizeof(len), "%010zu", total);
        first.replace(first.find("0000000000"), 10, len);
        const size_t h = header(first).size() + body.size() + tail.size();
        std::unique_ptr<DocumentCtx> ctx = open(header(first) + body + tail);
        CHECK(ctx && total == h && ctx->metrics().linearized, "linearized: matching /L");
    }
    {
        // 残留的线性化字典：/L 对不上
        std::unique_ptr<DocumentCtx> ctx = open(header("1 0 obj\n<< /Linearized 1 /L 9999999999 >>\nendobj\n")
                                                + body + tail);
        CHECK(ctx && !ctx->metrics().linearized, "linearized: stale dictionary ignored");
    }
    {
        // /Linearized 不是文件头后的第一个对象
        std::unique_ptr<DocumentCtx> ctx = open(header(body.substr(0, body.size() - 1))
                                                + "1 0 obj\n<< /Linearized 1 /L 100 >>\nendobj\n" + tail);
        CHECK(ctx && !ctx->metrics().linearized, "linearized: must be the first object");
    }
}

// 文档信息字典：/Info 指向的对象可以同时是别的流（Qt 导出的 PDF 把它和 XMP 元数据流合成
// 一个对象，Title、Producer 等条目在流的字典里）；字面字符串里可以有原始的换行字节
// （"《" 的 UTF-16BE 编码是 30 0A，以它开头的书名都会这样）
void testInfoDictionary()
{
    const std::string path = "/tmp/dpeng_selftest_info.pdf";
    const std::string header = "%PDF-1.4\n%" + std::string(1, '\xE2') + "\xE3\xCF\xD3\n";
    const std::string pages[] = {
        "2 0 obj\n<< /Type /Catalog /Pages 3 0 R >>\nendobj\n",
        "3 0 obj\n<< /Type /Pages /Kids [4 0 R] /Count 1 >>\nendobj\n",
        "4 0 obj\n<< /Type /Page /Parent 3 0 R /MediaBox [0 0 200 100] >>\nendobj\n",
    };
    // 《统》的 UTF-16BE 字节：BOM、30 0A（含原始换行）、7E DF、30 0B
    const char titleBytes[] = {'\xFE', '\xFF', '0', '\n', '~', '\xDF', '0', '\x0B'};
    const std::string title(titleBytes, sizeof(titleBytes));
    const std::string xmp = "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"></x:xmpmeta>";
    auto open = [&](const std::string &first) {
        std::string data = header + first;
        size_t offs[5] = {}; // 对象 1…4 的偏移
        offs[1] = header.size();
        for (int i = 0; i < 3; ++i) {
            offs[i + 2] = data.size();
            data += pages[i];
        }
        const size_t xref = data.size();
        char row[160];
        data += "xref\n0 5\n0000000000 65535 f \n";
        for (int i = 1; i <= 4; ++i) {
            std::snprintf(row, sizeof(row), "%010zu 00000 n \n", offs[i]);
            data += row;
        }
        data += "trailer << /Size 5 /Root 2 0 R /Info 1 0 R >>\nstartxref\n" + std::to_string(xref)
                + "\n%%EOF\n";
        CHECK(writeTemp(path, data), "info: write");
        OpenStatus st = OpenStatus::Internal;
        return DocumentCtx::loadFile(path, st);
    };
    auto titleOf = [](DocumentCtx *ctx) {
        const PdfDict *info = ctx ? ctx->infoDict() : nullptr;
        const PdfVar *v = info ? dictGet(info, "Title") : nullptr;
        if (!v)
            return std::string();
        PdfVar r = ctx->resolve(*v); // 解析结果要留着：varAsStr 指向它
        const ByteStr *bs = varAsStr(r);
        return bs ? textStringToUtf8(bs->bytes) : std::string();
    };
    {
        // 信息字典与元数据流是同一个对象
        // 字面量里带 NUL 字节，不能靠 + 拼接（会按 C 字符串截断）
        const std::string producer = std::string("\xFE\xFF\x00Q\x00t", 6);
        const std::string first = "1 0 obj\n<< /Title (" + title + ") /Producer (" + producer
                                  + ") /Type /Metadata /Subtype /XML /Length " + std::to_string(xmp.size())
                                  + " >>\nstream\n" + xmp + "\nendstream\nendobj\n";
        std::unique_ptr<DocumentCtx> ctx = open(first);
        CHECK(ctx && titleOf(ctx.get()) == u8"《统》", "info: entries read from a stream object's dictionary");
    }
    {
        // 普通的字典对象
        std::unique_ptr<DocumentCtx> ctx = open("1 0 obj\n<< /Title (" + title + ") >>\nendobj\n");
        CHECK(ctx && titleOf(ctx.get()) == u8"《统》", "info: ordinary dictionary, raw newline inside the string");
    }
}

// 写坏了的页面框：退化的 MediaBox / CropBox、整个落在页面之外的 CropBox、颠倒的角点
void testPageBoxFallbacks()
{
    auto page = [](int num, const char *box) {
        return std::string("<< /Type /Page /Parent 2 0 R ") + box + " >>";
    };
    // 1 目录；2 页树（带 MediaBox 供继承）；3..7 五页
    std::vector<std::pair<std::string, std::string>> objs = {
        {"1 0 obj", "<< /Type /Catalog /Pages 2 0 R >>"},
        {"2 0 obj", "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R 7 0 R] /Count 5"
                    " /MediaBox [0 0 300 200] >>"},
        {"3 0 obj", page(3, "/MediaBox [0 0 0 0]")},                   // 退化的 MediaBox → 用继承的
        {"4 0 obj", page(4, "/MediaBox [0 0 400 300] /CropBox [0 0 0 0]")}, // 退化的 CropBox → 用 MediaBox
        {"5 0 obj", page(5, "/CropBox [500 500 600 600]")},             // 落在页面之外 → 用继承的 MediaBox
        {"6 0 obj", page(6, "/CropBox [-20 100 150 900]")},             // 超出部分裁掉
        {"7 0 obj", page(7, "/MediaBox [400 300 0 0]")},                // 角点颠倒 → 摆正
    };
    // 没有 Content 的页面也能打开
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> off(7);
    for (size_t i = 0; i < objs.size(); ++i) {
        off[i] = pdf.size();
        pdf += objs[i].first + "\n" + objs[i].second + "\nendobj\n";
    }
    const size_t xref = pdf.size();
    pdf += "xref\n0 8\n0000000000 65535 f \n";
    char row[32];
    for (size_t i = 0; i < off.size(); ++i) {
        std::snprintf(row, sizeof(row), "%010zu 00000 n \n", off[i]);
        pdf += row;
    }
    pdf += "trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    const std::string path = "/tmp/dpeng_selftest_pageboxes.pdf";
    CHECK(writeTemp(path, pdf), "page boxes: write");
    OpenStatus st = OpenStatus::Internal;
    std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok && ctx && ctx->pageCount() == 5, "page boxes: open");
    if (!ctx)
        return;
    auto size = [&](int index, float *w, float *h) {
        PageRenderer r(ctx.get(), ctx->pageSnapshotAt(index));
        *w = r.viewWidthPt();
        *h = r.viewHeightPt();
    };
    float w = 0.f, h = 0.f;
    size(0, &w, &h);
    CHECK(std::fabs(w - 300.f) < 1e-3 && std::fabs(h - 200.f) < 1e-3, "page boxes: degenerate MediaBox falls back to the inherited one");
    size(1, &w, &h);
    CHECK(std::fabs(w - 400.f) < 1e-3 && std::fabs(h - 300.f) < 1e-3, "page boxes: degenerate CropBox ignored");
    size(2, &w, &h);
    CHECK(std::fabs(w - 300.f) < 1e-3 && std::fabs(h - 200.f) < 1e-3, "page boxes: CropBox outside the page ignored");
    size(3, &w, &h);
    CHECK(std::fabs(w - 150.f) < 1e-3 && std::fabs(h - 100.f) < 1e-3, "page boxes: CropBox clamped to the page");
    size(4, &w, &h);
    CHECK(std::fabs(w - 400.f) < 1e-3 && std::fabs(h - 300.f) < 1e-3, "page boxes: inverted corners normalized");

    // 整棵页树都没有可用的 MediaBox：缺省 US Letter
    std::vector<std::pair<std::string, std::string>> bare = {
        {"1 0 obj", "<< /Type /Catalog /Pages 2 0 R >>"},
        {"2 0 obj", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>"},
        {"3 0 obj", "<< /Type /Page /Parent 2 0 R >>"},
    };
    std::string pdf2 = "%PDF-1.4\n";
    std::vector<size_t> off2(3);
    for (size_t i = 0; i < bare.size(); ++i) {
        off2[i] = pdf2.size();
        pdf2 += bare[i].first + "\n" + bare[i].second + "\nendobj\n";
    }
    const size_t xref2 = pdf2.size();
    pdf2 += "xref\n0 4\n0000000000 65535 f \n";
    for (size_t i = 0; i < off2.size(); ++i) {
        std::snprintf(row, sizeof(row), "%010zu 00000 n \n", off2[i]);
        pdf2 += row;
    }
    pdf2 += "trailer\n<< /Size 4 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref2) + "\n%%EOF\n";
    CHECK(writeTemp(path, pdf2), "page boxes: write bare");
    std::unique_ptr<DocumentCtx> bareCtx = DocumentCtx::loadFile(path, st);
    CHECK(bareCtx && bareCtx->pageCount() == 1, "page boxes: document without any MediaBox opens");
    if (bareCtx) {
        PageRenderer r(bareCtx.get(), bareCtx->pageSnapshotAt(0));
        CHECK(std::fabs(r.viewWidthPt() - 612.f) < 1e-3 && std::fabs(r.viewHeightPt() - 792.f) < 1e-3,
              "page boxes: US Letter when no MediaBox at all");
    }
}

// xref 流版本：对象流内嵌对象 + Flate 压缩 xref stream
void testXrefStream()
{
    std::string out = "%PDF-1.5\n";
    std::vector<size_t> off;

    // 1: Catalog；2: Pages；3: Page
    off.push_back(0);
    off.push_back(out.size());
    out += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    off.push_back(out.size());
    out += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
    off.push_back(out.size());
    out += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 144] >>\nendobj\n";

    // 4: 对象流，装 5 号对象（Info 字典）
    std::string inner = "5 0\n<< /Producer (in-objstm) >>";
    std::string header = std::to_string(5) + " 0 " + std::to_string(inner.find("\n") + 1);
    // 简化：直接手写数字对表 "5 0"
    std::string objstmData = "5 0 " + inner; // 不规范但可解析：首对象相对偏移 0
    // 正确格式：First = 头表长度；数据区从 First 开始
    std::string table = "5 0\n";
    std::string body = "<< /Producer (in-objstm) >>";
    objstmData = table + body;
    uLongf compLen = compressBound(objstmData.size());
    std::vector<Bytef> comp(compLen);
    compress2(comp.data(), &compLen, reinterpret_cast<const Bytef *>(objstmData.data()),
              objstmData.size(), 6);
    comp.resize(compLen);
    off.push_back(out.size());
    out += "4 0 obj\n<< /Type /ObjStm /N 1 /First " + std::to_string(table.size())
           + " /Length " + std::to_string(comp.size())
           + " /Filter /FlateDecode >>\nstream\n";
    out.append(reinterpret_cast<const char *>(comp.data()), comp.size());
    out += "\nendstream\nendobj\n";

    // 5: Info（在 ObjStm 4 内）；6: xref stream（W [1 4 2]，覆盖 0..6）
    struct Row { uint8_t t; uint32_t f2; uint16_t f3; };
    size_t xrefPos0 = out.size();
    std::vector<Row> rows = {
        {0, 0, 0}, {1, (uint32_t)off[1], 0}, {1, (uint32_t)off[2], 0},
        {1, (uint32_t)off[3], 0}, {1, (uint32_t)off[4], 0}, {2, 4, 0},
        {1, (uint32_t)xrefPos0, 0}};
    std::string xdata;
    for (auto &r : rows) {
        xdata.push_back(static_cast<char>(r.t));
        xdata.push_back(static_cast<char>((r.f2 >> 24) & 0xff));
        xdata.push_back(static_cast<char>((r.f2 >> 16) & 0xff));
        xdata.push_back(static_cast<char>((r.f2 >> 8) & 0xff));
        xdata.push_back(static_cast<char>(r.f2 & 0xff));
        xdata.push_back(static_cast<char>((r.f3 >> 8) & 0xff));
        xdata.push_back(static_cast<char>(r.f3 & 0xff));
    }
    uLongf xcompLen = compressBound(xdata.size());
    std::vector<Bytef> xcomp(xcompLen);
    compress2(xcomp.data(), &xcompLen, reinterpret_cast<const Bytef *>(xdata.data()),
              xdata.size(), 6);
    xcomp.resize(xcompLen);
    out += "6 0 obj\n<< /Type /XRef /Size 7 /W [1 4 2] /Root 1 0 R /Info 5 0 R /Filter /FlateDecode /Length "
           + std::to_string(xcomp.size()) + " >>\nstream\n";
    out.append(reinterpret_cast<const char *>(xcomp.data()), xcomp.size());
    out += "\nendstream\nendobj\nstartxref\n" + std::to_string(xrefPos0) + "\n%%EOF\n";

    const std::string path = "/tmp/dpeng_selftest_xrefstm.pdf";
    CHECK(writeTemp(path, out), "write xrefstm pdf");

    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok, "xrefstm open ok");
    if (!ctx)
        return;
    CHECK(ctx->pageCount() == 1, "xrefstm page count");
    // 对象流内的 Info
    const PdfDict *info = ctx->infoDict();
    const std::string *producer = info ? dictStrBytes(info, "Producer") : nullptr;
    CHECK(producer && *producer == "in-objstm", "objstm object");
}

// ---------- 标准安全处理器：加密文档的打开、解密与保持加密的保存 ----------
// 测试用的加密文件在这里按 ISO 32000-1 7.6.3 的算法现做（R2/R3/R4/R6 各一份），
// 被测的安全处理器要把它们解回来；保存之后的文件还要保持加密、内容不变。

namespace {

using Bytes = std::vector<uint8_t>;

constexpr uint8_t kSecPad[32] = {0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E,
                                0x56, 0xFF, 0xFA, 0x01, 0x08, 0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68,
                                0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A};
constexpr int32_t kSecPerms = -4; // 全部允许

Bytes operator+(Bytes a, const Bytes &b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

Bytes md5(const Bytes &b)
{
    return digest(HashKind::Md5, b);
}

Bytes sha(HashKind kind, const Bytes &b)
{
    return digest(kind, b);
}

// 带填充的口令：口令后面接填充串的开头部分，凑满 32 字节
Bytes padded(const std::string &pw)
{
    const size_t n = std::min(pw.size(), size_t(32));
    Bytes out(pw.begin(), pw.begin() + static_cast<std::ptrdiff_t>(n));
    out.insert(out.end(), kSecPad, kSecPad + (32 - n));
    return out;
}

Bytes rc4(const Bytes &key, Bytes data)
{
    Rc4 s;
    s.init(key.data(), key.size());
    s.process(data.data(), data.data(), data.size());
    return data;
}

// 连用 20 轮 RC4：第 i 轮的密钥是 key 的每个字节异或 i（i 从 19 递减到 0）
Bytes rc4Rounds(const Bytes &key, Bytes data)
{
    for (int i = 19; i >= 0; --i) {
        Bytes k(key.size());
        for (size_t j = 0; j < key.size(); ++j)
            k[j] = static_cast<uint8_t>(key[j] ^ i);
        data = rc4(k, std::move(data));
    }
    return data;
}

// R6 的散列（算法 2.A）：输入 = 口令 + 盐 [+ /U 的 48 字节]
Bytes hashR6(const std::string &pw, const Bytes &salt, const Bytes *userEntry)
{
    Bytes input(pw.begin(), pw.end());
    input = input + salt;
    if (userEntry)
        input = input + *userEntry;
    Bytes k = sha(HashKind::Sha256, input);
    int round = 0;
    uint8_t last = 0;
    while (round < 64 || round < last + 32) {
        Bytes block;
        for (int j = 0; j < 64; ++j) {
            block.insert(block.end(), pw.begin(), pw.end());
            block = block + k;
            if (userEntry)
                block = block + *userEntry;
        }
        const Bytes key(k.begin(), k.begin() + 16), iv(k.begin() + 16, k.begin() + 32);
        const Bytes e = aesCbcBlocks(key, iv, block.data(), block.size(), true);
        // 按密文前 16 字节作为大整数除 3 的余数挑下一种摘要
        int mod = 0;
        for (int b = 0; b < 16; ++b)
            mod = (mod * 256 + e[static_cast<size_t>(b)]) % 3;
        k = sha(mod == 0 ? HashKind::Sha256 : mod == 1 ? HashKind::Sha384 : HashKind::Sha512, e);
        last = e.back();
        ++round;
    }
    k.resize(32);
    return k;
}

// 一种加密配置
struct SecScheme {
    int version;
    int revision;
    int keyLength;    // 文件密钥长度（字节）
    bool aes;         // 逐对象的 AES-128（AESV2）
    bool aes256;      // 整份文档一把 AES-256 密钥（AESV3）
    const char *name;
};

// 逐对象密钥（R2–R4）：MD5(文件密钥 + 对象号 + 代号 [+ "sAlT"]) 的前若干字节
Bytes objectKey(const SecScheme &s, const Bytes &fileKey, uint32_t num, uint16_t gen, bool salt)
{
    Bytes b = fileKey;
    b.push_back(static_cast<uint8_t>(num));
    b.push_back(static_cast<uint8_t>(num >> 8));
    b.push_back(static_cast<uint8_t>(num >> 16));
    b.push_back(static_cast<uint8_t>(gen));
    b.push_back(static_cast<uint8_t>(gen >> 8));
    if (salt) {
        b.push_back(0x73);
        b.push_back(0x41);
        b.push_back(0x6C);
        b.push_back(0x54);
    }
    const Bytes d = md5(b);
    return Bytes(d.begin(), d.begin() + std::min(s.keyLength + 5, 16));
}

Bytes encryptBytes(const SecScheme &s, const Bytes &fileKey, uint32_t num, uint16_t gen, const Bytes &plain)
{
    if (s.aes256) {
        const Bytes iv(16, 0x5A);
        return iv + aesCbcEncrypt(fileKey, iv, plain.data(), plain.size());
    }
    if (s.aes) {
        const Bytes iv(16, 0x5A);
        return iv + aesCbcEncrypt(objectKey(s, fileKey, num, gen, true), iv, plain.data(), plain.size());
    }
    return rc4(objectKey(s, fileKey, num, gen, false), plain);
}

std::string hexString(const Bytes &b)
{
    static const char *digits = "0123456789ABCDEF";
    std::string out = "<";
    for (uint8_t c : b) {
        out.push_back(digits[c >> 4]);
        out.push_back(digits[c & 15]);
    }
    return out + ">";
}

// 组装一份加密的小 PDF：页面上写着 "Hello engine"，信息字典的标题是 "Encrypted doc"。
// identityFilters：R6 下流和字符串用 Identity（只加密附件 /EFF），内容不加密
std::string buildEncryptedPdf(const SecScheme &s, const std::string &user, const std::string &owner,
                              const Bytes &fileId, const Bytes &fileKey, bool identityFilters = false)
{
    Bytes o, u, oe, ue, perms;
    if (s.aes256) {
        const Bytes userSalt = {'V', 'a', 'l', 'S', 'a', 'l', 't', '1'};
        const Bytes keySalt = {'K', 'e', 'y', 'S', 'a', 'l', 't', '1'};
        const Bytes ownerSalt = {'V', 'a', 'l', 'S', 'a', 'l', 't', '2'};
        const Bytes ownerKeySalt = {'K', 'e', 'y', 'S', 'a', 'l', 't', '2'};
        const Bytes zero(16, 0);
        u = hashR6(user, userSalt, nullptr) + userSalt + keySalt;
        ue = aesCbcEncrypt(hashR6(user, keySalt, nullptr), zero, fileKey.data(), fileKey.size());
        o = hashR6(owner, ownerSalt, &u) + ownerSalt + ownerKeySalt;
        oe = aesCbcEncrypt(hashR6(owner, ownerKeySalt, &u), zero, fileKey.data(), fileKey.size());
        Bytes p;
        for (int b = 0; b < 4; ++b)
            p.push_back(static_cast<uint8_t>(static_cast<uint32_t>(kSecPerms) >> (8 * b)));
        p.insert(p.end(), {0xFF, 0xFF, 0xFF, 0xFF, 'T', 'a', 'd', 'b', 0xFF, 0xFF, 0xFF, 0xFF});
        perms = aesCbcEncrypt(fileKey, zero, p.data(), p.size());
    } else {
        // /O：用所有者口令的散列做密钥，加密带填充的用户口令
        Bytes d = md5(padded(owner));
        if (s.revision >= 3)
            for (int i = 0; i < 50; ++i)
                d = md5(d);
        const Bytes okey(d.begin(), d.begin() + s.keyLength);
        o = s.revision == 2 ? rc4(okey, padded(user)) : rc4Rounds(okey, padded(user));
        // /U：R2 是文件密钥加密填充串；R3/R4 是文件密钥 20 轮加密 MD5(填充串 + 文件标识)
        if (s.revision == 2) {
            u = rc4(fileKey, Bytes(kSecPad, kSecPad + 32));
        } else {
            u = rc4Rounds(fileKey, md5(Bytes(kSecPad, kSecPad + 32) + fileId));
            u.resize(32, 0);
        }
    }
    std::string encrypt;
    if (s.aes256) {
        encrypt = "<< /Filter /Standard /V 5 /R 6 /Length 256 /P -4 /CF << /StdCF << /CFM /AESV3 /AuthEvent /DocOpen /Length 32 >> >> "
                  + std::string(identityFilters ? "/StmF /Identity /StrF /Identity /EFF /StdCF" : "/StmF /StdCF /StrF /StdCF")
                  + " /OE " + hexString(oe) + " /UE " + hexString(ue) + " /Perms " + hexString(perms)
                  + " /O " + hexString(o) + " /U " + hexString(u) + " >>";
    } else if (s.aes) {
        encrypt = "<< /Filter /Standard /V 4 /R 4 /Length 128 /P -4 /CF << /StdCF << /CFM /AESV2 /AuthEvent /DocOpen /Length 16 >> >> "
                  "/StmF /StdCF /StrF /StdCF /O " + hexString(o) + " /U " + hexString(u) + " >>";
    } else {
        encrypt = "<< /Filter /Standard /V " + std::to_string(s.version) + " /R " + std::to_string(s.revision)
                  + " /Length " + std::to_string(s.keyLength * 8) + " /P -4 /O " + hexString(o) + " /U " + hexString(u) + " >>";
    }

    const Bytes plain{'B', 'T', ' ', '/', 'F', '1', ' ', '2', '4', ' ', 'T', 'f', ' ', '7', '2', ' ', '7', '0', '0',
                      ' ', 'T', 'd', ' ', '(', 'H', 'e', 'l', 'l', 'o', ' ', 'e', 'n', 'g', 'i', 'n', 'e', ')', ' ',
                      'T', 'j', ' ', 'E', 'T', '\n'};
    const Bytes content = identityFilters ? plain : encryptBytes(s, fileKey, 4, 0, plain);
    const std::string title = utf8ToPdfTextString("Encrypted doc");
    const Bytes titleCipher = identityFilters ? Bytes(title.begin(), title.end())
                                              : encryptBytes(s, fileKey, 6, 0, Bytes(title.begin(), title.end()));

    std::string out = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
    std::vector<size_t> offsets(8, 0);
    auto put = [&](int num, const std::string &body) {
        offsets[size_t(num)] = out.size();
        out += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    };
    put(1, "<< /Type /Catalog /Pages 2 0 R >>");
    put(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    put(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>");
    offsets[4] = out.size();
    out += "4 0 obj\n<< /Length " + std::to_string(content.size()) + " >>\nstream\n";
    out.append(reinterpret_cast<const char *>(content.data()), content.size());
    out += "\nendstream\nendobj\n";
    put(5, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    put(6, "<< /Title " + hexString(titleCipher) + " >>");
    put(7, encrypt);

    const size_t xrefPos = out.size();
    out += "xref\n0 8\n0000000000 65535 f \n";
    char row[32];
    for (int i = 1; i <= 7; ++i) {
        std::snprintf(row, sizeof(row), "%010zu 00000 n \n", offsets[size_t(i)]);
        out += row;
    }
    out += "trailer << /Size 8 /Root 1 0 R /Info 6 0 R /Encrypt 7 0 R /ID [" + hexString(fileId) + " "
           + hexString(fileId) + "] >>\nstartxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";
    return out;
}

// 文件密钥（R2–R4）：由口令、/O、/P 与文件标识派生；R3 起再散列 50 轮
Bytes legacyFileKey(const SecScheme &s, const std::string &user, const Bytes &o, const Bytes &fileId)
{
    Bytes b = padded(user) + o;
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<uint8_t>(static_cast<uint32_t>(kSecPerms) >> (8 * i)));
    b = b + fileId;
    Bytes d = md5(b);
    if (s.revision >= 3)
        for (int i = 0; i < 50; ++i)
            d = md5(Bytes(d.begin(), d.begin() + s.keyLength));
    return Bytes(d.begin(), d.begin() + s.keyLength);
}

std::string pageText(DocumentCtx *ctx)
{
    PageRenderer r(ctx, ctx->pageSnapshotAt(0));
    std::string out;
    for (char32_t c : r.textFlow()->text()) {
        if (c < 0x80)
            out.push_back(static_cast<char>(c));
        else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

} // namespace

void testEncryption()
{
    const SecScheme schemes[] = {
        {1, 2, 5, false, false, "R2 RC4-40"},   {2, 3, 16, false, false, "R3 RC4-128"},
        {4, 4, 16, true, false, "R4 AES-128"},   {5, 6, 32, true, true, "R6 AES-256"},
    };
    const Bytes fileId = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF, 0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10};
    for (const SecScheme &s : schemes) {
        const std::string tag = std::string("encrypt ") + s.name;
        Bytes fileKey;
        if (s.aes256) {
            fileKey.resize(32);
            for (size_t i = 0; i < 32; ++i)
                fileKey[i] = static_cast<uint8_t>(0x11 * (i + 1));
        } else {
            // 先按用户口令算 /O，再得到文件密钥（与被测的解密方无关，这里就是规范里的生成步骤）
            Bytes d = md5(padded("ownerpw"));
            if (s.revision >= 3)
                for (int i = 0; i < 50; ++i)
                    d = md5(d);
            const Bytes okey(d.begin(), d.begin() + s.keyLength);
            const Bytes o = s.revision == 2 ? rc4(okey, padded("userpw")) : rc4Rounds(okey, padded("userpw"));
            fileKey = legacyFileKey(s, "userpw", o, fileId);
        }
        const std::string path = std::string("/tmp/dpeng_selftest_enc_r") + std::to_string(s.revision) + ".pdf";
        CHECK(writeTemp(path, buildEncryptedPdf(s, "userpw", "ownerpw", fileId, fileKey)), (tag + ": write").c_str());

        OpenStatus st = OpenStatus::Internal;
        auto ctx = DocumentCtx::loadFile(path, st);
        CHECK(!ctx && st == OpenStatus::NeedPassword, (tag + ": needs password").c_str());
        st = OpenStatus::Internal;
        ctx = DocumentCtx::loadFile(path, std::string("wrongpw"), st);
        CHECK(!ctx && st == OpenStatus::NeedPassword, (tag + ": wrong password rejected").c_str());
        st = OpenStatus::Internal;
        ctx = DocumentCtx::loadFile(path, std::string("userpw"), st);
        CHECK(ctx && st == OpenStatus::Ok && ctx->encrypted(), (tag + ": user password opens").c_str());
        if (!ctx)
            continue;
        CHECK(pageText(ctx.get()).find("Hello engine") != std::string::npos, (tag + ": content stream decrypted").c_str());
        const PdfDict *info = ctx->infoDict();
        const std::string *title = info ? dictStrBytes(info, "Title") : nullptr;
        CHECK(title && textStringToUtf8(*title) == "Encrypted doc", (tag + ": strings decrypted").c_str());
        st = OpenStatus::Internal;
        auto owner = DocumentCtx::loadFile(path, std::string("ownerpw"), st);
        CHECK(owner && st == OpenStatus::Ok, (tag + ": owner password opens").c_str());

        // 写回：保持加密，注释与原内容都在
        auto table = AnnotTable::load(ctx.get(), ctx->pageSnapshotAt(0));
        CHECK(table && table->addTextNote(ctx.get(), ctx->pageSnapshotAt(0), Area(100, 600, 120, 620), "note")
                        == 0, (tag + ": annotate").c_str());
        const std::string saved = path + ".saved";
        CHECK(saveDocument(ctx.get(), saved), (tag + ": save").c_str());
        st = OpenStatus::Internal;
        auto again = DocumentCtx::loadFile(saved, st);
        CHECK(!again && st == OpenStatus::NeedPassword, (tag + ": saved file still needs password").c_str());
        st = OpenStatus::Internal;
        again = DocumentCtx::loadFile(saved, std::string("userpw"), st);
        CHECK(again && st == OpenStatus::Ok && again->encrypted(), (tag + ": reopen with password").c_str());
        if (!again)
            continue;
        CHECK(pageText(again.get()).find("Hello engine") != std::string::npos, (tag + ": saved content intact").c_str());
        auto annots = AnnotTable::load(again.get(), again->pageSnapshotAt(0));
        CHECK(annots && annots->entries().size() == 1 && annots->entries()[0].contents == "note",
              (tag + ": saved annotation readable").c_str());
    }
}

// 只加密了附件（/EFF），内容流和字符串用 Identity：页面内容本来就是明文，不要求口令。
// pypdf 生成的 encrypted-attachment.pdf 的口令条目对不上任何口令，旧库和 poppler 照样直接打开，
// 带错误口令也放行；引擎此前报“需要口令”，阅读器会对它反复索要密码
void testEncryptedIdentityFilters()
{
    const SecScheme r6 = {5, 6, 32, true, true, "R6 identity"};
    const Bytes fileId = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF, 0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10};
    Bytes fileKey(32);
    for (size_t i = 0; i < 32; ++i)
        fileKey[i] = static_cast<uint8_t>(0x11 * (i + 1));
    const std::string path = "/tmp/dpeng_selftest_enc_identity.pdf";
    CHECK(writeTemp(path, buildEncryptedPdf(r6, "userpw", "ownerpw", fileId, fileKey, true)),
          "encrypt identity: write");

    OpenStatus st = OpenStatus::Internal;
    std::unique_ptr<DocumentCtx> ctx = DocumentCtx::loadFile(path, st);
    CHECK(ctx && st == OpenStatus::Ok && ctx->encrypted(),
          "encrypt identity: no password needed when streams and strings are not encrypted");
    if (ctx) {
        CHECK(pageText(ctx.get()).find("Hello engine") != std::string::npos, "encrypt identity: page content readable");
        const PdfDict *info = ctx->infoDict();
        const std::string *title = info ? dictStrBytes(info, "Title") : nullptr;
        CHECK(title && textStringToUtf8(*title) == "Encrypted doc", "encrypt identity: strings readable");
    }
    st = OpenStatus::Internal;
    ctx = DocumentCtx::loadFile(path, std::string("anything"), st);
    CHECK(ctx && st == OpenStatus::Ok, "encrypt identity: any password is accepted, as poppler and PDFium do");
}

void testEncryptedAndDamaged()
{
    // 损坏：非 PDF
    const std::string p1 = "/tmp/dpeng_selftest_bad.pdf";
    CHECK(writeTemp(p1, "this is not a pdf at all"), "write bad pdf");
    OpenStatus st = OpenStatus::Ok;
    auto ctx = DocumentCtx::loadFile(p1, st);
    CHECK(!ctx && st == OpenStatus::FormatError, "bad pdf rejected");

    // 加密：/Encrypt 存在 → NeedPassword
    std::string data = buildClassicPdf();
    size_t tp = data.rfind("trailer <<");
    std::string enc = "trailer << /Size 8 /Root 1 0 R /Encrypt 7 0 R ";
    data.replace(tp, 12, enc);
    const std::string p2 = "/tmp/dpeng_selftest_enc.pdf";
    CHECK(writeTemp(p2, data), "write encrypted pdf");
    st = OpenStatus::Ok;
    ctx = DocumentCtx::loadFile(p2, st);
    CHECK(!ctx && st == OpenStatus::NeedPassword, "encrypted requires password");
}

} // namespace

// 真实文件冒烟：dump 文档级信息（argv[1] 为 PDF 路径）
static int dumpDoc(const char *path)
{
    OpenStatus st = OpenStatus::Internal;
    std::string note;
    auto ctx = DocumentCtx::loadFile(path, std::string(), st, &note);
    if (!ctx) {
        std::printf("open failed: status=%d (%s)\n", static_cast<int>(st), note.c_str());
        return 1;
    }
    std::printf("path        : %s\n", path);
    std::printf("version     : %d.%d%s\n", ctx->metrics().majorVer, ctx->metrics().minorVer,
                ctx->metrics().linearized ? " (linearized)" : "");
    std::printf("pages       : %d\n", ctx->pageCount());
    std::printf("fileId      : %s\n", ctx->permanentFileId().c_str());
    const PdfDict *cat = ctx->catalog();
    std::printf("catalog keys:");
    if (cat) {
        for (auto &kv : cat->entries)
            std::printf(" %s", kv.first.c_str());
    }
    std::printf("\n");
    const PdfDict *info = ctx->infoDict();
    if (info) {
        for (auto &kv : info->entries) {
            const dpeng::ByteStr *s = dpeng::varAsStr(kv.second);
            std::printf("info %-10s: %s\n", kv.first.c_str(),
                        s ? s->bytes.c_str() : "(non-string)");
        }
    }
    for (int i = 0; i < ctx->pageCount() && i < 3; ++i) {
        const dpeng::PageSnapshot *snap = ctx->pageSnapshotAt(i);
        if (!snap)
            continue;
        const PdfArray *mb = varAsArray(snap->mediaBox);
        const PdfArray *cb = varAsArray(snap->cropBox);
        auto boxStr = [](const PdfArray *a) -> std::string {
            if (!a)
                return "inherit/default";
            std::string s = "[";
            for (auto &e : a->items)
                s += std::to_string(static_cast<int>(dpeng::varNumber(e, 0))) + " ";
            return s + "]";
        };
        std::printf("page %-3d    : MediaBox=%s CropBox=%s Rotate=%d\n", i,
                    boxStr(mb).c_str(), boxStr(cb).c_str(), snap->rotate);
    }
    return 0;
}

// 渲染单测：构造已知内容流的 PDF，断言非白像素数
static void testRenderBasic()
{
    struct Case {
        const char *name;
        std::string content;
        size_t minPixels; // 期望非白像素下限
    };
    std::vector<Case> cases = {
        {"rect-fill", "1 0 0 rg 100 100 200 300 re f\n", 1000},
        {"bezier-circle",
         "0 0 1 rg 300 300 m 300 500 100 500 100 300 c 100 100 300 100 300 300 c f\n", 500},
        {"clip-rect",
         "0 1 0 rg 50 50 200 200 re W n 100 100 300 300 re f\n", 800},
    };

    for (auto &cs : cases) {
        // 组装单页 PDF
        std::string out = "%PDF-1.4\n";
        std::vector<size_t> off(8, 0);
        auto addObj = [&](int num, const std::string &body) {
            off[num] = out.size();
            out += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
        };
        addObj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        addObj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R "
                  "/Resources << >> >>");
        std::string data = cs.content;
        addObj(4, "<< /Length " + std::to_string(data.size()) + " >>\nstream\n" + data
                      + "endstream");
        size_t xrefPos = out.size();
        out += "xref\n0 5\n0000000000 65535 f \n";
        char row[32];
        for (int i = 1; i <= 4; ++i) {
            std::snprintf(row, sizeof(row), "%010zu 00000 n \n", off[i]);
            out += row;
        }
        out += "trailer << /Size 5 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefPos)
               + "\n%%EOF\n";

        const std::string path = "/tmp/dpeng_selftest_render.pdf";
        writeTemp(path, out);

        OpenStatus st = OpenStatus::Internal;
        auto ctx = DocumentCtx::loadFile(path, st);
        if (!ctx || st != OpenStatus::Ok || ctx->pageCount() != 1) {
            CHECK(false, cs.name);
            continue;
        }
        PageRenderer renderer(ctx.get(), ctx->pageSnapshotAt(0));
        if (const PdfDict *pd = ctx->pageDictAt(0)) {
            if (const PdfVar *cv = dictGet(pd, "Contents")) {
                PdfVar resolved = ctx->resolve(*cv);
                std::printf("  contents raw idx=%d resolved idx=%d\n",
                            static_cast<int>(cv->index()), static_cast<int>(resolved.index()));
                if (auto *sp = std::get_if<std::shared_ptr<StreamPayload>>(&resolved)) {
                    auto data = (*sp)->decoded;
                    std::printf("  stream raw=[%zu,%zu) decoded=%zu\n", (*sp)->rawBegin,
                                (*sp)->rawEnd, data ? data->size() : 0);
                }
            } else {
                std::printf("  no Contents key!\n");
            }
        }
        DrawList *dl = renderer.drawList();
        std::printf("  case '%s': %zu draw cmds\n", cs.name, dl ? dl->items.size() : 0);
        if (dl && !dl->items.empty()) {
            // 打印第一条 fill 的路径首尾点
            for (auto &c : dl->items) {
                if (auto fc = dynamic_cast<FillCmd *>(c.get())) {
                    if (!fc->path.empty() && !fc->path[0].empty()) {
                        std::printf("    first fill: pts=%zu p0=(%.1f,%.1f) pN=(%.1f,%.1f) "
                                    "ctm=[%.2f %.2f %.2f %.2f %.2f %.2f]\n",
                                    fc->path[0].size(), fc->path[0].front().x,
                                    fc->path[0].front().y, fc->path[0].back().x,
                                    fc->path[0].back().y, fc->ctm.a, fc->ctm.b, fc->ctm.c,
                                    fc->ctm.d, fc->ctm.e, fc->ctm.f);
                        break;
                    }
                }
            }
        }
        int w = 300, h = 388;
        PixelBuffer buf;
        buf.allocate(w, h);
        renderer.render(buf, w, h, 0, 0);
        size_t nonWhite = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if ((buf.pixel(x, y) & 0x00FFFFFF) != 0x00FFFFFF)
                    ++nonWhite;
        CHECK(nonWhite >= cs.minPixels,
              (std::string(cs.name) + " pixels").c_str());
        if (nonWhite < cs.minPixels)
            std::printf("  case '%s': only %zu non-white (expect >= %zu)\n", cs.name, nonWhite,
                        cs.minPixels);
    }
}

// 图像渲染：构造含 DCT JPEG XObject 的单页 PDF，断言图像像素绘出
static void testImageRender()
{
    // 生成一个 32x32 红→蓝渐变 JPEG（libjpeg 压缩）
    std::vector<uint8_t> jpeg;
    {
        jpeg_compress_struct cinfo;
        jpeg_error_mgr jerr;
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&cinfo);
        unsigned char *outBuf = nullptr;
        unsigned long outSize = 0;
        jpeg_mem_dest(&cinfo, &outBuf, &outSize);
        cinfo.image_width = 32;
        cinfo.image_height = 32;
        cinfo.input_components = 3;
        cinfo.in_color_space = JCS_RGB;
        jpeg_set_defaults(&cinfo);
        jpeg_set_quality(&cinfo, 90, TRUE);
        jpeg_start_compress(&cinfo, TRUE);
        std::vector<uint8_t> row(32 * 3, 0);
        for (int x = 0; x < 32; ++x) {
            row[x * 3] = 200;
            row[x * 3 + 2] = static_cast<uint8_t>(x * 6);
        }
        while (cinfo.next_scanline < cinfo.image_height) {
            JSAMPROW rp = row.data();
            jpeg_write_scanlines(&cinfo, &rp, 1);
        }
        jpeg_finish_compress(&cinfo);
        jpeg.assign(outBuf, outBuf + outSize);
        free(outBuf);
        jpeg_destroy_compress(&cinfo);
    }
    CHECK(jpeg.size() > 100, "image: jpeg generated");

    // 组装 PDF：页 Contents = q 400 0 0 400 100 200 cm /Im0 Do Q
    std::string out = "%PDF-1.5\n%\xE2\xE3\xCF\xD3\n";
    std::vector<size_t> off(8, 0);
    auto addObj = [&](int num, const std::string &body) {
        off[num] = out.size();
        out += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    };
    addObj(1, "<< /Type /Catalog /Pages 2 0 R >>");
    addObj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents 4 0 R "
              "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    std::string content = "q 400 0 0 400 100 200 cm /Im0 Do Q\n";
    addObj(4, "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content
                  + "endstream");
    off[5] = out.size();
    out += "5 0 obj\n<< /Type /XObject /Subtype /Image /Width 32 /Height 32 "
           "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length "
           + std::to_string(jpeg.size()) + " >>\nstream\n";
    out.append(reinterpret_cast<const char *>(jpeg.data()), jpeg.size());
    out += "\nendstream\nendobj\n";
    size_t xrefPos = out.size();
    out += "xref\n0 6\n0000000000 65535 f \n";
    char row[32];
    for (int i = 1; i <= 5; ++i) {
        std::snprintf(row, sizeof(row), "%010zu 00000 n \n", off[i]);
        out += row;
    }
    out += "trailer << /Size 6 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefPos)
           + "\n%%EOF\n";

    const std::string path = "/tmp/dpeng_selftest_image.pdf";
    CHECK(writeTemp(path, out), "image: write pdf");

    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    CHECK(st == OpenStatus::Ok && ctx && ctx->pageCount() == 1, "image: open");
    if (!ctx)
        return;
    PageRenderer renderer(ctx.get(), ctx->pageSnapshotAt(0));
    DrawList *dl = renderer.drawList();
    size_t imgCount = 0;
    if (dl) {
        for (auto &c : dl->items)
            if (dynamic_cast<ImageCmd *>(c.get()))
                ++imgCount;
    }
    std::printf("  image case: drawlist img cmds = %zu (total %zu)\n", imgCount,
                dl ? dl->items.size() : 0);
    CHECK(imgCount >= 1, "image: ImageCmd produced");

    int w = 300, h = 424;
    PixelBuffer buf;
    buf.allocate(w, h);
    renderer.render(buf, w, h, 0, 0);
    size_t nonWhite = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if ((buf.pixel(x, y) & 0x00FFFFFF) != 0x00FFFFFF)
                ++nonWhite;
    std::printf("  image case: nonwhite=%zu\n", nonWhite);
    CHECK(nonWhite > 3000, "image: pixels rendered");
}

// 注释往返：创建→保存→重开→读取一致→删除→保存→重开为空
static void testAnnotRoundTrip()
{
    const std::string src = "/tmp/dpeng_selftest_classic.pdf";
    writeTemp(src, buildClassicPdf());

    {
        OpenStatus st = OpenStatus::Internal;
        auto ctx = DocumentCtx::loadFile(src, st);
        CHECK(st == OpenStatus::Ok && ctx, "annot: open");
        if (!ctx)
            return;
        const PageSnapshot *snap = ctx->pageSnapshotAt(0);
        CHECK(snap != nullptr, "annot: snapshot");

        auto t1 = AnnotTable::load(ctx.get(), snap);
        CHECK(t1 && t1->entries().empty(), "annot: initially empty");

        dpeng::Area line(100, 720, 300, 700);
        line.unset = false;
        int idx = t1->addHighlight(ctx.get(), snap, {line}, "highlight text", 1.0f, 0.5f, 0.f,
                                   0.4f);
        CHECK(idx == 0, "annot: highlight added");

        dpeng::Area note(150, 650, 170, 630);
        note.unset = false;
        int idx2 = t1->addTextNote(ctx.get(), snap, note, "note text");
        CHECK(idx2 == 1, "annot: note added");

        CHECK(saveDocument(ctx.get(), "/tmp/dpeng_annot_saved.pdf"), "annot: save");
    }

    {
        OpenStatus st = OpenStatus::Internal;
        auto ctx = DocumentCtx::loadFile("/tmp/dpeng_annot_saved.pdf", st);
        CHECK(st == OpenStatus::Ok && ctx, "annot: reopen");
        if (!ctx)
            return;
        CHECK(ctx->pageCount() == 1, "annot: page count kept");
        auto t = AnnotTable::load(ctx.get(), ctx->pageSnapshotAt(0));
        CHECK(t && t->entries().size() == 2, "annot: two entries");
        if (t && t->entries().size() == 2) {
            CHECK(t->entries()[0].subtype == "Highlight", "annot: subtype highlight");
            CHECK(t->entries()[0].mapped == 2, "annot: mapped highlight");
            CHECK(t->entries()[0].quads.size() == 4, "annot: quadpoints");
            CHECK(t->entries()[1].subtype == "Text", "annot: subtype text");
            CHECK(t->entries()[1].mapped == 1, "annot: mapped text");
        }
        // 渲染仍工作（注释外观叠加不崩）
        PageRenderer renderer(ctx.get(), ctx->pageSnapshotAt(0));
        PixelBuffer buf;
        buf.allocate(200, 258);
        renderer.render(buf, 200, 258, 0, 0);

        CHECK(t && t->removeAt(ctx.get(), ctx->pageSnapshotAt(0), 0), "annot: remove");
        CHECK(saveDocument(ctx.get(), "/tmp/dpeng_annot_removed.pdf"), "annot: save removed");
    }

    {
        OpenStatus st = OpenStatus::Internal;
        auto ctx = DocumentCtx::loadFile("/tmp/dpeng_annot_removed.pdf", st);
        CHECK(st == OpenStatus::Ok && ctx, "annot: reopen removed");
        if (!ctx)
            return;
        auto t = AnnotTable::load(ctx.get(), ctx->pageSnapshotAt(0));
        CHECK(t && t->entries().size() == 1, "annot: one entry after remove");
        CHECK(t && t->entries()[0].subtype == "Text", "annot: highlight gone");
        CHECK(ctx->permanentFileId() == "0123456789abcdef0123456789abcdef", "annot: file id kept");
    }
}

// 对象值精简转储（诊断用）：流只显示字典键与关键项
static void dumpVar(const PdfVar &v, DocumentCtx *ctx, int depth)
{
    if (depth > 6) {
        std::printf("...");
        return;
    }
    if (varIsNull(v)) {
        std::printf("null");
    } else if (auto b = std::get_if<bool>(&v)) {
        std::printf("%s", *b ? "true" : "false");
    } else if (auto i = std::get_if<int64_t>(&v)) {
        std::printf("%lld", static_cast<long long>(*i));
    } else if (auto d = std::get_if<double>(&v)) {
        std::printf("%.4g", *d);
    } else if (auto n = varAsName(v)) {
        std::printf("/%s", n->text.c_str());
    } else if (auto st = varAsStr(v)) {
        std::printf("(%s)", st->bytes.substr(0, 40).c_str());
    } else if (auto r = varAsRef(v)) {
        std::printf("%u %u R", r->id, r->gen);
    } else if (auto a = varAsArray(v)) {
        std::printf("[");
        for (auto &e : a->items) {
            dumpVar(e, ctx, depth + 1);
            std::printf(" ");
        }
        std::printf("]");
    } else if (auto d = varAsDict(v)) {
        std::printf("<<");
        for (auto &kv : d->entries) {
            std::printf("/%s=", kv.first.c_str());
            dumpVar(kv.second, ctx, depth + 1);
            std::printf(" ");
        }
        std::printf(">>");
    } else if (auto sp = varAsStream(v)) {
        std::printf("STREAM(%dx%d ", static_cast<int>(dictInteger(&sp->dict, "Width", 0)),
                    static_cast<int>(dictInteger(&sp->dict, "Height", 0)));
        for (auto &kv : sp->dict.entries) {
            if (kv.first == "Width" || kv.first == "Height")
                continue;
            std::printf("/%s=", kv.first.c_str());
            dumpVar(kv.second, ctx, depth + 1);
        }
        std::printf(")");
    }
}

// 绘制列表转储（递归展开透明度组与软蒙版组；缩进表示嵌套深度）
static void dumpDrawList(const DrawList &dl, int maxShown, int depth, int &shown)
{
    for (auto &c : dl.items) {
        if (shown >= maxShown)
            return;
        std::printf("%*s", depth * 2, "");
        ++shown;
        if (auto f = dynamic_cast<const FillCmd *>(c.get())) {
            std::printf("FILL  rgb=(%d,%d,%d) a=%.2f blend=%d contours=%zu pts=%zu\n", f->color.r,
                        f->color.g, f->color.b, f->alpha, static_cast<int>(f->blend), f->path.size(),
                        f->path.empty() ? 0 : f->path[0].size());
        } else if (auto s = dynamic_cast<const StrokeCmd *>(c.get())) {
            std::printf("STROKE rgb=(%d,%d,%d) a=%.2f blend=%d w=%.2f\n", s->color.r, s->color.g,
                        s->color.b, s->alpha, static_cast<int>(s->blend), s->width);
        } else if (auto i = dynamic_cast<const ImageCmd *>(c.get())) {
            std::printf("IMAGE %dx%d/%d stencil=%d comps=%d a=%.3f blend=%d smask=%d\n",
                        i->pixels->width, i->pixels->height, i->pixels->comps, i->stencil ? 1 : 0,
                        i->space->components(), i->alpha, static_cast<int>(i->blend),
                        i->smask ? 1 : 0);
        } else if (auto t = dynamic_cast<const TextCmd *>(c.get())) {
            std::printf("TEXT  rgb=(%d,%d,%d) a=%.2f blend=%d glyphs=%zu size=%.1f\n", t->color.r,
                        t->color.g, t->color.b, t->alpha, static_cast<int>(t->blend),
                        t->glyphs.size(), t->glyphs.empty() ? 0.f : t->glyphs[0].fontSizePt);
        } else if (auto sh = dynamic_cast<const ShadeCmd *>(c.get())) {
            float in[1] = {0.f}, out0[4] = {0, 0, 0, 0}, out1[4] = {0, 0, 0, 0};
            if (sh->func) {
                sh->func->evaluate(in, out0);
                in[0] = 1.f;
                sh->func->evaluate(in, out1);
            }
            Rgb8 r0 = sh->space->toRgb(out0), r1 = sh->space->toRgb(out1);
            // 变换到页面用户空间后的两端点（渐变的实际方向与长度）
            Vec2 q0 = sh->ctm.apply(sh->p0), q1 = sh->ctm.apply(sh->p1);
            std::printf("SHADE kind=%d a=%.2f blend=%d ext=%d%d (%d,%d,%d)->(%d,%d,%d) "
                        "axis=(%.1f,%.1f)->(%.1f,%.1f) r=%.2f/%.2f\n",
                        static_cast<int>(sh->kind), sh->alpha, static_cast<int>(sh->blend),
                        sh->extend0 ? 1 : 0, sh->extend1 ? 1 : 0, r0.r, r0.g, r0.b, r1.r, r1.g,
                        r1.b, q0.x, q0.y, q1.x, q1.y,
                        sh->r0 * std::sqrt(std::fabs(sh->ctm.determinant())),
                        sh->r1 * std::sqrt(std::fabs(sh->ctm.determinant())));
        } else if (auto g = dynamic_cast<const GroupCmd *>(c.get())) {
            std::printf("GROUP a=%.3f blend=%d cmds=%zu {\n", g->alpha, static_cast<int>(g->blend),
                        g->group ? g->group->items.size() : 0);
            if (g->group && depth < 4)
                dumpDrawList(*g->group, maxShown, depth + 1, shown);
            std::printf("%*s}\n", depth * 2, "");
        } else if (auto sm = dynamic_cast<const SoftMaskPushCmd *>(c.get())) {
            std::printf("SOFTMASK %s cmds=%zu {\n", sm->luminosity ? "lum" : "alpha",
                        sm->group ? sm->group->items.size() : 0);
            if (sm->group && depth < 4)
                dumpDrawList(*sm->group, maxShown, depth + 1, shown);
            std::printf("%*s}\n", depth * 2, "");
        } else if (dynamic_cast<const SoftMaskPopCmd *>(c.get())) {
            std::printf("SOFTMASK-END\n");
        } else if (dynamic_cast<const ClipPushCmd *>(c.get())) {
            std::printf("CLIP\n");
        } else if (dynamic_cast<const ClipPopCmd *>(c.get())) {
            std::printf("UNCLIP\n");
        }
    }
}

// 资源与绘制命令转储：engine-selftest <pdf> res [page] [maxCmds]
static int dumpResources(const char *path, int page, int maxCmds)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx)
        return 1;
    const PageSnapshot *snap = ctx->pageSnapshotAt(page);
    if (!snap)
        return 1;
    PdfVar res = ctx->resolve(snap->resources);
    if (auto rd = varAsDict(res)) {
        for (const char *kind : {"ColorSpace", "Shading", "ExtGState", "Pattern"}) {
            const PdfVar *bv = dictGet(rd, kind);
            PdfVar kv = bv ? ctx->resolve(*bv) : PdfVar();
            if (auto bucket = varAsDict(kv)) {
                std::printf("--- %s\n", kind);
                for (auto &e : bucket->entries) {
                    PdfVar v = ctx->resolve(e.second);
                    std::printf("  /%s = ", e.first.c_str());
                    dumpVar(v, ctx.get(), 0);
                    std::printf("\n");
                }
            }
        }
    }
    PageRenderer renderer(ctx.get(), snap);
    DrawList *dl = renderer.drawList();
    if (!dl)
        return 0;
    std::printf("--- draw commands (total %zu, showing <= %d)\n", dl->items.size(), maxCmds);
    int shown = 0;
    dumpDrawList(*dl, maxCmds, 0, shown);
    return 0;
}

// 文档目录：engine-selftest <pdf> catalog
static int dumpCatalog(const char *path)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx)
        return 1;
    const PdfDict *tr = ctx->xref().trailer();
    const PdfVar *root = tr ? dictGet(tr, "Root") : nullptr;
    if (!root)
        return 1;
    PdfVar cat = ctx->resolve(*root);
    if (auto cd = varAsDict(cat)) {
        for (auto &kv : cd->entries) {
            std::printf("/%s = ", kv.first.c_str());
            dumpVar(kv.second, ctx.get(), 0);
            std::printf("\n");
        }
    }
    return 0;
}

// 内容流原文：engine-selftest <pdf> stream <page|objN> [maxBytes]
// 参数为 "obj123" 时转储该流对象，否则按页码转储页面内容流
static int dumpStream(const char *path, const char *what, int maxBytes)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx)
        return 1;
    std::vector<PdfVar> streams;
    if (std::strncmp(what, "obj", 3) == 0) {
        streams.push_back(ctx->object(static_cast<uint32_t>(std::atoi(what + 3))));
    } else {
        const PageSnapshot *snap = ctx->pageSnapshotAt(std::atoi(what));
        if (!snap || !snap->dict)
            return 1;
        PdfVar c = ctx->resolve(*dictGet(snap->dict.get(), "Contents"));
        if (auto arr = varAsArray(c)) {
            for (auto &e : arr->items)
                streams.push_back(ctx->resolve(e));
        } else {
            streams.push_back(c);
        }
    }
    int printed = 0;
    for (auto &v : streams) {
        StreamPayload *sp = varAsStream(v);
        if (!sp)
            continue;
        std::vector<uint8_t> data;
        if (!decodeStreamBytes(ctx.get(), *sp, data))
            std::printf("[stream decode failed]\n");
        int n = std::min<int>(static_cast<int>(data.size()), maxBytes - printed);
        if (n <= 0)
            break;
        std::fwrite(data.data(), 1, static_cast<size_t>(n), stdout);
        printed += n;
    }
    std::printf("\n[printed %d bytes]\n", printed);
    return 0;
}

// XObject 字典（图像与 Form）：engine-selftest <pdf> xobj [page]
static int dumpImageXObjects(const char *path, int page)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx)
        return 1;
    const PageSnapshot *snap = ctx->pageSnapshotAt(page);
    if (!snap)
        return 1;
    PdfVar res = ctx->resolve(snap->resources);
    const PdfDict *rd = varAsDict(res);
    if (!rd)
        return 1;
    const PdfVar *xv = dictGet(rd, "XObject");
    PdfVar bucket = xv ? ctx->resolve(*xv) : PdfVar();
    const PdfDict *bd = varAsDict(bucket);
    if (!bd) {
        std::printf("no XObject resource\n");
        return 1;
    }
    for (auto &e : bd->entries) {
        PdfVar v = ctx->resolve(e.second);
        StreamPayload *sp = varAsStream(v);
        const std::string *sub = sp ? dictNameText(&sp->dict, "Subtype") : nullptr;
        if (!sub)
            continue;
        std::printf("/%s = ", e.first.c_str());
        dumpVar(v, ctx.get(), 0);
        std::printf("\n");
    }
    return 0;
}

// 对象转储：engine-selftest <pdf> obj <num> [<num> ...]
static int dumpObjects(const char *path, char **nums, int count)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx)
        return 1;
    for (int i = 0; i < count; ++i) {
        uint32_t num = static_cast<uint32_t>(std::atoi(nums[i]));
        std::printf("%u 0 obj = ", num);
        dumpVar(ctx->object(num), ctx.get(), 0);
        std::printf("\n");
    }
    return 0;
}

// 字体转储：engine-selftest <pdf> fonts [page]
static int dumpFonts(const char *path, int page)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx) {
        std::printf("open failed\n");
        return 1;
    }
    const PageSnapshot *snap = ctx->pageSnapshotAt(page);
    if (!snap)
        return 1;
    PdfVar res = ctx->resolve(snap->resources);
    const PdfDict *rd = varAsDict(res);
    if (!rd) {
        std::printf("no resources\n");
        return 1;
    }
    PdfVar fv = ctx->resolve(*dictGet(rd, "Font"));
    const PdfDict *fd = varAsDict(fv);
    if (!fd) {
        std::printf("no font resource\n");
        return 1;
    }
    for (auto &kv : fd->entries) {
        PdfVar v = ctx->resolve(kv.second);
        const PdfDict *d = varAsDict(v);
        if (!d)
            continue;
        const std::string *sub = dictNameText(d, "Subtype");
        const std::string *base = dictNameText(d, "BaseFont");
        const std::string *enc = dictNameText(d, "Encoding");
        std::printf("%-8s %-8s base=%s enc=%s", kv.first.c_str(), sub ? sub->c_str() : "?",
                    base ? base->c_str() : "?", enc ? enc->c_str() : "-");
        const PdfDict *desc = nullptr; // 后代字体或简单字体本体
        PdfVar descHolder;
        std::string cidToGid = "-";
        const PdfDict *fontDesc = nullptr;
        PdfVar fdHolder;
        if (sub && *sub == "Type0") {
            PdfVar kids = ctx->resolve(*dictGet(d, "DescendantFonts"));
            if (auto a = varAsArray(kids)) {
                if (!a->items.empty()) {
                    descHolder = ctx->resolve(a->items[0]);
                    desc = varAsDict(descHolder);
                }
            }
            if (desc) {
                if (const PdfVar *cg = dictGet(desc, "CIDToGIDMap")) {
                    if (auto n = varAsName(*cg))
                        cidToGid = n->text;
                    else if (varAsStream(ctx->resolve(*cg)))
                        cidToGid = "stream";
                }
                if (const PdfVar *ds = dictGet(desc, "FontDescriptor")) {
                    fdHolder = ctx->resolve(*ds);
                    fontDesc = varAsDict(fdHolder);
                }
            }
        } else {
            if (const PdfVar *ds = dictGet(d, "FontDescriptor")) {
                fdHolder = ctx->resolve(*ds);
                fontDesc = varAsDict(fdHolder);
            }
        }
        std::printf(" CIDToGIDMap=%s", cidToGid.c_str());
        if (fontDesc) {
            const char *keys[] = {"FontFile3", "FontFile2", "FontFile"};
            for (const char *k : keys) {
                if (const PdfVar *ff = dictGet(fontDesc, k)) {
                    PdfVar fv2 = ctx->resolve(*ff);
                    StreamPayload *sp = varAsStream(fv2);
                    const std::string *fst = sp ? dictNameText(&sp->dict, "Subtype") : nullptr;
                    std::printf(" %s(%s)", k, fst ? fst->c_str() : "raw");
                }
            }
        }
        if (desc) {
            std::printf(" DW=%lld", static_cast<long long>(dictInteger(desc, "DW", 1000)));
            std::printf(" W=%s", dictGet(desc, "W") ? "yes" : "no");
        } else {
            std::printf(" FirstChar=%lld Widths=%s",
                        static_cast<long long>(dictInteger(d, "FirstChar", 0)),
                        dictGet(d, "Widths") ? "yes" : "no");
        }
        std::printf(" ToUnicode=%s", dictGet(d, "ToUnicode") ? "yes" : "no");
        std::printf("\n");
    }
    return 0;
}

// 文字框可视化：engine-selftest <pdf> boxes <out.png> <page> <widthPx> [keyword]
// 渲染页面，并把字符链中每个字符的框（红）与搜索命中框（蓝）画上去，
// 用于检查文字选择/高亮所依赖的坐标是否对齐字形。
// 框经 PageRenderer::userToView 换算（含 CropBox 平移与 /Rotate），旋转页同样适用。
static int dumpBoxes(const char *path, const char *outPath, int page, int widthPx,
                     const char *keyword)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx)
        return 1;
    const PageSnapshot *snap = ctx->pageSnapshotAt(page);
    if (!snap)
        return 1;
    PageRenderer renderer(ctx.get(), snap);
    int w = widthPx > 0 ? widthPx : 1200;
    int h = static_cast<int>(w * renderer.viewHeightPt() / renderer.viewWidthPt());
    PixelBuffer buf;
    buf.allocate(w, h);
    renderer.render(buf, w, h, 0, 0);

    const float kx = static_cast<float>(w) / static_cast<float>(renderer.viewWidthPt());
    const float ky = static_cast<float>(h) / static_cast<float>(renderer.viewHeightPt());
    auto plot = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
        if (x < 0 || y < 0 || x >= w || y >= h)
            return;
        uint8_t *p = buf.data() + static_cast<size_t>(y) * buf.stride() + x * 4;
        p[0] = b;
        p[1] = g;
        p[2] = r;
        p[3] = 255;
    };
    // 用户空间点 → 视图像素（零尺寸矩形的映射即点）
    auto mapPt = [&](float x, float y) {
        Area a = renderer.userToView(Area(x, y, x, y), kx, ky);
        return Vec2(a.l, a.t);
    };
    auto line = [&](Vec2 p, Vec2 q, uint8_t r, uint8_t g, uint8_t b) {
        int x0 = std::lround(p.x), y0 = std::lround(p.y);
        int x1 = std::lround(q.x), y1 = std::lround(q.y);
        int dx = std::abs(x1 - x0), dy = -std::abs(y1 - y0);
        int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx + dy;
        for (;;) {
            plot(x0, y0, r, g, b);
            if (x0 == x1 && y0 == y1)
                break;
            int e2 = 2 * err;
            if (e2 >= dy) {
                err += dy;
                x0 += sx;
            }
            if (e2 <= dx) {
                err += dx;
                y0 += sy;
            }
        }
    };
    // 用户空间矩形（y 向上）→ 视图中的四边形框；旋转页上随页面一同旋转
    auto frame = [&](const Area &a, uint8_t r, uint8_t g, uint8_t b) {
        Vec2 c[4] = {mapPt(a.l, a.b), mapPt(a.r, a.b), mapPt(a.r, a.t), mapPt(a.l, a.t)};
        for (int k = 0; k < 4; ++k)
            line(c[k], c[(k + 1) % 4], r, g, b);
    };

    const TextFlow *flow = renderer.textFlow();
    size_t chars = flow->chars().size();
    for (const auto &ci : flow->chars()) {
        if (!ci.generated())
            frame(ci.box, 220, 0, 0); // 字符紧框：红
    }
    size_t hits = 0;
    if (keyword && *keyword) {
        std::u32string needle;
        for (const unsigned char *q = reinterpret_cast<const unsigned char *>(keyword); *q;) {
            unsigned c = *q++;
            int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : 0;
            unsigned cp = extra ? (c & (0x3F >> extra)) : c;
            for (int k = 0; k < extra; ++k, ++q)
                cp = (cp << 6) | (*q & 0x3F);
            needle.push_back(static_cast<char32_t>(cp));
        }
        for (const auto &hit : flow->search(needle, false, false)) {
            ++hits;
            for (const Area &a : flow->charRects(hit.start, hit.count, false))
                frame(a, 0, 60, 255); // 搜索命中：蓝
        }
    }
    std::printf("page %d: %dx%d chars=%zu%s hits=%zu\n", page, w, h, chars,
                keyword && *keyword ? "" : " (未指定关键词)", hits);

    FILE *fp = std::fopen(outPath, "wb");
    if (!fp)
        return 1;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) {
        std::fclose(fp);
        return 1;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), 8,
                 PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<uint8_t> row(static_cast<size_t>(w) * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t *src = buf.data() + static_cast<size_t>(y) * buf.stride();
        for (int x = 0; x < w; ++x) {
            row[x * 4] = src[x * 4 + 2];
            row[x * 4 + 1] = src[x * 4 + 1];
            row[x * 4 + 2] = src[x * 4];
            row[x * 4 + 3] = src[x * 4 + 3];
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    std::fclose(fp);
    return 0;
}

// 文本模式：engine-selftest <pdf> text [page]
static int dumpText(const char *path, int page)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx)
        return 1;
    const PageSnapshot *snap = ctx->pageSnapshotAt(page);
    if (!snap)
        return 1;
    PageRenderer renderer(ctx.get(), snap);
    TextFlow *flow = renderer.textFlow();
    if (!flow) {
        std::printf("no textflow\n");
        return 1;
    }
    std::printf("chars=%zu\n", flow->chars().size());
    std::u32string acc;
    for (const auto &ci : flow->chars()) {
        acc.push_back(ci.unicode);
        if (acc.size() >= 400)
            break;
    }
    // UTF-8 输出
    std::string utf8;
    for (char32_t c : acc) {
        if (c < 0x80)
            utf8.push_back(static_cast<char>(c));
        else if (c < 0x800) {
            utf8.push_back(static_cast<char>(0xC0 | (c >> 6)));
            utf8.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            utf8.push_back(static_cast<char>(0xE0 | (c >> 12)));
            utf8.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            utf8.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            utf8.push_back(static_cast<char>(0xF0 | (c >> 18)));
            utf8.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            utf8.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            utf8.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    std::printf("%s\n", utf8.c_str());
    return 0;
}

// 渲染模式：engine-selftest <pdf> render <out.png> [page] [widthPx] [heightPx]
// heightPx 省略时按页面宽高比取整；给出时按指定尺寸出图（与参照渲染逐像素同栅格时用）
static int renderDoc(const char *path, const char *outPath, int page, int widthPx, int heightPx = 0)
{
    OpenStatus st = OpenStatus::Internal;
    auto ctx = DocumentCtx::loadFile(path, st);
    if (!ctx || st != OpenStatus::Ok) {
        std::printf("open failed\n");
        return 1;
    }
    const PageSnapshot *snap = ctx->pageSnapshotAt(page);
    if (!snap) {
        std::printf("no page %d\n", page);
        return 1;
    }
    PageRenderer renderer(ctx.get(), snap);
    int w = widthPx > 0 ? widthPx : 800;
    int h = heightPx > 0 ? heightPx : static_cast<int>(w * renderer.viewHeightPt() / renderer.viewWidthPt());

    // 诊断：DrawList 命令统计
    if (DrawList *dl = renderer.drawList()) {
        size_t nFill = 0, nText = 0, nImg = 0, nShade = 0, nGlyph = 0, nStroke = 0;
        for (auto &c : dl->items) {
            if (dynamic_cast<FillCmd *>(c.get()))
                ++nFill;
            else if (dynamic_cast<TextCmd *>(c.get())) {
                ++nText;
                nGlyph += dynamic_cast<TextCmd *>(c.get())->glyphs.size();
            } else if (dynamic_cast<ImageCmd *>(c.get()))
                ++nImg;
            else if (dynamic_cast<ShadeCmd *>(c.get()))
                ++nShade;
            else if (dynamic_cast<StrokeCmd *>(c.get()))
                ++nStroke;
        }
        std::printf("drawlist: %zu cmds (fill=%zu stroke=%zu text=%zu/%zu glyphs img=%zu shade=%zu)\n",
                    dl->items.size(), nFill, nStroke, nText, nGlyph, nImg, nShade);
    }

    PixelBuffer buf;
    buf.allocate(w, h);
    renderer.render(buf, w, h, 0, 0);

    // 诊断：非白像素统计
    {
        size_t nonWhite = 0;
        int minX = w, maxX = 0, minY = h, maxY = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint32_t px = buf.pixel(x, y);
                if ((px & 0x00FFFFFF) != 0x00FFFFFF) {
                    ++nonWhite;
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }
        std::printf("nonwhite=%zu bbox=[%d,%d]-[%d,%d] of %dx%d\n", nonWhite, minX, minY, maxX,
                    maxY, w, h);
    }

    // BGRA → RGBA PNG
    FILE *fp = std::fopen(outPath, "wb");
    if (!fp)
        return 1;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) {
        std::fclose(fp);
        return 1;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), 8,
                 PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<uint8_t> row(static_cast<size_t>(w) * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t *src = buf.data() + static_cast<size_t>(y) * buf.stride();
        for (int x = 0; x < w; ++x) {
            row[x * 4] = src[x * 4 + 2];
            row[x * 4 + 1] = src[x * 4 + 1];
            row[x * 4 + 2] = src[x * 4];
            row[x * 4 + 3] = src[x * 4 + 3];
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    std::fclose(fp);
    std::printf("rendered %dx%d -> %s\n", w, h, outPath);
    return 0;
}

int main(int argc, char **argv)
{
    std::signal(SIGSEGV, crashHandler);
    std::signal(SIGABRT, crashHandler);
    // --only <子串>：只跑名字含该子串的回归测试项
    const char *only = nullptr;
    std::vector<char *> args;
    args.push_back(argv[0]); // 保留程序名，其余参数整体前移不能丢了它
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
            only = argv[++i];
        } else {
            args.push_back(argv[i]);
        }
    }
    if (only) {
        runRenderRegressionTests(only);
        std::printf("dpeng selftest: %d passed, %d failed\n", g_pass, g_fail);
        return g_fail == 0 ? 0 : 1;
    }
    argc = static_cast<int>(args.size());
    argv = args.data();
    if (argc > 3 && std::strcmp(argv[2], "render") == 0)
        return renderDoc(argv[1], argv[3], argc > 4 ? std::atoi(argv[4]) : 0,
                         argc > 5 ? std::atoi(argv[5]) : 800,
                         argc > 6 ? std::atoi(argv[6]) : 0);
    if (argc > 5 && std::strcmp(argv[2], "boxes") == 0)
        return dumpBoxes(argv[1], argv[3], std::atoi(argv[4]), std::atoi(argv[5]),
                         argc > 6 ? argv[6] : "");
    if (argc > 2 && std::strcmp(argv[2], "text") == 0)
        return dumpText(argv[1], argc > 3 ? std::atoi(argv[3]) : 0);
    if (argc > 2 && std::strcmp(argv[2], "fonts") == 0)
        return dumpFonts(argv[1], argc > 3 ? std::atoi(argv[3]) : 0);
    if (argc > 2 && std::strcmp(argv[2], "catalog") == 0)
        return dumpCatalog(argv[1]);
    if (argc > 3 && std::strcmp(argv[2], "stream") == 0)
        return dumpStream(argv[1], argv[3], argc > 4 ? std::atoi(argv[4]) : 4000);
    if (argc > 2 && std::strcmp(argv[2], "xobj") == 0)
        return dumpImageXObjects(argv[1], argc > 3 ? std::atoi(argv[3]) : 0);
    if (argc > 3 && std::strcmp(argv[2], "obj") == 0)
        return dumpObjects(argv[1], argv + 3, argc - 3);
    if (argc > 2 && std::strcmp(argv[2], "res") == 0)
        return dumpResources(argv[1], argc > 3 ? std::atoi(argv[3]) : 0,
                             argc > 4 ? std::atoi(argv[4]) : 40);
    if (argc > 1)
        return dumpDoc(argv[1]);

    testClassic();
    testRepair();
    testXrefRobustness();
    testObjStmRevision();
    testDamagedPageTree();
    testVerticalCmapAndGsub();
    testLinearizedFlag();
    testInfoDictionary();
    testPageBoxFallbacks();
    testXrefStream();
    testEncryptedAndDamaged();
    testEncryption();
    testEncryptedIdentityFilters();
    testRenderBasic();
    testImageRender();
    testAnnotRoundTrip();
    runRenderRegressionTests();
    std::printf("dpeng selftest: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
