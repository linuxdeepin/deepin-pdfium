// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// 渲染链路回归测试：每项对应一个出现过（或改动时容易破坏）的缺陷，用手工构造的
// 最小 PDF 断言绘制列表的结构与光栅化结果。与参照渲染器无关，只断言 PDF 语义
// 本身：矩阵复合顺序、透明度、颜色取值、坐标换算、线条画法等。

#include "selftest_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>
#include <zlib.h>

#include <jpeglib.h>

#include "engine/content/colorspace.h"
#include "engine/filters/fax_tables.h"
#include "engine/filters/faxdec.h"
#include "engine/format/docctx.h"
#include "engine/render/pagerender.h"
#include "engine/raster/rasterdev.h"
#include "engine/text/textflow.h"

using namespace dpeng;

namespace selftest {

int g_pass = 0;
int g_fail = 0;

std::string flate(const std::string &in)
{
    uLongf n = compressBound(static_cast<uLong>(in.size()));
    std::string out(n, '\0');
    compress2(reinterpret_cast<Bytef *>(&out[0]), &n, reinterpret_cast<const Bytef *>(in.data()),
              static_cast<uLong>(in.size()), 6);
    out.resize(n);
    return out;
}

std::string buildPdf(const std::vector<Obj> &objs)
{
    std::string out = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
    std::vector<size_t> off(objs.size());
    for (size_t i = 0; i < objs.size(); ++i) {
        off[i] = out.size();
        out += std::to_string(i + 1) + " 0 obj\n";
        if (objs[i].isStream) {
            out += "<< /Length " + std::to_string(objs[i].stream.size()) + " " + objs[i].body
                   + " >>\nstream\n" + objs[i].stream + "\nendstream\nendobj\n";
        } else {
            out += objs[i].body + "\nendobj\n";
        }
    }
    const size_t xref = out.size();
    out += "xref\n0 " + std::to_string(objs.size() + 1) + "\n0000000000 65535 f \n";
    char row[32];
    for (size_t i = 0; i < objs.size(); ++i) {
        std::snprintf(row, sizeof(row), "%010zu 00000 n \n", off[i]);
        out += row;
    }
    out += "trailer << /Size " + std::to_string(objs.size() + 1)
           + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return out;
}

bool writeTempFile(const std::string &path, const std::string &data)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f)
        return false;
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return true;
}

namespace {

// ---------- 辅助 ----------

struct Rgb {
    int r = 0, g = 0, b = 0;
};

bool nearRgb(const Rgb &c, int r, int g, int b, int tol = 3)
{
    return std::abs(c.r - r) <= tol && std::abs(c.g - g) <= tol && std::abs(c.b - b) <= tol;
}

int grayOf(const Rgb &c)
{
    return (c.r + c.g + c.b) / 3;
}

// 已打开的文档 + 首页渲染器 + 整页位图
struct Scene {
    std::unique_ptr<DocumentCtx> ctx;
    std::unique_ptr<PageRenderer> renderer;
    PixelBuffer buf;
    int k = 1; // 每 pt 的像素数
};

// 组装、写出并打开单页 PDF，按 k px/pt 整页渲染
bool openScene(const std::string &name, const std::vector<Obj> &objs, int k, Scene *sc)
{
    const std::string path = "/tmp/dpeng_regress_" + name + ".pdf";
    if (!writeTempFile(path, buildPdf(objs)))
        return false;
    OpenStatus st = OpenStatus::Internal;
    sc->ctx = DocumentCtx::loadFile(path, st);
    if (!sc->ctx || st != OpenStatus::Ok)
        return false;
    sc->renderer = std::make_unique<PageRenderer>(sc->ctx.get(), sc->ctx->pageSnapshotAt(0));
    sc->k = k;
    const int w = static_cast<int>(std::lround(sc->renderer->viewWidthPt() * k));
    const int h = static_cast<int>(std::lround(sc->renderer->viewHeightPt() * k));
    sc->buf.allocate(w, h);
    sc->renderer->render(sc->buf, w, h, 0, 0);
    return true;
}

Rgb px(const Scene &sc, int x, int y)
{
    const uint32_t v = sc.buf.pixel(x, y);
    return Rgb{static_cast<int>((v >> 16) & 255), static_cast<int>((v >> 8) & 255),
               static_cast<int>(v & 255)};
}

// 未旋转页：用户空间点所在的像素
Rgb pxAtUser(const Scene &sc, double x, double y)
{
    const double dy = sc.buf.height() - y * sc.k;
    return px(sc, static_cast<int>(std::floor(x * sc.k)), static_cast<int>(std::floor(dy)));
}

bool isDark(const Rgb &c)
{
    return c.r <= 100 && c.g <= 100 && c.b <= 100;
}

bool isWhite(const Rgb &c)
{
    return c.r >= 250 && c.g >= 250 && c.b >= 250;
}

template <typename T>
int countOf(const DrawList *dl)
{
    int n = 0;
    if (dl) {
        for (const auto &c : dl->items)
            if (dynamic_cast<const T *>(c.get()))
                ++n;
    }
    return n;
}

template <typename T>
const T *firstOf(const DrawList *dl)
{
    if (!dl)
        return nullptr;
    for (const auto &c : dl->items)
        if (const T *t = dynamic_cast<const T *>(c.get()))
            return t;
    return nullptr;
}

// 单页 PDF：目录 1、页树 2、页 3、内容流 4；extra 接在后面（对象号从 5 起）。
// pageEntries：页字典的附加条目（如 /Resources ...），以空格开头。
std::vector<Obj> onePage(const std::string &mediaBox, const std::string &pageEntries,
                         const std::string &content, const std::vector<Obj> &extra = {})
{
    std::vector<Obj> objs;
    objs.push_back({"<< /Type /Catalog /Pages 2 0 R >>"});
    objs.push_back({"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"});
    objs.push_back({"<< /Type /Page /Parent 2 0 R /MediaBox [" + mediaBox + "] /Contents 4 0 R"
                          + pageEntries + " >>"});
    objs.push_back({"", content, true});
    objs.insert(objs.end(), extra.begin(), extra.end());
    return objs;
}

// 最小 TrueType 字体：3 个字形（.notdef、A、B），1000 单位 em，推进量 500/600/400，
// 上升 800、下降 -200。只含 FreeType 需要的 7 个表。
std::string buildTinyTtf()
{
    auto be16 = [](uint32_t v) { return std::string{char(v >> 8), char(v & 0xff)}; };
    auto be16s = [be16](int v) { return be16(static_cast<uint16_t>(static_cast<int16_t>(v))); };
    auto be32 = [](uint32_t v) {
        return std::string{char(v >> 24), char(v >> 16), char(v >> 8), char(v & 0xff)};
    };

    // 简单字形：单条闭合轮廓，顶点均在曲线上，坐标为 int16 差分
    auto glyph = [be16, be16s](const std::vector<std::pair<int, int>> &pts) {
        int xmin = pts[0].first, xmax = xmin, ymin = pts[0].second, ymax = ymin;
        for (const auto &p : pts) {
            xmin = std::min(xmin, p.first);
            xmax = std::max(xmax, p.first);
            ymin = std::min(ymin, p.second);
            ymax = std::max(ymax, p.second);
        }
        std::string g = be16(1) + be16s(xmin) + be16s(ymin) + be16s(xmax) + be16s(ymax);
        g += be16(static_cast<uint32_t>(pts.size() - 1)); // endPtsOfContours
        g += be16(0);                                    // instructionLength
        g.append(pts.size(), '\x01');                    // flags：在曲线上，int16 差分坐标
        int prev = 0;
        for (const auto &p : pts) {
            g += be16s(p.first - prev);
            prev = p.first;
        }
        prev = 0;
        for (const auto &p : pts) {
            g += be16s(p.second - prev);
            prev = p.second;
        }
        return g;
    };

    // 每个字形的数据补齐到偶数长度（loca 短格式的偏移以 2 字节为单位）
    std::string glyphA = glyph({{100, 0}, {500, 0}, {300, 700}});
    if (glyphA.size() % 2 != 0)
        glyphA.push_back('\0');
    std::string glyphB = glyph({{100, 0}, {500, 0}, {500, 600}, {100, 600}});
    if (glyphB.size() % 2 != 0)
        glyphB.push_back('\0');
    const std::string glyf = glyphA + glyphB;
    // 短格式 loca：偏移以 2 字节为单位；.notdef 长度为 0
    const std::string loca =
        be16(0) + be16(0) + be16(static_cast<uint32_t>(glyphA.size() / 2))
        + be16(static_cast<uint32_t>(glyf.size() / 2));

    // cmap：格式 0（单字节），'A' → 1，'B' → 2
    std::string cmap = be16(0) + be16(1) + be16(3) + be16(1) + be32(12);
    cmap += be16(0) + be16(262) + be16(0);
    cmap.append(256, '\0');
    cmap[18 + 'A'] = '\x01';
    cmap[18 + 'B'] = '\x02';

    std::string head = be32(0x00010000) + be32(0x00010000) + be32(0) + be32(0x5F0F3CF5);
    head += be16(0x000B) + be16(1000);
    head.append(16, '\0'); // 创建 / 修改时间
    head += be16s(0) + be16s(0) + be16s(500) + be16s(700); // xMin yMin xMax yMax
    head += be16(0) + be16(8) + be16s(2) + be16(0) + be16(0);

    std::string hhea = be32(0x00010000) + be16s(800) + be16s(-200) + be16s(0) + be16(600)
                       + be16s(0) + be16s(0) + be16s(500) + be16s(1) + be16s(0) + be16s(0);
    hhea.append(8, '\0');
    hhea += be16s(0) + be16(3);

    // 左边界必须等于字形头的 xMin：TrueType 以 pp1 = xMin − lsb 为字形原点，两者不等时
    // FreeType 会把轮廓平移到 pp1 = 0（这里曾写 0，字形因此左移 0.1 em）
    const std::string hmtx =
        be16(500) + be16s(0) + be16(600) + be16s(100) + be16(400) + be16s(100);
    // 版本 1.0 的 maxp：版本 + 字形数 + 13 个字段，共 32 字节
    const std::string maxp = be32(0x00010000) + be16(3) + be16(4) + be16(1) + be16(0) + be16(0)
                             + be16(2) + std::string(16, '\0');

    struct Table {
        const char *tag;
        std::string data;
    };
    const std::vector<Table> tables = {{"cmap", cmap}, {"glyf", glyf}, {"head", head},
                                       {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca},
                                       {"maxp", maxp}};
    std::string out = be32(0x00010000) + be16(static_cast<uint32_t>(tables.size())) + be16(0)
                      + be16(0) + be16(0);
    uint32_t offset = 12 + 16 * static_cast<uint32_t>(tables.size());
    for (const auto &t : tables) {
        out += std::string(t.tag) + be32(0) + be32(offset)
               + be32(static_cast<uint32_t>(t.data.size()));
        offset += (static_cast<uint32_t>(t.data.size()) + 3) & ~3u;
    }
    for (const auto &t : tables) {
        out += t.data;
        while (out.size() % 4 != 0)
            out.push_back('\0');
    }
    return out;
}

// 最小 ICC 配置文件：矩阵 + 传递曲线的 RGB 配置文件（gamma 由参数给出）。
// 取 1.0 得到"线性 RGB"：输入 0.5 应显示为约 187，与"输入即 sRGB"（128）
// 明显可分，用来确认色彩管理确实生效。
std::string buildIccProfile(double gamma)
{
    auto be16 = [](uint32_t v) { return std::string{char(v >> 8), char(v & 0xff)}; };
    auto be32 = [](uint32_t v) {
        return std::string{char(v >> 24), char(v >> 16), char(v >> 8), char(v & 0xff)};
    };
    auto s15 = [be32](double v) {
        return be32(static_cast<uint32_t>(std::lround(v * 65536.0)));
    };
    auto tag = [be32](const char *type, const std::string &data) {
        return std::string(type) + be32(0) + data;
    };
    // 描述（v2 的 desc 类型）：ASCII 计数 + 串，其后的多语言/脚码字段留空
    const std::string desc = tag("desc", be32(4) + std::string("icc\0", 4) + be32(0) + be32(0)
                                       + be16(0) + std::string(1, '\0') + std::string(67, '\0'));
    const std::string wtpt = tag("XYZ ", s15(0.9642) + s15(1.0) + s15(0.8249));
    const std::string rXYZ = tag("XYZ ", s15(0.4360) + s15(0.2225) + s15(0.0139));
    const std::string gXYZ = tag("XYZ ", s15(0.3851) + s15(0.7169) + s15(0.0971));
    const std::string bXYZ = tag("XYZ ", s15(0.1431) + s15(0.0606) + s15(0.7141));
    const std::string trc = tag("curv", be32(1)
                                            + be16(static_cast<uint32_t>(std::lround(gamma * 256.0))));

    // 目录按标签签名升序
    const std::pair<const char *, const std::string *> entries[] = {
        {"bTRC", &trc}, {"bXYZ", &bXYZ}, {"cprt", &desc}, {"desc", &desc}, {"gTRC", &trc},
        {"gXYZ", &gXYZ}, {"rTRC", &trc}, {"rXYZ", &rXYZ}, {"wtpt", &wtpt}};
    const uint32_t count = static_cast<uint32_t>(sizeof(entries) / sizeof(entries[0]));
    const uint32_t tableEnd = 128 + 4 + 12 * count; // 头部 + 标签计数字段 + 目录

    std::string out;
    out += be32(0);                     // 总长度，最后回填
    out += be32(0) + be32(0x02100000);  // 首选 CMM、版本
    out += std::string("mntr") + std::string("RGB ") + std::string("XYZ ");
    out += be16(2020) + be16(1) + be16(1) + be16(0) + be16(0) + be16(0); // 日期
    out += std::string("acsp") + be32(0) + be32(0) + be32(0); // 签名、平台、标志、厂商
    out += be32(0) + std::string(8, '\0') + be32(0);          // 型号、属性、渲染意图
    out += s15(0.9642) + s15(1.0) + s15(0.8249);              // 光源 D50
    out += be32(0) + std::string(16, '\0') + std::string(28, '\0'); // 创建者、标识、保留
    out += be32(count);
    std::string body;
    uint32_t at = tableEnd;
    for (const auto &e : entries) {
        out += std::string(e.first) + be32(at) + be32(static_cast<uint32_t>(e.second->size()));
        body += *e.second;
        while (body.size() % 4 != 0)
            body.push_back('\0');
        at = tableEnd + static_cast<uint32_t>(body.size());
    }
    out += body;
    out.replace(0, 4, be32(static_cast<uint32_t>(out.size())));
    return out;
}

// bfchar 形式的 ToUnicode CMap：2 字节字符码 → Unicode
std::string toUnicodeCmap(const std::vector<std::pair<uint32_t, char32_t>> &map)
{
    std::string s = "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
                    "/CMapName /A def\n/CMapType 2 def\n"
                    "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n";
    s += std::to_string(map.size()) + " beginbfchar\n";
    char row[64];
    for (const auto &m : map) {
        std::snprintf(row, sizeof(row), "<%04X> <%04X>\n", static_cast<unsigned>(m.first),
                      static_cast<unsigned>(m.second));
        s += row;
    }
    s += "endbfchar\nendcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    return s;
}

// ---------- 图形状态与矩阵 ----------

// 嵌套 cm：新矩阵先作用，再经原 CTM（列向量约定）
void testNestedCm()
{
    Scene sc;
    const std::string content = "q 2 0 0 2 10 20 cm 0 1 -1 0 30 40 cm 0 0 10 10 re f Q\n";
    if (!openScene("nestedcm", onePage("0 0 200 200", "", content), 2, &sc)) {
        CHECK(false, "nested cm: open");
        return;
    }
    const FillCmd *fill = firstOf<FillCmd>(sc.renderer->drawList());
    CHECK(fill != nullptr, "nested cm: fill produced");
    if (!fill)
        return;
    const Vec2 o = fill->ctm.apply(Vec2(0, 0));
    const Vec2 c = fill->ctm.apply(Vec2(10, 10));
    const Vec2 e = fill->ctm.apply(Vec2(10, 0));
    CHECK(std::fabs(o.x - 70) < 1e-3 && std::fabs(o.y - 100) < 1e-3,
          "nested cm: inner cm applied first, then outer");
    CHECK(std::fabs(c.x - 50) < 1e-3 && std::fabs(c.y - 120) < 1e-3, "nested cm: far corner");
    CHECK(std::fabs(e.x - 70) < 1e-3 && std::fabs(e.y - 120) < 1e-3,
          "nested cm: x axis ends up along +y");
    // 结果是 [50,70]x[100,120] 的正方形
    CHECK(isDark(pxAtUser(sc, 60.5, 110.5)), "nested cm: centre painted");
    CHECK(isWhite(pxAtUser(sc, 45.5, 110.5)), "nested cm: left of square untouched");
    CHECK(isWhite(pxAtUser(sc, 60.5, 95.5)), "nested cm: below square untouched");
}

// Form XObject：/Matrix 先作用，内容并入调用处的图形状态；内容裁剪到表单的 /BBox
void testFormXObject()
{
    // 第二个矩形（绿）伸到 /BBox [0 0 50 50] 之外，超出部分不应画出
    const std::vector<Obj> extra = {
        {" /Type /XObject /Subtype /Form /BBox [0 0 50 50] /Matrix [1 0 0 1 100 200]",
         "1 0 0 rg 10 10 30 30 re f\n0 1 0 rg 30 30 40 40 re f\n", true}};
    Scene sc;
    if (!openScene("form", onePage("0 0 400 400", " /Resources << /XObject << /Fm0 5 0 R >> >>",
                                   "q 0 0 1 rg 0 0 400 400 re f Q /Fm0 Do\n", extra),
                   1, &sc)) {
        CHECK(false, "form: open");
        return;
    }
    DrawList *dl = sc.renderer->drawList();
    CHECK(countOf<FillCmd>(dl) == 3, "form: page fill and the two form fills present");
    // 表单内容包在一对 BBox 剪裁里：页面填充、剪裁压入、表单内容、剪裁弹回
    CHECK(dl && dl->items.size() == 5 && dynamic_cast<const ClipPushCmd *>(dl->items[1].get())
              && dynamic_cast<const ClipPopCmd *>(dl->items[4].get()),
          "form: form content wrapped in a clip to its /BBox");
    const FillCmd *formFill =
        dl && dl->items.size() == 5 ? dynamic_cast<const FillCmd *>(dl->items[2].get()) : nullptr;
    CHECK(formFill != nullptr, "form: form content kept as a fill");
    if (!formFill)
        return;
    const Vec2 o = formFill->ctm.apply(Vec2(0, 0));
    const Vec2 c = formFill->ctm.apply(Vec2(40, 40));
    CHECK(std::fabs(o.x - 100) < 1e-3 && std::fabs(o.y - 200) < 1e-3,
          "form: /Matrix translation applied");
    CHECK(std::fabs(c.x - 140) < 1e-3 && std::fabs(c.y - 240) < 1e-3, "form: far corner");
    CHECK(formFill->color.r == 255 && formFill->color.g == 0 && formFill->color.b == 0,
          "form: fill colour taken inside the form");
    CHECK(nearRgb(pxAtUser(sc, 125.5, 225.5), 255, 0, 0), "form: rect painted at form coords");
    CHECK(nearRgb(pxAtUser(sc, 105.5, 205.5), 0, 0, 255), "form: nothing outside the rect");
    // /BBox 之内照常绘制，之外被裁掉（露出页面的蓝色底）
    CHECK(nearRgb(pxAtUser(sc, 145.5, 245.5), 0, 255, 0), "form: content inside the /BBox painted");
    CHECK(nearRgb(pxAtUser(sc, 160.5, 260.5), 0, 0, 255), "form: content beyond the /BBox clipped");
    CHECK(nearRgb(pxAtUser(sc, 50.5, 50.5), 0, 0, 255), "form: page background kept");
}

// ---------- 透明度 ----------

// 带 /Group /Transparency 的 Form 是透明度组：以调用时刻的常量不透明度整体合成；
// 不带 /Group 的 Form 直接并入，不透明
void testTransparencyGroup()
{
    const std::string formBody = " /Type /XObject /Subtype /Form /BBox [0 0 400 400]";
    const std::string formContent = "0 0 0 rg 0 0 400 400 re f\n";
    const std::string content = "1 0 0 rg 0 0 400 400 re f /GS0 gs /Fm0 Do\n";
    const std::string pageEntries =
        " /Resources << /XObject << /Fm0 5 0 R >> /ExtGState << /GS0 6 0 R >> >>";
    const Obj gs = {"<< /Type /ExtGState /ca 0.5 /CA 0.5 /BM /Normal >>"};

    Scene grouped;
    const std::vector<Obj> withGroup = {
        {formBody + " /Group << /S /Transparency /CS /DeviceRGB >>", formContent, true}, gs};
    if (!openScene("group", onePage("0 0 400 400", pageEntries, content, withGroup), 1, &grouped)) {
        CHECK(false, "group: open");
        return;
    }
    DrawList *dl = grouped.renderer->drawList();
    const GroupCmd *grp = firstOf<GroupCmd>(dl);
    CHECK(grp != nullptr, "group: transparency form becomes a group");
    if (grp) {
        CHECK(std::fabs(grp->alpha - 0.5f) < 1e-6, "group: constant alpha from the caller");
        CHECK(grp->group && countOf<FillCmd>(grp->group.get()) == 1,
              "group: content kept in its own list");
    }
    CHECK(nearRgb(pxAtUser(grouped, 200.5, 200.5), 128, 0, 0), "group: black at 50% over red");

    // 不带 /Group 的 Form 直接并入当前列表；内容按当时的图形状态不透明地画出
    // （若调用前设了 ca 0.5，其内容同样半透明——那是常量不透明度的正常语义，不是组）
    Scene plain;
    const std::vector<Obj> withoutGroup = {{formBody, formContent, true}};
    if (!openScene("formplain", onePage("0 0 400 400", pageEntries,
                                        "1 0 0 rg 0 0 400 400 re f /Fm0 Do\n", withoutGroup), 1,
                   &plain)) {
        CHECK(false, "plain form: open");
        return;
    }
    CHECK(countOf<GroupCmd>(plain.renderer->drawList()) == 0, "plain form: no group");
    CHECK(nearRgb(pxAtUser(plain, 200.5, 200.5), 0, 0, 0), "plain form: painted opaque");
}

// 混合模式：结果按可分离混合公式；Q 之后恢复为 Normal
void testBlendModes()
{
    const std::string pageEntries =
        " /Resources << /ExtGState << /Mul 5 0 R /Dif 6 0 R /Scr 7 0 R >> >>";
    const std::vector<Obj> extra = {{"<< /Type /ExtGState /BM /Multiply >>"},
                                    {"<< /Type /ExtGState /BM /Difference >>"},
                                    {"<< /Type /ExtGState /BM /Screen >>"}};
    const std::string content =
        "q 1 0 0 rg 0 0 100 100 re f /Mul gs 0 0 1 rg 25 25 50 50 re f Q "
        "q 1 0 0 rg 100 0 100 100 re f /Dif gs 0 0 1 rg 125 25 50 50 re f Q "
        "q 0 1 0 rg 200 0 100 100 re f /Scr gs 0 0 1 rg 225 25 50 50 re f Q "
        "q /Mul gs Q 1 0 0 rg 300 0 100 100 re f 0 0 1 rg 325 25 50 50 re f\n";
    Scene sc;
    if (!openScene("blend", onePage("0 0 400 100", pageEntries, content, extra), 1, &sc)) {
        CHECK(false, "blend: open");
        return;
    }
    CHECK(nearRgb(pxAtUser(sc, 50.5, 50.5), 0, 0, 0), "blend: multiply red by blue");
    CHECK(nearRgb(pxAtUser(sc, 10.5, 50.5), 255, 0, 0), "blend: multiply leaves the rest");
    CHECK(nearRgb(pxAtUser(sc, 150.5, 50.5), 255, 0, 255), "blend: difference");
    CHECK(nearRgb(pxAtUser(sc, 250.5, 50.5), 0, 255, 255), "blend: screen");
    CHECK(nearRgb(pxAtUser(sc, 350.5, 50.5), 0, 0, 255), "blend: Q restores Normal");
}

// 软蒙版：亮度蒙版取组内容的不透明度 × 亮度；Alpha 蒙版取不透明度；/SMask /None 清除
void testSoftMask()
{
    const std::string groupForm =
        " /Type /XObject /Subtype /Form /BBox [0 0 400 400] /Group << /S /Transparency /CS /DeviceGray >>";
    const std::string pageEntries =
        " /Resources << /XObject << /Gm 5 0 R >> /ExtGState << /GS0 6 0 R >> >>";
    const std::string paint = "1 1 1 rg 0 0 400 400 re f /GS0 gs 0 0 0 rg 0 0 400 400 re f\n";

    Scene lum;
    const std::vector<Obj> lumObjs = {
        {groupForm, "0.5 g 100 100 200 200 re f\n", true},
        {"<< /Type /ExtGState /SMask << /S /Luminosity /G 5 0 R >> >>"}};
    if (!openScene("softmask_lum", onePage("0 0 400 400", pageEntries, paint, lumObjs), 1, &lum)) {
        CHECK(false, "softmask: open");
        return;
    }
    CHECK(std::abs(grayOf(pxAtUser(lum, 200.5, 200.5)) - 127) <= 4,
          "softmask: luminance 50% lets 50% of the black through");
    CHECK(isWhite(pxAtUser(lum, 50.5, 50.5)), "softmask: outside the mask nothing painted");

    Scene alpha;
    const std::vector<Obj> alphaObjs = {
        {groupForm + " /Resources << /ExtGState << /Half 7 0 R >> >>",
         "q /Half gs 0 0 0 rg 100 100 200 200 re f Q\n", true},
        {"<< /Type /ExtGState /SMask << /S /Alpha /G 5 0 R >> >>"},
        {"<< /Type /ExtGState /ca 0.5 /CA 0.5 >>"}};
    if (openScene("softmask_alpha", onePage("0 0 400 400", pageEntries, paint, alphaObjs), 1,
                  &alpha)) {
        CHECK(std::abs(grayOf(pxAtUser(alpha, 200.5, 200.5)) - 127) <= 4,
              "softmask: alpha mask uses the group opacity");
        CHECK(isWhite(pxAtUser(alpha, 50.5, 50.5)), "softmask: alpha mask outside");
    } else {
        CHECK(false, "softmask: alpha open");
    }

    Scene none;
    const std::vector<Obj> noneObjs = {
        {groupForm, "0.5 g 100 100 200 200 re f\n", true},
        {"<< /Type /ExtGState /SMask << /S /Luminosity /G 5 0 R >> >>"},
        {"<< /Type /ExtGState /SMask /None >>"}};
    if (openScene("softmask_none",
                  onePage("0 0 400 400",
                          " /Resources << /XObject << /Gm 5 0 R >> /ExtGState << /GS0 6 0 R /GS1 7 0 R >> >>",
                          paint + "/GS1 gs 0 0 0 rg 0 0 400 400 re f\n", noneObjs),
                  1, &none)) {
        CHECK(isDark(pxAtUser(none, 50.5, 50.5)), "softmask: /None clears the mask");
    } else {
        CHECK(false, "softmask: none open");
    }
}

// ---------- 渐变与函数 ----------

void testShading()
{
    const Obj grayRamp = {"<< /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [1] /N 1 >>"};
    const Obj alphaRamp = {"<< /FunctionType 2 /Domain [0 1] /C0 [0 0 0 1] /C1 [0 0 0 0] /N 1 >>"};
    const std::string pageEntries = " /Resources << /Shading << /Sh0 6 0 R >> >>";
    const std::string band = "q 0 0 400 100 re W n /Sh0 sh Q\n";

    struct Case {
        const char *name;
        std::vector<Obj> objs;
        double x;
        int gray;   // 期望灰度；负数表示期望保持原样（白底为 255）
        int tol;
    };
    // 轴向 100→300，两端延伸
    const std::vector<Obj> axial = {grayRamp,
                                    {"<< /ShadingType 2 /ColorSpace /DeviceGray /Coords [100 0 300 0] /Function 5 0 R /Extend [true true] >>"}};
    // 不延伸：轴外不画
    const std::vector<Obj> axialNoExt = {grayRamp,
                                         {"<< /ShadingType 2 /ColorSpace /DeviceGray /Coords [100 0 300 0] /Function 5 0 R >>"}};
    // 径向：(200,200) 半径 0→150，外端延伸；铺在红底上以分辨"不画"与"画成白"
    const std::vector<Obj> radial = {grayRamp,
                                     {"<< /ShadingType 3 /ColorSpace /DeviceGray /Coords [200 200 0 200 200 150] /Function 5 0 R /Extend [false true] >>"}};
    // 带不透明度输出的渐变：黑（不透明）→ 全透明
    const std::vector<Obj> withAlpha = {alphaRamp,
                                        {"<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [100 0 300 0] /Function 5 0 R /Extend [true true] >>"}};

    Scene sc;
    if (openScene("shade_axial", onePage("0 0 400 100", pageEntries, band, axial), 1, &sc)) {
        CHECK(grayOf(pxAtUser(sc, 50.5, 50.5)) <= 2, "shading: /Extend holds the start colour");
        CHECK(std::abs(grayOf(pxAtUser(sc, 200.5, 50.5)) - 128) <= 3, "shading: axial midpoint");
        CHECK(grayOf(pxAtUser(sc, 350.5, 50.5)) >= 253, "shading: /Extend holds the end colour");
        CHECK(isWhite(pxAtUser(sc, 200.5, 95.5)) == false, "shading: band painted up to the clip");
    } else {
        CHECK(false, "shading: axial open");
    }
    Scene noExt;
    if (openScene("shade_noext", onePage("0 0 400 100", pageEntries, band, axialNoExt), 1, &noExt)) {
        CHECK(isWhite(pxAtUser(noExt, 50.5, 50.5)), "shading: no /Extend leaves the axis unpainted");
        CHECK(std::abs(grayOf(pxAtUser(noExt, 200.5, 50.5)) - 128) <= 3, "shading: midpoint still painted");
    } else {
        CHECK(false, "shading: noext open");
    }
    Scene rad;
    if (openScene("shade_radial",
                  onePage("0 0 400 400", pageEntries,
                          "1 0 0 rg 0 0 400 400 re f q 0 0 400 400 re W n /Sh0 sh Q\n", radial),
                  1, &rad)) {
        CHECK(isDark(pxAtUser(rad, 200.5, 200.5)), "shading: radial centre is the start colour");
        CHECK(std::abs(grayOf(pxAtUser(rad, 275.5, 200.5)) - 128) <= 6,
              "shading: radial half way along the radius");
        CHECK(isWhite(pxAtUser(rad, 20.5, 200.5)), "shading: radial end extended outwards");
    } else {
        CHECK(false, "shading: radial open");
    }
    Scene al;
    if (openScene("shade_alpha", onePage("0 0 400 100", pageEntries, band, withAlpha), 1, &al)) {
        CHECK(isDark(pxAtUser(al, 50.5, 50.5)), "shading: opaque end");
        CHECK(std::abs(grayOf(pxAtUser(al, 200.5, 50.5)) - 127) <= 5,
              "shading: 4th function output is the alpha");
        CHECK(isWhite(pxAtUser(al, 350.5, 50.5)), "shading: transparent end");
    } else {
        CHECK(false, "shading: alpha open");
    }
}

// PDF 函数 type 0 / 2 / 3 / 4
void testPdfFunctions()
{
    const std::vector<Obj> extra = {
        {"<< /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >>"},               // 5
        {" /FunctionType 0 /Domain [0 1 0 1] /Range [0 1] /Size [2 2] /BitsPerSample 8 /Order 1",
         std::string("\0\377\377\0", 4), true},                                             // 6
        {"<< /FunctionType 3 /Domain [0 1] /Functions [8 0 R 9 0 R] /Bounds [0.5] /Encode [0 1 0 1] >>"}, // 7
        {"<< /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [0.5] /N 1 >>"},                     // 8
        {"<< /FunctionType 2 /Domain [0 1] /C0 [0.5] /C1 [1] /N 1 >>"},                     // 9
        {" /FunctionType 4 /Domain [0 1] /Range [0 1]", "{ dup mul }", true},               // 10
    };
    Scene sc;
    if (!openScene("functions", onePage("0 0 10 10", "", "", extra), 1, &sc)) {
        CHECK(false, "functions: open");
        return;
    }
    auto fn = [&](uint32_t num) { return PdfFunction::resolve(sc.ctx.get(), makeRef(num)); };
    auto close = [](float a, float b, float tol = 2e-3) { return std::fabs(a - b) <= tol; };

    float in[2] = {0.5f, 0.f}, out[4] = {0, 0, 0, 0};
    std::shared_ptr<PdfFunction> f = fn(5);
    CHECK(f && f->outputCount() == 3, "function 2: resolved");
    if (f) {
        f->evaluate(in, out);
        CHECK(close(out[0], 0.5f) && close(out[1], 0.f) && close(out[2], 0.5f),
              "function 2: exponential interpolation");
    }
    f = fn(6);
    CHECK(f && f->inputCount() == 2, "function 0: resolved with 2 inputs");
    if (f) {
        const float q[4][2] = {{0.f, 0.f}, {1.f, 0.f}, {0.5f, 0.5f}, {1.f, 1.f}};
        const float want[4] = {0.f, 1.f, 0.5f, 0.f};
        for (int i = 0; i < 4; ++i) {
            f->evaluate(q[i], out);
            CHECK(close(out[0], want[i]), "function 0: multilinear interpolation");
        }
    }
    f = fn(7);
    CHECK(f != nullptr, "function 3: resolved");
    if (f) {
        const float xs[3] = {0.25f, 0.5f, 0.75f};
        const float want[3] = {0.25f, 0.5f, 0.75f};
        for (int i = 0; i < 3; ++i) {
            f->evaluate(&xs[i], out);
            CHECK(close(out[0], want[i]), "function 3: stitching across the bound");
        }
    }
    f = fn(10);
    CHECK(f != nullptr, "function 4: resolved");
    if (f) {
        const float xs[2] = {0.5f, 0.9f};
        const float want[2] = {0.25f, 0.81f};
        for (int i = 0; i < 2; ++i) {
            f->evaluate(&xs[i], out);
            CHECK(close(out[0], want[i]), "function 4: calculator { dup mul }");
        }
    }
}

// ---------- 图像与色彩 ----------

// 索引色图像、PNG / TIFF 预测器
void testImages()
{
    const std::string indexed =
        " /Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace [/Indexed /DeviceRGB 1 <FF0000 00FF00>] /BitsPerComponent 8";
    const std::string pngPred =
        " /Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray /BitsPerComponent 8"
        " /Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors 1 /Columns 2 /BitsPerComponent 8 >>";
    const std::string tiffPred =
        " /Type /XObject /Subtype /Image /Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8"
        " /Filter /FlateDecode /DecodeParms << /Predictor 2 /Colors 3 /Columns 2 /BitsPerComponent 8 >>";
    const std::vector<Obj> extra = {
        {indexed, std::string("\0\1\1\0", 4), true},
        {pngPred, flate(std::string("\0\0\377\0\377\0", 6)), true},
        {tiffPred, flate(std::string("\12\24\36\36\36\36", 6)), true}};
    const std::string content = "q 100 0 0 100 0 0 cm /Im0 Do Q "
                                "q 100 0 0 100 100 0 cm /Im1 Do Q "
                                "q 100 0 0 100 200 0 cm /Im2 Do Q\n";
    Scene sc;
    if (!openScene("images", onePage("0 0 300 100", " /Resources << /XObject << /Im0 5 0 R /Im1 6 0 R /Im2 7 0 R >> >>", content, extra), 1, &sc)) {
        CHECK(false, "images: open");
        return;
    }
    DrawList *dl = sc.renderer->drawList();
    CHECK(countOf<ImageCmd>(dl) == 3, "images: three image commands");
    if (countOf<ImageCmd>(dl) != 3)
        return;
    const ImageCmd *im[3] = {dynamic_cast<const ImageCmd *>(dl->items[0].get()),
                             dynamic_cast<const ImageCmd *>(dl->items[1].get()),
                             dynamic_cast<const ImageCmd *>(dl->items[2].get())};
    // 解码后的 RGBA：每像素 4 字节
    const DecodedImage *rgba = imageRgba(*im[0]);
    CHECK(rgba && rgba->width == 2 && rgba->height == 2, "indexed: decoded");
    if (rgba) {
        const uint8_t *d = rgba->data.data();
        CHECK(d[0] == 255 && d[1] == 0 && d[2] == 0 && d[3] == 255, "indexed: palette entry 0");
        CHECK(d[4] == 0 && d[5] == 255 && d[6] == 0, "indexed: palette entry 1");
        CHECK(d[8] == 0 && d[9] == 255 && d[10] == 0, "indexed: entry 1 again");
        CHECK(d[12] == 255 && d[13] == 0 && d[14] == 0, "indexed: entry 0 again");
    }
    rgba = imageRgba(*im[1]);
    CHECK(rgba && rgba->width == 2 && rgba->height == 2, "png predictor: decoded");
    if (rgba) {
        const uint8_t *d = rgba->data.data();
        CHECK(d[0] == 0 && d[4] == 255 && d[8] == 255 && d[12] == 0,
              "png predictor: sample values restored");
    }
    rgba = imageRgba(*im[2]);
    CHECK(rgba && rgba->width == 2 && rgba->height == 1, "tiff predictor: decoded");
    if (rgba) {
        const uint8_t *d = rgba->data.data();
        CHECK(d[0] == 10 && d[1] == 20 && d[2] == 30, "tiff predictor: first pixel");
        CHECK(d[4] == 40 && d[5] == 50 && d[6] == 60, "tiff predictor: differences undone");
    }
    // 2x2 的图像放大到 100x100：左上角调色板第 0 项（红），右上角第 1 项（绿）
    CHECK(nearRgb(pxAtUser(sc, 25.5, 75.5), 255, 0, 0), "indexed: painted on the page");
    CHECK(nearRgb(pxAtUser(sc, 75.5, 75.5), 0, 255, 0), "indexed: second palette entry on the page");
}

// 图像缩小时的面积平均。足迹不足两个源像素宽时，凡是与足迹有交的源像素都要算进去：
// 只取中心落在足迹内的像素会漏掉边缘那部分，归一之后颜色偏掉，而且随相位变
void testImageMinification()
{
    // 源图 1 行高，每 3 列一条黑线；画成 6 pt 宽、4 pt 高（每 pt 4 像素 → 设备上 24 像素宽），
    // 换几个缩小倍率、几个相位。同一张图画两遍：不插值、插值，缩小时结果应当相同
    struct Case {
        int srcWidth;
        double x; // 左边缘（pt）
        const char *name;
    };
    const Case cases[] = {
        {48, 10.0, "2x"},   {48, 10.3, "2x, phase 0.3"}, {30, 10.55, "1.25x"},
        {36, 10.15, "1.5x"}, {72, 10.4, "3x"},
    };
    std::string content;
    std::vector<Obj> extra;
    for (const Case &c : cases) {
        std::string pixels;
        for (int x = 0; x < c.srcWidth; ++x)
            pixels.push_back(x % 3 == 0 ? '\0' : '\xff');
        for (int j = 0; j < 2; ++j) {
            const int obj = 5 + static_cast<int>(extra.size());
            extra.push_back({std::string(" /Type /XObject /Subtype /Image /Width ") + std::to_string(c.srcWidth)
                                 + " /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8"
                                 + (j ? " /Interpolate true" : ""),
                             pixels, true});
            const double y = 4 + 16 * static_cast<double>(&c - cases) + 8 * j;
            content += "q 6 0 0 4 " + std::to_string(c.x) + " " + std::to_string(y) + " cm /Im" + std::to_string(obj)
                       + " Do Q\n";
        }
    }
    std::string resources = " /Resources << /XObject << ";
    for (size_t n = 0; n < extra.size(); ++n)
        resources += "/Im" + std::to_string(5 + n) + " " + std::to_string(5 + n) + " 0 R ";
    resources += ">> >>";
    Scene sc;
    if (!openScene("imgminify", onePage("0 0 100 96", resources, content, extra), 4, &sc)) {
        CHECK(false, "image minify: open");
        return;
    }
    for (const Case &c : cases) {
        for (int j = 0; j < 2; ++j) {
            const double x0 = c.x * 4; // 图像左边缘在设备上的位置
            const double scale = c.srcWidth / 24.0; // 每个设备像素占几个源像素
            const int row = static_cast<int>((96 - (4 + 16 * (&c - cases) + 8 * j)) * 4) - 8;
            int worst = 0;
            std::string detail;
            for (int d = 1; d <= 22; ++d) { // 首尾两个设备像素被图像边缘压着，不看
                const int col = static_cast<int>(x0) + d;
                const double lo = (col - x0) * scale, hi = lo + scale; // 这个设备像素在源图上盖住的区间
                double sum = 0;
                for (int p = std::max(0, static_cast<int>(std::floor(lo))); p <= std::min(c.srcWidth - 1, static_cast<int>(hi)); ++p)
                    sum += (std::min(p + 1.0, hi) - std::max(p + 0.0, lo)) * (p % 3 == 0 ? 0 : 255);
                const int want = static_cast<int>(std::lround(sum / scale));
                const int got = grayOf(px(sc, col, row));
                if (std::abs(got - want) > worst) {
                    worst = std::abs(got - want);
                    detail = "device x " + std::to_string(col) + ": got " + std::to_string(got) + ", want " + std::to_string(want);
                }
            }
            CHECK(worst <= 2, (std::string("image minify: area average, ") + c.name + (j ? ", interpolate" : ", nearest declared")
                               + (worst > 2 ? " — " + detail : "")).c_str());
        }
    }
    // 放大：不插值是最近邻，色块边界干净
    const std::vector<Obj> big{{" /Type /XObject /Subtype /Image /Width 2 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8",
                                std::string("\0\377", 2), true}};
    Scene sc2;
    if (!openScene("imgmagnify", onePage("0 0 40 20", " /Resources << /XObject << /Im0 5 0 R >> >>",
                                         "q 4 0 0 4 8 8 cm /Im0 Do Q\n", big), 2, &sc2)) {
        CHECK(false, "image magnify: open");
        return;
    }
    // 图像占设备 x 16..24、y 16..24；2 个源像素画成 8 个设备像素：左 4 个黑、右 4 个白
    CHECK(isDark(px(sc2, 17, 20)) && isDark(px(sc2, 19, 20)) && isWhite(px(sc2, 20, 20)) && isWhite(px(sc2, 22, 20)),
          "image magnify: nearest keeps a hard edge");
}

// Lab 与 ICC：操作数按各自的自然取值解释；ICC 经 lcms 变换；色彩空间按文档缓存
void testColourSpaces()
{
    Scene lab;
    if (openScene("lab_fill",
                  onePage("0 0 200 200", " /Resources << /ColorSpace << /CS0 5 0 R >> >>",
                          "/CS0 cs 50 0 0 sc 0 0 100 100 re f /CS0 cs 50 0 0 sc 100 0 100 100 re f\n",
                          {{"[/Lab << /WhitePoint [1 1 1] >>]"}}),
                  1, &lab)) {
        const Rgb c = pxAtUser(lab, 50.5, 50.5);
        const Rgb c2 = pxAtUser(lab, 150.5, 50.5);
        // L*=50 的中性灰约为 sRGB 119
        CHECK(std::abs(grayOf(c) - 119) <= 5, "Lab: L* 50 operand is a mid grey");
        CHECK(std::abs(c.r - c.b) <= 4 && std::abs(c.r - c.g) <= 4, "Lab: neutral a=b=0");
        CHECK(nearRgb(c2, c.r, c.g, c.b, 1), "Lab: cached colour space gives the same colour");
    } else {
        CHECK(false, "Lab: open");
    }

    Scene icc;
    if (openScene("icc_fill",
                  onePage("0 0 200 200", " /Resources << /ColorSpace << /CS0 6 0 R >> >>",
                          "/CS0 cs 0.5 0 0 sc 0 0 100 100 re f\n",
                          {{" /N 3", buildIccProfile(1.0), true}, {"[/ICCBased 5 0 R]"}}),
                  1, &icc)) {
        const Rgb c = pxAtUser(icc, 50.5, 50.5);
        // 线性 RGB 的 0.5 经色彩管理显示为 sRGB 约 187（未经变换则为 128）
        CHECK(c.r >= 177 && c.r <= 197, "ICC: input is converted through the profile");
        CHECK(c.g <= 8 && c.b <= 8, "ICC: green and blue stay near zero");
    } else {
        CHECK(false, "ICC: open");
    }

    Scene labImg;
    const std::vector<Obj> img = {
        {" /Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8"
         " /ColorSpace [/Lab << /WhitePoint [1 1 1] >>]",
         std::string("\200\200\200", 3), true}};
    if (openScene("lab_image",
                  onePage("0 0 100 100", " /Resources << /XObject << /Im0 5 0 R >> >>",
                          "q 100 0 0 100 0 0 cm /Im0 Do Q\n", img),
                  1, &labImg)) {
        const Rgb c = pxAtUser(labImg, 50.5, 50.5);
        // 样本 128,128,128 即 L*≈50、a=b=0：应与 L*50 的填充同色，而不是近乎全黑
        CHECK(std::abs(grayOf(c) - 119) <= 6, "Lab image: sample bytes use the L* / a / b ranges");
        CHECK(std::abs(c.r - c.b) <= 4, "Lab image: neutral");
    } else {
        CHECK(false, "Lab image: open");
    }

    // CalRGB / CalGray：分量取伽马后是 CIE XYZ（CalRGB 再乘矩阵），换到设备时要按 sRGB 的
    // 传递函数编码。Typst 等工具用 Gamma 1 + sRGB 矩阵的 CalRGB 表示线性 sRGB，
    // 把分量直接当显示值会整体偏暗
    Scene cal;
    if (openScene("calrgb_fill",
                  onePage("0 0 300 100",
                          " /Resources << /ColorSpace << /CS0 [/CalRGB << /WhitePoint [0.9505 1 1.0888]"
                          " /Gamma [1 1 1] /Matrix [0.4124 0.2126 0.0193 0.3576 0.715 0.1192"
                          " 0.1805 0.0722 0.9505] >>]"
                          " /CS1 [/CalRGB << /WhitePoint [1 1 1] /Gamma [2.2 2.2 2.2] >>]"
                          " /CS2 [/CalGray << /WhitePoint [1 1 1] /Gamma 2.2 >>] >> >>",
                          "/CS0 cs 0.5 0.25 0 sc 0 0 100 100 re f"
                          " /CS1 cs 0.5 0.5 0.5 sc 100 0 100 100 re f"
                          " /CS2 cs 0.5 sc 200 0 100 100 re f\n",
                          {}),
                  1, &cal)) {
        const Rgb a = pxAtUser(cal, 50.5, 50.5);
        const Rgb b = pxAtUser(cal, 150.5, 50.5);
        const Rgb c = pxAtUser(cal, 250.5, 50.5);
        // 线性 (0.5, 0.25, 0) → sRGB (188, 137, 0)；Gamma 2.2 的 0.5 → sRGB 约 129
        CHECK(nearRgb(a, 188, 137, 0, 3), "CalRGB: linear sRGB values are encoded for display");
        CHECK(nearRgb(b, 129, 129, 129, 3), "CalRGB: neutral stays neutral through the white point");
        CHECK(nearRgb(c, 129, 129, 129, 3), "CalGray: gamma then sRGB encoding");
    } else {
        CHECK(false, "CalRGB: open");
    }
}

// ---------- 字体与文本 ----------

// 嵌入 TrueType（Flate 压缩的字体流）：宽度取 /Widths，度量取字体描述符，
// 字符盒随文本矩阵缩放；同一字体字典只加载一次
void testEmbeddedFont()
{
    const std::string ttf = buildTinyTtf();
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 66 /Widths [700 300] /FontDescriptor 7 0 R /Encoding /WinAnsiEncoding >>"}, // 5
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true},                                                                                      // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"}};                     // 7
    const std::string content = "BT /F1 12 Tf 3 0 0 3 100 100 Tm (AB) Tj ET BT /F1 12 Tf (A) Tj ET\n";
    Scene sc;
    if (!openScene("embeddedfont",
                   onePage("0 0 400 300", " /Resources << /Font << /F1 5 0 R >> >>", content, extra),
                   1, &sc)) {
        CHECK(false, "embedded font: open");
        return;
    }
    DrawList *dl = sc.renderer->drawList();
    CHECK(countOf<TextCmd>(dl) == 2, "embedded font: two text objects");
    const TextCmd *t = firstOf<TextCmd>(dl);
    if (!t || t->glyphs.size() != 2) {
        CHECK(false, "embedded font: glyphs emitted");
        return;
    }
    const GlyphItem &a = t->glyphs[0];
    const GlyphItem &b = t->glyphs[1];
    CHECK(a.font && a.font->valid(), "embedded font: font program loaded from the Flate stream");
    if (!a.font || !a.font->valid())
        return;
    CHECK(a.unicode == U'A' && b.unicode == U'B', "embedded font: WinAnsi maps codes to Unicode");
    CHECK(std::fabs(a.font->advanceEm(65, a.gid) - 0.7f) < 1e-5, "embedded font: /Widths for A");
    CHECK(std::fabs(a.font->advanceEm(66, b.gid) - 0.3f) < 1e-5, "embedded font: /Widths for B");
    CHECK(a.font->ascentPermille() == 900, "embedded font: /Ascent from descriptor");
    CHECK(a.font->descentPermille() == -250, "embedded font: /Descent from descriptor");
    // 字形在字体程序里的包围盒（千单位）：A 是 (100..500) x (0..700) 的三角形
    int boxA[4] = {-9, -9, -9, -9}, advA = 0;
    CHECK(a.font->glyphMetrics(a.gid, boxA, &advA) && boxA[0] == 100 && boxA[1] == 0
              && boxA[2] == 500 && boxA[3] == 700,
          "embedded font: glyph outline box from the font program");
    // 文本矩阵把 12pt 放大 3 倍：一个 em 为 36 用户单位；推进 0.7em
    const Vec2 o = a.trm.apply(Vec2(0, 0));
    const Vec2 top = a.trm.apply(Vec2(0, 1));
    const Vec2 o2 = b.trm.apply(Vec2(0, 0));
    CHECK(std::fabs(o.x - 100) < 1e-3 && std::fabs(o.y - 100) < 1e-3, "text: Tm origin");
    CHECK(std::fabs((top.y - o.y) - 36) < 1e-3, "text: em height follows Tm scaling");
    CHECK(std::fabs((o2.x - o.x) - 25.2) < 1e-3, "text: advance = 0.7em x 36");
    // 字形确实可光栅化
    // 在"每 em 36 像素、y 向下"的设备空间里光栅化（PDF 字形空间 y 向上，故纵向为负）
    int orgX = 0, orgY = 0;
    const FontFace::GlyphBitmap *bm =
        a.font->glyphBitmap(a.gid, Map2D::scaling(36.f, -36.f), Vec2(0.f, 0.f), &orgX, &orgY);
    CHECK(bm && bm->width > 0 && bm->height > 0, "embedded font: glyph rasterised");

