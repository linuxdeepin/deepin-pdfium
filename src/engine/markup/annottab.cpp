// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "annottab.h"

#include <algorithm>
#include <cmath>

#include "base/textstr.h"
#include "content/drawlist.h"
#include "content/interpret.h"
#include "format/docctx.h"

namespace dpeng {

namespace {

bool parseRect(const PdfVar &v, Area *out)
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

// 目标数组 [页 /Fit …] → 页序号与 XYZ 坐标
void readDest(DocumentCtx *ctx, const PdfVar &dest, AnnotTable::Entry *e)
{
    const PdfArray *darr = varAsArray(dest);
    if (!darr) {
        // 有的生成工具把目标包在字典里：<< /D [页 /XYZ …] >>（pdfTeX 把不存在的命名目标
        // 换成固定位置的目标时就这样写）
        const PdfDict *wrap = varAsDict(dest);
        const PdfVar *inner = wrap ? dictGet(wrap, "D") : nullptr;
        if (!inner && wrap)
            inner = dictGet(wrap, "Dest");
        if (inner) {
            const PdfVar v = ctx->resolve(*inner);
            if (varAsArray(v))
                readDest(ctx, v, e);
        }
        return;
    }
    if (darr->items.empty())
        return;
    e->destPage = ctx->indexOfPage(darr->items[0]);
    if (darr->items.size() >= 4) {
        const std::string *fit = nullptr;
        if (auto n = varAsName(darr->items[1]))
            fit = &n->text;
        if (fit && *fit == "XYZ") {
            e->destHasXY = true;
            e->destX = static_cast<float>(varNumber(darr->items[2], 0));
            e->destY = static_cast<float>(varNumber(darr->items[3], 0));
        }
    }
}

} // namespace

int AnnotTable::mapSubtype(const std::string &s)
{
    if (s == "Text")
        return 1;
    if (s == "Highlight")
        return 2;
    if (s == "Link")
        return 3;
    if (s == "Circle")
        return 6;
    if (s == "Widget")
        return 7;
    return 0;
}

std::unique_ptr<AnnotTable> AnnotTable::load(DocumentCtx *ctx, const PageSnapshot *snap)
{
    auto table = std::unique_ptr<AnnotTable>(new AnnotTable());
    if (!ctx || !snap || !snap->dict)
        return table;
    table->mPageIndex = ctx->indexOfPage(PdfVar(snap->dict));

    const PdfVar *av = dictGet(snap->dict.get(), "Annots");
    if (!av)
        return table;
    PdfVar resolved = ctx->resolve(*av);
    const PdfArray *arr = varAsArray(resolved);
    if (!arr)
        return table;

    for (const auto &item : arr->items) {
        Entry e;
        if (const RawRef *r = varAsRef(item))
            e.objNum = r->id;
        PdfVar obj = ctx->resolve(item);
        if (auto holder = std::get_if<std::shared_ptr<PdfDict>>(&obj))
            e.obj = *holder;
        const PdfDict *d = e.obj.get();
        if (!d) {
            e.mapped = 0; // 占位保持索引对齐
            table->mEntries.push_back(e);
            continue;
        }
        // 注释字典的各成员都允许是间接引用
        auto value = [&](const char *key) -> PdfVar {
            const PdfVar *v = dictGet(d, key);
            return v ? ctx->resolve(*v) : makeNull();
        };
        if (const std::string *st = dictNameText(d, "Subtype")) {
            e.subtype = *st;
            e.mapped = mapSubtype(*st);
        }
        parseRect(value("Rect"), &e.rect);
        e.rect.unset = false;
        // 注意：resolve 的结果要落成变量再取指针——条件里的临时值在条件求值完即销毁，
        // 循环体里再用指针会悬空（字节串按值存放，长串的缓冲在堆上）
        PdfVar contentsVal = value("Contents");
        if (const ByteStr *c = varAsStr(contentsVal))
            e.contents = textStringToUtf8(c->bytes);
        if (const PdfArray *cv = varAsArray(value("C"))) {
            size_t n = std::min<size_t>(cv->items.size(), 3);
            for (size_t k = 0; k < n; ++k)
                e.color[k] = static_cast<float>(varNumber(cv->items[k], 0));
            e.hasColor = n > 0;
        }
        e.ca = static_cast<float>(varNumber(value("CA"), 1.0));
        if (const PdfArray *qa = varAsArray(value("QuadPoints"))) {
            for (size_t k = 0; k + 1 < qa->items.size(); k += 2)
                e.quads.emplace_back(static_cast<float>(varNumber(qa->items[k], 0)),
                                     static_cast<float>(varNumber(qa->items[k + 1], 0)));
        }
        // 链接：URI、GoToR 之外的动作者按文档内跳转处理（目标延时解析）
        if (e.mapped == 3) {
            e.linkKind = 3;
            PdfVar action = value("A");
            const PdfDict *ad = varAsDict(action);
            const std::string *stype = ad ? dictNameText(ad, "S") : nullptr;
            if (stype && *stype == "URI") {
                e.linkKind = 1;
                const PdfVar *uv = dictGet(ad, "URI");
                PdfVar uval = uv ? ctx->resolve(*uv) : makeNull();
                if (const ByteStr *u = varAsStr(uval))
                    e.uri = u->bytes;
            } else if (stype && *stype == "GoToR") {
                e.linkKind = 2;
                const PdfVar *fv = dictGet(ad, "F");
                PdfVar fval = fv ? ctx->resolve(*fv) : makeNull();
                if (const ByteStr *f = varAsStr(fval))
                    e.filePath = f->bytes;
            }
        }
        table->mEntries.push_back(e);
    }
    return table;
}

bool AnnotTable::resolveGoto(DocumentCtx *ctx, Entry &e)
{
    if (e.linkKind != 3)
        return true;
    if (e.destResolved)
        return e.destPage >= 0;
    e.destResolved = true;

    PdfDict *d = e.obj.get();
    if (!d && e.objNum) {
        PdfVar o = ctx->object(e.objNum);
        if (auto holder = std::get_if<std::shared_ptr<PdfDict>>(&o)) {
            e.obj = *holder;
            d = e.obj.get();
        }
    }
    if (!d)
        return false;

    PdfVar dest;
    if (const PdfVar *dv = dictGet(d, "Dest"))
        dest = ctx->resolve(*dv);
    if (varIsNull(dest)) {
        if (const PdfVar *action = dictGet(d, "A")) {
            PdfVar av = ctx->resolve(*action);
            const PdfDict *ad = varAsDict(av);
            const PdfVar *dd = ad ? dictGet(ad, "D") : nullptr;
            if (dd)
                dest = ctx->resolve(*dd);
        }
    }
    // 名称目标：字符串或名称，经目录的 /Dests 或名称树查找
    if (const ByteStr *nm = varAsStr(dest))
        dest = ctx->namedDestination(nm->bytes);
    else if (auto nm = varAsName(dest))
        dest = ctx->namedDestination(nm->text);
    if (varIsNull(dest))
        return false;
    readDest(ctx, dest, &e);
    return e.destPage >= 0;
}

// 把新注释挂到页的 /Annots 上
static bool appendToPage(DocumentCtx *ctx, const PageSnapshot *snap, uint32_t num)
{
    PdfDict *page = ctx->pageDictMut(ctx->indexOfPage(PdfVar(snap->dict)));
    if (!page)
        return false;
    const PdfVar *annots = dictGet(page, "Annots");
    if (!annots) {
        auto arr = std::make_shared<PdfArray>();
        arr->items.push_back(makeRef(num));
        page->set("Annots", PdfVar(arr));
        return true;
    }
    // /Annots 若为间接数组对象，改的是缓存里的那一份，并把它标脏
    PdfVar resolved = ctx->resolve(*annots);
    if (PdfArray *arr = varAsArray(resolved)) {
        arr->items.push_back(makeRef(num));
        if (const RawRef *r = varAsRef(*annots))
            ctx->markDirty(r->id);
        return true;
    }
    return false;
}

int AnnotTable::addHighlight(DocumentCtx *ctx, const PageSnapshot *snap,
                             const std::vector<Area> &lines, const std::string &contents, float r,
                             float g, float b, float ca)
{
    if (!ctx || !snap->dict || lines.empty())
        return -1;

    Entry e;
    e.subtype = "Highlight";
    e.mapped = 2;
    e.contents = contents;
    e.hasColor = true;
    e.color[0] = r;
    e.color[1] = g;
    e.color[2] = b;
    e.ca = ca;
    e.rect = Area::invalid();
    for (const auto &a : lines) {
        e.rect.unite(a);
        // QuadPoints 四点：左上/右上/左下/右下
        e.quads.emplace_back(a.l, a.t);
        e.quads.emplace_back(a.r, a.t);
        e.quads.emplace_back(a.l, a.b);
        e.quads.emplace_back(a.r, a.b);
    }

    auto dict = std::make_shared<PdfDict>();
    dict->set("Type", makeName("Annot"));
    dict->set("Subtype", makeName("Highlight"));
    dict->set("Rect", arrayFromList({makeReal(e.rect.l), makeReal(e.rect.b), makeReal(e.rect.r),
                                     makeReal(e.rect.t)}));
    dict->set("Contents", makeStr(utf8ToPdfTextString(contents)));
    dict->set("C", arrayFromList({makeReal(r), makeReal(g), makeReal(b)}));
    dict->set("CA", makeReal(ca));
    auto quads = std::make_shared<PdfArray>();
    for (const auto &a : lines) {
        quads->items.push_back(makeReal(a.l));
        quads->items.push_back(makeReal(a.t));
        quads->items.push_back(makeReal(a.r));
        quads->items.push_back(makeReal(a.t));
        quads->items.push_back(makeReal(a.l));
        quads->items.push_back(makeReal(a.b));
        quads->items.push_back(makeReal(a.r));
        quads->items.push_back(makeReal(a.b));
    }
    dict->set("QuadPoints", PdfVar(quads));

    e.objNum = ctx->addNewObject(PdfVar(dict));
    e.obj = dict;
    if (!appendToPage(ctx, snap, e.objNum))
        return -1;
    mEntries.push_back(e);
    return static_cast<int>(mEntries.size()) - 1;
}

int AnnotTable::addTextNote(DocumentCtx *ctx, const PageSnapshot *snap, const Area &rect,
                            const std::string &contents)
{
    if (!ctx || !snap->dict)
        return -1;

    auto dict = std::make_shared<PdfDict>();
    dict->set("Type", makeName("Annot"));
    dict->set("Subtype", makeName("Text"));
    dict->set("Rect", arrayFromList({makeReal(rect.l), makeReal(rect.b), makeReal(rect.r),
                                     makeReal(rect.t)}));
    dict->set("Contents", makeStr(utf8ToPdfTextString(contents)));

    Entry e;
    e.obj = dict;
    e.subtype = "Text";
    e.mapped = 1;
    e.rect = rect;
    e.rect.unset = false;
    e.contents = contents;
    e.objNum = ctx->addNewObject(PdfVar(dict));
    if (!appendToPage(ctx, snap, e.objNum))
        return -1;
    mEntries.push_back(e);
    return static_cast<int>(mEntries.size()) - 1;
}

void AnnotTable::markAnnotsDirty(DocumentCtx *ctx)
{
    PdfDict *page = ctx->pageDictMut(mPageIndex);
    const PdfVar *annots = page ? dictGet(page, "Annots") : nullptr;
    if (annots) {
        if (const RawRef *r = varAsRef(*annots))
            ctx->markDirty(r->id);
    }
}

bool AnnotTable::updateEntry(DocumentCtx *ctx, size_t index, const std::string *contents,
                             const float *rgb, float ca, const Area *newRect)
{
    if (index >= mEntries.size())
        return false;
    Entry &e = mEntries[index];
    PdfDict *d = e.obj.get();
    if (!d && e.objNum) {
        PdfVar o = ctx->object(e.objNum);
        if (auto holder = std::get_if<std::shared_ptr<PdfDict>>(&o)) {
            e.obj = *holder;
            d = e.obj.get();
        }
    }
    if (!d)
        return false;
    if (contents) {
        d->set("Contents", makeStr(utf8ToPdfTextString(*contents)));
        e.contents = *contents;
    }
    if (rgb) {
        d->set("C", arrayFromList({makeReal(rgb[0]), makeReal(rgb[1]), makeReal(rgb[2])}));
        e.color[0] = rgb[0];
        e.color[1] = rgb[1];
        e.color[2] = rgb[2];
        e.hasColor = true;
    }
    if (ca >= 0 && ca != e.ca) {
        d->set("CA", makeReal(ca));
        e.ca = ca;
    }
    if (newRect) {
        d->set("Rect", arrayFromList({makeReal(newRect->l), makeReal(newRect->b),
                                      makeReal(newRect->r), makeReal(newRect->t)}));
        e.rect = *newRect;
    }
    if (e.objNum)
        ctx->markDirty(e.objNum);
    else
        markAnnotsDirty(ctx); // inline 字典：改的是页内的那一份
    return true;
}

bool AnnotTable::removeAt(DocumentCtx *ctx, const PageSnapshot *snap, size_t index)
{
    if (index >= mEntries.size())
        return false;
    PdfDict *page = ctx->pageDictMut(ctx->indexOfPage(PdfVar(snap->dict)));
    if (!page)
        return false;
    const PdfVar *annots = dictGet(page, "Annots");
    if (!annots)
        return false;
    PdfVar resolved = ctx->resolve(*annots);
    PdfArray *arr = varAsArray(resolved);
    if (!arr || index >= arr->items.size())
        return false;
    arr->items.erase(arr->items.begin() + static_cast<long>(index));
    if (const RawRef *r = varAsRef(*annots))
        ctx->markDirty(r->id);
    mEntries.erase(mEntries.begin() + static_cast<long>(index));
    return true;
}

namespace {

constexpr uint32_t kFlagHidden = 2;
constexpr uint32_t kFlagNoView = 32;

// 字段的可继承属性（/AS、/V 等）：控件自己没有时沿 /Parent 找父字段
PdfVar inheritedField(DocumentCtx *ctx, const PdfDict *d, const char *key)
{
    for (int depth = 0; d && depth < 32; ++depth) {
        if (const PdfVar *v = dictGet(d, key)) {
            PdfVar r = ctx->resolve(*v);
            if (!varIsNull(r))
                return r;
        }
        const PdfVar *pv = dictGet(d, "Parent");
        d = pv ? varAsDict(ctx->resolve(*pv)) : nullptr;
    }
    return PdfVar();
}

// 注释的 /AP /N：外观流本身，或"外观状态字典"里当前状态指定的那一项。
// 状态的确定（复选框、单选按钮）：先取 /AS；没有 /AS 时取字段的值 /V——按钮字段的值就是
// "开"状态的名字或 /Off。指名的状态在 /N 里没有时按未选中处理：/Off 的外观也没有就不画
// （Acrobat、poppler 均如此；不能退回去取"开"的外观，否则未选中的框会显示成选中）
StreamPayload *normalAppearance(DocumentCtx *ctx, const PdfDict *d)
{
    const PdfVar *apv = dictGet(d, "AP");
    if (!apv)
        return nullptr;
    PdfVar ap = ctx->resolve(*apv);
    const PdfDict *apd = varAsDict(ap);
    if (!apd)
        return nullptr;
    const PdfVar *nv = dictGet(apd, "N");
    if (!nv)
        return nullptr;
    PdfVar n = ctx->resolve(*nv);
    if (StreamPayload *sp = varAsStream(n))
        return sp;
    const PdfDict *states = varAsDict(n);
    if (!states)
        return nullptr;

    auto streamOf = [&](const PdfVar &v) -> StreamPayload * {
        PdfVar r = ctx->resolve(v);
        return varAsStream(r);
    };
    auto stateStream = [&](const std::string &state) -> StreamPayload * {
        if (const PdfVar *v = dictGet(states, state.c_str()))
            return streamOf(*v);
        return nullptr;
    };
    std::string want = "Off"; // 既没有 /AS 也没有 /V：未选中
    PdfVar state = inheritedField(ctx, d, "AS");
    if (varIsNull(state))
        state = inheritedField(ctx, d, "V");
    if (const PdfName *nm = varAsName(state)) {
        want = nm->text;
    } else if (const ByteStr *bs = varAsStr(state)) {
        want = bs->bytes;
    }
    if (StreamPayload *sp = stateStream(want))
        return sp;
    return want == "Off" ? nullptr : stateStream("Off");
}

// 外观流坐标 → 页面用户空间：把外观流的 /BBox（经其 /Matrix）按比例居中放进注释 /Rect
bool appearanceMatrix(DocumentCtx *ctx, const StreamPayload *sp, const Area &rect, Map2D *out)
{
    Area bbox = rect; // 没有 /BBox 时按注释矩形理解
    if (const PdfVar *bv = dictGet(&sp->dict, "BBox")) {
        PdfVar br = ctx->resolve(*bv);
        if (const PdfArray *ba = varAsArray(br)) {
            if (ba->items.size() == 4) {
                const float x1 = static_cast<float>(varNumber(ba->items[0], 0));
                const float y1 = static_cast<float>(varNumber(ba->items[1], 0));
                const float x2 = static_cast<float>(varNumber(ba->items[2], 0));
                const float y2 = static_cast<float>(varNumber(ba->items[3], 0));
                if (std::isfinite(x1) && std::isfinite(y1) && std::isfinite(x2)
                    && std::isfinite(y2)) {
                    bbox = Area(std::min(x1, x2), std::max(y1, y2), std::max(x1, x2),
                                std::min(y1, y2));
                    bbox.unset = false;
                }
            }
        }
    }
    Map2D fm = Map2D::identity();
    if (const PdfVar *mv = dictGet(&sp->dict, "Matrix")) {
        PdfVar mr = ctx->resolve(*mv);
        if (const PdfArray *ma = varAsArray(mr)) {
            if (ma->items.size() == 6) {
                fm = Map2D(static_cast<float>(varNumber(ma->items[0], 1)),
                           static_cast<float>(varNumber(ma->items[1], 0)),
                           static_cast<float>(varNumber(ma->items[2], 0)),
                           static_cast<float>(varNumber(ma->items[3], 1)),
                           static_cast<float>(varNumber(ma->items[4], 0)),
                           static_cast<float>(varNumber(ma->items[5], 0)));
            }
        }
    }
    Area tb = mapArea(fm, bbox);
    if (tb.unset)
        return false;
    const float dw = rect.width(), dh = rect.height();
    const float sw = tb.width(), sh = tb.height();
    if (!(dw > 0.f) || !(dh > 0.f) || !(sw > 0.f) || !(sh > 0.f) || !std::isfinite(sw)
        || !std::isfinite(sh))
        return false;
    // 等比缩放到刚好放下：注释矩形相对更"窄"时按宽度贴合（左沿对齐、上下居中），
    // 否则按高度贴合（底沿对齐、左右居中）
    const float diff = dw / sw - dh / sh;
    if (diff < 0.f) {
        const float s = dw / sw;
        *out = Map2D::translating(rect.l - s * tb.l,
                                  (rect.b + rect.t - s * (tb.b + tb.t)) / 2.f)
               * Map2D::scaling(s, s);
    } else {
        const float s = dh / sh;
        *out = Map2D::translating((rect.l + rect.r - s * (tb.l + tb.r)) / 2.f,
                                  rect.b - s * tb.b)
               * Map2D::scaling(s, s);
    }
    return true;
}

std::vector<float> numberArray(DocumentCtx *ctx, const PdfDict *d, const char *key)
{
    std::vector<float> out;
    const PdfVar *v = dictGet(d, key);
    if (!v)
        return out;
    PdfVar r = ctx->resolve(*v);
    if (const PdfArray *arr = varAsArray(r)) {
        for (const PdfVar &it : arr->items)
            out.push_back(static_cast<float>(varNumber(it, 0)));
    }
    return out;
}

// 注释颜色数组 → RGB：1 个分量灰、3 个分量 RGB、4 个分量 CMYK
Rgb8 compsToRgb(const std::vector<float> &c)
{
    auto ch = [](float v) {
        return static_cast<uint8_t>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f));
    };
    if (c.size() == 1)
        return {ch(c[0]), ch(c[0]), ch(c[0])};
    if (c.size() >= 4) {
        const float k = 1.f - c[3];
        return {ch((1.f - c[0]) * k), ch((1.f - c[1]) * k), ch((1.f - c[2]) * k)};
    }
    return {ch(c[0]), ch(c.size() > 1 ? c[1] : 0.f), ch(c.size() > 2 ? c[2] : 0.f)};
}