    const TextCmd *t2 = dl && dl->items.size() == 2 ? dynamic_cast<const TextCmd *>(dl->items[1].get()) : nullptr;
    CHECK(t2 && !t2->glyphs.empty() && t2->glyphs[0].font.get() == a.font.get(),
          "embedded font: same font dict is loaded once per document");

    // 第二个文本对象在另一行（BT 之后文本矩阵复位到原点）：两个字符之间补一对换行符
    const TextFlow *flow = sc.renderer->textFlow();
    CHECK(flow && flow->chars().size() == 5, "text flow: three characters plus a line break");
    if (!flow || flow->chars().size() != 5)
        return;
    CHECK(flow->chars()[2].unicode == U'\r' && flow->chars()[3].unicode == U'\n'
              && flow->chars()[2].generated() && flow->chars()[3].generated()
              && flow->text() == U"AB\r\nA",
          "text flow: line break generated between the lines");
    const auto &c0 = flow->chars()[0];
    CHECK(c0.unicode == U'A' && std::fabs(c0.fontSize - 12.f) < 1e-3, "text flow: Tf size kept");
    // 松框（选区高亮）：宽 = 文本矩阵横轴比例 × 字符宽度 × 字号（3 x 0.7 x 12）；
    // 高 = 横轴比例 × 字号（36），上下按上、下伸缩部的比例分（0.9 : 0.25）
    const Area &loose = c0.looseBox;
    CHECK(std::fabs(loose.width() - 25.2f) < 0.3f, "text flow: loose box width");
    CHECK(std::fabs(loose.height() - 36.f) < 0.3f, "text flow: loose box height");
    CHECK(std::fabs(loose.b - 92.17f) < 0.3f && std::fabs(loose.t - 128.17f) < 0.3f,
          "text flow: loose box split by ascent / descent ratio");
    // 紧框：字形包围盒 x 字号，放到起点上（(100..500) x (0..700) x 12/1000 x 3）
    const Area &tight = c0.box;
    CHECK(std::fabs(tight.l - 103.6f) < 0.3f && std::fabs(tight.r - 118.f) < 0.3f
              && std::fabs(tight.b - 100.f) < 0.3f && std::fabs(tight.t - 125.2f) < 0.3f,
          "text flow: tight box is the glyph outline box");
    CHECK(flow->search(U"AB", false, false).size() == 1, "text flow: search AB");
    CHECK(flow->search(U"B", false, false).size() == 1, "text flow: search B");
    size_t ink = 0;
    for (int y = 0; y < sc.buf.height(); ++y)
        for (int x = 0; x < sc.buf.width(); ++x)
            if (!isWhite(px(sc, x, y)))
                ++ink;
    CHECK(ink > 300, "embedded font: glyphs painted");
}