// 主色：/C；没有时为黄色（Acrobat 类软件对批注的缺省色）
Rgb8 mainColor(const AnnotTable::Entry &e)
{
    if (e.hasColor)
        return compsToRgb({e.color[0], e.color[1], e.color[2]});
    return {255, 255, 0};
}

// 边框宽度：/BS /W，否则 /Border 的第三项；都没有为 1
float borderWidth(DocumentCtx *ctx, const PdfDict *d)
{
    if (const PdfVar *bsv = dictGet(d, "BS")) {
        PdfVar bs = ctx->resolve(*bsv);
        const PdfDict *bsd = varAsDict(bs);
        const PdfVar *wv = bsd ? dictGet(bsd, "W") : nullptr;
        if (wv)
            return static_cast<float>(varNumber(ctx->resolve(*wv), 1.0));
    }
    const std::vector<float> border = numberArray(ctx, d, "Border");
    if (border.size() >= 3)
        return border[2];
    return 1.f;
}

void strokePath(DrawList *list, PathContour line, float width, Rgb8 color, float alpha)
{
    if (line.size() < 2)
        return;
    StrokeCmd cmd;
    cmd.path.push_back(std::move(line));
    cmd.closed.push_back(0);
    cmd.width = std::max(width, 0.f);
    cmd.cap = 1; // 圆头圆角：批注类的手绘线条
    cmd.join = 1;
    cmd.color = color;
    cmd.alpha = alpha;
    list->append(std::move(cmd));
}

std::vector<Vec2> pointList(DocumentCtx *ctx, const PdfVar &v)
{
    std::vector<Vec2> out;
    PdfVar r = ctx->resolve(v);
    if (const PdfArray *arr = varAsArray(r)) {
        for (size_t i = 0; i + 1 < arr->items.size(); i += 2)
            out.emplace_back(static_cast<float>(varNumber(arr->items[i], 0)),
                             static_cast<float>(varNumber(arr->items[i + 1], 0)));
    }
    return out;
}

// 线端的箭头 / 圆点等端饰（/LE）
void lineEnds(DrawList *list, const Vec2 &tip, const Vec2 &from, const std::string &style,
              float width, Rgb8 color, float alpha)
{
    if (style.empty() || style == "None")
        return;
    float dx = tip.x - from.x, dy = tip.y - from.y;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (!(len > 0.f))
        return;
    dx /= len;
    dy /= len;
    const float size = std::max(3.f, width * 3.f);
    const Vec2 back(tip.x - dx * size, tip.y - dy * size);
    if (style == "OpenArrow" || style == "ClosedArrow") {
        const Vec2 a(back.x - dy * size * 0.45f, back.y + dx * size * 0.45f);
        const Vec2 b(back.x + dy * size * 0.45f, back.y - dx * size * 0.45f);
        if (style == "OpenArrow") {
            PathContour l{a, tip, b};
            strokePath(list, std::move(l), width, color, alpha);
        } else {
            FillCmd f;
            f.path.push_back(PathContour{a, b, tip});
            f.color = color;
            f.alpha = alpha;
            list->append(std::move(f));
            PathContour l{a, tip, b};
            strokePath(list, std::move(l), width, color, alpha);
        }
    } else if (style == "Circle" || style == "Square" || style == "Diamond") {
        FillCmd f;
        PathContour shape;
        if (style == "Square") {
            shape = {Vec2(back.x - size * 0.5f, back.y - size * 0.5f),
                     Vec2(back.x + size * 0.5f, back.y - size * 0.5f),
                     Vec2(back.x + size * 0.5f, back.y + size * 0.5f),
                     Vec2(back.x - size * 0.5f, back.y + size * 0.5f)};
        } else {
            const int n = style == "Diamond" ? 4 : 24;
            for (int i = 0; i < n; ++i) {
                const double t = 6.28318530718 * i / n + (style == "Diamond" ? 0.78539816339 : 0.0);
                shape.emplace_back(back.x + size * 0.5f * static_cast<float>(std::cos(t)),
                                   back.y + size * 0.5f * static_cast<float>(std::sin(t)));
            }
        }
        f.path.push_back(std::move(shape));
        f.color = color;
        f.alpha = alpha;
        list->append(std::move(f));
    }
}