// 字形在设备空间的定位：每个字形实例画在自己的位置上（位图缓存只按相位复用，
// 不携带位置）；旋转、横向缩放与大字/小字两条路径的字形轮廓都落在应有的范围
void testTextPlacement()
{
    // 复用嵌入的测试字体：A = 实心三角形（0.1..0.5 em 宽，0..0.7 em 高），
    // B = 实心方块（0.1..0.5 em 宽，0..0.6 em 高）
    const std::string ttf = buildTinyTtf();
    const std::vector<Obj> fontObjs = {
        {"<< /Type /Font /Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 66 /Widths [700 300] /FontDescriptor 7 0 R /Encoding /WinAnsiEncoding >>"}, // 5
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true},                                                                                      // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"}};                     // 7
    const std::string pageEntries = " /Resources << /Font << /F1 5 0 R >> >>";
    auto open = [&](const char *name, const std::string &media, const std::string &content,
                    Scene *sc) { return openScene(name, onePage(media, pageEntries, content, fontObjs), 1, sc); };

    // 1) 同一字形在不同位置：各画各的，颜色互不串。
    //    （曾因参考原点进了位图缓存，第二个字形被画到第一个字形的位置上）
    {
        Scene sc;
        if (!open("glyph-positions", "0 0 300 100",
                  "BT /F1 30 Tf 1 0 0 rg 20 30 Td (B) Tj ET BT /F1 30 Tf 0 0 1 rg 200 30 Td (B) Tj ET\n",
                  &sc)) {
            CHECK(false, "glyph positions: open");
        } else {
            // 30pt：B 为 12x18 像素的方块，分别位于 x 23..35 与 x 203..215（基线 y=30）
            const Rgb first = pxAtUser(sc, 29.5, 39.5), second = pxAtUser(sc, 209.5, 39.5);
            CHECK(nearRgb(first, 255, 0, 0), "glyph positions: first instance is red at its own place");
            CHECK(nearRgb(second, 0, 0, 255), "glyph positions: second instance is blue at its own place");
            CHECK(isWhite(pxAtUser(sc, 209.5, 39.5)) == false
                      && isWhite(pxAtUser(sc, 29.5, 39.5)) == false,
                  "glyph positions: both instances painted");
            // 第二个字形的位置之外（例如两字之间的空白）不应有墨
            CHECK(isWhite(pxAtUser(sc, 120.5, 39.5)), "glyph positions: nothing painted in between");
        }
    }

    // 2) 旋转 45° 的文字：字形轮廓整体旋转，面积不变。
    //    （曾是把正向渲染的位图做最近邻重采样，45° 的水印字因此支离破碎）
    {
        Scene upright, rotated;
        const bool okA = open("glyph-upright", "0 0 200 200",
                              "BT /F1 30 Tf 0 0 0 rg 1 0 0 1 100 100 Tm (B) Tj ET\n", &upright);
        const bool okB = open("glyph-rotated", "0 0 200 200",
                              "BT /F1 30 Tf 0 0 0 rg 0.707107 0.707107 -0.707107 0.707107 100 100 Tm (B) Tj ET\n",
                              &rotated);
        CHECK(okA && okB, "rotated glyph: open");
        if (okA && okB) {
            auto inkNear = [&](const Scene &sc) {
                // 统计原点附近 60x60 像素内的"实心"像素数（阈值把抗锯齿边缘折算一半）
                int solid = 0, half = 0, minX = 1 << 30, maxX = -1, minY = 1 << 30, maxY = -1;
                for (int y = 0; y < sc.buf.height(); ++y) {
                    for (int x = 0; x < sc.buf.width(); ++x) {
                        const int g = grayOf(px(sc, x, y));
                        if (g >= 250)
                            continue;
                        // 只看原点附近的像素：基线原点在视图 (100,100) 附近
                        if (std::abs(x - 100) > 40 || std::abs(y - 100) > 40)
                            continue;
                        if (g < 128)
                            ++solid;
                        else
                            ++half;
                        minX = std::min(minX, x); maxX = std::max(maxX, x);
                        minY = std::min(minY, y); maxY = std::max(maxY, y);
                    }
                }
                return std::pair<int, std::pair<int, int>>(solid * 2 + half, std::pair<int, int>(maxX - minX, maxY - minY));
            };
            const auto a = inkNear(upright), b = inkNear(rotated);
            // 正方形的墨量约 2 × 12 × 18 = 432（半像素计 1）；旋转后应基本不变
            CHECK(std::abs(a.first - 432) < 110, "rotated glyph: upright ink as expected");
            CHECK(std::abs(b.first - a.first) * 100 / a.first <= 15,
                  "rotated glyph: rotated ink matches upright (no resampling loss)");
        }
    }

    // 3) 小字与大字两条路径：字形轮廓落在应有范围（B 的方块：x 0.1..0.5 em，y 0..0.6 em）
    {
        // 小字（LCD 路径）：12pt，1 像素每 pt → em 12 像素；方块 4.8 x 7.2 像素
        Scene small;
        if (open("glyph-small", "0 0 200 120",
                 "BT /F1 12 Tf 0 0 0 rg 1 0 0 1 50 50 Tm (B) Tj ET\n", &small)) {
            // 方块 x 51.2..56.0，y 50..57.3：取内部一点 (53.5, 54.5)
            CHECK(isDark(pxAtUser(small, 53.5, 54.5)), "small glyph: inside painted");
            CHECK(isWhite(pxAtUser(small, 58.5, 54.5)), "small glyph: right of the glyph untouched");
        }
        // 大字（灰度路径）：60pt，1 像素每 pt；方块 24 x 36 像素，x 56..80，y 50..86
        Scene large;
        if (open("glyph-large", "0 0 300 200",
                 "BT /F1 60 Tf 0 0 0 rg 1 0 0 1 50 50 Tm (B) Tj ET\n", &large)) {
            CHECK(isDark(pxAtUser(large, 57.5, 51.5)), "large glyph: lower-left inside corner painted");
            CHECK(isDark(pxAtUser(large, 79.5, 85.5)), "large glyph: upper-right inside corner painted");
            CHECK(isWhite(pxAtUser(large, 54.5, 85.5)), "large glyph: left of the glyph untouched");
            CHECK(isWhite(pxAtUser(large, 82.5, 51.5)), "large glyph: right of the glyph untouched");
            CHECK(isWhite(pxAtUser(large, 68.5, 88.5)), "large glyph: above the glyph untouched");
        } else {
            CHECK(false, "large glyph: open");
        }
    }

    // 4) 横向缩放（Tz）：字形轮廓按比例变窄，位置不变
    {
        Scene narrow;
        if (open("glyph-tz", "0 0 300 200",
                 "BT /F1 60 Tf 80 Tz 0 0 0 rg 1 0 0 1 50 50 Tm (B) Tj ET\n", &narrow)) {
            // 80%：方块宽 19.2 像素，x 56..75.2
            CHECK(isDark(pxAtUser(narrow, 60.5, 51.5)), "Tz: glyph painted at the same origin");
            CHECK(isWhite(pxAtUser(narrow, 78.5, 51.5)), "Tz: glyph narrowed to 80%");
            CHECK(isDark(pxAtUser(narrow, 72.5, 51.5)), "Tz: glyph still spans most of its width");
        } else {
            CHECK(false, "Tz: open");
        }
    }
}

// 未嵌入字体：系统回退、推进量取替代字体的度量、字符码经 ToUnicode 的 CID 字体
void testSystemFonts()
{
    Scene sc;
    if (!openScene("sysfont",
                   onePage("0 0 300 200", " /Resources << /Font << /F1 5 0 R >> >>",
                           "BT /F1 12 Tf 50 150 Td (WWW) Tj ET\n",
                           {{"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"}}),
                   1, &sc)) {
        CHECK(false, "system font: open");
        return;
    }
    const TextCmd *t = firstOf<TextCmd>(sc.renderer->drawList());
    CHECK(t && t->glyphs.size() == 3, "system font: glyphs emitted");
    if (!t || t->glyphs.size() != 3)
        return;
    for (const GlyphItem &g : t->glyphs) {
        CHECK(g.font && g.font->valid(), "system font: a substitute font was found");
        CHECK(g.unicode == U'W', "system font: WinAnsi code maps to Unicode");
        const float adv = g.font->advanceEm('W', g.gid);
        CHECK(adv > 0.3f && adv < 1.6f, "system font: advance in font units, not 16.16 fixed point");
    }
    // 逐字符推进：后一个字的起点比前一个远（未缩放的推进量曾被误除以 65536）
    const float x0 = t->glyphs[0].trm.apply(Vec2(0, 0)).x;
    const float x2 = t->glyphs[2].trm.apply(Vec2(0, 0)).x;
    CHECK(x2 - x0 > 14.f, "system font: consecutive glyphs do not overlap");

    // 未嵌入的 CID 字体：字符码是原字体的字形号，须经 ToUnicode 才能查替代字体
    const std::string desc =
        "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /SimSun /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
        "/FontDescriptor << /Type /FontDescriptor /FontName /SimSun /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 /Ascent 880 /Descent -120 /CapHeight 700 >> /DW 1000 >>";
    Scene cid;
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /Type0 /BaseFont /SimSun /Encoding /Identity-H /DescendantFonts [6 0 R] /ToUnicode 7 0 R >>"}, // 5
        {desc},                                                                                                                 // 6
        {" /Type /CMap", toUnicodeCmap({{1, U'中'}, {2, U'文'}}), true}};                                                       // 7
    if (openScene("syscid", onePage("0 0 200 100", " /Resources << /Font << /F1 5 0 R >> >>",
                                    "BT /F1 20 Tf 20 40 Td <00010002> Tj ET\n", extra),
                  1, &cid)) {
        const TextCmd *ct = firstOf<TextCmd>(cid.renderer->drawList());
        CHECK(ct && ct->glyphs.size() == 2, "system cid font: glyphs emitted");
        if (ct && ct->glyphs.size() == 2) {
            CHECK(ct->glyphs[0].unicode == U'中' && ct->glyphs[1].unicode == U'文',
                  "system cid font: ToUnicode applied");
            CHECK(ct->glyphs[0].font->isCid(), "system cid font: recognised as CID");
            CHECK(ct->glyphs[0].font->valid() && ct->glyphs[0].gid != 0,
                  "system cid font: glyph looked up by Unicode in the substitute");
        }
    } else {
        CHECK(false, "system cid font: open");
    }
}

// 不足 8 位的像素（1/2/4 位图）：每行从字节边界开始，行尾补位不算进下一行
void testSubByteImageRows()
{
    const std::string stencil =
        " /Type /XObject /Subtype /Image /Width 10 /Height 2 /ImageMask true /BitsPerComponent 1 /Decode [1 0]";
    const std::string nibble =
        " /Type /XObject /Subtype /Image /Width 5 /Height 2 /ColorSpace /DeviceGray /BitsPerComponent 4";
    const std::vector<Obj> extra = {
        {stencil, std::string("\377\300\000\100", 4), true},  // 行 0 全 1；行 1 只有最右一个
        {nibble, std::string("\377\377\360\000\000\360", 6), true}}; // 每行 20 位补齐到 3 字节：行 0 全白；行 1 最右白、其余黑
    const std::string content = "0 g q 10 0 0 2 0 0 cm /Im0 Do Q q 5 0 0 2 20 0 cm /Im1 Do Q\n";
    Scene sc;
    if (!openScene("subbyte", onePage("0 0 40 10", " /Resources << /XObject << /Im0 5 0 R /Im1 6 0 R >> >>",
                                      content, extra), 1, &sc)) {
        CHECK(false, "sub-byte: open");
        return;
    }
    const Rgb black{0, 0, 0}, white{255, 255, 255};
    CHECK(nearRgb(pxAtUser(sc, 9.5, 1.5), black.r, black.g, black.b), "sub-byte: stencil top row spans the padding");
    CHECK(nearRgb(pxAtUser(sc, 9.5, 0.5), black.r, black.g, black.b), "sub-byte: stencil bottom row starts at a byte boundary");
    CHECK(nearRgb(pxAtUser(sc, 0.5, 0.5), white.r, white.g, white.b), "sub-byte: stencil bottom row leading zeros");
    CHECK(nearRgb(pxAtUser(sc, 24.5, 1.5), white.r, white.g, white.b), "sub-byte: 4-bit top row");
    CHECK(nearRgb(pxAtUser(sc, 24.5, 0.5), white.r, white.g, white.b), "sub-byte: 4-bit bottom row, last pixel");
    CHECK(nearRgb(pxAtUser(sc, 20.5, 0.5), black.r, black.g, black.b), "sub-byte: 4-bit bottom row, first pixel");
}

// ---------- CID 编码：预置 CMap、嵌入 CMap、Identity ----------
void testCidEncodings()
{
    auto codeOf = [](const CidMap &m, const uint8_t *p, size_t n, int *used) {
        uint32_t c = 0;
        *used = m.nextCode(p, n, &c);
        return c;
    };
    auto bytesOf = [](std::initializer_list<uint8_t> list) { return std::vector<uint8_t>(list); };

    // Identity：码即 CID。它的映射从 CID 0 起，CID 0 不能被当成"没有映射"
    CidMap id;
    CHECK(CidMap::predefined("Identity-H", &id), "cmap: Identity-H is predefined");
    CHECK(id.valid() && !id.vertical(), "cmap: Identity-H is horizontal");
    CHECK(id.cidOf(0x0020) == 0x20 && id.cidOf(0xABCD) == 0xABCD && id.cidOf(0x10000) == 0x10000,
          "cmap: identity maps every code to the same CID");
    int used = 0;
    const uint8_t two[] = {0x00, 0x2D, 0x01, 0x5B};
    CHECK(codeOf(id, two, 4, &used) == 0x002D && used == 2, "cmap: identity takes two bytes");
    CHECK(codeOf(id, two + 3, 1, &used) == 0x5B00 && used == 1, "cmap: odd trailing byte is padded with zero");
    CidMap idv;
    CHECK(CidMap::predefined("Identity-V", &idv) && idv.vertical() && idv.cidOf(0x002D) == 0x2D,
          "cmap: Identity-V is vertical");
    CidMap unknown;
    CHECK(!CidMap::predefined("NoSuch-CMap-H", &unknown) && !unknown.valid(), "cmap: unknown name rejected");
    CHECK(cidToUnicode(CidCollection::None, 1) == 0 && cidToUnicode(static_cast<CidCollection>(9), 1) == 0,
          "cmap: no CID → Unicode table without a collection");
    CHECK(cidCollectionFromOrdering("GB1") == CidCollection::GB1
              && cidCollectionFromOrdering("Adobe-Japan1") == CidCollection::Japan1
              && cidCollectionFromOrdering("Identity") == CidCollection::None,
          "cmap: ordering names");

    // GBK-EUC-H：单字节与双字节混排，未嵌入的字体经 CID → Unicode 取字形
    CidMap gbk;
    CHECK(CidMap::predefined("GBK-EUC-H", &gbk), "cmap: GBK-EUC-H is predefined");
    CHECK(gbk.collection() == CidCollection::GB1 && !gbk.vertical(), "cmap: GBK-EUC-H belongs to GB1");
    const std::vector<uint8_t> mark = bytesOf({0xC4, 0xDA, 0xB2, 0xBF}); // 内部
    CHECK(codeOf(gbk, mark.data(), mark.size(), &used) == 0xC4DA && used == 2, "cmap: two-byte GBK code");
    const uint32_t cid = gbk.cidOf(0xC4DA);
    CHECK(cid != 0 && cidToUnicode(CidCollection::GB1, cid) == U'内', "cmap: 内 via CID → Unicode");
    CHECK(gbk.cidOf(0xB2BF) != 0 && cidToUnicode(CidCollection::GB1, gbk.cidOf(0xB2BF)) == U'部',
          "cmap: 部 via CID → Unicode");
    const std::vector<uint8_t> ascii = bytesOf({0x41, 0x20});
    CHECK(codeOf(gbk, ascii.data(), ascii.size(), &used) == 0x41 && used == 1, "cmap: one-byte GBK code");
    CHECK(cidToUnicode(CidCollection::GB1, gbk.cidOf(0x41)) == U'A', "cmap: single-byte letters stay ASCII");
    CHECK(cidToUnicode(CidCollection::GB1, gbk.cidOf(0x20)) == U' ',
          "cmap: the space glyph is the space character, not a typographic space");
    const std::vector<uint8_t> lead = bytesOf({0x81});
    CHECK(codeOf(gbk, lead.data(), 1, &used) == 0x8100 && used == 1, "cmap: truncated two-byte code");
    CHECK(gbk.cidOf(0x0001) == 0 && gbk.cidOf(0xFFFF) == 0, "cmap: unmapped codes give CID 0");
    CidMap gbkv;
    CHECK(CidMap::predefined("GBK-EUC-V", &gbkv) && gbkv.vertical() && gbkv.cidOf(0xC4DA) == cid,
          "cmap: GBK-EUC-V inherits the mapping through usecmap");

    // 按 Unicode 取 CID 的编码
    CidMap ucs2;
    CHECK(CidMap::predefined("UniGB-UCS2-H", &ucs2) && ucs2.scheme() == CidMap::Scheme::Ucs2
              && ucs2.collection() == CidCollection::GB1,
          "cmap: UniGB-UCS2-H is Unicode keyed");
    CHECK(ucs2.cidOf(U'中') != 0 && ucs2.cidOf(0x0020) != 0, "cmap: UCS2 code is the scalar");
    CidMap utf32, utf8;
    CHECK(CidMap::predefined("UniJIS-UTF32-H", &utf32) && CidMap::predefined("UniJIS-UTF8-H", &utf8),
          "cmap: UTF32 and UTF8 CMaps are predefined");
    CHECK(utf8.scheme() == CidMap::Scheme::Utf8 && utf32.scheme() == CidMap::Scheme::Utf32,
          "cmap: UTF8 and UTF32 take codes by Unicode form");
    const std::vector<uint8_t> day = bytesOf({0xE6, 0x97, 0xA5, 0x41}); // 日 A
    CHECK(codeOf(utf8, day.data(), day.size(), &used) == U'日' && used == 3, "cmap: UTF-8 sequence");
    CHECK(utf8.cidOf(U'日') == utf32.cidOf(U'日') && cidToUnicode(CidCollection::Japan1, utf8.cidOf(U'日')) == U'日',
          "cmap: UTF8 name resolves to the UTF32 table");
    const std::vector<uint8_t> bad = bytesOf({0xFF, 0xE6, 0x97});
    CHECK(codeOf(utf8, bad.data(), 3, &used) == 0xFF && used == 1, "cmap: invalid UTF-8 byte");
    CHECK(codeOf(utf8, bad.data() + 1, 2, &used) == 0xE6 && used == 1, "cmap: truncated UTF-8 sequence");
    const std::vector<uint8_t> utf16 = bytesOf({0xD8, 0x40, 0xDC, 0x00, 0x00, 0x41, 0xD8, 0x40, 0x00, 0x42});
    CidMap u16;
    CHECK(CidMap::predefined("UniJIS-UTF16-H", &u16) && u16.scheme() == CidMap::Scheme::Utf16,
          "cmap: UniJIS-UTF16-H is predefined");
    CHECK(codeOf(u16, utf16.data(), utf16.size(), &used) == 0x20000 && used == 4, "cmap: UTF-16 surrogate pair");
    CHECK(codeOf(u16, utf16.data() + 4, 6, &used) == 0x41 && used == 2, "cmap: UTF-16 two-byte code");
    CHECK(codeOf(u16, utf16.data() + 6, 4, &used) == 0xD840 && used == 2, "cmap: lone high surrogate");
    CidMap sjis, big5, uhc;
    const std::vector<uint8_t> kanji = bytesOf({0x93, 0xFA});
    CHECK(CidMap::predefined("90ms-RKSJ-H", &sjis) && codeOf(sjis, kanji.data(), 2, &used) == 0x93FA
              && cidToUnicode(CidCollection::Japan1, sjis.cidOf(0x93FA)) == U'日',
          "cmap: Shift-JIS code → 日");
    const std::vector<uint8_t> zhong = bytesOf({0xA4, 0xA4});
    CHECK(CidMap::predefined("ETen-B5-H", &big5)
              && codeOf(big5, zhong.data(), 2, &used) == 0xA4A4 && used == 2
              && cidToUnicode(CidCollection::CNS1, big5.cidOf(0xA4A4)) == U'中',
          "cmap: Big5 code → 中");
    CHECK(CidMap::predefined("KSCms-UHC-HW-H", &uhc) && cidToUnicode(CidCollection::Korea1, uhc.cidOf(0xC7D1)) == U'한',
          "cmap: UHC code → 한");

    // 嵌入的 CMap 流：后出现的映射覆盖先出现的；码空间决定每个码的字节数
    const std::string embedded =
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) /Supplement 2 >> def\n"
        "/WMode 0 def\n"
        "2 begincodespacerange\n<00> <80>\n<8140> <FEFE>\nendcodespacerange\n"
        "2 begincidrange\n<8140> <81FF> 100\n<8180> <8180> 500\nendcidrange\n"
        "1 begincidchar\n<41> 77\nendcidchar\nendcmap\n";
    CidMap emb;
    CHECK(CidMap::parse(embedded, &emb) && emb.valid() && emb.collection() == CidCollection::GB1 && !emb.vertical(),
          "cmap: embedded CMap parsed");
    CHECK(emb.cidOf(0x8140) == 100 && emb.cidOf(0x817F) == 163 && emb.cidOf(0x8181) == 165,
          "cmap: cidrange is linear");
    CHECK(emb.cidOf(0x8180) == 500, "cmap: a later mapping overrides an earlier one");
    CHECK(emb.cidOf(0x41) == 77 && emb.cidOf(0x0042) == 0 && emb.cidOf(0x8200) == 0, "cmap: cidchar and unmapped codes");
    const std::vector<uint8_t> mixed = bytesOf({0x81, 0x40, 0x41, 0x81});
    CHECK(codeOf(emb, mixed.data(), 4, &used) == 0x8140 && used == 2, "cmap: embedded two-byte code");
    CHECK(codeOf(emb, mixed.data() + 2, 2, &used) == 0x41 && used == 1, "cmap: embedded one-byte code");
    CHECK(codeOf(emb, mixed.data() + 3, 1, &used) == 0x8100 && used == 1, "cmap: embedded truncated code");

    // usecmap：自己没定义的码位问预置 CMap，映射到 CID 0 的条目取消它
    const std::string derived =
        "/GBK-EUC-H usecmap\n"
        "2 begincidrange\n<C4DA> <C4DA> 999\n<B2BF> <B2BF> 0\nendcidrange\nendcmap\n";
    CidMap use;
    CHECK(CidMap::parse(derived, &use) && use.collection() == CidCollection::GB1, "cmap: embedded CMap with usecmap");
    CHECK(use.cidOf(0xC4DA) == 999, "cmap: own mapping wins over the referenced CMap");
    CHECK(use.cidOf(0xB2BF) == 0, "cmap: mapping to CID 0 cancels the referenced mapping");
    CHECK(use.cidOf(0xD7CA) == gbk.cidOf(0xD7CA) && use.cidOf(0xD7CA) != 0, "cmap: other codes come from the referenced CMap");
    CidMap junk;
    CHECK(!CidMap::parse("% nothing here\n", &junk), "cmap: empty CMap stream rejected");
    CidMap vertical;
    CHECK(CidMap::parse("/WMode 1 def\n1 begincidrange\n<0000> <FFFF> 0\nendcidrange\n", &vertical) && vertical.vertical(),
          "cmap: /WMode 1 marks vertical writing");

    // 字体层：GBK-EUC-H 的未嵌入字体按编码取码、按 /W 取宽度
    const std::string desc =
        "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /SimSun /CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) /Supplement 2 >> "
        "/FontDescriptor << /Type /FontDescriptor /FontName /SimSun /Flags 4 /FontBBox [0 -200 1000 900] /ItalicAngle 0 /Ascent 880 /Descent -120 /CapHeight 700 >> "
        "/DW 1000 /W [7716 [500] 2877 [600] 1158 [600]] >>";
    const std::vector<Obj> gbkObjs = {
        {"<< /Type /Font /Subtype /Type0 /BaseFont /SimSun /Encoding /GBK-EUC-H /DescendantFonts [6 0 R] >>"}, // 5
        {desc}};                                                                                            // 6
    Scene sc;
    if (!openScene("cidgbk", onePage("0 0 200 100", " /Resources << /Font << /F1 5 0 R >> >>",
                                     "BT /F1 20 Tf 20 40 Td <C4DAB2BF2041> Tj ET\n", gbkObjs),
                   1, &sc)) {
        CHECK(false, "cmap font: open");
        return;
    }
    const TextCmd *t = firstOf<TextCmd>(sc.renderer->drawList());
    CHECK(t && t->glyphs.size() == 4, "cmap font: one glyph per code, single- and two-byte mixed");
    if (!t || t->glyphs.size() != 4)
        return;
    CHECK(t->glyphs[0].code == 0xC4DA && t->glyphs[1].code == 0xB2BF && t->glyphs[2].code == 0x20
              && t->glyphs[3].code == 0x41,
          "cmap font: codes follow the CMap");
    CHECK(t->glyphs[0].unicode == U'内' && t->glyphs[1].unicode == U'部' && t->glyphs[2].unicode == U' '
              && t->glyphs[3].unicode == U'A',
          "cmap font: Unicode via the collection table");
    CHECK(std::fabs(t->glyphs[0].advanceEm - 0.6f) < 1e-6f && std::fabs(t->glyphs[2].advanceEm - 0.5f) < 1e-6f
              && std::fabs(t->glyphs[3].advanceEm - 1.f) < 1e-6f,
          "cmap font: /W widths are looked up by CID");
    CHECK(t->glyphs[3].gid != 0 && t->glyphs[3].font->valid(), "cmap font: glyph taken from the system font by Unicode");
    // 字形按宽度依次排开：内部 两个字各 12pt，空格 10pt
    const float x0 = t->glyphs[0].trm.apply(Vec2(0, 0)).x;
    CHECK(std::fabs(t->glyphs[1].trm.apply(Vec2(0, 0)).x - x0 - 12.f) < 1e-4f
              && std::fabs(t->glyphs[2].trm.apply(Vec2(0, 0)).x - x0 - 24.f) < 1e-4f
              && std::fabs(t->glyphs[3].trm.apply(Vec2(0, 0)).x - x0 - 34.f) < 1e-4f,
          "cmap font: advances place the glyphs");

    // Identity：宽度同样按 CID 查 /W（曾经全部算成 CID 0）
    const std::string idDesc =
        "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /SimSun /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
        "/FontDescriptor << /Type /FontDescriptor /FontName /SimSun /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 /Ascent 880 /Descent -120 /CapHeight 700 >> "
        "/DW 1000 /W [1 [400] 3 [700]] >>";
    const std::vector<Obj> idObjs = {
        {"<< /Type /Font /Subtype /Type0 /BaseFont /SimSun /Encoding /Identity-H /DescendantFonts [6 0 R] /ToUnicode 7 0 R >>"}, // 5
        {idDesc},                                                                                                                 // 6
        {" /Type /CMap", toUnicodeCmap({{1, U'中'}, {2, U'文'}, {3, U'字'}}), true}};                                              // 7
    Scene si;
    if (!openScene("cididentity", onePage("0 0 200 100", " /Resources << /Font << /F1 5 0 R >> >>",
                                          "BT /F1 20 Tf 20 40 Td <000100020003> Tj ET\n", idObjs),
                   1, &si)) {
        CHECK(false, "identity font: open");
        return;
    }
    const TextCmd *it = firstOf<TextCmd>(si.renderer->drawList());
    CHECK(it && it->glyphs.size() == 3, "identity font: glyphs emitted");
    if (!it || it->glyphs.size() != 3)
        return;
    CHECK(it->glyphs[0].unicode == U'中' && it->glyphs[1].unicode == U'文' && it->glyphs[2].unicode == U'字',
          "identity font: ToUnicode applied");
    CHECK(std::fabs(it->glyphs[0].advanceEm - 0.4f) < 1e-6f && std::fabs(it->glyphs[1].advanceEm - 1.f) < 1e-6f
              && std::fabs(it->glyphs[2].advanceEm - 0.7f) < 1e-6f,
          "identity font: /W widths are looked up by CID");
}