// 没有外观流的批注：按几何属性直接画
void drawFallback(DocumentCtx *ctx, const PdfDict *d, const AnnotTable::Entry &e, DrawList *list)
{
    const Rgb8 color = mainColor(e);
    const bool textMarkup = e.subtype == "Underline" || e.subtype == "StrikeOut"
                            || e.subtype == "Squiggly";
    if (e.mapped == 2 && !e.quads.empty()) {
        // 高亮：QuadPoints 成组四边形，Multiply 叠加
        FillCmd fill;
        fill.blend = BlendMode::Multiply;
        fill.alpha = e.ca;
        fill.color = color;
        for (size_t k = 0; k + 3 < e.quads.size(); k += 4) {
            PathContour quad;
            quad.push_back(e.quads[k]);
            quad.push_back(e.quads[k + 1]);
            quad.push_back(e.quads[k + 3]);
            quad.push_back(e.quads[k + 2]);
            fill.path.push_back(std::move(quad));
        }
        list->append(std::move(fill));
        return;
    }
    if (textMarkup && !e.quads.empty()) {
        for (size_t k = 0; k + 3 < e.quads.size(); k += 4) {
            const Vec2 &tl = e.quads[k], &tr = e.quads[k + 1];
            const Vec2 &bl = e.quads[k + 2], &br = e.quads[k + 3];
            const float h = std::max(1.f, std::max(std::abs(tl.y - bl.y), std::abs(tr.y - br.y)));
            const float thick = std::max(0.5f, h * 0.06f);
            PathContour line;
            if (e.subtype == "Underline") {
                line = {Vec2(bl.x, bl.y + thick * 0.5f), Vec2(br.x, br.y + thick * 0.5f)};
            } else if (e.subtype == "StrikeOut") {
                line = {Vec2(tl.x, (tl.y + bl.y) / 2.f), Vec2(tr.x, (tr.y + br.y) / 2.f)};
            } else { // Squiggly：沿中线画之字形
                const float y1 = (tl.y + bl.y) / 2.f, y2 = (tr.y + br.y) / 2.f;
                const float dx = tr.x - tl.x, dy = y2 - y1;
                const float period = std::max(1.f, h * 0.17f);
                const int steps = std::clamp(static_cast<int>(std::sqrt(dx * dx + dy * dy) / period
                                                              * 2.f),
                                             4, 4000);
                const float amp = h * 0.09f;
                for (int i = 0; i <= steps; ++i) {
                    const float t = static_cast<float>(i) / steps;
                    line.emplace_back(tl.x + dx * t, y1 + dy * t + amp * ((i & 1) ? -1.f : 1.f));
                }
            }
            strokePath(list, std::move(line), thick, color, e.ca);
        }
        return;
    }
    if (e.subtype == "Square" || e.subtype == "Circle") {
        PathContour outline;
        if (e.subtype == "Circle") {
            const float cx = (e.rect.l + e.rect.r) / 2.f, cy = (e.rect.t + e.rect.b) / 2.f;
            const float rx = e.rect.width() / 2.f, ry = e.rect.height() / 2.f;
            constexpr int kSeg = 96;
            for (int i = 0; i < kSeg; ++i) {
                const double t = 6.28318530718 * i / kSeg;
                outline.emplace_back(cx + rx * static_cast<float>(std::cos(t)),
                                     cy + ry * static_cast<float>(std::sin(t)));
            }
        } else {
            outline = {Vec2(e.rect.l, e.rect.b), Vec2(e.rect.r, e.rect.b), Vec2(e.rect.r, e.rect.t),
                       Vec2(e.rect.l, e.rect.t)};
        }
        const std::vector<float> ic = numberArray(ctx, d, "IC");
        if (!ic.empty()) {
            FillCmd fill;
            fill.path.push_back(outline);
            fill.color = compsToRgb(ic);
            fill.alpha = e.ca;
            list->append(std::move(fill));
        }
        StrokeCmd cmd;
        outline.push_back(outline.front());
        cmd.path.push_back(std::move(outline));
        cmd.closed.push_back(1);
        cmd.width = borderWidth(ctx, d);
        cmd.color = color;
        cmd.alpha = e.ca;
        list->append(std::move(cmd));
        return;
    }
    if (e.subtype == "Line") {
        const std::vector<float> l = numberArray(ctx, d, "L");
        if (l.size() >= 4) {
            const Vec2 p1(l[0], l[1]), p2(l[2], l[3]);
            const float width = borderWidth(ctx, d);
            std::vector<std::string> le;
            if (const PdfVar *lev = dictGet(d, "LE")) {
                PdfVar r = ctx->resolve(*lev);
                if (const PdfArray *arr = varAsArray(r)) {
                    for (const PdfVar &it : arr->items) {
                        PdfVar n = ctx->resolve(it);
                        if (auto nm = varAsName(n))
                            le.push_back(nm->text);
                    }
                }
            }
            strokePath(list, PathContour{p1, p2}, width, color, e.ca);
            lineEnds(list, p1, p2, le.size() > 0 ? le[0] : std::string(), width, color, e.ca);
            lineEnds(list, p2, p1, le.size() > 1 ? le[1] : std::string(), width, color, e.ca);
        }
        return;
    }
    if (e.subtype == "Polygon" || e.subtype == "Polyline") {
        const std::vector<Vec2> pts = pointList(ctx, *dictGet(d, "Vertices"));
        if (pts.size() >= 2) {
            if (e.subtype == "Polygon") {
                const std::vector<float> ic = numberArray(ctx, d, "IC");
                if (!ic.empty()) {
                    FillCmd fill;
                    fill.path.push_back(pts);
                    fill.color = compsToRgb(ic);
                    fill.alpha = e.ca;
                    list->append(std::move(fill));
                }
            }
            StrokeCmd cmd;
            std::vector<Vec2> line = pts;
            if (e.subtype == "Polygon")
                line.push_back(pts.front()); // 闭合：末点即首点
            cmd.path.push_back(std::move(line));
            cmd.closed.push_back(e.subtype == "Polygon" ? 1 : 0);
            cmd.width = borderWidth(ctx, d);
            cmd.cap = 1;
            cmd.join = 1;
            cmd.color = color;
            cmd.alpha = e.ca;
            list->append(std::move(cmd));
        }
        return;
    }
    if (e.subtype == "Ink") {
        const float width = borderWidth(ctx, d);
        if (const PdfVar *ilv = dictGet(d, "InkList")) {
            PdfVar il = ctx->resolve(*ilv);
            if (const PdfArray *arr = varAsArray(il)) {
                for (const PdfVar &stroke : arr->items) {
                    PathContour line;
                    for (const Vec2 &p : pointList(ctx, stroke))
                        line.push_back(p);
                    strokePath(list, std::move(line), width, color, e.ca);
                }
            }
        }
        return;
    }
    if (e.mapped == 1) {
        // 便签图标（没有外观流时）：黄底黑边、三条横线，左下一个尖角。固定 20×20 pt，
        // 贴在注释矩形的左下角
        const Rgb8 ink{0, 0, 0};
        const float l = e.rect.l, b = e.rect.b;
        const Vec2 lo(l + 0.5f, b + 4.5f), hi(l + 19.5f, b + 19.5f);
        PathContour body{lo, Vec2(lo.x, hi.y), hi, Vec2(hi.x, lo.y), Vec2(l + 8.5f, lo.y),
                         Vec2(l + 6.5f, b + 0.5f), Vec2(l + 4.5f, lo.y)};
        FillCmd paper;
        paper.color = {255, 255, 0};
        paper.alpha = e.ca;
        paper.path.push_back(body);
        list->append(std::move(paper));
        StrokeCmd edge;
        edge.path.push_back(std::move(body));
        edge.closed.push_back(1);
        edge.width = 1.f;
        edge.color = ink;
        edge.alpha = e.ca;
        list->append(std::move(edge));
        const float dy = (hi.y - lo.y) / 4.f;
        for (int i = 1; i <= 3; ++i) {
            const float y = hi.y - i * dy;
            strokePath(list, PathContour{Vec2(lo.x + 2.f, y), Vec2(hi.x - 2.f, y)}, 1.f, ink, e.ca);
        }
    }
}

} // namespace