// ---------- 坐标与切片 ----------

// 切片渲染与整页渲染逐像素一致
void testSliceRendering()
{
    const std::string content =
        "0 0 1 rg 0 0 300 200 re f 1 1 0 rg 10.3 20.7 120.5 90.5 re f "
        "0 0 0 RG 3 w 5 5 m 290 190 l S 1 0 0 rg 150 100 m 150 190 290 190 290 100 c f "
        "1 0 1 rg 200 20 60.5 60.5 re f 0.5 w 0 0 0 RG 10 190 m 290 10 l S\n";
    Scene sc;
    if (!openScene("slice", onePage("0 0 300 200", "", content), 2, &sc)) {
        CHECK(false, "slice: open");
        return;
    }
    const int W = sc.buf.width(), H = sc.buf.height();
    const int slices[][4] = {{0, 0, W / 2, H / 2}, {W / 2, 0, W - W / 2, H / 2},
                             {0, H / 2, W / 2, H - H / 2}, {W / 2, H / 2, W - W / 2, H - H / 2},
                             {151, 67, 137, 211}, {W - 33, H - 21, 33, 21}};
    for (const auto &s : slices) {
        PixelBuffer part;
        part.allocate(s[2], s[3]);
        sc.renderer->render(part, W, H, s[0], s[1]);
        size_t diff = 0;
        for (int y = 0; y < s[3]; ++y) {
            for (int x = 0; x < s[2]; ++x) {
                const uint32_t a = part.pixel(x, y), b = sc.buf.pixel(x + s[0], y + s[1]);
                if (std::abs(int((a >> 16) & 255) - int((b >> 16) & 255)) > 1
                    || std::abs(int((a >> 8) & 255) - int((b >> 8) & 255)) > 1
                    || std::abs(int(a & 255) - int(b & 255)) > 1)
                    ++diff;
            }
        }
        CHECK(diff == 0, "slice: matches the full-page render");
    }
}

// /Rotate 0/90/180/270 配非原点 /CropBox：视图尺寸、裁剪框角点、往变换换、内容落点
void testRotationAndCrop()
{
    struct Case {
        int rotate;
        double viewW, viewH;
        Vec2 originCorner;  // 映射到视图原点的用户空间角点
        int redX, redY;     // 红色方块（用户空间 10,145 - 60,190）应出现的视图像素
    };
    const Case cases[] = {
        {0, 220, 140, Vec2(40, 170), 20, 40},
        {90, 140, 220, Vec2(40, 30), 250, 20},
        {180, 220, 140, Vec2(260, 30), 420, 250}, // view.x = r − x，view.y = y − b：右下
        {270, 140, 220, Vec2(260, 170), 20, 420},
    };
    for (const Case &c : cases) {
        Scene sc;
        const std::string entries = " /CropBox [40 30 260 170] /Rotate " + std::to_string(c.rotate);
        if (!openScene("rot" + std::to_string(c.rotate),
                       onePage("0 0 300 200", entries, "1 0 0 rg 10 145 50 45 re f\n"), 2, &sc)) {
            CHECK(false, "rotation: open");
            continue;
        }
        PageRenderer &r = *sc.renderer;
        CHECK(std::fabs(r.viewWidthPt() - c.viewW) < 1e-6
                  && std::fabs(r.viewHeightPt() - c.viewH) < 1e-6,
              "rotation: view size follows CropBox and /Rotate");
        const Area o = r.userToView(Area(c.originCorner.x, c.originCorner.y, c.originCorner.x, c.originCorner.y), 1, 1);
        CHECK(std::fabs(o.l) < 1e-3 && std::fabs(o.t) < 1e-3, "rotation: crop corner is the view origin");
        const Area far = r.userToView(Area(40, 170, 260, 30), 1, 1);
        // 视图约定：t 为上沿、b 为下沿（t < b）
        CHECK(std::fabs(far.l) < 1e-3 && std::fabs(far.t) < 1e-3 && std::fabs(far.r - c.viewW) < 1e-3
                  && std::fabs(far.b - c.viewH) < 1e-3 && far.t < far.b,
              "rotation: crop box covers the whole view");
        // 往返：用户空间矩形 → 视图 → 用户空间
        const Area round = r.viewToUser(r.userToView(Area(50, 160, 240, 100), 1, 1), 1, 1);
        CHECK(std::fabs(round.l - 50) < 1e-3 && std::fabs(round.r - 240) < 1e-3
                  && std::fabs(round.t - 160) < 1e-3 && std::fabs(round.b - 100) < 1e-3,
              "rotation: userToView / viewToUser round trip");
        CHECK(nearRgb(px(sc, c.redX, c.redY), 255, 0, 0), "rotation: content lands on the right spot");
    }
}

// 图片对象包围盒：与整页渲染对齐、裁到视图内、含透明度组内的图片、不含软蒙版组里的
void testImageBounds()
{
    const std::string image = " /Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8";
    const std::vector<Obj> extra = {
        {image, std::string("\200", 1), true},                                                                              // 5 Im0
        {image, std::string("\200", 1), true},                                                                              // 6 Im1
        {" /Type /XObject /Subtype /Form /BBox [0 0 400 300] /Group << /S /Transparency /CS /DeviceRGB >> /Resources << /XObject << /Im0 5 0 R >> >>",
         "q 50 0 0 50 0 250 cm /Im0 Do Q\n", true},                                                                          // 7 Fm0
        {" /Type /XObject /Subtype /Form /BBox [0 0 400 300] /Group << /S /Transparency /CS /DeviceGray >> /Resources << /XObject << /Im0 5 0 R >> >>",
         "q 400 0 0 300 0 0 cm /Im0 Do Q\n", true},                                                                          // 8 mask group
        {"<< /Type /ExtGState /SMask << /S /Luminosity /G 8 0 R >> >>"},                                                    // 9 GS0
        {"<< /Type /ExtGState /SMask /None >>"}};                                                                            // 10 GS1
    const std::string content =
        "q 200 0 0 100 100 100 cm /Im0 Do Q q 100 0 0 100 350 -20 cm /Im1 Do Q "
        "/GS0 gs 0 0 0 RG 0 0 0 RG 0 w 0 0 m 1 1 l S /GS1 gs /Fm0 Do\n";
    Scene sc;
    if (!openScene("imagebounds",
                   onePage("0 0 400 300",
                           " /Resources << /XObject << /Im0 5 0 R /Im1 6 0 R /Fm0 7 0 R >> /ExtGState << /GS0 9 0 R /GS1 10 0 R >> >>",
                           content, extra),
                   1, &sc)) {
        CHECK(false, "image bounds: open");
        return;
    }
    const std::vector<Area> rects = sc.renderer->imageBounds(sc.buf.width(), sc.buf.height());
    CHECK(rects.size() == 3, "image bounds: three visible images (soft-mask group excluded)");
    auto has = [&](float l, float t, float r, float b) {
        for (const Area &a : rects) {
            if (std::fabs(a.l - l) <= 0.51f && std::fabs(a.t - t) <= 0.51f
                && std::fabs(a.r - r) <= 0.51f && std::fabs(a.b - b) <= 0.51f)
                return true;
        }
        return false;
    };
    CHECK(has(100, 100, 300, 200), "image bounds: plain image");
    CHECK(has(350, 220, 400, 300), "image bounds: clipped to the view");
    CHECK(has(0, 0, 50, 50), "image bounds: image inside a transparency group");
}

// ---------- 描边与细线填充 ----------

void testStrokes()
{
    const std::string content =
        // 闭合描边：s 先闭合子路径，斜边也要画出来
        "2 w 0 0 0 RG 20 20 m 60 20 l 20 60 l s "
        "2 w 120 20 m 160 20 l 120 60 l S "
        // 0 宽度：设备分辨率下最细的线（1 像素）
        "0 w 10 150 m 390 150 l S "
        // 细的轴对齐线：满色的 1 像素
        "0.25 w 0.235 G 10 100.3 m 390 100.3 l S "
        // 虚线与相位
        "1 w 0 G [10 10] 0 d 0 50 m 200 50 l S [10 10] 5 d 0 30 m 200 30 l S [] 0 d "
        // 线帽
        "10 w 1 J 100 200 m 120 200 l S 10 w 0 J 100 230 m 120 230 l S "
        // 拐角：斜接在限制内伸出尖角；斜切与超出限制时不伸
        "8 w 0 j 50 100 m 70 150 l 90 100 l S 8 w 2 j 150 100 m 170 150 l 190 100 l S "
        "8 w 0 j 2 M 250 100 m 270 150 l 290 100 l S\n";
    Scene sc;
    if (!openScene("strokes", onePage("0 0 400 300", "", content), 1, &sc)) {
        CHECK(false, "strokes: open");
        return;
    }
    // 闭合边是 (20,60)→(20,20) 的竖边：中点 (20,40) → 设备 (20,260)
    CHECK(isDark(px(sc, 20, 260)), "stroke: s closes the subpath (closing edge drawn)");
    CHECK(isDark(px(sc, 40, 260)), "stroke: s still draws the legs");
    // 对照路径（S）：闭合边 (120,60)→(120,20) 不画，斜边照画
    CHECK(isWhite(px(sc, 120, 260)), "stroke: S leaves the subpath open");
    CHECK(isDark(px(sc, 140, 260)), "stroke: S draws the legs");
    CHECK(isDark(px(sc, 200, 150)), "stroke: zero width is a 1 pixel line");
    CHECK(isWhite(px(sc, 200, 149)) && isWhite(px(sc, 200, 151)), "stroke: hairline is one row");
    CHECK(std::abs(grayOf(px(sc, 200, 199)) - 60) <= 3, "stroke: thin axis-aligned line at full colour");
    CHECK(isWhite(px(sc, 200, 198)) && isWhite(px(sc, 200, 200)), "stroke: thin line snapped to one row");
    CHECK(isDark(px(sc, 5, 250)) && isWhite(px(sc, 15, 250)) && isDark(px(sc, 25, 250)),
          "stroke: dash pattern");
    CHECK(isDark(px(sc, 2, 270)) && isWhite(px(sc, 10, 270)) && isDark(px(sc, 20, 270)),
          "stroke: dash phase");
    CHECK(isDark(px(sc, 95, 100)), "stroke: round cap extends past the end point");
    CHECK(isWhite(px(sc, 95, 70)), "stroke: butt cap does not extend");
    CHECK(isDark(px(sc, 70, 142)), "stroke: miter join reaches the apex tip");
    CHECK(isWhite(px(sc, 170, 142)), "stroke: bevel join stays inside");
    CHECK(isWhite(px(sc, 270, 142)), "stroke: miter beyond the limit falls back to bevel");
}

// 文字渲染模式（Tr）：0 填充、1 描边、2 填充并描边、3 不画、4–7 另加文字剪裁。
// TrueType 字形 B 是 (100..500) x (0..600) 的方框；Type3 字形是 (100..900)² 的方框
void testTextRenderModes()
{
    const std::string ttf = buildTinyTtf();
    const std::string glyph = "100 100 800 800 d1 0 0 1 rg 100 100 m 900 100 l 900 900 l 100 900 l h f\n";
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 66 /Widths [700 300] /FontDescriptor 7 0 R /Encoding /WinAnsiEncoding >>"}, // 5
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true},                                                                                      // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"},                       // 7
        {"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] /CharProcs 9 0 R /Encoding << /Type /Encoding /Differences [65 /A] >> /FirstChar 65 /LastChar 65 /Widths [1000] >>"}, // 8
        {"<< /A 10 0 R >>"},                                                                                                                                                                             // 9
        {"", glyph, true},                                                                                                                                                                                 // 10
    };
    const std::string content =
        "BT 0 Tr /F1 40 Tf 1 0 0 1 20 200 Tm (B) Tj ET "
        "BT 1 Tr 2 w 1 0 0 1 60 200 Tm (B) Tj ET "
        "BT 2 Tr 2 w 1 0 0 rg 0 G 1 0 0 1 100 200 Tm (B) Tj ET "
        "BT 3 Tr 0 g 1 0 0 1 140 200 Tm (B) Tj ET "
        "q BT 7 Tr 1 0 0 1 180 200 Tm (B) Tj ET 0 0 1 rg 170 190 60 50 re f Q "
        "q 0 g BT 4 Tr 1 0 0 1 20 60 Tm (B) Tj ET 0 0 1 rg 10 50 60 50 re f Q "
        "0 1 0 rg 10 50 10 50 re f "
        "BT /F2 40 Tf 0 Tr 1 0 0 1 240 200 Tm (A) Tj ET "
        "BT /F2 40 Tf 3 Tr 1 0 0 1 280 200 Tm (A) Tj ET "
        "BT /F2 40 Tf 0 G 50 w 1 Tr 1 0 0 1 240 120 Tm (A) Tj ET "
        "q BT /F2 40 Tf 7 Tr 1 0 0 1 320 120 Tm (A) Tj ET 0 1 0 rg 310 110 60 60 re f Q\n";
    Scene sc;
    if (!openScene("textrender",
                   onePage("0 0 400 300",
                           " /Resources << /Font << /F1 5 0 R /F2 8 0 R >> >>", content, extra),
                   1, &sc)) {
        CHECK(false, "text render: open");
        return;
    }

    // 0：填充——方框内部着色
    CHECK(isDark(pxAtUser(sc, 32.5, 212.5)), "text render 0: filled glyph is solid");
    // 1：只描边——内部留白，轮廓上宽 2 的边线着色
    CHECK(isWhite(pxAtUser(sc, 72.5, 212.5)), "text render 1: stroke leaves the inside empty");
    CHECK(isDark(pxAtUser(sc, 64.5, 212.5)), "text render 1: left outline stroked");
    CHECK(isDark(pxAtUser(sc, 72.5, 224.5)), "text render 1: top outline stroked");
    // 2：先填充后描边——内部是填充色，轮廓上是描边色
    CHECK(nearRgb(pxAtUser(sc, 112.5, 212.5), 255, 0, 0), "text render 2: inside keeps the fill colour");
    CHECK(isDark(pxAtUser(sc, 104.5, 212.5)), "text render 2: outline stroked over the fill");
    // 3：不画
    CHECK(isWhite(pxAtUser(sc, 152.5, 212.5)), "text render 3: nothing painted");
    // 7：只剪裁——其后的矩形只在字形范围内着色（字形占 x 184..200、y 200..224）；
    // 剪裁持续到 Q
    CHECK(nearRgb(pxAtUser(sc, 192.5, 212.5), 0, 0, 255), "text render 7: later painting lands in the glyphs");
    CHECK(isWhite(pxAtUser(sc, 182.5, 212.5)), "text render 7: painting outside the glyphs clipped");
    CHECK(isWhite(pxAtUser(sc, 192.5, 198.5)), "text render 7: clip limited to the glyph height");
    // 4：填充 + 剪裁——蓝矩形只落进字形（x 24..40、y 60..84）；Q 之后剪裁失效，绿矩形照常着色
    CHECK(nearRgb(pxAtUser(sc, 32.5, 72.5), 0, 0, 255), "text render 4: painting lands inside the glyphs");
    CHECK(isWhite(pxAtUser(sc, 55.5, 72.5)), "text render 4: painting outside the glyphs clipped");
    CHECK(nearRgb(pxAtUser(sc, 12.5, 72.5), 0, 255, 0), "text render 4: clip released by Q");

    // Type3：字形过程的画法跟随文字渲染模式
    CHECK(nearRgb(pxAtUser(sc, 250.5, 212.5), 0, 0, 255), "text render 0 (Type3): glyph procedure filled");
    CHECK(isWhite(pxAtUser(sc, 292.5, 212.5)), "text render 3 (Type3): glyph procedure not painted");
    CHECK(isWhite(pxAtUser(sc, 250.5, 132.5)), "text render 1 (Type3): glyph procedure stroked, inside empty");
    CHECK(isDark(pxAtUser(sc, 244.5, 132.5)), "text render 1 (Type3): glyph procedure outline stroked");
    // 7（Type3）：按字形 d1 给出的包围盒剪裁（x 324..356、y 124..156）
    CHECK(nearRgb(pxAtUser(sc, 338.5, 138.5), 0, 255, 0), "text render 7 (Type3): inside the glyph box");
    CHECK(isWhite(pxAtUser(sc, 322.5, 138.5)), "text render 7 (Type3): outside the glyph box clipped");

    // 绘制列表：各文字命令的画法、描边命令、文字剪裁的进出
    const DrawList *dl = sc.renderer->drawList();
    std::vector<const TextCmd *> texts;
    std::vector<int> kinds; // 0 其它，1 ClipPush，2 ClipPop
    for (const auto &c : dl->items) {
        if (auto *t = dynamic_cast<const TextCmd *>(c.get()))
            texts.push_back(t);
        kinds.push_back(dynamic_cast<const ClipPushCmd *>(c.get()) ? 1
                        : dynamic_cast<const ClipPopCmd *>(c.get()) ? 2 : 0);
    }
    CHECK(texts.size() == 10, "text render: ten text objects");
    if (texts.size() != 10)
        return;
    const int want[] = {0, 1, 2, 3, 3, 0, 0, 3, 1, 3};
    bool modesOk = true;
    for (int i = 0; i < 10; ++i)
        modesOk = modesOk && texts[static_cast<size_t>(i)]->render == want[i];
    CHECK(modesOk, "text render: paint kind recorded per text object");
    CHECK(!texts[0]->stroke && !texts[5]->stroke && !texts[3]->stroke,
          "text render: no stroke for fill / clip / invisible");
    CHECK(texts[1]->stroke && texts[1]->stroke->width == 2.f && texts[1]->stroke->path.size() == 1
              && texts[1]->stroke->closed.size() == 1 && texts[1]->stroke->closed[0] == 1,
          "text render: stroked text carries its closed outline and line width");
    CHECK(texts[2]->stroke && isDark(Rgb{texts[2]->stroke->color.r, texts[2]->stroke->color.g,
                                         texts[2]->stroke->color.b}),
          "text render: fill+stroke uses the stroke colour for the outline");
    if (texts[1]->stroke && !texts[1]->stroke->path.empty()) {
        // 轮廓已变换到用户空间：字形 B 占 x 64..80、y 200..224
        Area box = Area::invalid();
        for (const Vec2 &p : texts[1]->stroke->path.front())
            box.expandTo(p);
        CHECK(std::fabs(box.l - 64) < 0.05 && std::fabs(box.r - 80) < 0.05
                  && std::fabs(box.b - 200) < 0.05 && std::fabs(box.t - 224) < 0.05,
              "text render: outline stored in user space");
    }
    CHECK(std::count(kinds.begin(), kinds.end(), 1) == 3, "text render: three text clips pushed");
    CHECK(std::count(kinds.begin(), kinds.end(), 2) == 3, "text render: clips of the three q blocks popped");

    // 不可见文字仍在文本层里（扫描件的 OCR 文字层靠它搜索、选取）
    const TextFlow *flow = sc.renderer->textFlow();
    CHECK(flow && std::count(flow->text().begin(), flow->text().end(), U'B') == 6
              && std::count(flow->text().begin(), flow->text().end(), U'A') == 4,
          "text render: invisible text stays in the text layer");
}

// 从右向左的文字（阿拉伯文一类）：文本层给出阅读顺序的普通字母。
// 三种字体字典共用一个字体程序，只以 ToUnicode 区分：F1 码位 41→ا、42→ﺏ（词首形式），
// F2 41→H、42→i，F3 41→2、42→4。每行的内容流按制作工具的两种写法各出一种
std::string toUnicodeCmap(const std::string &hex1, const std::string &hex2)
{
    return "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n/CMapName /U def\n"
           "/CMapType 2 def\n1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
           "2 beginbfchar\n<41> <" + hex1 + ">\n<42> <" + hex2 + ">\nendbfchar\nendcmap\n"
           "CMapName currentdict /CMap defineresource pop\nend\nend\n";
}

void testRightToLeft()
{
    const std::string ttf = buildTinyTtf();
    const std::string fontDict = "/Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 66 /Widths [700 300] "
                                 "/FontDescriptor 7 0 R /Encoding /WinAnsiEncoding";
    const std::vector<Obj> extra = {
        {"<< /Type /Font " + fontDict + " /ToUnicode 10 0 R >>"},  // 5  F1 阿拉伯文
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true}, // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"}, // 7
        {"<< /Type /Font " + fontDict + " /ToUnicode 11 0 R >>"},  // 8  F2 拉丁文
        {"<< /Type /Font " + fontDict + " /ToUnicode 12 0 R >>"},  // 9  F3 数字
        {"", toUnicodeCmap("0627", "FE91"), true},                 // 10
        {"", toUnicodeCmap("0048", "0069"), true},                 // 11
        {"", toUnicodeCmap("0032", "0034"), true},                 // 12
    };
    const std::string content =
        // 右起的行，内容流按视觉顺序从左到右写（本样本库里的阿拉伯文就是这种写法）：
        // 左边的词在 x 120（ﺏ 在 120、ا 在 126），右边的词在 x 200（ا 在 200、ﺏ 在 214）
        "BT /F1 20 Tf 1 0 0 1 120 200 Tm (BA) Tj 1 0 0 1 200 200 Tm (AB) Tj ET "
        // 左起的行，中间夹一个右起的词（x 120：ﺏ 在 120、ا 在 126）
        "BT /F2 20 Tf 1 0 0 1 40 150 Tm (AB) Tj ET "
        "BT /F1 20 Tf 1 0 0 1 120 150 Tm (BA) Tj ET "
        // 右起的行，夹着拉丁文词和数字：内容流按阅读顺序写（最右的词最先出现）
        "BT /F1 20 Tf 1 0 0 1 240 100 Tm (BA) Tj ET "
        "BT /F2 20 Tf 1 0 0 1 140 100 Tm (AB) Tj ET "
        "BT /F3 20 Tf 1 0 0 1 60 100 Tm (AB) Tj ET\n";
    Scene sc;
    if (!openScene("rtl",
                   onePage("0 0 400 300",
                           " /Resources << /Font << /F1 5 0 R /F2 8 0 R /F3 9 0 R >> >>", content, extra),
                   1, &sc)) {
        CHECK(false, "rtl: open");
        return;
    }
    const TextFlow *flow = sc.renderer->textFlow();
    if (!flow) {
        CHECK(false, "rtl: text flow");
        return;
    }
    const std::u32string want = U"با اب\r\nHi اب\r\nاب Hi 24";
    CHECK(flow->text() == want, "rtl: text in reading order with plain letters");
    if (flow->text() != want) {
        std::string got;
        for (char32_t c : flow->text()) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%04X ", static_cast<unsigned>(c));
            got += buf;
        }
        std::printf("   got: %s\n", got.c_str());
    }
    // 选区跟着字符走：右起行的第一个词是右边那个（ا 在 x 200、ﺏ 在 x 214，
    // 字形墨迹各占 em 的 0.1–0.5），并集在 x 202..224
    const std::vector<Area> rects = flow->charRects(0, 2, true);
    CHECK(rects.size() == 1 && std::fabs(rects[0].l - 202) < 0.5 && std::fabs(rects[0].r - 224) < 0.5,
          "rtl: selection covers the right-hand word");
    // 搜索：按敲进去的普通字母匹配（每行各一处）
    const std::vector<TextFlow::Hit> hits = flow->search(U"اب", false, false);
    CHECK(hits.size() == 3, "rtl: search matches every word");
    const std::vector<TextFlow::Hit> latin = flow->search(U"Hi", false, false);
    CHECK(latin.size() == 2 && latin[0].start > 0 && flow->textFrom(latin[0].start, 2) == U"Hi"
              && flow->textFrom(latin[1].start, 2) == U"Hi",
          "rtl: Latin word and digits keep their order inside right-to-left lines");
}

// ToUnicode 缺失或把字形映射到非字符的嵌入字体：按字形在字体程序的 Unicode 字符表里
// 反查出字符。Type0 / Identity-H 的 CID 字体，CID 即字形号（1 = A、2 = B）
void testGlyphUnicodeFallback()
{
    const std::string ttf = buildTinyTtf();
    const std::string head = "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
                             "/CMapName /U def\n/CMapType 2 def\n1 begincodespacerange\n<0000> <FFFF>\n"
                             "endcodespacerange\n";
    // 每个码位单独一条区间，一律映到 U+FFFF（样本库里见过这种写法）
    const std::string garbage = head + "2 beginbfrange\n<0001> <0001> <FFFF>\n<0002> <0002> <FFFF>\n"
                                       "endbfrange\nendcmap\n"
                                       "CMapName currentdict /CMap defineresource pop\nend\nend\n";
    const std::string honest = head + "2 beginbfchar\n<0001> <0058>\n<0002> <0059>\nendbfchar\nendcmap\n"
                                      "CMapName currentdict /CMap defineresource pop\nend\nend\n";
    auto fontObjects = [&ttf](const std::string *toUnicodeText) {
        const std::string tu = toUnicodeText ? " /ToUnicode 9 0 R" : "";
        const std::string descendant = "/Type /Font /Subtype /CIDFontType2 /BaseFont /TinyTest "
                                       "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
                                       "/FontDescriptor 7 0 R /DW 1000 /CIDToGIDMap /Identity";
        return std::vector<Obj>{
            {"<< /Type /Font /Subtype /Type0 /BaseFont /TinyTest /Encoding /Identity-H /DescendantFonts [8 0 R]"
             + tu + " >>"},                                                           // 5
            {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true}, // 6
            {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 4 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"}, // 7
            {"<< " + descendant + " >>"},                                             // 8
            {"", toUnicodeText ? *toUnicodeText : std::string(), true},               // 9
        };
    };
    const std::string content = "BT /F1 12 Tf 20 100 Td <00010002> Tj ET\n";
    const std::string resources = " /Resources << /Font << /F1 5 0 R >> >>";

    // 没有 ToUnicode
    Scene none;
    if (!openScene("glyphuni-none", onePage("0 0 200 100", resources, content, fontObjects(nullptr)), 1,
                   &none)) {
        CHECK(false, "glyph unicode: open (no ToUnicode)");
        return;
    }
    CHECK(none.renderer->textFlow() && none.renderer->textFlow()->text() == U"AB",
          "glyph unicode: characters recovered from the font's Unicode cmap");

    // ToUnicode 把码位都映到 U+FFFF
    Scene junk;
    if (!openScene("glyphuni-junk", onePage("0 0 200 100", resources, content, fontObjects(&garbage)), 1,
                   &junk)) {
        CHECK(false, "glyph unicode: open (garbage ToUnicode)");
        return;
    }
    CHECK(junk.renderer->textFlow() && junk.renderer->textFlow()->text() == U"AB",
          "glyph unicode: mappings to non-characters are ignored");

    // bfrange 的数组形式，'[' 与首元素、']' 与末元素之间不留空格（有的制作工具这么写）
    const std::string spaced = head + "1 beginbfrange\n<0001> <0004> [<0054><006F>\n<0062><0065>]"
                                      "\nendbfrange\nendcmap\n"
                                      "CMapName currentdict /CMap defineresource pop\nend\nend\n";
    Scene array;
    if (!openScene("glyphuni-array", onePage("0 0 200 100", resources, content, fontObjects(&spaced)), 1,
                   &array)) {
        CHECK(false, "glyph unicode: open (array bfrange)");
        return;
    }
    CHECK(array.renderer->textFlow() && array.renderer->textFlow()->text() == U"To",
          "glyph unicode: array destinations map onto consecutive codes");

    // ToUnicode 给了正经映射：以它为准
    Scene real;
    if (!openScene("glyphuni-real", onePage("0 0 200 100", resources, content, fontObjects(&honest)), 1,
                   &real)) {
        CHECK(false, "glyph unicode: open (real ToUnicode)");
        return;
    }
    CHECK(real.renderer->textFlow() && real.renderer->textFlow()->text() == U"XY",
          "glyph unicode: a real ToUnicode wins over the font's cmap");
}

// 没嵌入字体程序的标准 14 号字体：字宽按规范规定的度量，不随系统里的替代字体变。
// /Widths 给了的码位以 /Widths 为准；/Differences 给了字形名的按字形名查
void testStandardFontMetrics()
{
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Arial /Encoding /WinAnsiEncoding >>"},                  // 5
        {"<< /Type /Font /Subtype /Type1 /BaseFont /ABCDEF+Times-Bold >>"},                                  // 6
        {"<< /Type /Font /Subtype /Type1 /BaseFont /CourierNew /FirstChar 65 /LastChar 65 /Widths [1234] >>"}, // 7
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding << /Differences [65 /i] >> >>"},      // 8
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Symbol >>"},                                             // 9
        {"<< /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats >>"},                                       // 10
        {"<< /Type /Font /Subtype /Type1 /BaseFont /NimbusSans-Regular >>"},                                  // 11
    };
    Scene sc;
    if (!openScene("stdmetrics",
                   onePage("0 0 200 100", " /Resources << /Font << /F1 5 0 R /F2 6 0 R /F3 7 0 R /F4 8 0 R"
                                         " /F5 9 0 R /F6 10 0 R /F7 11 0 R >> >>", "", extra),
                   1, &sc)) {
        CHECK(false, "standard metrics: open");
        return;
    }
    DocumentCtx *ctx = sc.ctx.get();
    auto font = [&](const char *name) {
        // 对象号自 5 起：/F1 → 5
        return FontFace::fromFontDict(ctx, varAsDict(ctx->resolve(makeRef(static_cast<uint32_t>(name[2] - '0' + 4)))), nullptr);
    };
    auto width = [](const std::shared_ptr<FontFace> &f, uint32_t code) {
        return static_cast<int>(std::lround(f->advanceEm(code, f->glyphForCode(code)) * 1000.f));
    };
    const std::shared_ptr<FontFace> arial = font("/F1");
    const std::shared_ptr<FontFace> times = font("/F2");
    const std::shared_ptr<FontFace> courier = font("/F3");
    const std::shared_ptr<FontFace> diffed = font("/F4");
    const std::shared_ptr<FontFace> symbol = font("/F5");
    const std::shared_ptr<FontFace> dingbats = font("/F6");
    CHECK(arial && times && courier && diffed && symbol && dingbats && !arial->embedded(),
          "standard metrics: fonts loaded without a font program");
    if (!arial || !times || !courier || !diffed || !symbol || !dingbats)
        return;
    // Arial 是 Helvetica 的别名：A 667、i 222、欧元符（WinAnsi 0x80）556
    CHECK(width(arial, 'A') == 667 && width(arial, 'i') == 222 && width(arial, 0x80) == 556,
          "standard metrics: Helvetica widths for its alias Arial");
    CHECK(arial->unicodeForCode(0x80) == U"\u20AC", "standard metrics: WinAnsi euro sign decoded");
    // 没写 /Encoding 的未嵌入西文字体按 WinAnsiEncoding 理解；子集前缀不影响识别
    CHECK(times->unicodeForCode(0x80) == U"\u20AC" && times->unicodeForCode(0x93) == U"\u201C",
          "standard metrics: WinAnsi is the implied encoding of non-embedded fonts");
    CHECK(width(times, 'A') == 722 && width(times, 'i') == 278, "standard metrics: Times-Bold widths");
    CHECK(width(courier, 'A') == 1234 && width(courier, 'B') == 600,
          "standard metrics: /Widths wins where given, fixed pitch elsewhere");
    CHECK(width(diffed, 'A') == 222 && diffed->unicodeForCode('A') == U"i",
          "standard metrics: /Differences glyph names select the glyph");
    CHECK(symbol->unicodeForCode('A') == U"\u0391" && width(symbol, 'A') == 722,
          "standard metrics: Symbol has its own encoding");
    CHECK(dingbats->unicodeForCode(0x21) == U"\u2701" && width(dingbats, 0x21) == 974,
          "standard metrics: ZapfDingbats has its own encoding");
    // 不是标准字体、也没嵌入：没有内置度量可用（字宽取系统替代字体的），这里只要求不崩
    const std::shared_ptr<FontFace> other = font("/F7");
    CHECK(other && !other->embedded(), "standard metrics: a non-standard font still loads");
}

// TJ 数组里的数字：两段字符串之间的挪动后面的字形；数组末尾的只挪动此后的文本位置，
// 本数组里的字形不受它影响
void testTJAdjustments()
{
    const std::string ttf = buildTinyTtf();
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 67 /Widths [700 300 500] /FontDescriptor 7 0 R /Encoding /WinAnsiEncoding >>"}, // 5
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true},                                                                                      // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"},                       // 7
    };
    // A 在 100；-200 把 B 右挪 0.2em；B 之后推进 0.3em，末尾的 500 再左挪 0.5em：紧接的 C 落在那里
    const std::string content = "BT /F1 12 Tf 1 0 0 1 100 100 Tm [(A)-200(B)500]TJ [(C)]TJ ET\n";
    Scene sc;
    if (!openScene("tj-adj", onePage("0 0 200 150", " /Resources << /Font << /F1 5 0 R >> >>", content, extra),
                   1, &sc)) {
        CHECK(false, "tj adjust: open");
        return;
    }
    const DrawList *dl = sc.renderer->drawList();
    std::vector<const TextCmd *> texts;
    for (const auto &c : dl->items)
        if (auto *t = dynamic_cast<const TextCmd *>(c.get()))
            texts.push_back(t);
    CHECK(texts.size() == 2 && texts[0]->glyphs.size() == 2 && texts[1]->glyphs.size() == 1,
          "tj adjust: one text object per array");
    if (texts.size() != 2 || texts[0]->glyphs.size() != 2 || texts[1]->glyphs.size() != 1)
        return;
    const Vec2 a = texts[0]->glyphs[0].trm.apply(Vec2(0.f, 0.f));
    const Vec2 b = texts[0]->glyphs[1].trm.apply(Vec2(0.f, 0.f));
    const Vec2 c = texts[1]->glyphs[0].trm.apply(Vec2(0.f, 0.f));
    CHECK(std::fabs(a.x - 100.f) < 1e-3, "tj adjust: first glyph at the text matrix origin");
    CHECK(std::fabs(b.x - 110.8f) < 1e-3, "tj adjust: number between strings shifts the next glyph");
    CHECK(std::fabs(c.x - 108.4f) < 1e-3, "tj adjust: trailing number only moves what follows");
}

// /Contents 是数组：各段首尾相接当成一个流解释。有的制作工具按固定长度切块，数组、
// 路径、操作符都可能跨在两段之间——逐段解释会丢掉边界上的内容
void testSplitContentStreams()
{
    const std::vector<Obj> objs = {
        {"<< /Type /Catalog /Pages 2 0 R >>"},                                                    // 1
        {"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"},                                            // 2
        {"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents [4 0 R 6 0 R 7 0 R]"
         " /Resources << /Font << /F1 8 0 R >> >> >>"},                                           // 3
        {"", "BT /F1 12 Tf 20 80 Td [(A)120(B)80(C)]", true},                                     // 4 数组在段尾断开
        {"", "", true},                                                                           // 5 空段
        {"", "     TJ ET\n1 0 0 rg 100 10 30", true},                                            // 6 操作符在下一段开头；路径也断开
        {"", " 20 re f\n", true},                                                                // 7
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"},   // 8
    };
    Scene sc;
    // 页面对象的 /Contents 是数组：手工组装后写入并打开
    const std::string path = "/tmp/dpeng_regress_split.pdf";
    if (!writeTempFile(path, buildPdf(objs))) {
        CHECK(false, "split content: write");
        return;
    }
    OpenStatus st = OpenStatus::Internal;
    sc.ctx = DocumentCtx::loadFile(path, st);
    if (!sc.ctx || st != OpenStatus::Ok) {
        CHECK(false, "split content: open");
        return;
    }
    sc.renderer = std::make_unique<PageRenderer>(sc.ctx.get(), sc.ctx->pageSnapshotAt(0));
    sc.k = 1;
    sc.buf.allocate(200, 100);
    sc.renderer->render(sc.buf, 200, 100, 0, 0);
    const DrawList *dl = sc.renderer->drawList();
    const TextCmd *text = firstOf<TextCmd>(dl);
    CHECK(text && text->glyphs.size() == 3, "split content: TJ array closed in one stream, operator in the next");
    CHECK(sc.renderer->textFlow() && sc.renderer->textFlow()->text() == U"ABC", "split content: text kept");
    CHECK(countOf<FillCmd>(dl) == 1, "split content: rectangle split across streams is filled");
    CHECK(nearRgb(pxAtUser(sc, 110.5, 15.5), 255, 0, 0), "split content: the split path painted");
}

// 轴对齐矩形的填充对齐到像素：不足 1 像素厚的矩形是满色的一行
void testAxisAlignedRectFill()
{
    Scene sc;
    if (!openScene("thinrect", onePage("0 0 400 300", "", "0.235 g 20 100.3 100 0.24 re f\n"), 1,
                   &sc)) {
        CHECK(false, "thin rect: open");
        return;
    }
    // 用户空间 y 100.3..100.54 → 设备行 199（页面高 300）
    CHECK(std::abs(grayOf(px(sc, 60, 199)) - 60) <= 3, "thin rect: painted at full colour");
    CHECK(isWhite(px(sc, 60, 198)) && isWhite(px(sc, 60, 200)), "thin rect: exactly one row");
    CHECK(isWhite(px(sc, 15, 199)) && isWhite(px(sc, 125, 199)), "thin rect: horizontal extent kept");
}

// 图案填充：渐变图案（PatternType 2）与平铺图案（PatternType 1，有色 / 无色），
// 画路径和文字。图案空间以页面的默认用户空间为基准，与当前 CTM 无关
void testPatternFills()
{
    const std::string tileDict = " /Type /Pattern /PatternType 1 /TilingType 1 /BBox [0 0 10 10] /XStep 10 /YStep 10 /Resources << >>";
    const std::vector<Obj> extra = {
        {tileDict + " /PaintType 1", "1 0 0 rg 0 0 5 10 re f\n", true},                   // 5：左半格红色
        {tileDict + " /PaintType 2", "0 0 5 10 re f\n", true},                             // 6：颜色由 scn 给
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>", "", false},              // 7
        {" /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 40 10] /XStep 40 /YStep 10"
         " /Resources << /Font << /F1 7 0 R >> >>",
         "BT /F1 8 Tf 1 0 Td (zz) Tj ET\n", true},                                         // 8：格子里有文字
        {tileDict + " /PaintType 2", "0 0 0 rg 0 0 5 10 re f\n", true},                   // 9：无色，格子里自己写了 rg
    };
    // 渐变沿 x 从红到蓝，0 ≤ x ≤ 100；两端之外不延续
    const std::string resources =
        " /Resources << /ColorSpace << /PCS [/Pattern /DeviceRGB] >>"
        " /Pattern << /PSh << /PatternType 2 /Shading << /ShadingType 2 /ColorSpace /DeviceRGB"
        " /Coords [0 0 100 0] /Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >>"
        " /PTile 5 0 R /PUnc 6 0 R /PText 8 0 R /PUnc2 9 0 R >> /Font << /F1 7 0 R >> >>";
    const std::string content =
        "/Pattern cs /PSh scn\n"
        "20 500 120 40 re f\n"
        "BT /F1 40 Tf 20 440 Td (HHHH) Tj ET\n"
        "/Pattern cs /PTile scn\n"
        "20 300 100 30 re f\n"
        "q 2 0 0 1 0 0 cm 20 250 50 30 re f Q\n"
        "/PCS cs 0 0 1 /PUnc scn\n"
        "20 200 100 30 re f\n"
        "0 g\n"
        "20 150 100 20 re f\n"
        "0 G 2 w /Pattern cs /PTile scn 20 100 100 20 re B\n"
        "/Pattern cs /PText scn 20 40 100 20 re f\n"
        "/DeviceRGB cs 0 1 0 sc 130 495 40 40 re f\n"
        "/PCS cs 1 1 0 /PUnc2 scn 20 165 100 20 re f\n"
        "BT /F1 12 Tf 20 10 Td (real) Tj ET\n";
    Scene sc;
    if (!openScene("patterns", onePage("0 0 200 600", resources, content, extra), 2, &sc)) {
        CHECK(false, "patterns: open");
        return;
    }
    // 渐变：路径
    CHECK(nearRgb(pxAtUser(sc, 20.0, 520.0), 204, 0, 51, 14), "patterns: shading pattern starts red");
    CHECK(nearRgb(pxAtUser(sc, 60.0, 520.0), 102, 0, 153, 14), "patterns: shading pattern mid purple");
    CHECK(nearRgb(pxAtUser(sc, 99.0, 520.0), 3, 0, 252, 14), "patterns: shading pattern ends blue");
    CHECK(isWhite(pxAtUser(sc, 120.0, 520.0)) && isWhite(pxAtUser(sc, 15.0, 520.0)),
          "patterns: shading stops at the axis and stays inside the path");
    // 渐变：文字。字形内部不能再是黑色，要既有偏红又有偏蓝的像素
    bool black = false, reddish = false, bluish = false;
    for (int x = 40; x <= 200; ++x) {
        for (int y = static_cast<int>((600 - 472) * 2); y <= static_cast<int>((600 - 441) * 2); ++y) {
            const Rgb c = px(sc, x, y);
            if (c.r < 40 && c.g < 40 && c.b < 40)
                black = true;
            if (c.r > 150 && c.b < 110 && c.g < 60)
                reddish = true;
            if (c.b > 150 && c.r < 110 && c.g < 60)
                bluish = true;
        }
    }
    CHECK(reddish && bluish && !black, "patterns: text filled with the shading pattern");
    // 平铺（有色）：x 除 10 余 0–4 是红条
    CHECK(nearRgb(pxAtUser(sc, 22.0, 315.0), 255, 0, 0) && isWhite(pxAtUser(sc, 27.0, 315.0)),
          "patterns: coloured tiling stripes");
    CHECK(isWhite(pxAtUser(sc, 19.0, 315.0)) && isWhite(pxAtUser(sc, 121.0, 315.0)) && isWhite(pxAtUser(sc, 70.0, 331.0)),
          "patterns: tiling stays inside the path");
    // 当前 CTM 横向放大 2 倍：路径变宽，条纹仍对齐默认用户空间
    CHECK(nearRgb(pxAtUser(sc, 62.0, 265.0), 255, 0, 0) && isWhite(pxAtUser(sc, 67.0, 265.0)),
          "patterns: tiling follows default user space, not the CTM");
    // 无色平铺：颜色来自 scn 的分量
    CHECK(nearRgb(pxAtUser(sc, 22.0, 215.0), 0, 0, 255) && isWhite(pxAtUser(sc, 27.0, 215.0)),
          "patterns: uncoloured tiling takes its colour from scn");
    // 回到纯色
    CHECK(isDark(pxAtUser(sc, 70.0, 160.0)), "patterns: a plain colour operator clears the pattern");
    // B：条纹填充加黑边
    CHECK(isDark(pxAtUser(sc, 70.0, 100.0)) && nearRgb(pxAtUser(sc, 22.0, 110.0), 255, 0, 0) && isWhite(pxAtUser(sc, 27.0, 110.0)),
          "patterns: fill-then-stroke paints the pattern and the stroke");
    // 单元格里的文字只是花纹：文本层不能有它
    // 直接写设备色彩空间名的 cs
    CHECK(nearRgb(pxAtUser(sc, 150.0, 515.0), 0, 255, 0), "patterns: cs with a device colour space name");
    // 无色单元格里自己写的 rg 不改颜色：仍是 scn 给的黄
    CHECK(nearRgb(pxAtUser(sc, 22.0, 175.0), 255, 255, 0) && isWhite(pxAtUser(sc, 27.0, 175.0)),
          "patterns: colour operators inside an uncoloured cell keep the scn colour");
    // 页面自己的文字是 HHHH 与 real；格子里那两个 z 不能出现
    const std::u32string pageText = sc.renderer->textFlow() ? sc.renderer->textFlow()->text() : U"?";
    CHECK(pageText.find(U'z') == std::u32string::npos && pageText.find(U"real") != std::u32string::npos,
          "patterns: text inside tiles is not page text");
}

// 图案描边：SCN 指定图案之后描边（S、描边类文字渲染模式），描边轮廓里画的是图案
void testPatternStroke()
{
    const std::vector<Obj> extra = {
        {" /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] /XStep 10 /YStep 10"
         " /Resources << >>",
         "1 0 0 rg 0 0 5 10 re f\n", true}, // 5：左半格红色
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>", "", false}, // 6
        {"<< /Type /Pattern /PatternType 2 /Shading << /ShadingType 2 /ColorSpace /DeviceRGB"
         " /Coords [0 0 180 0] /Extend [true true] /Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >>",
         "", false}, // 7：沿 x 从红到蓝，两端之外延续
        {" /Type /XObject /Subtype /Image /Width 4 /Height 4 /ImageMask true /BitsPerComponent 1",
         std::string("\xAA\x55\xAA\x55", 4), true}, // 8：4×4 的棋盘模板图像
    };
    const std::string resources =
        " /Resources << /Pattern << /P1 5 0 R /PSh 7 0 R >> /Font << /F1 6 0 R >> /XObject << /Im0 8 0 R >> >>";
    const std::string content =
        "/Pattern CS /P1 SCN 6 w 20 100 160 40 re S\n"
        "BT /F1 40 Tf 1 Tr 3 w /Pattern CS /P1 SCN 20 200 Td (HHHH) Tj ET\n"
        "/Pattern CS /PSh SCN 4 w 20 40 160 20 re S\n"
        "q 80 0 0 80 60 300 cm /Pattern cs /PSh scn /Im0 Do Q\n";
    Scene sc;
    if (!openScene("pattern_stroke", onePage("0 0 200 600", resources, content, extra), 2, &sc)) {
        CHECK(false, "pattern stroke: open");
        return;
    }
    // 路径描边：上边缘的描边带（y 137–143）里是条纹，矩形内部不着色
    CHECK(nearRgb(pxAtUser(sc, 22.0, 140.0), 255, 0, 0) && isWhite(pxAtUser(sc, 27.0, 140.0)),
          "pattern stroke: stroked path shows the tile stripes");
    CHECK(nearRgb(pxAtUser(sc, 20.0, 120.0), 255, 0, 0) && isWhite(pxAtUser(sc, 120.0, 120.0)),
          "pattern stroke: left edge striped, interior untouched");
    // 描边文字：轮廓里没有纯黑，有红条
    int black = 0, red = 0;
    for (int x = 36; x <= 240; ++x) {
        for (int y = 2 * (600 - 232); y <= 2 * (600 - 198); ++y) {
            const Rgb c = px(sc, x, y);
            if (c.r < 40 && c.g < 40 && c.b < 40)
                ++black;
            if (nearRgb(c, 255, 0, 0, 20))
                ++red;
        }
    }
    CHECK(black == 0 && red > 20, "pattern stroke: stroked text shows the tile stripes");
    // 渐变图案描边：左边缘偏红，右边缘偏蓝
    const Rgb left = pxAtUser(sc, 20.0, 50.0), right = pxAtUser(sc, 180.0, 50.0);
    CHECK(left.r > 200 && left.b < 60 && right.b > 200 && right.r < 60,
          "pattern stroke: shading pattern stroked along the path");

    // 用图案着色的模板图像：掩码为 0 的格子里是图案，其余格子不着色。
    // 4×4 的棋盘每格 20pt，图像占 x 60–140、y 300–380；首行（图像最上一行）是 AA：第 1、3 列着色
    CHECK(nearRgb(pxAtUser(sc, 90.0, 370.0), 128, 0, 128, 30) && isWhite(pxAtUser(sc, 70.0, 370.0)),
          "pattern mask: shading pattern colours the stencil's sample-0 cells");
    CHECK(nearRgb(pxAtUser(sc, 70.0, 350.0), 155, 0, 100, 30) && isWhite(pxAtUser(sc, 90.0, 350.0)),
          "pattern mask: the next row of the checkerboard is coloured the other way round");
    CHECK(isWhite(pxAtUser(sc, 50.0, 340.0)) && isWhite(pxAtUser(sc, 150.0, 340.0)),
          "pattern mask: nothing is painted outside the image");
}

// 平铺图案的格子位图：步长不是整像素时各格首尾相接，没有浅色的缝；
// 旋转的图案矩阵走取样路径，条纹照常铺开
void testTilingSeams()
{
    const std::string tile = " /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1"
                             " /BBox [0 0 7.3 10] /XStep 7.3 /YStep 10 /Resources << >>";
    const std::vector<Obj> extra = {
        {tile, "1 0 0 rg 0 0 3.65 10 re f\n", true}, // 5：左半格红色
        {tile + " /Matrix [0.7071 0.7071 -0.7071 0.7071 0 0]", "1 0 0 rg 0 0 3.65 10 re f\n", true}, // 6：旋转 45°
        {tile + " /Matrix [0.7071 0.7071 -0.7071 0.7071 0 0]", "0.2 0.4 0.6 rg 0 0 3.65 10 re f\n",
         true}, // 7：旋转 45°，非原色的条纹（取样后颜色不能失真）
    };
    const std::string resources = " /Resources << /Pattern << /P1 5 0 R /PR 6 0 R /PC 7 0 R >> >>";
    const std::string content = "/Pattern cs /P1 scn 10 300 180 30 re f\n"
                                "/Pattern cs /PR scn 20 400 160 60 re f\n"
                                "/Pattern cs /PC scn 20 480 160 60 re f\n";
    Scene sc;
    if (!openScene("tiling_seams", onePage("0 0 200 600", resources, content, extra), 2, &sc)) {
        CHECK(false, "tiling seams: open");
        return;
    }
    // 7.3 pt = 14.6 像素：贴图取 5 格共 73 像素，条纹的边落在像素中间，过渡像素是红与白之间的
    // 粉色（r = 255、g = b）。带内不能有别的颜色；344 像素合 23.56 个周期，每行 23 或 24 条红条纹
    // （格子之间有缝会把条纹截断，条纹数变多）
    int off = 0, runs = 0, rows = 0;
    for (int y = 2 * (600 - 320); y <= 2 * (600 - 310); ++y) {
        ++rows;
        bool inRed = false;
        for (int x = 28; x <= 372; ++x) {
            const Rgb c = px(sc, x, y);
            off += !(c.r > 243 && std::abs(static_cast<int>(c.g) - static_cast<int>(c.b)) <= 2);
            const bool red = c.g < 128;
            runs += red && !inRed;
            inRed = red;
        }
    }
    CHECK(off == 0, "tiling: stripes are red, white or a pink edge pixel — no seam colours");
    CHECK(runs >= 23 * rows && runs <= 24 * rows,
          ("tiling: one red stripe per 14.6 px period, none split by a seam (" + std::to_string(runs / rows) + " per row)").c_str());
    // 旋转 45° 的条纹：红、白都有；取样的过渡色只能是红与白之间的粉色（r 高、g ≈ b），
    // 不能有发暗、发蓝的颜色
    int red = 0, white = 0;
    int other = 0;
    for (int x = 2 * 30; x <= 2 * 170; ++x) {
        for (int y = 2 * (600 - 450); y <= 2 * (600 - 410); ++y) {
            const Rgb c = px(sc, x, y);
            if (nearRgb(c, 255, 0, 0, 20))
                ++red;
            else if (isWhite(c))
                ++white;
            else if (c.r >= 235 && std::abs(c.g - c.b) <= 12)
                continue; // 红白之间的过渡
            else
                ++other;
        }
    }
    CHECK(red > 400 && white > 400 && other == 0, "tiling: rotated pattern is tiled by sampling");
    // 取样后的颜色不能失真：非原色的条纹（51 102 153）取样后仍是这个颜色。
    // （纯原色被过度放大后截断仍是原色，查不出错，所以要用一个中间色）
    int tinted = 0;
    for (int x = 2 * 30; x <= 2 * 170; ++x) {
        for (int y = 2 * (600 - 530); y <= 2 * (600 - 490); ++y)
            tinted += nearRgb(px(sc, x, y), 51, 102, 153, 25);
    }
    CHECK(tinted > 4000, "tiling: sampled colours keep their values");
}