void appendAnnotOverlay(DocumentCtx *ctx, const PageSnapshot *snap, const AnnotTable &table,
                        DrawList *list, bool fullPage)
{
    if (!list || !snap)
        return;
    PdfVar pageRes = snap->resources.index() == 0 ? PdfVar() : ctx->resolve(snap->resources);
    for (const auto &e : table.entries()) {
        const PdfDict *d = e.obj.get();
        if (!d)
            continue;
        const uint32_t flags = static_cast<uint32_t>(dictInteger(d, "F", 0));
        if (flags & (kFlagHidden | kFlagNoView))
            continue; // 隐藏、仅打印可见
        if (e.subtype == "Popup" && !dictInteger(d, "Open", 0))
            continue; // 弹窗注释：只在打开状态显示

        const bool widget = e.subtype == "Widget";
        StreamPayload *ap = normalAppearance(ctx, d);
        // 切片渲染不带表单域（含签章），与旧实现一致
        if (ap && !(widget && !fullPage)) {
            Map2D m;
            if (appearanceMatrix(ctx, ap, e.rect, &m)) {
                if (auto form = interpretAppearance(ctx, *ap, m, pageRes)) {
                    PdfVar groupVar = dictGet(&ap->dict, "Group") ? ctx->resolve(*dictGet(&ap->dict, "Group"))
                                                                  : PdfVar();
                    if (const PdfDict *groupDict = varAsDict(groupVar)) {
                        GroupCmd group;
                        group.group = std::move(form);
                        group.isolated = dictInteger(groupDict, "I", 0) != 0;
                        group.knockout = dictInteger(groupDict, "K", 0) != 0;
                        list->append(std::move(group));
                    } else {
                        for (auto &cmd : form->items)
                            list->items.push_back(std::move(cmd));
                    }
                }
            }
            continue;
        }
        if (widget)
            continue;
        drawFallback(ctx, d, e, list);
    }
}

} // namespace dpeng