// 竖排文字：竖排的预定义 CMap（X-V）映射同 X-H；字形的竖排原点落在文本位置上，
// 沿文本空间的 −y 推进；标点换成竖排写法
void testVerticalText()
{
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /Type0 /BaseFont /VerticalTest /Encoding /UniJIS-UTF16-V"
         " /DescendantFonts [6 0 R] >>", "", false}, // 5
        {"<< /Type /Font /Subtype /CIDFontType0 /BaseFont /VerticalTest /CIDSystemInfo"
         " << /Registry (Adobe) /Ordering (Japan1) /Supplement 6 >> /FontDescriptor 7 0 R /DW 1000 >>",
         "", false}, // 6
        {"<< /Type /FontDescriptor /FontName /VerticalTest /Flags 4 /FontBBox [0 -200 1000 900]"
         " /ItalicAngle 0 /Ascent 880 /Descent -120 >>", "", false}, // 7
    };
    // あ、あ：第一个的竖排原点在 (100, 500)，第二个在它下方 40 pt
    const std::string content = "BT /F1 40 Tf 1 0 0 1 100 500 Tm <30423042> Tj ET\n";
    Scene sc;
    if (!openScene("vertical_text", onePage("0 0 200 600", " /Resources << /Font << /F1 5 0 R >> >>",
                                            content, extra),
                   2, &sc)) {
        CHECK(false, "vertical text: open");
        return;
    }
    const std::u32string text = sc.renderer->textFlow() ? sc.renderer->textFlow()->text() : U"?";
    CHECK(text.find(U"ああ") != std::u32string::npos, "vertical text: UniJIS-UTF16-V decodes the characters");
    auto darkIn = [&](double x0, double y0, double x1, double y1) {
        int n = 0;
        for (int x = static_cast<int>(2 * x0); x <= static_cast<int>(2 * x1); ++x)
            for (int y = static_cast<int>(2 * (600 - y1)); y <= static_cast<int>(2 * (600 - y0)); ++y)
                if (isDark(px(sc, x, y)))
                    ++n;
        return n;
    };
    // 字身框：竖排原点下方一个 em，横向以原点为中心
    CHECK(darkIn(85, 468, 115, 492) > 40, "vertical text: first glyph sits below the text origin");
    CHECK(darkIn(85, 428, 115, 452) > 40, "vertical text: next glyph advances downward");
    CHECK(darkIn(70, 502, 130, 540) == 0, "vertical text: nothing above the text origin");
    CHECK(darkIn(82, 465, 97, 495) > 10 && darkIn(103, 465, 118, 495) > 10,
          "vertical text: glyph is centred on the column");

    // 嵌入字体的竖排（Identity-V + CIDFontType2）：字形仍取自嵌入的字体程序，不会被换成
    // 系统 CJK 字体；/W2 给出竖排原点，缺省推进取 −1em
    const std::string ttf = buildTinyTtf();
    const std::string toUnicode =
        "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
        "1 begincodespacerange\n<00> <ff>\nendcodespacerange\n"
        "2 beginbfchar\n<01> <3042>\n<02> <3044>\nendbfchar\n"
        "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    const std::vector<Obj> embedded = {
        {"<< /Type /Font /Subtype /Type0 /BaseFont /TinyVert /Encoding /Identity-V"
         " /DescendantFonts [6 0 R] /ToUnicode 9 0 R >>", "", false}, // 5
        {"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /TinyVert /CIDSystemInfo"
         " << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> /FontDescriptor 7 0 R /DW 1000"
         " /CIDToGIDMap /Identity /W2 [1 1 [-1000 500 880]] >>", "", false}, // 6
        {"<< /Type /FontDescriptor /FontName /TinyVert /Flags 4 /FontBBox [0 0 500 700] /ItalicAngle 0"
         " /Ascent 880 /Descent -120 /CapHeight 700 /StemV 80 /FontFile2 8 0 R >>", "", false}, // 7
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true}, // 8
        {"", toUnicode, true}, // 9
    };
    Scene se;
    if (!openScene("vertical_embedded",
                   onePage("0 0 200 600", " /Resources << /Font << /F1 5 0 R >> >>",
                           "BT /F1 40 Tf 1 0 0 1 100 500 Tm <00010002> Tj ET\n", embedded),
                   2, &se)) {
        CHECK(false, "vertical embedded: open");
        return;
    }
    const TextCmd *cmd = firstOf<TextCmd>(se.renderer->drawList());
    if (!cmd || cmd->glyphs.size() != 2) {
        CHECK(false, "vertical embedded: glyphs emitted");
        return;
    }
    const GlyphItem &g0 = cmd->glyphs[0];
    const GlyphItem &g1 = cmd->glyphs[1];
    CHECK(g0.font && g0.font->embedded() && g0.gid == 1 && g1.gid == 2,
          "vertical embedded: glyphs come from the embedded font program");
    // 竖排原点 (500, 880)‰ 落在文本位置 (100, 500) 上：字形横排原点在 (80, 464.8)；第二个低 40pt
    const Vec2 o0 = g0.trm.apply(Vec2(0.f, 0.f)), o1 = g1.trm.apply(Vec2(0.f, 0.f));
    CHECK(std::fabs(o0.x - 80.f) < 1e-3 && std::fabs(o0.y - 464.8f) < 1e-3
              && std::fabs(o1.x - 80.f) < 1e-3 && std::fabs(o1.y - 424.8f) < 1e-3,
          "vertical embedded: vertical origin from /W2, advance along -y");
    // 字形 A 的墨迹框 (100..500)‰ × (0..700)‰，40pt：x 84–100，y 464.8–492.8；B 在下方一格
    auto darkAt = [&](const Scene &s, double x0, double y0, double x1, double y1) {
        int n = 0;
        for (int x = static_cast<int>(2 * x0); x <= static_cast<int>(2 * x1); ++x)
            for (int y = static_cast<int>(2 * (600 - y1)); y <= static_cast<int>(2 * (600 - y0)); ++y)
                if (isDark(px(s, x, y)))
                    ++n;
        return n;
    };
    CHECK(darkAt(se, 85, 466, 99, 491) > 100 && darkAt(se, 85, 426, 99, 451) > 100,
          "vertical embedded: both glyphs painted below the text origin");
    CHECK(darkAt(se, 70, 502, 130, 540) == 0, "vertical embedded: nothing above the text origin");
    const TextFlow *flow = se.renderer->textFlow();
    CHECK(flow && flow->text() == U"あい", "vertical embedded: text layer reads the ToUnicode mapping");
}

// Type3 字形里的纯描边路径：文字是“填充并描边”时也不额外填充（只有字形里的填充操作按渲染模式来）
void testType3StrokeOnlyGlyph()
{
    const std::vector<Obj> extra = {
        {"", "1000 0 d0 10 w 0 0 1000 1000 re s\n", true},
        {"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0]"
         " /CharProcs << /g0 5 0 R >> /Encoding << /Type /Encoding /Differences [65 /g0] >>"
         " /FirstChar 65 /LastChar 65 /Widths [1000] /Resources << >> >>", "", false},
    };
    const std::string content = "BT /T3 100 Tf 1 Tr 20 400 Td (A) Tj ET\nBT /T3 100 Tf 2 Tr 20 250 Td (A) Tj ET\n";
    Scene sc;
    if (!openScene("type3stroke", onePage("0 0 200 600", " /Resources << /Font << /T3 6 0 R >> >>", content, extra), 2,
                   &sc)) {
        CHECK(false, "type3 stroke: open");
        return;
    }
    // 两个 100 pt 的方框（线宽 1 pt）：内部都不填，边线都描
    CHECK(isWhite(pxAtUser(sc, 70.0, 450.0)) && isDark(pxAtUser(sc, 20.0, 450.0)), "type3 stroke: stroke render mode keeps the box hollow");
    CHECK(isWhite(pxAtUser(sc, 70.0, 300.0)) && isDark(pxAtUser(sc, 20.0, 300.0)), "type3 stroke: fill-and-stroke mode does not fill a stroke-only path");
}

// 网格渐变（ShadingType 4 自由网格、5 格点网格、6 Coons 曲面片）：顶点颜色在三角形内插值。
// 位流手工构造：每样 8 位，正好每个顶点 / 点一字节对齐。坐标范围 0…100，颜色分量 0…1
void testMeshShading()
{
    auto q255 = [](double v) { return static_cast<uint8_t>(std::lround(v * 255.0)); };
    auto point = [&](double x, double y, std::string *out) {
        *out += static_cast<char>(q255(x / 100.0));
        *out += static_cast<char>(q255(y / 100.0));
    };
    auto colour = [&](int r, int g, int b, std::string *out) { // 分量本来就是 0–255
        *out += static_cast<char>(r);
        *out += static_cast<char>(g);
        *out += static_cast<char>(b);
    };
    const char *const common = " /ShadingType %d /ColorSpace /DeviceRGB /BitsPerCoordinate 8 /BitsPerComponent 8"
                               " /BitsPerFlag 8 /Decode [0 100 0 100 0 1 0 1 0 1]";

    // 类型 4：旗标 0（另起）红 (0,0)，旗标 1 绿 (100,0)，旗标 1 蓝 (0,100)
    std::string t4;
    t4 += std::string("\0", 1);
    point(0, 0, &t4);
    colour(255, 0, 0, &t4);
    t4 += std::string("\1", 1);
    point(100, 0, &t4);
    colour(0, 255, 0, &t4);
    t4 += std::string("\1", 1);
    point(0, 100, &t4);
    colour(0, 0, 255, &t4);
    // 类型 5：2×2 格点，依次 红绿蓝白
    std::string t5;
    const int cols[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}};
    for (int i = 0; i < 4; ++i) {
        point((i & 1) * 100.0, (i >> 1) * 100.0, &t5);
        colour(cols[i][0], cols[i][1], cols[i][2], &t5);
    }
    // 类型 6：一个曲面片（旗标 0），控制点都落在双线性正方形的边上
    std::string t6;
    t6 += std::string("\0", 1);
    for (double x : {0.0, 100.0 / 3, 200.0 / 3, 100.0})
        point(x, 0, &t6); // 底边
    for (double y : {100.0 / 3, 200.0 / 3, 100.0})
        point(100, y, &t6); // 右边
    point(200.0 / 3, 100, &t6);
    point(100.0 / 3, 100, &t6);
    for (double y : {100.0, 200.0 / 3, 100.0 / 3})
        point(0, y, &t6); // 顶边从右往左
    // 角颜色按绕边界的次序给：B0 (0,0)、B3 (100,0)、B6 (100,100)、B9 (0,100)
    colour(255, 0, 0, &t6);     // (0,0) 红
    colour(0, 255, 0, &t6);     // (100,0) 绿
    colour(255, 255, 255, &t6); // (100,100) 白
    colour(0, 0, 255, &t6);     // (0,100) 蓝

    // 类型 7（张量积）：12 个边界点之后再来 4 个中间点，流里的次序是 (2,1) (2,2) (1,1) (1,2)
    std::string t7 = t6;
    const size_t coloursAt = t7.size() - 12;
    std::string inner;
    for (Vec2 p : {Vec2(200.f / 3, 100.f / 3), Vec2(200.f / 3, 200.f / 3), Vec2(100.f / 3, 100.f / 3),
                   Vec2(100.f / 3, 200.f / 3)})
        point(p.x, p.y, &inner);
    t7.insert(coloursAt, inner);

    struct Case {
        const char *name;
        int type;
        std::string bytes;
        const char *extra;
    };
    const Case cases[] = {
        {"type4", 4, t4, ""}, {"type5", 5, t5, " /VerticesPerRow 2"}, {"type6", 6, t6, ""},
        {"type7", 7, t7, ""},
    };
    for (const Case &c : cases) {
        char head[256];
        std::snprintf(head, sizeof head, common, c.type);
        const std::vector<Obj> extra{{std::string(head) + c.extra, c.bytes, true}};
        // 渐变画在 0…100 的剪裁方块里
        Scene sc;
        if (!openScene(std::string("mesh") + c.name, onePage("0 0 200 200", " /Resources << /Shading << /Sh 5 0 R >> >>",
                                                             "q 0 0 100 100 re W n /Sh sh Q\n", extra), 2, &sc)) {
            CHECK(false, (std::string("mesh ") + c.name + ": open").c_str());
            continue;
        }
        const std::string tag = std::string("mesh ") + c.name + ": ";
        // (10,10) 离红角近：三角形 / 曲面片上大约是八成红
        CHECK(nearRgb(pxAtUser(sc, 10.0, 10.0), 207, 29, 29, 14), (tag + "red corner").c_str());
        if (c.type == 4) {
            // 只有一个三角形：(90,10) 在斜边上之外的区域没有被网格覆盖
            CHECK(isWhite(pxAtUser(sc, 80.0, 80.0)), (tag + "outside the mesh stays unpainted").c_str());
            // (40,40)：三个顶点的权重 0.2、0.4、0.4
            CHECK(nearRgb(pxAtUser(sc, 40.0, 40.0), 51, 102, 102, 10), (tag + "barycentric blend").c_str());
        } else {
            // 右上角：白 0.8、绿 0.1、蓝 0.1
            CHECK(nearRgb(pxAtUser(sc, 90.0, 90.0), 204, 230, 230, 14), (tag + "far corner").c_str());
        }
        CHECK(isWhite(pxAtUser(sc, 150.0, 150.0)), (tag + "clip bounds the shading").c_str());
    }

    // 续片：旗标 1 接在上一片远端那条边（B3–B6）上，2 接在右边的下一条（B6–B9）上，
    // 3 接在回到起点的最后一条（B9–B0）上。每片只给 8 个边界点和 2 个新角（B6、B9）的颜色。
    // 四片连成一串：A [0,100]²（旗标 0）、B 在 A 右边（1）、C 在 B 右边（2）、D 在 C 上方（3）。
    // 这一个渐变的坐标范围是 0…300 × 0…200
    {
        auto pt = [&](double x, double y, std::string *out) {
            *out += static_cast<char>(q255(x / 300.0));
            *out += static_cast<char>(q255(y / 200.0));
        };
        const double s3 = 100.0 / 3;
        std::string t;
        t += std::string("\0", 1); // A
        for (double x : {0.0, s3, 2 * s3, 100.0})
            pt(x, 0, &t);
        for (double y : {s3, 2 * s3, 100.0})
            pt(100, y, &t);
        pt(2 * s3, 100, &t);
        pt(s3, 100, &t);
        for (double y : {100.0, 2 * s3, s3})
            pt(0, y, &t);
        colour(255, 0, 0, &t);
        colour(0, 255, 0, &t);
        colour(255, 255, 255, &t);
        colour(0, 0, 255, &t);
        // B：B0–B3 是 A 的 B3–B6（右边，自下而上），新片向右长到 x = 200
        t += std::string("\1", 1);
        for (Vec2 p : {Vec2(100 + s3, 100), Vec2(100 + 2 * s3, 100), Vec2(200, 100), Vec2(200, 2 * s3),
                       Vec2(200, s3), Vec2(200, 0), Vec2(100 + 2 * s3, 0), Vec2(100 + s3, 0)})
            pt(p.x, p.y, &t);
        colour(0, 0, 0, &t); // B6 (200,100)
        colour(0, 0, 0, &t); // B9 (200,0)
        // C：B0–B3 是 B 的 B6–B9（x = 200，自上而下），新片再向右长到 x = 300
        t += std::string("\2", 1);
        for (Vec2 p : {Vec2(200 + s3, 0), Vec2(200 + 2 * s3, 0), Vec2(300, 0), Vec2(300, s3),
                       Vec2(300, 2 * s3), Vec2(300, 100), Vec2(200 + 2 * s3, 100), Vec2(200 + s3, 100)})
            pt(p.x, p.y, &t);
        colour(255, 0, 0, &t); // C6 (300,0)
        colour(255, 0, 0, &t); // C9 (300,100)
        // D：B0–B3 是 C 的 B9–B0（y = 100，自右向左），新片向上长到 y = 200
        t += std::string("\3", 1);
        for (Vec2 p : {Vec2(200, 100 + s3), Vec2(200, 100 + 2 * s3), Vec2(200, 200), Vec2(200 + s3, 200),
                       Vec2(200 + 2 * s3, 200), Vec2(300, 200), Vec2(300, 100 + 2 * s3), Vec2(300, 100 + s3)})
            pt(p.x, p.y, &t);
        colour(0, 255, 0, &t); // D6 (200,200)
        colour(0, 255, 0, &t); // D9 (300,200)

        const std::string head =
            " /ShadingType 6 /ColorSpace /DeviceRGB /BitsPerCoordinate 8 /BitsPerComponent 8"
            " /BitsPerFlag 8 /Decode [0 300 0 200 0 1 0 1 0 1]";
        const std::vector<Obj> extra{{head, t, true}};
        Scene sc;
        if (!openScene("meshchain", onePage("0 0 320 220", " /Resources << /Shading << /Sh 5 0 R >> >>",
                                            "q 0 0 300 200 re W n /Sh sh Q\n", extra),
                       2, &sc)) {
            CHECK(false, "mesh chain: open");
            return;
        }
        // A：同上
        CHECK(nearRgb(pxAtUser(sc, 10.0, 10.0), 207, 29, 29, 14), "mesh chain: first patch");
        // B 的角：(100,0) 绿、(100,100) 白（随共享边带来）、(200,100) 黑、(200,0) 黑
        CHECK(nearRgb(pxAtUser(sc, 110.0, 90.0), 207, 230, 207, 18),
              "mesh chain: flag 1 inherits the far edge and its corners");
        // C 的角：(200,100) 黑、(200,0) 黑、(300,0) 红、(300,100) 红
        CHECK(nearRgb(pxAtUser(sc, 290.0, 10.0), 230, 0, 0, 16), "mesh chain: flag 2 inherits the right-hand edge");
        // D 的角：(300,100) 红、(200,100) 红、(200,200) 绿、(300,200) 绿
        // (290,190)：B0 0.09、B3 0.01、B6 0.09、B9 0.81
        CHECK(nearRgb(pxAtUser(sc, 290.0, 190.0), 23, 230, 0, 16), "mesh chain: flag 3 inherits the closing edge");
        CHECK(isWhite(pxAtUser(sc, 10.0, 190.0)) && isWhite(pxAtUser(sc, 310.0, 10.0)),
              "mesh chain: nothing is painted where no patch is");
    }
}

// JPEG 压缩的软蒙版（/SMask 带 /DCTDecode）：透明区域在主图里是黑的，靠蒙版透出来
void testJpegSoftMask()
{
    auto compress = [](int w, int h, int comps, const std::vector<uint8_t> &pixels) {
        jpeg_compress_struct cinfo;
        jpeg_error_mgr jerr;
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&cinfo);
        unsigned char *outBuf = nullptr;
        unsigned long outSize = 0;
        jpeg_mem_dest(&cinfo, &outBuf, &outSize);
        cinfo.image_width = static_cast<JDIMENSION>(w);
        cinfo.image_height = static_cast<JDIMENSION>(h);
        cinfo.input_components = comps;
        cinfo.in_color_space = comps == 1 ? JCS_GRAYSCALE : JCS_RGB;
        jpeg_set_defaults(&cinfo);
        jpeg_set_quality(&cinfo, 95, TRUE);
        jpeg_start_compress(&cinfo, TRUE);
        std::vector<uint8_t> row(pixels.begin(), pixels.begin() + static_cast<size_t>(w) * comps);
        while (cinfo.next_scanline < cinfo.image_height) {
            std::copy(pixels.begin() + static_cast<size_t>(cinfo.next_scanline) * w * comps,
                      pixels.begin() + static_cast<size_t>(cinfo.next_scanline + 1) * w * comps, row.begin());
            JSAMPROW rp = row.data();
            jpeg_write_scanlines(&cinfo, &rp, 1);
        }
        jpeg_finish_compress(&cinfo);
        std::string jpeg(reinterpret_cast<char *>(outBuf), outSize);
        free(outBuf);
        jpeg_destroy_compress(&cinfo);
        return jpeg;
    };
    // 主图全黑；蒙版左半白（不透明）、右半黑（全透明）
    const int w = 32, h = 32;
    std::vector<uint8_t> black(static_cast<size_t>(w) * h * 3, 0);
    std::vector<uint8_t> mask(static_cast<size_t>(w) * h, 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w / 2; ++x)
            mask[static_cast<size_t>(y) * w + x] = 255;
    const std::vector<Obj> extra = {
        {" /Type /XObject /Subtype /Image /Width 32 /Height 32 /ColorSpace /DeviceRGB /BitsPerComponent 8"
         " /Filter /DCTDecode /SMask 6 0 R", compress(w, h, 3, black), true},
        {" /Type /XObject /Subtype /Image /Width 32 /Height 32 /ColorSpace /DeviceGray /BitsPerComponent 8"
         " /Filter /DCTDecode", compress(w, h, 1, mask), true},
    };
    Scene sc;
    if (!openScene("jpegsmask", onePage("0 0 200 200", " /Resources << /XObject << /Im0 5 0 R >> >>",
                                         "q 100 0 0 100 50 50 cm /Im0 Do Q\n", extra), 2, &sc)) {
        CHECK(false, "jpeg smask: open");
        return;
    }
    CHECK(isDark(pxAtUser(sc, 70.0, 100.0)), "jpeg smask: opaque half shows the image");
    CHECK(isWhite(pxAtUser(sc, 130.0, 100.0)), "jpeg smask: transparent half shows the page");
}

// sh 操作符：渐变字典自带的 /Matrix（渐变坐标 → 用户空间），以及当前图形状态的填充不透明度 ca
void testShadingMatrixAndAlpha()
{
    // 轴从渐变空间的 0 到 50，/Matrix 横向放大 2 倍 → 用户空间 0 到 100：x = 50 处是红蓝各半
    const std::string resources =
        " /Resources << /Shading << /Sh << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 50 0]"
        " /Matrix [2 0 0 1 0 0] /Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >>"
        " /ExtGState << /Half << /Type /ExtGState /ca 0.5 >> >> >>";
    const std::string content =
        "0 g 10 120 100 40 re f\n"                 // 黑底
        "q 10 120 100 40 re W n /Half gs /Sh sh Q\n" // 半透明渐变盖在黑底上
        "q 10 30 100 40 re W n /Sh sh Q\n";         // 不透明渐变
    Scene sc;
    if (!openScene("shmatrix", onePage("0 0 200 200", resources, content, {}), 2, &sc)) {
        CHECK(false, "shading matrix: open");
        return;
    }
    // 轴在用户空间 0…100（与剪裁框的左边无关）：x = 12 处 t ≈ 0.12
    CHECK(nearRgb(pxAtUser(sc, 12.0, 50.0), 224, 0, 31, 10) && nearRgb(pxAtUser(sc, 98.0, 50.0), 5, 0, 250, 10),
          "shading matrix: axis stretched by the shading's own matrix");
    CHECK(nearRgb(pxAtUser(sc, 60.0, 50.0), 102, 0, 153, 14), "shading matrix: midpoint at x = 50");
    // 盖在黑底上的半透明渐变：颜色与黑底各半
    CHECK(nearRgb(pxAtUser(sc, 12.0, 140.0), 112, 0, 15, 12) && nearRgb(pxAtUser(sc, 98.0, 140.0), 2, 0, 125, 12),
          "shading alpha: ca applies to sh");
}

// 渐变字典的 /Domain：轴上参数 0…1 先映射到 [t0 t1] 再交给函数；/BBox：矩形之外不画
void testShadingDomainAndBBox()
{
    const std::string resources =
        " /Resources << /Shading << /ShD << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0]"
        " /Domain [-1 1] /Function << /FunctionType 2 /Domain [0 1] /C0 [0 0 0] /C1 [1 1 1] /N 1 >> >>"
        " /ShB << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] /BBox [40 0 60 100]"
        " /Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >> >>";
    const std::string content = "q 0 100 100 40 re W n /ShD sh Q\n"
                                "q 0 30 100 40 re W n /ShB sh Q\n";
    Scene sc;
    if (!openScene("shdomain", onePage("0 0 200 200", resources, content, {}), 2, &sc)) {
        CHECK(false, "shading domain: open");
        return;
    }
    // 输入 = −1 + 2t，再被函数自己的定义域 [0 1] 截住：t ≤ 0.5 全黑，之后线性变白
    CHECK(grayOf(pxAtUser(sc, 25.0, 120.0)) <= 8 && grayOf(pxAtUser(sc, 50.0, 120.0)) <= 8,
          "shading domain: parameter mapped into [t0 t1] before the function");
    CHECK(std::abs(grayOf(pxAtUser(sc, 75.0, 120.0)) - 128) <= 8
              && std::abs(grayOf(pxAtUser(sc, 95.0, 120.0)) - 229) <= 10,
          "shading domain: the mapped range is linear in t");
    // /BBox 只留 x 40…60 的一段
    CHECK(isWhite(pxAtUser(sc, 30.0, 50.0)) && isWhite(pxAtUser(sc, 70.0, 50.0))
              && nearRgb(pxAtUser(sc, 45.0, 50.0), 128, 0, 127, 14),
          "shading bbox: the shading is clipped to its /BBox");
}

// ---------- 旋转文字 ----------

// 旋转文字的朝向。测试字体的 A 是底边在基线上、顶点朝上的三角形（40 pt 时底边 (4,0)–(20,0)，
// 顶点 (12,28)）：绕文字位置 (200,100) 逆时针转 90° 后顶点在它的左侧、底边竖着在右；顺时针
// 转 90° 则到了右下方；转 45° 时顶点在左上方。
// （曾把 FreeType 矩阵的 xy、yx 两个系数填反，所有带角度的文字都朝相反方向转、字符互相重叠；
// 按面积相等的断言查不出来，这里直接断言墨迹落在哪一侧）
void testRotatedTextOrientation()
{
    const std::string ttf = buildTinyTtf();
    const std::vector<Obj> fontObjs = {
        {"<< /Type /Font /Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 66 /Widths [700 300] /FontDescriptor 7 0 R /Encoding /WinAnsiEncoding >>"}, // 5
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true},                                                                                      // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"}};                     // 7
    const std::string pageEntries = " /Resources << /Font << /F1 5 0 R >> >>";
    auto open = [&](const std::string &name, const std::string &tm, const std::string &text, Scene *sc) {
        return openScene(name, onePage("0 0 300 300", pageEntries,
                                       "BT /F1 40 Tf 0 0 0 rg " + tm + " (" + text + ") Tj ET\n", fontObjs), 2,
                         sc);
    };
    struct Case {
        const char *name;
        std::string tm;
        Vec2 ink;   // 三角形的重心：应有墨
        Vec2 blank; // 朝相反方向转时三角形所在的位置：应无墨
    };
    const Case cases[] = {
        {"rot-90ccw", "0 1 -1 0 200 100 Tm", Vec2(190.7, 112), Vec2(209.3, 88)},
        {"rot-90cw", "0 -1 1 0 200 100 Tm", Vec2(209.3, 88), Vec2(190.7, 112)},
        {"rot-45", "0.707107 0.707107 -0.707107 0.707107 200 100 Tm", Vec2(201.9, 115.1), Vec2(215.1, 98.1)},
    };
    for (const Case &c : cases) {
        Scene sc;
        if (!open(c.name, c.tm, "A", &sc)) {
            CHECK(false, c.name);
            continue;
        }
        CHECK(isDark(pxAtUser(sc, c.ink.x, c.ink.y)), (std::string(c.name) + ": ink on the correct side").c_str());
        CHECK(isWhite(pxAtUser(sc, c.blank.x, c.blank.y)),
              (std::string(c.name) + ": nothing on the mirrored side").c_str());
    }
    // 推进方向：逆时针 90° 的 "AB" 从下往上排（A 的字宽 0.7 em = 28 pt），B 的方块在 A 上方、
    // 字头同样朝左（x 176…200）
    {
        Scene sc;
        if (!open("rot-90ccw-ab", "0 1 -1 0 200 100 Tm", "AB", &sc)) {
            CHECK(false, "rot-90ccw-ab: open");
        } else {
            CHECK(isDark(pxAtUser(sc, 188.0, 140.0)),
                  "rotated text: advance goes along the rotated baseline, glyph tops to the left");
        }
    }
    // /Rotate 90 的页面：整页文字都经页面矩阵旋转，字头应朝着视图的上方（三角形内部靠近顶点的
    // 一点有墨；绕文字位置转 180° 的对应处没有）
    {
        Scene sc;
        if (!openScene("rot-90page", onePage("0 0 300 200", pageEntries + " /Rotate 90",
                                             "BT /F1 40 Tf 0 0 0 rg 150 100 Td (A) Tj ET\n", fontObjs),
                       2, &sc)) {
            CHECK(false, "rotated page: open");
        } else {
            PageRenderer &r = *sc.renderer;
            const Area apex = r.userToView(Area(160, 112, 160, 112), 2, 2);
            const Area mirror = r.userToView(Area(140, 88, 140, 88), 2, 2);
            CHECK(isDark(px(sc, static_cast<int>(apex.l), static_cast<int>(apex.t)))
                      && isWhite(px(sc, static_cast<int>(mirror.l), static_cast<int>(mirror.t))),
                  "rotated page: glyphs upright in the view");
        }
    }
}

// ---------- 表单的资源继承 ----------

// 带 /Group /Transparency 的表单没有 /Resources 时沿用页面的资源（Distiller 一类工具这么写）：
// 表单里的 /BM /Multiply 和字体都来自页面。页面上的黑方块是底，表单用正片叠底在其上画绿块，
// 绿 × 黑 = 黑；资源没继承到时 gs 失效，画出来是纯绿。
// （曾在这里把隐式资源传成空值：正片叠底失效成不透明色块盖住文字，表单里的文字也不画）
void testFormInheritsResources()
{
    const std::string ttf = buildTinyTtf();
    const std::vector<Obj> extra = {
        {" /Type /XObject /Subtype /Form /BBox [0 0 200 100] /Group << /Type /Group /S /Transparency >>",
         "/Mul gs 0 1 0 rg 100 20 60 60 re f\nBT /F1 40 Tf 0 0 0 rg 20 20 Td (A) Tj ET\n", true},                 // 5
        {"<< /Type /ExtGState /BM /Multiply >>"},                                                                   // 6
        {"<< /Type /Font /Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 66 /Widths [700 300] /FontDescriptor 9 0 R /Encoding /WinAnsiEncoding >>"}, // 7
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true},                     // 8
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 8 0 R >>"}, // 9
    };
    const std::string entries = " /Resources << /XObject << /Fm0 5 0 R >> /ExtGState << /Mul 6 0 R >> /Font << /F1 7 0 R >> >>";
    const std::string content = "BT /F1 40 Tf 0 0 0 rg 100 20 Td (B) Tj ET\n/Fm0 Do\n";
    Scene sc;
    if (!openScene("form-inherit", onePage("0 0 200 100", entries, content, extra), 2, &sc)) {
        CHECK(false, "form inherit: open");
        return;
    }
    CHECK(nearRgb(pxAtUser(sc, 112.0, 32.0), 0, 0, 0), "form inherit: /BM /Multiply from the page resources applies");
    CHECK(isDark(pxAtUser(sc, 32.0, 30.0)), "form inherit: text in the form drawn with the page's font");
    CHECK(isWhite(pxAtUser(sc, 170.0, 50.0)), "form inherit: nothing outside the form's drawing");
}

// ---------- 表单控件的外观状态 ----------

// 复选框、单选按钮的外观状态：/AP /N 是状态字典时按 /AS 取外观；没有 /AS 时取字段的值 /V；
// 都没有就是未选中。/AS、/V 都是字段的可继承属性，控件自己没有时找父字段。指名的状态在 /N 里
// 没有时按未选中处理，未选中的外观也没有就不画——不能退回去取"开"的外观，否则未选中的框
// 显示成选中（法国税单 160F-2019 的复选框、acrobat 表单的单选按钮都这样写）
void testWidgetAppearanceStates()
{
    std::vector<Obj> objs = onePage("0 0 200 300", "", "", {});
    auto add = [&objs](const Obj &o) {
        objs.push_back(o);
        return static_cast<int>(objs.size());
    };
    const int apOff = add({" /Type /XObject /Subtype /Form /BBox [0 0 20 20]", "0 0 1 rg 1 1 18 18 re f\n", true});
    const int apYes = add({" /Type /XObject /Subtype /Form /BBox [0 0 20 20]", "1 0 0 rg 1 1 18 18 re f\n", true});
    const std::string both = "/Off " + std::to_string(apOff) + " 0 R /Yes " + std::to_string(apYes) + " 0 R";
    const std::string yesOnly = "/Yes " + std::to_string(apYes) + " 0 R";
    const std::string radio = "/Off " + std::to_string(apOff) + " 0 R /Two " + std::to_string(apYes) + " 0 R";
    struct Case {
        const char *name;
        std::string states; // /AP /N 里的状态
        std::string own;    // 控件自己的字段属性
        std::string parent; // 父字段的字段属性（空 = 没有父字段）
        int r, g, b;        // 控件中央应有的颜色
    };
    const Case cases[] = {
        {"as-off", both, " /AS /Off", "", 0, 0, 255},
        {"as-off-without-off-ap", yesOnly, " /AS /Off", "", 255, 255, 255},
        {"no-state", both, "", "", 0, 0, 255},
        {"no-state-without-off-ap", yesOnly, "", "", 255, 255, 255},
        {"parent-as-off", yesOnly, "", " /AS /Off /V /Off", 255, 255, 255},
        {"as-yes", both, " /AS /Yes", "", 255, 0, 0},
        {"parent-as-yes", both, "", " /AS /Yes /V /Yes", 255, 0, 0},
        {"v-off", yesOnly, " /V /Off", "", 255, 255, 255},
        {"parent-v-yes", both, "", " /V /Yes", 255, 0, 0},
        {"radio-not-selected", radio, "", " /V /One", 0, 0, 255},
    };
    std::string annots, fields;
    std::vector<std::pair<double, Rgb>> probes;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const Case &c = cases[i];
        const int y = 260 - static_cast<int>(i) * 24;
        std::string parentRef;
        if (!c.parent.empty()) {
            const int widgetNum = static_cast<int>(objs.size()) + 2; // 父字段先入列，控件紧随其后
            add({"<< /T (g" + std::to_string(i) + ") /FT /Btn /Kids [" + std::to_string(widgetNum) + " 0 R]"
                 + c.parent + " >>"});
            parentRef = " /Parent " + std::to_string(widgetNum - 1) + " 0 R";
            fields += " " + std::to_string(widgetNum - 1) + " 0 R";
        }
        const int widget = add({"<< /Type /Annot /Subtype /Widget /FT /Btn /F 4 /Rect [20 " + std::to_string(y)
                               + " 40 " + std::to_string(y + 20) + "] /AP << /N <<" + c.states + " >> >>" + c.own
                               + parentRef + " >>"});
        if (parentRef.empty())
            fields += " " + std::to_string(widget) + " 0 R";
        annots += " " + std::to_string(widget) + " 0 R";
        probes.emplace_back(y + 10, Rgb{c.r, c.g, c.b});
    }
    objs[0].body = "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [" + fields + "] >> >>";
    objs[2].body = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 300] /Contents 4 0 R /Annots ["
                   + annots + "] >>";
    Scene sc;
    if (!openScene("widget-states", objs, 2, &sc)) {
        CHECK(false, "widget states: open");
        return;
    }
    for (size_t i = 0; i < probes.size(); ++i) {
        const Rgb c = pxAtUser(sc, 30.0, probes[i].first);
        CHECK(nearRgb(c, probes[i].second.r, probes[i].second.g, probes[i].second.b), cases[i].name);
    }
}

// ---------- 渐变的扫描范围 ----------

// 渐变逐像素扫描的范围要按渐变自己的几何取，不能拿"轴端点、圆心向外各伸一个画布对角线"来估：
// 渐变的轴、圆心离画布很远时（轴定义在页面底边之外、只渲染页面下部的切片；末端延伸的径向渐变
// 圆心在画布外）估出来的范围够不着或只够到一部分，整块区域漏画。带 /Background 的渐变在带状区
// 之外也要铺背景色，与轴在哪里无关。整页与三块切片（各含一种情况）的同一位置颜色应相同
void testShadingScanRange()
{
    const std::string fn = "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >>";
    const std::string resources =
        " /Resources << /Shading << "
        "/ShH << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 -150 500 -150] /Extend [false false] " + fn + " >> "
        "/ShV << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 0 400] /Extend [false false] " + fn + " >> "
        "/ShR << /ShadingType 3 /ColorSpace /DeviceRGB /Coords [-300 200 0 -290 200 60] /Extend [false true] " + fn + " >> "
        "/ShB << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [200 -150 210 -150] /Extend [false false] /Background [0 1 0] " + fn + " >> "
        ">> >>";
    const std::string content =
        "q 20 70 100 60 re W n /ShH sh Q\n"  // 横向渐变，轴在页面下方 150 pt
        "q 230 50 50 60 re W n /ShV sh Q\n"  // 纵向渐变，轴在页面左边缘
        "q 400 30 60 60 re W n /ShR sh Q\n"  // 径向渐变，圆心在页面左侧 300 pt 之外，末端延伸
        "q 120 20 60 50 re W n /ShB sh Q\n"; // 带背景色：轴很短，矩形里全是带状区之外
    Scene sc;
    if (!openScene("shading-range", onePage("0 0 500 400", resources, content, {}), 1, &sc)) {
        CHECK(false, "shading range: open");
        return;
    }
    struct Probe {
        const char *name;
        double x, y;
        int r, g, b;
    };
    const Probe probes[] = {
        {"horizontal axis far below", 30.5, 100, 239, 0, 16},  // t = 30.5 / 500
        {"vertical axis far left", 240.5, 80, 204, 0, 51},     // t = 80.5 / 400
        {"radial with far centre, extended", 430.5, 60, 0, 0, 255},
        {"background fills the whole area", 150.5, 68, 0, 255, 0},
    };
    for (const Probe &p : probes)
        CHECK(nearRgb(pxAtUser(sc, p.x, p.y), p.r, p.g, p.b, 6), p.name);
    // 三块切片：左下（横向渐变）、中下（纵向渐变、背景色）、右下（径向渐变）
    const int origins[][2] = {{0, 250}, {100, 250}, {350, 250}};
    for (const auto &origin : origins) {
        PixelBuffer part;
        part.allocate(150, 150);
        sc.renderer->render(part, 500, 400, origin[0], origin[1]);
        for (const Probe &p : probes) {
            const int px = static_cast<int>(std::floor(p.x)) - origin[0];
            const int py = static_cast<int>(std::floor(400 - p.y)) - origin[1];
            if (px < 0 || py < 0 || px >= 150 || py >= 150)
                continue;
            const uint32_t v = part.pixel(px, py);
            const Rgb c{static_cast<int>((v >> 16) & 255), static_cast<int>((v >> 8) & 255),
                        static_cast<int>(v & 255)};
            CHECK(nearRgb(c, p.r, p.g, p.b, 6), (std::string("shading range, slice: ") + p.name).c_str());
        }
    }
}

// ---------- 平铺图案的步长 ----------

// 沿一列量出的边界位置对序号做直线拟合，返回斜率；残差的最大值写入 *residual
float fitSlope(const std::vector<float> &positions, float *residual)
{
    const size_t n = positions.size();
    float meanY = 0.f;
    for (float v : positions)
        meanY += v;
    meanY /= static_cast<float>(n);
    const float meanX = static_cast<float>(n - 1) / 2.f;
    float num = 0.f, den = 0.f;
    for (size_t i = 0; i < n; ++i) {
        num += (static_cast<float>(i) - meanX) * (positions[i] - meanY);
        den += (static_cast<float>(i) - meanX) * (static_cast<float>(i) - meanX);
    }
    const float slope = num / den;
    *residual = 0.f;
    for (size_t i = 0; i < n; ++i)
        *residual = std::max(*residual, std::fabs(positions[i] - (meanY + slope * (static_cast<float>(i) - meanX))));
    return slope;
}

// 平铺图案的格子步长按设备矩阵的线性部分算，不能拿"步长端点 − 原点"相减：图案原点离页面很远时
// （这里在 50 万 pt 之外）相减的舍入误差远大于取整的容差，步长 60.48 px 会被推成 60.5。
// 步长不是整像素，贴图取 2 格共 121 px：色段边界的间距应是半个周期 30.24 px，不漂移。
// （贴图只取一格时只能取整像素，周期 60 px，17 个周期下来边界漂出 8 px）
void testTilingStepPrecision()
{
    const std::vector<Obj> extra = {
        {" /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 30 30.24] /XStep 30 /YStep 30.24"
         " /Matrix [1 0 0 1 0 500000.1] /Resources << >>",
         "1 0 0 rg 0 0 30 15.12 re f\n0 0 1 rg 0 15.12 30 15.12 re f\n", true}};
    const std::string entries = " /Resources << /Pattern << /P0 5 0 R >> >>";
    Scene sc;
    if (!openScene("tiling-step", onePage("0 0 200 600", entries, "/Pattern cs /P0 scn 10 10 180 580 re f\n",
                                          extra), 2, &sc)) {
        CHECK(false, "tiling step: open");
        return;
    }
    // 沿一列自下而上找红蓝交界：上方蓝、下方红。过渡行是混合色时按蓝色占比定出小数位置
    std::vector<float> bounds;
    int prev = -1;          // 已经看过的上一行纯色（在下面）的颜色：0 红 1 蓝
    bool mixedSeen = false; // 那行纯色之后已经过了交界（交界的混合色行不能再多记一次）
    for (int py = sc.buf.height() - 21; py >= 20; --py) {
        const Rgb c = px(sc, 100, py);
        const float blue = (255.f - static_cast<float>(c.r)) / 255.f; // 纯红 0，纯蓝 1
        if (blue > 0.02f && blue < 0.98f) {
            // 混合色行的上段红、下段蓝：蓝色占比 blue 就是交界离本行底边的距离
            bounds.push_back(static_cast<float>(py) + (prev == 1 ? 1.f - blue : blue));
            mixedSeen = true;
        } else {
            // 纯色之间的交界在本行（新颜色，在上）的下边缘
            if (prev >= 0 && (blue > 0.5f ? 1 : 0) != prev && !mixedSeen)
                bounds.push_back(static_cast<float>(py + 1));
            prev = blue > 0.5f ? 1 : 0;
            mixedSeen = false;
        }
    }
    if (bounds.size() < 20) {
        CHECK(false, "tiling step: stripes painted");
        return;
    }
    float residual = 0.f;
    const float slope = fitSlope(bounds, &residual);
    CHECK(std::fabs(slope + 30.24f) < 0.05f,
          ("tiling step: stripe spacing follows the true 60.48 px step, not a rounded one (slope " + std::to_string(slope) + ")").c_str());
    CHECK(residual <= 0.2f, ("tiling step: stripe boundaries do not drift over the page (residual " + std::to_string(residual) + ")").c_str());
}

// 步长 2.4 px（不是整像素）：贴图取 5 格共 12 px，条纹按真实周期排列。只取一格时周期取整成
// 2 px，第 20 条条纹就偏出 8 px
void testTilingFractionalStep()
{
    const std::vector<Obj> extra = {
        {" /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 2.4] /XStep 10 /YStep 2.4"
         " /Resources << >>",
         "0 g 0 0 10 0.5 re f\n", true}};
    const std::string entries = " /Resources << /Pattern << /P0 5 0 R >> >>";
    Scene sc;
    if (!openScene("tiling-fraction", onePage("0 0 60 100", entries, "/Pattern cs /P0 scn 10 10 40 80 re f\n",
                                              extra), 1, &sc)) {
        CHECK(false, "tiling fraction: open");
        return;
    }
    // 第 n 条线占用户空间 y ∈ [2.4n, 2.4n + 0.5]：量它的墨迹中心所在的像素行
    std::vector<float> centres;
    for (int n = 10; n <= 30; ++n) {
        const float edge = 100.f - 2.4f * n; // 线的下边缘（像素行坐标）
        double sum = 0, weighted = 0;
        for (int py = static_cast<int>(edge) - 3; py <= static_cast<int>(edge) + 3; ++py) {
            const double ink = 255 - px(sc, 30, py).r;
            sum += ink;
            weighted += ink * (py + 0.5);
        }
        if (sum < 60) {
            CHECK(false, "tiling fraction: stripes painted");
            return;
        }
        centres.push_back(static_cast<float>(weighted / sum));
    }
    float residual = 0.f;
    const float slope = fitSlope(centres, &residual);
    CHECK(std::fabs(slope + 2.4f) < 0.02f, "tiling fraction: stripes follow the true 2.4 px period");
    CHECK(residual <= 0.3f, "tiling fraction: stripe positions stay on the true period");
}

// 多格合一的贴图按超采样渲染，格子的边落在超采样像素的边界上：铺满格子的纯色没有浅色的缝
void testTilingSeamlessCells()
{
    const std::vector<Obj> extra = {
        {" /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 2.4 2.4] /XStep 2.4 /YStep 2.4"
         " /Resources << >>",
         "1 0 0 rg 0 0 2.4 2.4 re f\n", true}};
    const std::string entries = " /Resources << /Pattern << /P0 5 0 R >> >>";
    Scene sc;
    if (!openScene("tiling-seamless", onePage("0 0 30 30", entries, "/Pattern cs /P0 scn 0 0 30 30 re f\n",
                                              extra), 1, &sc)) {
        CHECK(false, "tiling seamless: open");
        return;
    }
    int worst = 0;
    for (int py = 0; py < sc.buf.height(); ++py) {
        for (int x = 0; x < sc.buf.width(); ++x) {
            const Rgb c = px(sc, x, py);
            worst = std::max(worst, std::max(255 - static_cast<int>(c.r),
                                             std::max(static_cast<int>(c.g), static_cast<int>(c.b))));
        }
    }
    CHECK(worst <= 1, "tiling seamless: a cell-sized fill tiles as one uniform colour");
}

// 格子内容伸到斜对角邻格时，各格按图案空间的格号先后叠压：对角邻格后画，盖在上面（与单格
// 贴图相同）。页面 y 轴向下，按设备行号从上往下画次序正好相反，满页会变成后画的那种颜色
void testTilingCellOrder()
{
    const std::vector<Obj> extra = {
        {" /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 20.8 20.8] /XStep 10.4"
         " /YStep 10.4 /Resources << >>",
         "1 0 0 rg 0 0 10.4 10.4 re f 0 0 1 rg 10.4 10.4 10.4 10.4 re f\n", true}};
    const std::string entries = " /Resources << /Pattern << /P0 5 0 R >> >>";
    Scene sc;
    if (!openScene("tiling-order", onePage("0 0 40 40", entries, "/Pattern cs /P0 scn 0 0 40 40 re f\n", extra),
                   1, &sc)) {
        CHECK(false, "tiling order: open");
        return;
    }
    int blue = 0, red = 0;
    for (int py = 1; py < sc.buf.height() - 1; ++py) {
        for (int x = 1; x < sc.buf.width() - 1; ++x) {
            const Rgb c = px(sc, x, py);
            if (c.b > 200 && c.r < 100)
                ++blue;
            if (c.r > 200 && c.b < 100)
                ++red;
        }
    }
    CHECK(blue == 0, "tiling order: the diagonal neighbour's cell is painted on top, as with a one-cell tile");
    CHECK(red == 38 * 38, "tiling order: the whole area is covered");
}

// 字形轮廓的展平容差与轮廓点同为 em：描边、剪裁、图案填充的文字里曲线要足够细。
// 容差曾误乘了字体单位数（成了 0.2 em），O 的每段弧被一条弦代替，整条轮廓只剩十来个点
void testGlyphOutlineTolerance()
{
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"}, // 5
    };
    Scene sc;
    if (!openScene("outline-tolerance",
                   onePage("0 0 200 100", " /Resources << /Font << /F1 5 0 R >> >>", "", extra), 1, &sc)) {
        CHECK(false, "outline tolerance: open");
        return;
    }
    DocumentCtx *ctx = sc.ctx.get();
    const std::shared_ptr<FontFace> font = FontFace::fromFontDict(
        ctx, varAsDict(ctx->resolve(makeRef(static_cast<uint32_t>(5)))), nullptr);
    if (!font) {
        CHECK(false, "outline tolerance: font loaded");
        return;
    }
    std::vector<std::vector<Vec2>> outline;
    const uint32_t gid = font->glyphForCode('O');
    if (!gid || !font->glyphOutline(gid, 0.0002f, outline)) {
        CHECK(false, "outline tolerance: outline of O");
        return;
    }
    int points = 0;
    float longest = 0.f;
    for (const std::vector<Vec2> &contour : outline) {
        points += static_cast<int>(contour.size());
        for (size_t i = 0; i < contour.size(); ++i) {
            const Vec2 a = contour[i], b = contour[(i + 1) % contour.size()];
            longest = std::max(longest, std::hypot(a.x - b.x, a.y - b.y));
        }
    }
    // O 的上下缘曲率很低，那里的弦可以长到 0.1 em 上下（控制点离弦已在容差之内）；缺陷时整条弧
    // 是一条 0.3 em 以上的弦
    CHECK(points >= 60 && longest < 0.2f,
          ("outline tolerance: curves are subdivided in em units (" + std::to_string(points) + " points, longest chord "
           + std::to_string(longest) + " em)").c_str());
}

// 内联图像的过滤器用缩写键 /F 写（名字或数组）。这个键曾没有归一化成 /Filter：内联图像的原始
// 字节不经解码直接当像素画——CCITT 扫描件成了黑块，Flate、ASCIIHex 的成了乱码
// （bug1795263.pdf 标题里的连字符是一张 28×120 的内联 CCITT 图像，画成了黑方块）
void testInlineImageFilters()
{
    // 10×10 的灰度图：左半黑、右半白，写成 ASCIIHex；10×10 的 RGB 图：中间两列黑，
    // 其余左半红、右半绿，先 Flate 再 ASCIIHex（过滤器数组）；8×4 的一位图：每行第 2–6 列黑，
    // G4 编码
    std::string grayHex;
    std::string rgb;
    const std::string black(3, '\0'), red("\xff\0\0", 3), green("\0\xff\0", 3);
    for (int y = 0; y < 10; ++y) {
        grayHex += "0000000000FFFFFFFFFF";
        rgb += black + red + red + red + red + green + green + green + green + green;
    }
    std::string rgbHex;
    for (unsigned char c : flate(rgb)) {
        rgbHex += "0123456789ABCDEF"[c >> 4];
        rgbHex += "0123456789ABCDEF"[c & 15];
    }
    const std::string ccitt = std::string("\x2e\xff\xf0", 3);
    const std::string content =
        "q 20 0 0 20 0 10 cm BI /CS /G /W 10 /H 10 /BPC 8 /F /AHx ID " + grayHex + "> EI Q\n"
        + "q 20 0 0 20 30 10 cm BI /CS /RGB /W 10 /H 10 /BPC 8 /F [/AHx /Fl] ID " + rgbHex + "> EI Q\n"
        + "q 16 0 0 8 70 10 cm BI /CS /G /W 8 /H 4 /BPC 1 /F /CCF /DP <</K -1 /Columns 8>> ID " + ccitt
        + " EI Q\n";
    Scene sc;
    if (!openScene("inline-filters", onePage("0 0 100 40", "", content), 2, &sc)) {
        CHECK(false, "inline image: open");
        return;
    }
    // 两张 10×10 的图各占 20×20 pt（屏幕 40×40 像素，列 20…60、60…100，行 20…60）；
    // 8×4 的图占 16×8 pt（列 140…172，行 44…60），每行 4 像素高，第 2–6 列黑（列 148…164）
    CHECK(isDark(px(sc, 10, 40)) && isWhite(px(sc, 30, 40)), "inline image: /F /AHx is applied");
    CHECK(nearRgb(px(sc, 66, 40), 255, 0, 0, 10) && nearRgb(px(sc, 96, 40), 0, 255, 0, 10),
          "inline image: a filter array written as /F [/AHx /Fl] is applied");
    CHECK(isDark(px(sc, 156, 54)) && isDark(px(sc, 156, 58)) && isWhite(px(sc, 144, 58))
              && isWhite(px(sc, 168, 58)),
          "inline image: /F /CCF with /DP is decoded (black run on every row)");
}

// ---------- 文本层 ----------

// Type3 字形的过程里画的文字是字形的图画，不是页面的文字：文本层只取页面自己显示的字
void testType3GlyphTextIsArtwork()
{
    const std::string ttf = buildTinyTtf();
    const std::vector<Obj> extra = {
        {"", "BT /F1 1000 Tf 0 0 0 rg 0 0 Td (B) Tj ET\n", true},                              // 5 字形过程
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true}, // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 32 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"}, // 7
        {"<< /Type /Font /Subtype /TrueType /BaseFont /TinyTest /FirstChar 65 /LastChar 66 /Widths [700 300] /FontDescriptor 7 0 R /Encoding /WinAnsiEncoding >>"}, // 8
        {"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 700] /FontMatrix [0.001 0 0 0.001 0 0]"
         " /CharProcs << /gA 5 0 R >> /Encoding << /Type /Encoding /Differences [65 /gA] >>"
         " /FirstChar 65 /LastChar 65 /Widths [600] /Resources << /Font << /F1 8 0 R >> >> >>"}, // 9
    };
    // Type3 的 "A"（字宽 0.6 em = 12 pt）后面紧接页面自己画的 "B"
    const std::string content = "BT /T3 20 Tf 0 0 0 rg 50 300 Td (A) Tj ET\n"
                               "BT /F1 20 Tf 0 0 0 rg 62 300 Td (B) Tj ET\n";
    Scene sc;
    if (!openScene("type3-text", onePage("0 0 200 400", " /Resources << /Font << /T3 9 0 R /F1 8 0 R >> >>",
                                        content, extra), 2, &sc)) {
        CHECK(false, "type3 text: open");
        return;
    }
    // 字形过程里的方块照常画出（20 pt 的字形，方块占字形空间 0.1…0.5 × 0…0.6 em）
    CHECK(isDark(pxAtUser(sc, 56.0, 306.0)) && isDark(pxAtUser(sc, 68.0, 306.0)),
          "type3 text: glyph artwork and the page's own text both painted");
    const TextFlow *flow = sc.renderer->textFlow();
    CHECK(flow && flow->text() == U"AB", "type3 text: text inside glyph procedures is not page text");
    CHECK(flow && flow->textInArea(Area(0, 400, 200, 0)) == U"AB", "type3 text: selection text is the page's own");
}

// 没有 Unicode 的字符（这里是不带 ToUnicode 的 CID 字体里字形表里查不到的 CID 0）不输出给
// 上层：取词、框选复制都不带它。字符本身还在（占一个位置），前后的字照常输出
void testUnmappedCharNotOutput()
{
    const std::string ttf = buildTinyTtf();
    const std::string descendant = "/Type /Font /Subtype /CIDFontType2 /BaseFont /TinyTest "
                                   "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
                                   "/FontDescriptor 7 0 R /DW 1000 /CIDToGIDMap /Identity";
    const std::vector<Obj> fontObjs = {
        {"<< /Type /Font /Subtype /Type0 /BaseFont /TinyTest /Encoding /Identity-H /DescendantFonts [8 0 R] >>"}, // 5
        {" /Length1 " + std::to_string(ttf.size()) + " /Filter /FlateDecode", flate(ttf), true},                     // 6
        {"<< /Type /FontDescriptor /FontName /TinyTest /Flags 4 /FontBBox [0 0 500 700] /ItalicAngle 0 /Ascent 900 /Descent -250 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>"}, // 7
        {"<< " + descendant + " >>"},                                                                             // 8
    };
    // CID 0（.notdef，字符表里没有它）、CID 2（B）、CID 0
    Scene sc;
    if (!openScene("unmapped-char", onePage("0 0 200 200", " /Resources << /Font << /F1 5 0 R >> >>",
                                           "BT /F1 20 Tf 0 0 0 rg 50 100 Td <000000020000> Tj ET\n", fontObjs),
                   2, &sc)) {
        CHECK(false, "unmapped char: open");
        return;
    }
    const TextFlow *flow = sc.renderer->textFlow();
    CHECK(flow && flow->chars().size() == 3, "unmapped char: the character still occupies a place");
    if (!flow || flow->chars().size() != 3)
        return;
    CHECK(flow->textFrom(0, 1).empty() && flow->textFrom(2, 1).empty(), "unmapped char: no text for the character");
    CHECK(flow->textFrom(0, 3) == U"B", "unmapped char: the characters around it are output");
    CHECK(flow->textInArea(Area(0, 200, 200, 0)) == U"B", "unmapped char: selection text skips it");
}

// ZapfDingbats 的 /Differences 用 a109 一类字形名（不在拉丁字形名表里）：也要能取到 Unicode、画出字形
void testDingbatsDifferences()
{
    const std::vector<Obj> extra = {
        {"<< /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats /Encoding << /Type /Encoding"
         " /Differences [1 /a109 /a110 /a111 /a112] >> >>", "", false},
    };
    const std::string content = "0 g BT /F1 40 Tf 20 100 Td (\\001\\002\\003\\004) Tj ET\n";
    Scene sc;
    if (!openScene("dingbats", onePage("0 0 200 200", " /Resources << /Font << /F1 5 0 R >> >>", content, extra), 2,
                   &sc)) {
        CHECK(false, "dingbats: open");
        return;
    }
    CHECK(sc.renderer->textFlow() && sc.renderer->textFlow()->text() == U"♠♥♦♣", "dingbats: Differences glyph names a109… resolve to Unicode");
    CHECK(!isWhite(pxAtUser(sc, 30.0, 120.0)) && isWhite(pxAtUser(sc, 190.0, 120.0)), "dingbats: glyphs are drawn");
}

// ---- CCITT G3/G4 ----

// 模式码与 EOL（T.6 / T.4 的定长码，与游程码不同，就这十个）
const char *const kFaxV0 = "1";
const char *const kFaxVR1 = "011";
const char *const kFaxVR2 = "000011";
const char *const kFaxVR3 = "0000011";
const char *const kFaxVL1 = "010";
const char *const kFaxVL2 = "000010";
const char *const kFaxVL3 = "0000010";
const char *const kFaxHoriz = "001";
const char *const kFaxPass = "0001";
const char *const kFaxEol = "000000000001";

std::string faxCodeBits(const FaxCode &c)
{
    std::string s(static_cast<size_t>(c.len), '0');
    for (int i = 0; i < c.len; ++i)
        if (c.code & (1u << (c.len - 1 - i)))
            s[static_cast<size_t>(i)] = '1';
    return s;
}

// 游程的码字：贪心，每次减掉不超过剩余长度的最大加长码，最后是终止码
std::string faxRunCode(int run, bool white)
{
    const FaxCode *makeups = white ? kFaxWhiteMakeup : kFaxBlackMakeup;
    const size_t makeupCount = white ? kFaxWhiteMakeupCount : kFaxBlackMakeupCount;
    const FaxCode *terms = white ? kFaxWhiteTerm : kFaxBlackTerm;
    std::string out;
    while (run >= 64) {
        const FaxCode *best = nullptr;
        for (size_t i = 0; i < makeupCount; ++i)
            if (makeups[i].run <= run && (!best || makeups[i].run > best->run))
                best = &makeups[i];
        out += faxCodeBits(*best);
        run -= best->run;
    }
    for (size_t i = 0; i < 64; ++i)
        if (terms[i].run == run)
            return out + faxCodeBits(terms[i]);
    return out;
}

// 变化元素：位置，以及从该位置起的像素是不是白。位置 0 恒在，末尾三个哨兵颜色交替
struct FaxChange {
    int pos;
    bool white;
};

std::vector<FaxChange> faxChanges(const std::string &row)
{
    std::vector<FaxChange> out{{0, row[0] == '0'}};
    for (size_t x = 1; x < row.size(); ++x)
        if (row[x] != row[x - 1])
            out.push_back({static_cast<int>(x), row[x] == '0'});
    const bool lastWhite = row.back() == '0';
    const int end = static_cast<int>(row.size());
    out.push_back({end, !lastWhite});
    out.push_back({end, lastWhite});
    out.push_back({end, !lastWhite});
    return out;
}

std::string faxLine1D(const std::string &row)
{
    std::string out;
    int x = 0;
    bool white = true;
    while (x < static_cast<int>(row.size())) {
        int n = 0;
        while (x + n < static_cast<int>(row.size()) && ((row[static_cast<size_t>(x + n)] == '0') == white))
            ++n;
        out += faxRunCode(n, white);
        x += n;
        white = !white;
    }
    return out;
}

// 按 T.6 的朴素办法编一行：能通过就通过，偏差不超过 3 就垂直，否则水平。
// 这是测试自己的编码器，和解码器互为印证（口径另外拿 libtiff、poppler 对过）
std::string faxLine2D(const std::string &row, const std::string &ref)
{
    const std::vector<FaxChange> cur = faxChanges(row);
    const std::vector<FaxChange> reference = faxChanges(ref);
    const int width = static_cast<int>(row.size());
    std::string out;
    int a0 = -1;
    bool white = true;
    size_t ci = 0, ri = 0; // 两个游标都只随 a0 前进
    while (a0 < width) {
        while (cur[ci].pos <= a0)
            ++ci;
        size_t cj = ci;
        while (cur[cj].white == white)
            ++cj;
        const int a1 = cur[cj].pos, a2 = cur[cj + 1].pos;
        while (reference[ri].pos <= a0)
            ++ri;
        size_t rj = ri;
        while (reference[rj].white == white)
            ++rj;
        const int b1 = reference[rj].pos, b2 = reference[rj + 1].pos;
        if (b2 < a1) {
            out += kFaxPass;
            a0 = b2;
        } else if (std::abs(a1 - b1) <= 3) {
            static const char *const codes[7] = {kFaxVL3, kFaxVL2, kFaxVL1, kFaxV0, kFaxVR1, kFaxVR2, kFaxVR3};
            out += codes[a1 - b1 + 3];
            a0 = a1;
            white = !white;
        } else {
            out += kFaxHoriz + faxRunCode(a1 - std::max(a0, 0), white) + faxRunCode(a2 - a1, !white);
            a0 = a2;
        }
    }
    return out;
}

// k < 0：G4；k = 0：MH；k > 0：MR（首行与每 K 行二维之后是一维行）。行像素 '0' 白 '1' 黑
std::string faxEncode(const std::vector<std::string> &rows, int k, bool eol, bool byteAlign)
{
    std::string out;
    int twoDLeft = 0;
    for (size_t y = 0; y < rows.size(); ++y) {
        bool oneD = k == 0 || (k > 0 && (y == 0 || twoDLeft == 0));
        if (k > 0)
            twoDLeft = oneD ? k : twoDLeft - 1;
        if (k >= 0 && eol)
            out += kFaxEol;
        if (k > 0)
            out += oneD ? '1' : '0';
        out += oneD ? faxLine1D(rows[y]) : faxLine2D(rows[y], y ? rows[y - 1] : std::string(rows[y].size(), '0'));
        if (byteAlign)
            out.append((-static_cast<int>(out.size())) & 7, '0');
    }
    out += kFaxEol;
    out += kFaxEol;
    return out;
}

std::vector<uint8_t> faxBytes(const std::string &bits)
{
    std::vector<uint8_t> out;
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (size_t j = 0; j < 8; ++j)
            b = static_cast<uint8_t>((b << 1) | (i + j < bits.size() && bits[i + j] == '1' ? 1 : 0));
        out.push_back(b);
    }
    return out;
}

// 用引擎的解码器解出各行（'0' 白 '1' 黑）；解码器报告失败时 ok 置假
std::vector<std::string> faxDecode(const std::string &bits, int columns, int rows, int k, bool eol, bool byteAlign,
                                   bool blackIs1, bool *ok = nullptr)
{
    FaxParams p;
    p.k = k;
    p.columns = columns;
    p.rows = rows;
    p.endOfLine = eol;
    p.byteAlign = byteAlign;
    p.blackIs1 = blackIs1;
    const std::vector<uint8_t> bytes = faxBytes(bits);
    std::vector<uint8_t> out;
    const bool good = decodeFax(bytes.data(), bytes.size(), p, out);
    if (ok)
        *ok = good;
    const size_t rowBytes = (static_cast<size_t>(columns) + 7) / 8;
    std::vector<std::string> result;
    for (int y = 0; y < rows && out.size() >= (static_cast<size_t>(y) + 1) * rowBytes; ++y) {
        std::string line(static_cast<size_t>(columns), '1');
        for (int x = 0; x < columns; ++x)
            if ((out[static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x >> 3)] >> (7 - (x & 7))) & 1)
                line[static_cast<size_t>(x)] = '0';
        result.push_back(line);
    }
    return result;
}

std::string faxInverted(const std::string &row)
{
    std::string out(row);
    for (char &c : out)
        c = c == '0' ? '1' : '0';
    return out;
}

// 伪随机的一幅图：后一行多是上一行平移几像素再改动几处，文字边缘那种结构
std::vector<std::string> faxRandomImage(uint32_t *seed, int w, int h)
{
    auto next = [seed]() { return *seed = *seed * 1664525u + 1013904223u; };
    auto pick = [next](int n) { return static_cast<int>(next() % static_cast<uint32_t>(n)); };
    std::vector<std::string> rows;
    std::string cur(static_cast<size_t>(w), '0');
    for (int y = 0; y < h; ++y) {
        if (y > 0 && next() % 5 != 0) {
            const int shift = static_cast<int>(next() % 7) - 3;
            for (int x = 0; x < w; ++x) {
                const int from = x - shift;
                cur[static_cast<size_t>(x)] = from >= 0 && from < w ? rows[static_cast<size_t>(y - 1)][static_cast<size_t>(from)] : '0';
            }
        } else {
            std::fill(cur.begin(), cur.end(), '0');
            int x = pick(4);
            while (x < w) {
                const int black = 1 + pick(pick(4) == 0 ? 60 : 6);
                for (int k = 0; k < black && x + k < w; ++k)
                    cur[static_cast<size_t>(x + k)] = '1';
                x += black + 1 + pick(pick(3) == 0 ? 80 : 8);
            }
        }
        for (int n = pick(4); n > 0; --n)
            cur[static_cast<size_t>(pick(w))] = cur[static_cast<size_t>(pick(w))] == '0' ? '1' : '0';
        rows.push_back(cur);
    }
    return rows;
}

} // namespace

// CCITT G3/G4 解码：码表自检，再拿测试自己的 T.4/T.6 编码器编随机图让引擎解回来
void testCcittFax()
{
    // 码表：终止码 64 个、加长码 40 个，各自是前缀码；几个码字钉死，防止重生成时弄坏
    CHECK(kFaxWhiteTermCount == 64 && kFaxBlackTermCount == 64, "ccitt: 64 terminating codes per colour");
    CHECK(kFaxWhiteMakeupCount == 40 && kFaxBlackMakeupCount == 40, "ccitt: 40 makeup codes per colour");
    auto prefixFree = [](const FaxCode *a, size_t na, const FaxCode *b, size_t nb) {
        std::vector<std::string> codes;
        for (size_t i = 0; i < na; ++i)
            codes.push_back(faxCodeBits(a[i]));
        for (size_t i = 0; i < nb; ++i)
            codes.push_back(faxCodeBits(b[i]));
        std::sort(codes.begin(), codes.end());
        for (size_t i = 1; i < codes.size(); ++i)
            if (codes[i].compare(0, codes[i - 1].size(), codes[i - 1]) == 0)
                return false;
        return true;
    };
    CHECK(prefixFree(kFaxWhiteTerm, kFaxWhiteTermCount, kFaxWhiteMakeup, kFaxWhiteMakeupCount), "ccitt: white codes are a prefix code");
    CHECK(prefixFree(kFaxBlackTerm, kFaxBlackTermCount, kFaxBlackMakeup, kFaxBlackMakeupCount), "ccitt: black codes are a prefix code");
    struct Pin {
        bool white;
        int run, len;
        uint32_t code;
    };
    const Pin pins[] = {
        {true, 0, 8, 0x35},    {true, 5, 4, 0xC},     {true, 63, 8, 0x34},   {true, 320, 8, 0x36},
        {true, 1728, 9, 0x9B}, {true, 2560, 12, 0x1F}, {false, 0, 10, 0x37},  {false, 2, 2, 0x3},
        {false, 6, 4, 0x2},    {false, 64, 10, 0xF},   {false, 1728, 13, 0x65}, {false, 1792, 11, 0x8},
    };
    for (const Pin &pin : pins) {
        const FaxCode *table = pin.run < 64 ? (pin.white ? kFaxWhiteTerm : kFaxBlackTerm)
                                            : (pin.white ? kFaxWhiteMakeup : kFaxBlackMakeup);
        const size_t count = pin.run < 64 ? 64 : (pin.white ? kFaxWhiteMakeupCount : kFaxBlackMakeupCount);
        std::string code;
        for (size_t i = 0; i < count; ++i)
            if (table[i].run == pin.run)
                code = faxCodeBits(table[i]);
        char msg[96];
        std::snprintf(msg, sizeof msg, "ccitt: code for %s run %d", pin.white ? "white" : "black", pin.run);
        CHECK(static_cast<int>(code.size()) == pin.len
                  && std::stoul(code, nullptr, 2) == pin.code, msg);
    }

    // 随机图往返：G4、MH、限 K 的 MR；带不带 EOL、字节对齐、BlackIs1
    struct Variant {
        int k;
        bool eol, byteAlign;
        const char *name;
    };
    const Variant variants[] = {
        {-1, false, false, "G4"}, {-1, false, true, "G4 byte-aligned"},
        {0, true, false, "MH with EOL"}, {0, false, false, "MH without EOL"}, {0, true, true, "MH with EOL, byte-aligned"},
        {2, true, false, "MR K=2"}, {100, true, false, "MR K=100"}, {7, true, true, "MR K=7, byte-aligned"},
    };
    const int widths[] = {1, 2, 3, 7, 8, 9, 17, 40, 64, 100, 255, 300};
    for (const Variant &v : variants) {
        uint32_t seed = 12345u + static_cast<uint32_t>(v.k * 31 + v.eol * 7 + v.byteAlign * 2);
        std::string firstBad;
        for (int t = 0; t < 24 && firstBad.empty(); ++t) {
            const int w = widths[t % 12], h = 1 + static_cast<int>(seed % 11);
            const std::vector<std::string> rows = faxRandomImage(&seed, w, h);
            const std::string bits = faxEncode(rows, v.k, v.eol, v.byteAlign);
            bool ok = false;
            const std::vector<std::string> back = faxDecode(bits, w, h, v.k, v.eol, v.byteAlign, false, &ok);
            if (!ok || back != rows)
                firstBad = "image " + std::to_string(t) + " (" + std::to_string(w) + "x" + std::to_string(h) + ")";
        }
        CHECK(firstBad.empty(), (std::string("ccitt: round trip ") + v.name + (firstBad.empty() ? "" : " failed at " + firstBad)).c_str());
    }
    {
        // BlackIs1：解出来的位反相
        uint32_t seed = 777u;
        const std::vector<std::string> rows = faxRandomImage(&seed, 100, 9);
        std::vector<std::string> want;
        for (const std::string &r : rows)
            want.push_back(faxInverted(r));
        CHECK(faxDecode(faxEncode(rows, -1, false, false), 100, 9, -1, false, false, true) == want, "ccitt: BlackIs1 inverts the bits");
    }
    {
        // 每个游程码都走到：白、黑各一段游程，长度正好把 40 个加长码各用一次再接终止码 63
        int total = 63;
        for (size_t i = 0; i < kFaxWhiteMakeupCount; ++i)
            total += kFaxWhiteMakeup[i].run;
        const int w = total * 2;
        const std::string row = std::string(static_cast<size_t>(total), '0') + std::string(static_cast<size_t>(total), '1');
        const std::vector<std::string> rows{row, row, std::string(static_cast<size_t>(w), '1'), row};
        CHECK(faxDecode(faxEncode(rows, -1, false, false), w, 4, -1, false, false, false) == rows, "ccitt: every run code decodes");
    }

    // 解不下去：行数已知时，坏行留已解出的部分、其余补白，后面的行全是白，不再出黑块
    {
        const int w = 60, h = 8;
        uint32_t seed = 4242u;
        const std::vector<std::string> rows = faxRandomImage(&seed, w, h);
        std::string bits = faxEncode(rows, -1, false, false);
        bits.resize(bits.size() * 2 / 5); // 截在中间
        bool ok = false;
        const std::vector<std::string> back = faxDecode(bits, w, h, -1, false, false, false, &ok);
        CHECK(ok && back.size() == static_cast<size_t>(h), "ccitt: truncated stream still yields every row");
        int firstBad = -1;
        for (int y = 0; y < h && firstBad < 0; ++y)
            if (back[static_cast<size_t>(y)] != rows[static_cast<size_t>(y)])
                firstBad = y;
        bool tailWhite = firstBad >= 0;
        if (firstBad >= 0) {
            const std::string &got = back[static_cast<size_t>(firstBad)], &want = rows[static_cast<size_t>(firstBad)];
            size_t d = 0;
            while (d < want.size() && got[d] == want[d])
                ++d;
            tailWhite = got.compare(d, std::string::npos, std::string(want.size() - d, '0')) == 0;
            for (int y = firstBad + 1; y < h && tailWhite; ++y)
                tailWhite = back[static_cast<size_t>(y)].find('1') == std::string::npos;
        }
        CHECK(firstBad >= 0 && tailWhite, "ccitt: truncated stream keeps the decoded prefix and fills the rest with white");
    }
    {
        // 乱码：不出黑块，不卡死
        const int w = 80, h = 6;
        std::string bits;
        uint32_t seed = 99u;
        for (int i = 0; i < 400; ++i) {
            seed = seed * 1664525u + 1013904223u;
            bits += (seed >> 16) & 1 ? '1' : '0';
        }
        bool ok = false;
        const std::vector<std::string> back = faxDecode(bits, w, h, -1, false, false, false, &ok);
        bool noBlock = true;
        for (const std::string &r : back)
            noBlock = noBlock && r.find("1111111111") == std::string::npos;
        CHECK(ok && back.size() == static_cast<size_t>(h) && noBlock, "ccitt: garbage leaves no black blocks");
        std::vector<uint8_t> scratch;
        CHECK(!decodeFax(nullptr, 0, FaxParams(), scratch), "ccitt: empty input rejected");
    }
    {
        // 数据开头的 EOFB、行间多出来的 EOL、末尾没有 EOFB：都照常解
        const int w = 24, h = 4;
        const std::vector<std::string> rows{std::string(24, '0'), "000111100001111000011110",
                                            "001111000011110000111100", "011110000111100001111000"};
        std::string body = faxEncode(rows, -1, false, false);
        body.resize(body.size() - 24); // 去掉 EOFB
        CHECK(faxDecode(body, w, h, -1, false, false, false) == rows, "ccitt: stream without EOFB");
        CHECK(faxDecode(std::string(kFaxEol) + kFaxEol + body, w, h, -1, false, false, false) == rows, "ccitt: leading EOFB skipped");
        // 第一行是整行白，只有 1 位（V0），在它后面插一个 EOL
        CHECK(faxDecode(body.substr(0, 1) + kFaxEol + body.substr(1), w, h, -1, false, false, false) == rows,
              "ccitt: stray EOL between lines skipped");
    }
    {
        // 字节对齐：第一行 1 位加 7 个填充 0，第二行以 VL2（000010）开头，连起来是 11 个 0 再一个 1，
        // 恰好是 EOL 的样子。对齐的数据里它不是 EOL
        const std::vector<std::string> rows{std::string(16, '0'), std::string(14, '0') + "11"};
        const std::string bits = std::string(kFaxV0) + "0000000" + kFaxVL2 + kFaxV0;
        CHECK(bits.compare(1, 12, "000000000001") == 0, "ccitt: byte-aligned sample contains an EOL look-alike");
        CHECK(faxDecode(bits, 16, 2, -1, false, true, false) == rows, "ccitt: EOL look-alike in byte-aligned data");
    }
    {
        // 整条渲染链路：G4 图像画到页面上。各种字典写法的黑白表现与 poppler、PDFium 一致：
        // DeviceGray 缺省 Decode、ImageMask 缺省 Decode、DeviceGray + BlackIs1 + Decode [1 0] 黑像素是黑；
        // ImageMask 配 Decode [1 0] 则反过来
        const int w = 40, h = 12;
        std::vector<std::string> rows;
        for (int y = 0; y < h; ++y)
            rows.push_back(y == 3 ? std::string(static_cast<size_t>(w), '1')
                                  : std::string(4, '0') + std::string(12, '1') + std::string(static_cast<size_t>(w - 16), '0'));
        const std::vector<uint8_t> raw = faxBytes(faxEncode(rows, -1, false, false));
        const std::string rawBytes(raw.begin(), raw.end());
        struct Kind {
            const char *dict;
            const char *content;
            bool inverted;
        };
        const Kind kinds[] = {
            {" /ColorSpace /DeviceGray /Filter /CCITTFaxDecode /DecodeParms << /K -1 /Columns 40 /Rows 12 >>",
             "q 40 0 0 12 0 0 cm /Im0 Do Q\n", false},
            {" /ImageMask true /Decode [1 0] /Filter /CCITTFaxDecode /DecodeParms << /K -1 /Columns 40 /Rows 12 >>",
             "0 g q 40 0 0 12 0 0 cm /Im0 Do Q\n", true},
            {" /ImageMask true /Filter /CCITTFaxDecode /DecodeParms << /K -1 /Columns 40 /Rows 12 >>",
             "0 g q 40 0 0 12 0 0 cm /Im0 Do Q\n", false},
            {" /ColorSpace /DeviceGray /Decode [1 0] /Filter /CCITTFaxDecode /DecodeParms << /K -1 /Columns 40 /Rows 12 /BlackIs1 true >>",
             "q 40 0 0 12 0 0 cm /Im0 Do Q\n", false},
        };
        for (int i = 0; i < 4; ++i) {
            Scene sc;
            const std::vector<Obj> extra{{std::string(" /Type /XObject /Subtype /Image /Width 40 /Height 12 /BitsPerComponent 1") + kinds[i].dict,
                                          rawBytes, true}};
            if (!openScene("ccitt" + std::to_string(i), onePage("0 0 40 12", " /Resources << /XObject << /Im0 5 0 R >> >>", kinds[i].content, extra), 4, &sc)) {
                CHECK(false, "ccitt: open");
                continue;
            }
            // 图像第 3 行全黑 → 用户空间 y 8..9；第 10 行黑段在 x 4..16
            const bool darkRow = isDark(pxAtUser(sc, 20.0, 8.5)), whiteRow = isWhite(pxAtUser(sc, 20.0, 10.5));
            const bool darkSeg = isDark(pxAtUser(sc, 10.0, 1.5)), whiteSeg = isWhite(pxAtUser(sc, 30.0, 1.5));
            const std::string tag = "ccitt: kind " + std::to_string(i);
            CHECK(kinds[i].inverted ? (!darkRow && !whiteRow && !darkSeg && !whiteSeg) : (darkRow && whiteRow && darkSeg && whiteSeg),
                  (tag + (kinds[i].inverted ? " inverted like poppler and PDFium" : " black stays black")).c_str());
        }
    }
}

// 依次运行各项；filter 非空时只跑名字含该子串的项。
// 每项开始前输出名字并刷出：某项卡住或崩溃时能直接定位到它。
void runRenderRegressionTests(const char *filter)
{
    struct Entry {
        const char *name;
        void (*fn)();
    };
    const Entry tests[] = {
        {"nested-cm", testNestedCm},
        {"form-xobject", testFormXObject},
        {"transparency-group", testTransparencyGroup},
        {"blend-modes", testBlendModes},
        {"soft-mask", testSoftMask},
        {"shading", testShading},
        {"pdf-functions", testPdfFunctions},
        {"images", testImages},
        {"image-minification", testImageMinification},
        {"pattern-fills", testPatternFills},
        {"type3-stroke-only", testType3StrokeOnlyGlyph},
        {"mesh-shading", testMeshShading},
        {"jpeg-soft-mask", testJpegSoftMask},
        {"shading-matrix-alpha", testShadingMatrixAndAlpha},
        {"shading-domain-bbox", testShadingDomainAndBBox},
        {"shading-scan-range", testShadingScanRange},
        {"rotated-text", testRotatedTextOrientation},
        {"form-inherit-resources", testFormInheritsResources},
        {"widget-appearance-states", testWidgetAppearanceStates},
        {"tiling-step-precision", testTilingStepPrecision},
        {"tiling-fractional-step", testTilingFractionalStep},
        {"tiling-seamless-cells", testTilingSeamlessCells},
        {"tiling-cell-order", testTilingCellOrder},
        {"glyph-outline-tolerance", testGlyphOutlineTolerance},
        {"inline-image-filters", testInlineImageFilters},
        {"type3-text-artwork", testType3GlyphTextIsArtwork},
        {"unmapped-char", testUnmappedCharNotOutput},
        {"dingbats-differences", testDingbatsDifferences},
        {"colour-spaces", testColourSpaces},
        {"embedded-font", testEmbeddedFont},
        {"system-fonts", testSystemFonts},
        {"text-placement", testTextPlacement},
        {"cid-encodings", testCidEncodings},
        {"sub-byte-image-rows", testSubByteImageRows},
        {"slice-rendering", testSliceRendering},
        {"rotation-crop", testRotationAndCrop},
        {"image-bounds", testImageBounds},
        {"strokes", testStrokes},
        {"text-render-modes", testTextRenderModes},
        {"right-to-left-text", testRightToLeft},
        {"glyph-unicode-fallback", testGlyphUnicodeFallback},
        {"split-content-streams", testSplitContentStreams},
        {"tj-adjustments", testTJAdjustments},
        {"standard-font-metrics", testStandardFontMetrics},
        {"thin-rect-fill", testAxisAlignedRectFill},
        {"pattern-stroke", testPatternStroke},
        {"tiling-seams", testTilingSeams},
        {"vertical-text", testVerticalText},
        {"ccitt-fax", testCcittFax},
    };
    for (const Entry &t : tests) {
        if (filter && *filter && !std::strstr(t.name, filter))
            continue;
        std::printf("== %s\n", t.name);
        std::fflush(stdout);
        t.fn();
    }
}

} // namespace selftest
