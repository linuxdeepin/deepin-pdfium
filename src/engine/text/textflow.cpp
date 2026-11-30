// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "textflow.h"

#include "bidi.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace dpeng {

namespace {

constexpr float kSizeEpsilon = 0.01f;
constexpr char32_t kPlaceholder = 0xFFFE; // 没有 Unicode 的字符在文字缓冲里的占位
constexpr char32_t kNbsp = 160;

// ---------- 矩形小工具（Area：l 左、t 上、r 右、b 下） ----------

Area normalized(Area a)
{
    if (a.l > a.r)
        std::swap(a.l, a.r);
    if (a.b > a.t)
        std::swap(a.b, a.t);
    a.unset = false;
    return a;
}

Area unionOf(const Area &a, const Area &b)
{
    Area o(std::min(a.l, b.l), std::max(a.t, b.t), std::max(a.r, b.r), std::min(a.b, b.b));
    o.unset = false;
    return o;
}

Area intersection(const Area &a, const Area &b)
{
    Area o(std::max(a.l, b.l), std::min(a.t, b.t), std::min(a.r, b.r), std::max(a.b, b.b));
    o.unset = false;
    return o;
}

// 交集有正的面积
bool overlaps(const Area &a, const Area &b)
{
    return std::max(a.l, b.l) < std::min(a.r, b.r) && std::max(a.b, b.b) < std::min(a.t, b.t);
}

// 矩阵沿 x 轴的比例（横向距离的缩放系数）
float xScale(const Map2D &m)
{
    return std::sqrt(m.a * m.a + m.b * m.b);
}

bool isHyphenCode(char32_t c)
{
    return c == U'-' || c == 0xAD;
}

bool isAsciiDigit(char32_t c)
{
    return c >= U'0' && c <= U'9';
}

bool isAsciiAlpha(char32_t c)
{
    return (c >= U'A' && c <= U'Z') || (c >= U'a' && c <= U'z');
}

// 连字 → 普通字母（U+FB00..FB06）
const char32_t *ligatureExpansion(char32_t c)
{
    switch (c) {
    case 0xFB00:
        return U"ff";
    case 0xFB01:
        return U"fi";
    case 0xFB02:
        return U"fl";
    case 0xFB03:
        return U"ffi";
    case 0xFB04:
        return U"ffl";
    case 0xFB05:
    case 0xFB06:
        return U"st";
    default:
        return nullptr;
    }
}

// 简单的大小写折叠：ASCII、拉丁扩展、希腊文、西里尔文
char32_t toLower(char32_t c)
{
    if (c >= U'A' && c <= U'Z')
        return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7)
        return c + 32;
    if (c >= 0x100 && c < 0x180 && c % 2 == 0)
        return c + 1;
    if (c >= 0x391 && c <= 0x3AB)
        return c + 32;
    if (c >= 0x400 && c <= 0x40F)
        return c + 80;
    if (c >= 0x410 && c <= 0x42F)
        return c + 32;
    return c;
}

std::u32string lowered(std::u32string s)
{
    for (char32_t &c : s)
        c = toLower(c);
    return s;
}

// 关键词在这些字符处切开：切出来的段与段之间允许隔着空白
bool splitsKeyword(char32_t c)
{
    if (c < 255 || (c >= 0x0600 && c <= 0x06FF) || (c >= 0xFE70 && c <= 0xFEFF)
        || (c >= 0xFB50 && c <= 0xFDFF) || (c >= 0x0400 && c <= 0x04FF)
        || (c >= 0x0500 && c <= 0x052F) || (c >= 0xA640 && c <= 0xA69F)
        || (c >= 0x2DE0 && c <= 0x2DFF) || c == 8467 || (c >= 0x2000 && c <= 0x206F))
        return false;
    return true;
}

bool isBlank(char32_t c)
{
    return c == U'\n' || c == U' ' || c == U'\r' || c == kNbsp;
}

// 一个词再按上述字符切成单字（词中的弯引号直接跳过）
std::vector<std::u32string> splitWord(std::u32string word)
{
    std::vector<std::u32string> out;
    size_t pos = 0;
    while (pos < word.size()) {
        const char32_t c = word[pos];
        if (splitsKeyword(c)) {
            if (pos > 0 && c == 0x2019) {
                ++pos;
                continue;
            }
            if (pos > 0)
                out.push_back(word.substr(0, pos));
            out.push_back(std::u32string(1, c));
            if (pos + 1 == word.size())
                return out;
            word = word.substr(pos + 1);
            pos = 0;
            continue;
        }
        ++pos;
    }
    if (!word.empty())
        out.push_back(word);
    return out;
}

// 关键词 → 若干段：按空格分词（开头的空格不计，末尾的空格留一个空段），每段再切成单字
std::vector<std::u32string> splitKeyword(const std::u32string &keyword)
{
    std::vector<std::u32string> out;
    size_t p = 0;
    while (p < keyword.size() && keyword[p] == U' ')
        ++p;
    if (p == keyword.size()) { // 空串或全是空格
        out.push_back(keyword);
        return out;
    }
    while (true) {
        const size_t e = keyword.find(U' ', p);
        const std::vector<std::u32string> parts =
            splitWord(keyword.substr(p, e == std::u32string::npos ? e : e - p));
        out.insert(out.end(), parts.begin(), parts.end());
        if (e == std::u32string::npos)
            break;
        p = e + 1;
        while (p < keyword.size() && keyword[p] == U' ')
            ++p;
        if (p == keyword.size()) { // 末尾的空格：留一个空段
            out.emplace_back();
            break;
        }
    }
    return out;
}

// 整词匹配：命中两侧不能紧挨字母或数字
bool wholeWordMatch(const std::u32string &pageText, size_t start, size_t end)
{
    if (start > end || end >= pageText.size())
        return false;
    if (end - start + 1 == 1 && pageText[start] > 255)
        return true;
    const char32_t left = start >= 1 ? pageText[start - 1] : 0;
    const char32_t right = end + 1 < pageText.size() ? pageText[end + 1] : 0;
    auto wordChar = [](char32_t c) {
        return (c > U'A' && c < U'a') || (c > U'a' && c < U'z') || (c > 0xfb00 && c < 0xfb06)
               || isAsciiDigit(c);
    };
    if (wordChar(left) || wordChar(right))
        return false;
    auto asciiLetter = [](char32_t c) {
        return (c >= U'A' && c <= U'Z') || (c >= U'a' && c <= U'z');
    };
    if (asciiLetter(left) || asciiLetter(right))
        return false;
    if (isAsciiDigit(left) && isAsciiDigit(pageText[start]))
        return false;
    if (isAsciiDigit(right) && isAsciiDigit(pageText[end]))
        return false;
    return true;
}

bool isControl(const TextFlow::CharInfo &ci)
{
    switch (ci.unicode) {
    case 0x2:
    case 0x3:
    case 0x93:
    case 0x94:
    case 0x96:
    case 0x97:
    case 0x98:
    case kPlaceholder:
        return ci.kind != TextFlow::Kind::Hyphen;
    default:
        return false;
    }
}

// 阈值随字宽放宽的折扣
float normalizeThreshold(float threshold, float t1, float t2, float t3)
{
    if (threshold < t1)
        return threshold / 2.f;
    if (threshold < t2)
        return threshold / 4.f;
    if (threshold < t3)
        return threshold / 5.f;
    return threshold / 6.f;
}

// 起点间距是否足以判定为词间空格
bool gapIsSpace(const Vec2 &pos, float lastPos, float thisWidth, float lastWidth, float threshold)
{
    if (std::fabs(lastPos + lastWidth - pos.x) <= threshold)
        return false;
    const float thresholdPos = threshold + lastWidth;
    const float difference = pos.x - lastPos;
    if (std::fabs(difference) > thresholdPos)
        return true;
    if (pos.x < 0.f && -thresholdPos > difference)
        return true;
    return difference > thisWidth + lastWidth;
}

enum class Writing { Horizontal, Vertical, Unknown };
enum class Gen { None, Space, LineBreak, Hyphen };

using CharInfo = TextFlow::CharInfo;
using Kind = TextFlow::Kind;

// 一个文本对象：一次显示文字操作（Tj / TJ / ' / "）
struct TextObject {
    const TextCmd *cmd = nullptr;
    std::shared_ptr<FontFace> font; // 第一个字形的内容字体
    float fontSize = 0;             // Tf
    float hScale = 1.f;
    Map2D matrix;                   // 文本矩阵 × CTM
    Vec2 pos;                       // 起点（页面用户空间）
    Area rect;                      // 对象包围盒
    int holder = 0;                 // 所在绘制列表（页面 / 表单）
    int items = 0;                  // 条目数（字形 + TJ 定位项）
    int id = -1;                    // 处理时分配的序号
    size_t order = 0;               // 内容流里的先后

    size_t count() const { return cmd->glyphs.size(); }
    // 字形起点在文本空间的横坐标（pt）
    float textX(const GlyphItem &g) const
    {
        if (!matrix.invertible())
            return 0.f;
        return matrix.inverted().apply(g.trm.apply(Vec2(0.f, 0.f))).x;
    }
};

} // namespace

// 文本层的构建过程（需要写入 TextFlow 的私有成员）
class TextFlowBuilder {
public:
    TextFlowBuilder(const Map2D &toView, float pageWidth, float pageHeight)
        : mToView(toView), mPageWidth(pageWidth), mPageHeight(pageHeight)
    {
    }

    void run(const DrawList &page, TextFlow *flow);

private:
    static const FontFace *fontOf(const GlyphItem &g)
    {
        return g.source && g.source->valid() ? g.source.get() : g.font.get();
    }
    // 字符宽度（千单位）：PDF 给的宽度，否则字体程序的推进量，否则字形包围盒的宽度
    static int charWidthPm(const FontFace *font, uint32_t code)
    {
        if (!font || code == TextFlow::kNoCode)
            return 0;
        const int w = font->charWidthPermille(code);
        if (w > 0)
            return w;
        int box[4];
        return glyphBoxPm(font, code, box) ? std::max(box[2] - box[0], 0) : 0;
    }
    // 字形在字体程序里的包围盒 [左 下 右 上]（千单位）；不可用返回 false 并留全 -1
    static bool glyphBoxPm(const FontFace *font, uint32_t code, int box[4])
    {
        box[0] = box[1] = box[2] = box[3] = -1;
        if (!font)
            return false;
        if (font->isType3())
            return font->type3Box(code, box); // d1 给出的包围盒；没有则为全 0
        int advance = 0;
        if (!font->glyphMetrics(font->glyphForCidOrCode(code), box, &advance)) {
            // 字体里没有这个字形：非嵌入字体取空格的包围盒
            if (font->embedded() || code == 32)
                return false;
            return font->glyphMetrics(font->glyphForCidOrCode(32), box, &advance);
        }
        // 非嵌入字体而 PDF 给了宽度：横向按二者的比例缩放
        if (!font->embedded() && advance > 0 && font->hasPdfWidth(code)) {
            const int w = font->charWidthPermille(code);
            box[2] = box[2] * w / advance;
            box[0] = box[0] * w / advance;
        }
        if (font->isCid())
            box[3] += box[3] / 64;
        return true;
    }
    // 文本空间（pt）的点 → 页面：字形矩阵的输入是 em，横纵分别除以 Tfs·Th、Tfs
    static Vec2 textPoint(const TextObject &obj, const GlyphItem &g, float xt, float yt)
    {
        const float kx = obj.fontSize * obj.hScale;
        const float invX = std::fabs(kx) > 1e-9f ? 1.f / kx : 0.f;
        const float invY = std::fabs(obj.fontSize) > 1e-9f ? 1.f / obj.fontSize : 0.f;
        return g.trm.apply(Vec2(xt * invX, yt * invY));
    }
    // 字形的原始包围盒（字形程序里的度量 × 字号，文本空间 pt）；度量未知时四个分量为 -1
    // 字形的原始包围盒（字形程序里的度量 × 字号，文本空间 pt）；度量未知时四个分量为 -1。
    // 字形不是由内容流指定的字体画的（未嵌入的字体缺这个字形，改由回退字体画）时，
    // 取实际绘制的字体里该字形的度量
    static bool glyphBoxOf(const TextObject &obj, const GlyphItem &g, int box[4])
    {
        const FontFace *source = fontOf(g);
        int advance = 0;
        if (g.font && g.font.get() != source && g.gid && (!source || !source->embedded())
            && g.font->glyphMetrics(g.gid, box, &advance)) {
            // 与下面一样的 CID 字形高度微调
            if (source && source->isCid())
                box[3] += box[3] / 64;
            return true;
        }
        return glyphBoxPm(source, g.code, box);
    }
    static void rawGlyphBox(const TextObject &obj, const GlyphItem &g, float box[4])
    {
        int pm[4];
        glyphBoxOf(obj, g, pm);
        for (int k = 0; k < 4; ++k)
            box[k] = pm[k] * obj.fontSize / 1000.f;
    }
    // 对象范围：各字形原始包围盒的并集（页面空间）。空格这类没有墨迹的字形宽度为 0，
    // 只有空格的对象宽度也就为 0，随后被丢弃
    static Area inkRect(const TextObject &obj)
    {
        Area rect = Area::invalid();
        for (const GlyphItem &g : obj.cmd->glyphs) {
            float b[4];
            rawGlyphBox(obj, g, b);
            rect.expandTo(textPoint(obj, g, b[0], b[1]));
            rect.expandTo(textPoint(obj, g, b[2], b[3]));
        }
        rect.unset = false;
        return rect;
    }
    // 紧框：字形包围盒 × 字号，放到该字形的起点上，再经文字矩阵变换
    static Area tightBox(const TextObject &obj, const GlyphItem &g)
    {
        const FontFace *font = fontOf(g);
        const float fs = obj.fontSize;
        int box[4];
        glyphBoxOf(obj, g, box);
        const float k = fs / 1000.f;
        float left = box[0] * k, bottom = box[1] * k, right = box[2] * k, top = box[3] * k;
        // 没有墨迹范围的字形：补出一个极小的高度和按字宽计的宽度（字符框的惯例）
        if (std::fabs(top - bottom) < kSizeEpsilon)
            top = bottom + k;
        if (std::fabs(right - left) < kSizeEpsilon)
            right = left + charWidthPm(font, g.code) * fs / 1000.f;
        Area out = Area::invalid();
        for (Vec2 p : {Vec2(left, bottom), Vec2(right, bottom), Vec2(left, top), Vec2(right, top)})
            out.expandTo(textPoint(obj, g, p.x, p.y));
        out.unset = false;
        return out;
    }
    // 松框：高度为字号 × 文本矩阵的横轴比例，上下按字体的上、下伸缩部配；不随文字旋转
    static Area looseBox(const TextObject &obj, const GlyphItem &g, float matrixA)
    {
        const FontFace *font = fontOf(g);
        const int ascent = font ? font->ascentPermille() : 800;
        const int descent = font ? font->descentPermille() : -200;
        const Vec2 origin = g.trm.apply(Vec2(0.f, 0.f)); // 字形横排原点（基线起点）的位置
        const float fs = obj.fontSize;
        if (font && font->isVertical()) {
            // 竖排：一格 = 横排宽度那么宽、竖排推进量那么高，顶边在竖排原点上头
            // （竖排原点比字形的横排原点高出 vy，原点就是文本位置）。
            // origin 已含竖排原点的位移，所以直接从它量
            const float top = origin.y + font->verticalOriginY(g.code) * fs;
            const float height = std::fabs(font->verticalAdvanceEm(g.code)) * fs;
            Area out(origin.x, top, origin.x + charWidthPm(font, g.code) * fs / 1000.f, top - height);
            out.unset = false;
            return out;
        }
        if (!font || ascent == descent)
            return tightBox(obj, g); // 没有可用的字体度量
        const float width = matrixA * charWidthPm(font, g.code) * fs / 1000.f;
        const float scale = matrixA * fs / static_cast<float>(ascent - descent);
        const float bottom = origin.y + descent * scale;
        const float top = origin.y + ascent * scale;
        Area out(origin.x, top, origin.x + width, bottom);
        out.unset = false;
        return out;
    }

    void passOver(const DrawList &list, bool collect);
    // 整页文字的流向
    Writing flowOrientation() const;
    void collect(TextObject obj);
    bool sameTextObject(const TextObject &a, const TextObject &b) const;
    void flushPending();
    void processObject(TextObject &obj);
    Gen insertDecision(const TextObject &cur) const;
    void closeLine();
    // 看一批待处理的文本对象里有没有从右向左的文字，定下基本方向
    void noteBatchDirection(const std::vector<TextObject> &objects);
    // 对象要并入当前行了：把这一批的方向信息记到行上
    void joinLine();
    // 把当前行里的从右向左文字排成阅读顺序
    void reorderRightToLeft();
    void appendGenerated(char32_t unicode);
    std::optional<CharInfo> generatedChar(char32_t unicode) const;
    bool isLineEndHyphen(char32_t curChar) const;
    Writing writingMode(const TextObject &obj) const;
    const CharInfo *lastChar() const
    {
        if (!mLine.empty())
            return &mLine.back();
        return mChars.empty() ? nullptr : &mChars.back();
    }

    const Map2D &mToView;
    std::vector<CharInfo> mChars; // 收好的字符
    std::u32string mText;         // 页面文字（可取词的字符按序）
    std::vector<int> mTextIndex;  // 字符下标 → 文字下标；不可取词为 -1
    std::vector<CharInfo> mLine;  // 当前行上的字符
    std::u32string mLineText;     // 当前行上的文字（与 mLine 一一对应）
    std::vector<TextObject> mPending; // 同一行上待处理的文本对象（按横向位置有序）
    std::optional<TextObject> mPrev;  // 上一个处理过的文本对象
    Area mCurLineRect;
    Writing mWritingDir = Writing::Horizontal;
    std::vector<std::vector<TextObject>> mSeen; // 各绘制列表里已遇到的文本对象
    int mNextObjectId = 0;
    size_t mContentSeq = 0;         // 文本对象在内容流里的先后计数
    // 从右向左文字（阿拉伯文、希伯来文等）：当前这一批待处理对象里有没有、基本方向
    // 如何（1 自左向右，-1 自右向左，0 未定），以及正在收集的行的累计
    bool mBatchHasRtl = false;
    int mBatchBase = 0;
    bool mLineHasRtl = false;
    int mLineBase = 0;
    // 判流向用：页面上各文本对象在视图里的包围盒，以及视图尺寸
    std::vector<Area> mObjectRects;
    float mPageWidth = 0.f, mPageHeight = 0.f;
};

Writing TextFlowBuilder::writingMode(const TextObject &obj) const
{
    if (obj.count() <= 1)
        return mWritingDir;
    const Vec2 first = obj.cmd->glyphs.front().trm.apply(Vec2(0.f, 0.f));
    const Vec2 last = obj.cmd->glyphs.back().trm.apply(Vec2(0.f, 0.f));
    const float dX = std::fabs(last.x - first.x), dY = std::fabs(last.y - first.y);
    if (dX <= 0.0001f && dY <= 0.0001f)
        return Writing::Unknown;
    const float len = std::sqrt(dX * dX + dY * dY);
    const bool xSmall = dX / len <= 0.0872f;
    if (dY / len <= 0.0872f)
        return xSmall ? mWritingDir : Writing::Horizontal;
    return xSmall ? Writing::Vertical : mWritingDir;
}

// 整页文字的流向。把各文本对象占用的横向、纵向坐标带分别记进两张掩码（一格一个单位），
// 比较两张掩码在文字所占范围内的充满程度：一行行横着排的文字把横向带填满，竖着排的
// 把纵向带填满。文字零散、两张掩码都不太满又分不出高下时为"不确定"，这时斜排的
// 文字对象不按行带判断换行
Writing TextFlowBuilder::flowOrientation() const
{
    const auto pageWidth = static_cast<int32_t>(mPageWidth);
    const auto pageHeight = static_cast<int32_t>(mPageHeight);
    if (pageWidth <= 0 || pageHeight <= 0)
        return Writing::Unknown;
    std::vector<bool> horizontalMask(static_cast<size_t>(pageWidth), false);
    std::vector<bool> verticalMask(static_cast<size_t>(pageHeight), false);
    float lineHeight = 0.f;
    int32_t startH = pageWidth, endH = 0, startV = pageHeight, endV = 0;
    for (const Area &rect : mObjectRects) {
        const int32_t minH = std::max(static_cast<int32_t>(rect.l), int32_t(0));
        const int32_t maxH = std::min(static_cast<int32_t>(rect.r), pageWidth);
        const int32_t minV = std::max(static_cast<int32_t>(rect.t), int32_t(0));
        const int32_t maxV = std::min(static_cast<int32_t>(rect.b), pageHeight);
        if (minH >= maxH || minV >= maxV)
            continue; // 页面之外或压成一条线
        std::fill(horizontalMask.begin() + minH, horizontalMask.begin() + maxH, true);
        std::fill(verticalMask.begin() + minV, verticalMask.begin() + maxV, true);
        startH = std::min(startH, minH);
        endH = std::max(endH, maxH);
        startV = std::min(startV, minV);
        endV = std::max(endV, maxV);
        if (lineHeight <= 0.f)
            lineHeight = std::fabs(rect.height());
    }
    const auto filled = [](const std::vector<bool> &mask, int32_t from, int32_t to) {
        if (from >= to)
            return 0.f;
        return float(std::count(mask.begin() + from, mask.begin() + to, true)) / float(to - from);
    };
    const float sumH = filled(horizontalMask, startH, endH);
    const float sumV = filled(verticalMask, startV, endV);
    // 文字在纵（横）向上摊开不到两行高：只能是横（竖）排
    const int32_t doubleLineHeight = static_cast<int32_t>(2.f * lineHeight);
    if (endV - startV < doubleLineHeight)
        return Writing::Horizontal;
    if (endH - startH < doubleLineHeight)
        return Writing::Vertical;
    if (sumH > 0.8f)
        return Writing::Horizontal;
    if (sumH > sumV)
        return Writing::Horizontal;
    if (sumH < sumV)
        return Writing::Vertical;
    return Writing::Unknown;
}

void TextFlowBuilder::passOver(const DrawList &list, bool collectObjects)
{
    const int holder = static_cast<int>(mSeen.size());
    mSeen.emplace_back();
    int seq = 0;
    for (const auto &item : list.items) {
        if (auto *group = dynamic_cast<const GroupCmd *>(item.get())) {
            if (group->group)
                passOver(*group->group, collectObjects);
        } else if (auto *text = dynamic_cast<const TextCmd *>(item.get())) {
            if (!text->decorative && !text->glyphs.empty()) {
                TextObject obj;
                obj.cmd = text;
                obj.fontSize = text->fontSize;
                obj.hScale = text->hScale;
                obj.matrix = text->textMatrix;
                // 起点：首字形的实际位置（TJ 数组开头的位移已经作用之后的文本位置）
            obj.pos = text->glyphs.front().trm.apply(Vec2(0.f, 0.f));
                obj.holder = holder;
                obj.order = mContentSeq++;
                obj.font = text->glyphs.front().source && text->glyphs.front().source->valid()
                               ? text->glyphs.front().source
                               : text->glyphs.front().font;
                // 对象范围 = 各字形墨迹包围盒的并集（只有空格的对象宽度为 0，随后被丢弃）
                Area rect = inkRect(obj);
                // 条目数：字形 + 段间的定位项
                int items = static_cast<int>(text->glyphs.size()) + std::max(text->segments - 1, 0);
                if (holder == 0) {
                    // 页面自己的文本对象（表单里的不算）：记下它在视图里的范围
                    // 视图里 y 向下：t 记数值较小的 y
                    const Vec2 c0 = mToView.apply(Vec2(rect.l, rect.b));
                    const Vec2 c1 = mToView.apply(Vec2(rect.r, rect.t));
                    mObjectRects.push_back(Area(std::min(c0.x, c1.x), std::min(c0.y, c1.y),
                                                std::max(c0.x, c1.x), std::max(c0.y, c1.y)));
                }
                rect.unset = false;
                obj.rect = rect;
                obj.items = items;
                if (collectObjects)
                    collect(obj);
            }
        }
        ++seq;
    }
}

void TextFlowBuilder::run(const DrawList &page, TextFlow *flow)
{
    // 先判断整页文字的流向，再正式处理
    passOver(page, false);
    mWritingDir = flowOrientation();
    mSeen.clear();
    mObjectRects.clear();
    mObjectRects.shrink_to_fit();
    passOver(page, true);
    flushPending();
    closeLine();

    flow->mChars = std::move(mChars);
    flow->mText = std::move(mText);
    flow->mTextIndex = std::move(mTextIndex);
    flow->mCharOfText.assign(flow->mText.size(), -1);
    for (size_t i = 0; i < flow->mTextIndex.size(); ++i) {
        if (flow->mTextIndex[i] >= 0)
            flow->mCharOfText[static_cast<size_t>(flow->mTextIndex[i])] = static_cast<int>(i);
    }
}

// 两个文本对象是否"同一段文字"（同一位置重复绘制：伪粗体、描边加填充）
bool TextFlowBuilder::sameTextObject(const TextObject &a, const TextObject &b) const
{
    Area pre = b.rect;
    if (pre.empty() && a.rect.empty()) {
        const float dx = std::fabs(pre.l - a.rect.l);
        if (mChars.size() >= 2 && dx > mChars[mChars.size() - 2].box.width())
            return false;
    }
    if (!pre.empty() || !a.rect.empty()) {
        pre = intersection(pre, a.rect);
        if (pre.empty())
            return false;
        if (std::fabs(pre.width() - a.rect.width()) > a.rect.width() / 2.f)
            return false;
        if (b.fontSize != a.fontSize)
            return false;
    }
    if (a.items != b.items)
        return false;
    const size_t n = a.count();
    for (size_t i = 0; i < n; ++i) {
        if (a.cmd->glyphs[i].code != b.cmd->glyphs[i].code)
            return false;
    }
    const Vec2 diff = a.pos - b.pos;
    const float charSize = static_cast<float>(charWidthPm(b.font.get(), b.cmd->glyphs[0].code));
    const float maxSize = std::max(std::max(pre.height(), pre.width()), b.fontSize);
    return std::fabs(diff.x) <= 0.9f * charSize * b.fontSize / 1000.f
           && std::fabs(diff.y) <= maxSize / 8.f;
}

void TextFlowBuilder::collect(TextObject obj)
{
    std::vector<TextObject> &seen = mSeen[static_cast<size_t>(obj.holder)];
    const size_t seenCount = seen.size();
    seen.push_back(obj);
    // 只有空格的对象在书写方向上长度为 0，丢弃（竖排的量高度）
    const float runLength = obj.font && obj.font->isVertical() ? obj.rect.height() : obj.rect.width();
    if (runLength < kSizeEpsilon)
        return;
    if (mPending.empty()) {
        mPending.push_back(obj);
        return;
    }

    // 同一位置重复绘制的文字只取一次：回看同一绘制列表里前面的 5 个文本对象
    for (size_t i = seenCount; i-- > 0;) {
        if (seenCount - i > 5)
            break;
        if (seen[i].cmd != obj.cmd && sameTextObject(obj, seen[i]))
            return;
    }

    const TextObject &prev = mPending.back();
    if (prev.count() == 0)
        return;
    const float prevWidth =
        xScale(prev.matrix)
        * std::fabs(charWidthPm(prev.font.get(), prev.cmd->glyphs.back().code) * prev.fontSize
                    / 1000.f);
    const float thisWidth =
        xScale(obj.matrix)
        * std::fabs(charWidthPm(obj.font.get(), obj.cmd->glyphs.front().code) * obj.fontSize
                    / 1000.f);
    const float threshold = std::max(prevWidth, thisWidth) / 4.f;
    const Vec2 prevPos = mToView.apply(prev.pos), thisPos = mToView.apply(obj.pos);
    if (std::fabs(thisPos.y - prevPos.y) > threshold * 2.f) {
        flushPending(); // 换了行：先把这一行处理掉
        mPending.push_back(obj);
        return;
    }
    for (size_t i = mPending.size(); i > 0; --i) {
        if (thisPos.x >= mToView.apply(mPending[i - 1].pos).x) {
            mPending.insert(mPending.begin() + static_cast<long>(i), obj);
            return;
        }
    }
    mPending.insert(mPending.begin(), obj);
}

void TextFlowBuilder::flushPending()
{
    noteBatchDirection(mPending);
    for (TextObject &obj : mPending)
        processObject(obj);
    mPending.clear();
}

void TextFlowBuilder::noteBatchDirection(const std::vector<TextObject> &objects)
{
    mBatchHasRtl = false;
    mBatchBase = 0;
    // 基本方向取第一个有方向的字母的方向，按内容流里的先后找（同一行上的对象
    // 在待处理表里已按横向位置排过，这里按先后重排一遍）
    std::vector<const TextObject *> byContent;
    for (const TextObject &o : objects)
        byContent.push_back(&o);
    std::stable_sort(byContent.begin(), byContent.end(),
                     [](const TextObject *a, const TextObject *b) { return a->order < b->order; });
    for (const TextObject *o : byContent) {
        for (const GlyphItem &g : o->cmd->glyphs) {
            if (!g.unicode)
                continue;
            const Dir dir = directionOf(g.unicode);
            if (dir == Dir::RightToLeft) {
                mBatchHasRtl = true;
                if (mBatchBase == 0)
                    mBatchBase = -1;
            } else if (dir == Dir::LeftToRight && mBatchBase == 0) {
                mBatchBase = 1;
            }
            if (mBatchHasRtl && mBatchBase != 0)
                return;
        }
    }
}

void TextFlowBuilder::joinLine()
{
    mLineHasRtl = mLineHasRtl || mBatchHasRtl;
    if (mLineBase == 0)
        mLineBase = mBatchBase;
}

void TextFlowBuilder::reorderRightToLeft()
{
    if (!mLineHasRtl || mWritingDir != Writing::Horizontal || mLine.size() < 2)
        return;
    const size_t n = mLine.size();
    auto classOf = [&](size_t i) {
        const CharInfo &ci = mLine[i];
        if (ci.kind != Kind::Normal && ci.kind != Kind::Piece)
            return Dir::Neutral; // 生成的字符、没有 Unicode 的字符、连字符占位
        return directionOf(mLineText[i]);
    };
    std::vector<Dir> cls(n);
    for (size_t i = 0; i < n; ++i)
        cls[i] = classOf(i);

    // 排序用的横坐标（视图空间）：推断出的空格取两侧字符的中点，让它落在空档里
    std::vector<float> key(n, 0.f);
    for (size_t i = 0; i < n; ++i) {
        const CharInfo &ci = mLine[i];
        key[i] = mToView.apply(ci.origin).x;
        if (ci.kind == Kind::Generated && i > 0 && i + 1 < n && mLine[i - 1].kind != Kind::Generated
            && mLine[i + 1].kind != Kind::Generated)
            key[i] = 0.5f * (mToView.apply(mLine[i - 1].origin).x + mToView.apply(mLine[i + 1].origin).x);
    }

    std::vector<size_t> perm(n);
    for (size_t i = 0; i < n; ++i)
        perm[i] = i;
    auto permute = [&](size_t lo, size_t hi, bool descending) {
        std::vector<size_t> part(perm.begin() + static_cast<std::ptrdiff_t>(lo),
                                 perm.begin() + static_cast<std::ptrdiff_t>(hi));
        std::stable_sort(part.begin(), part.end(), [&](size_t a, size_t b) {
            return descending ? key[a] > key[b] : key[a] < key[b];
        });
        std::copy(part.begin(), part.end(), perm.begin() + static_cast<std::ptrdiff_t>(lo));
    };

    // 从右向左的区间：右起的行是整行；左起的行是从一个右起字母到下一个右起字母、中间
    // 不夹左起字母的一段（行首行尾的空白、标点不算）
    std::vector<std::pair<size_t, size_t>> spans;
    if (mLineBase < 0) {
        spans.emplace_back(0, n);
    } else {
        size_t i = 0;
        while (i < n) {
            if (cls[i] != Dir::RightToLeft) {
                ++i;
                continue;
            }
            size_t j = i, last = i;
            while (j < n) {
                const Dir d = cls[j];
                if (d == Dir::LeftToRight)
                    break;
                if (d == Dir::RightToLeft)
                    last = j;
                ++j;
            }
            spans.emplace_back(i, last + 1);
            i = j;
        }
    }
    for (const auto &span : spans)
        permute(span.first, span.second, true);

    // 区间里的拉丁文词、数字仍是从左向右：从一个左起字母（或数字）到下一个同类字符、
    // 中间只隔空白标点的一段
    for (const auto &span : spans) {
        size_t i = span.first;
        while (i < span.second) {
            const Dir d = cls[perm[i]];
            if (d != Dir::LeftToRight && d != Dir::Number) {
                ++i;
                continue;
            }
            size_t j = i, last = i;
            while (j < span.second) {
                const Dir e = cls[perm[j]];
                if (e == Dir::RightToLeft || (e != Dir::Neutral && e != d))
                    break;
                if (e == d)
                    last = j;
                ++j;
            }
            permute(i, last + 1, false);
            i = j;
        }
    }

    std::vector<CharInfo> line(n);
    std::u32string text(n, U' ');
    for (size_t i = 0; i < n; ++i) {
        line[i] = mLine[perm[i]];
        text[i] = mLineText[perm[i]];
    }
    mLine.swap(line);
    mLineText.swap(text);
}

std::optional<CharInfo> TextFlowBuilder::generatedChar(char32_t unicode) const
{
    const CharInfo *prev = lastChar();
    if (!prev)
        return std::nullopt;
    CharInfo info;
    info.kind = Kind::Generated;
    info.code = TextFlow::kNoCode;
    info.unicode = unicode;
    int preWidth = 0;
    if (prev->object >= 0 && prev->code != TextFlow::kNoCode)
        preWidth = charWidthPm(prev->font, prev->code);
    float fontSize = prev->font ? prev->fontSize : prev->box.height();
    if (fontSize == 0.f)
        fontSize = 1.f;
    info.origin = Vec2(prev->origin.x + preWidth * fontSize / 1000.f, prev->origin.y);
    info.box = Area(info.origin.x, info.origin.y, info.origin.x, info.origin.y);
    info.box.unset = false;
    info.looseBox = info.box;
    return info;
}

void TextFlowBuilder::appendGenerated(char32_t unicode)
{
    const CharInfo info = generatedChar(unicode).value_or(CharInfo());
    if (!lastChar())
        return;
    mTextIndex.push_back(static_cast<int>(mText.size()));
    mText += unicode;
    mChars.push_back(info);
}

bool TextFlowBuilder::isLineEndHyphen(char32_t curChar) const
{
    const std::u32string *cur = !mLineText.empty() ? &mLineText : &mText;
    if (cur->empty())
        return false;
    size_t i = cur->size() - 1; // 末尾的空格跳过（至少留一个字符）
    while (i > 0 && (*cur)[i] == U' ')
        --i;
    if (!isHyphenCode((*cur)[i]))
        return false;
    // 连字符前面是个字母（含尚未展开的连字 ﬁ 一类），下一行又以字母、数字开头：按断词处理
    const char32_t before = i > 0 ? (*cur)[i - 1] : 0;
    const bool letterBefore = isAsciiAlpha(before) || directionOf(before) == Dir::LeftToRight
                              || directionOf(before) == Dir::RightToLeft;
    if (letterBefore && (isAsciiAlpha(curChar) || isAsciiDigit(curChar)))
        return true;
    const CharInfo *prev = lastChar();
    return prev && prev->kind == Kind::Piece && isHyphenCode(prev->unicode);
}

void TextFlowBuilder::closeLine()
{
    if (mLine.empty()) {
        mLineHasRtl = false;
        mLineBase = 0;
        return;
    }
    reorderRightToLeft();
    mLineHasRtl = false;
    mLineBase = 0;
    // 连续的空格只留一个
    bool prevSpace = false;
    for (size_t i = 0; i < mLineText.size();) {
        if (mLineText[i] != U' ') {
            prevSpace = false;
            ++i;
            continue;
        }
        if (prevSpace) {
            mLineText.erase(i, 1);
            mLine.erase(mLine.begin() + static_cast<long>(i));
            continue;
        }
        prevSpace = true;
        ++i;
    }
    // 入表：行尾连字符不进文字；连字展开成普通字母
    for (size_t i = 0; i < mLine.size(); ++i) {
        CharInfo ci = mLine[i];
        // 行尾连字符并入了上一行：不进页面文字（按索引取它的文字得到空串）
        if (isControl(ci) || ci.kind == Kind::Hyphen) {
            mTextIndex.push_back(-1);
            mChars.push_back(ci);
            continue;
        }
        const char32_t *lig =
            ci.unicode >= 0xFB00 && ci.unicode <= 0xFB06 ? ligatureExpansion(ci.unicode) : nullptr;
        if (lig) {
            for (; *lig; ++lig) {
                ci.unicode = *lig;
                ci.kind = Kind::Piece;
                mTextIndex.push_back(static_cast<int>(mText.size()));
                mText += *lig;
                mChars.push_back(ci);
            }
        } else {
            mTextIndex.push_back(static_cast<int>(mText.size()));
            mText += mLineText[i];
            mChars.push_back(ci);
        }
    }
    mLine.clear();
    mLineText.clear();
}

Gen TextFlowBuilder::insertDecision(const TextObject &cur) const
{
    const TextObject &prev = *mPrev;
    if (prev.count() == 0)
        return Gen::None;
    const GlyphItem &prevLast = prev.cmd->glyphs.back();
    const GlyphItem &curFirst = cur.cmd->glyphs.front();
    Writing writing = writingMode(cur);
    if (writing == Writing::Unknown)
        writing = writingMode(prev);
    const char32_t curChar = curFirst.unicode ? curFirst.unicode : curFirst.code;

    // 与上一个对象不再交叠：一行结束
    if (writing == Writing::Horizontal) {
        const float top = std::min(cur.rect.t, prev.rect.t);
        const float bottom = std::max(cur.rect.b, prev.rect.b);
        if (!(cur.rect.height() <= 4.5f || prev.rect.height() <= 4.5f) && bottom >= top)
            return isLineEndHyphen(curChar) ? Gen::Hyphen : Gen::LineBreak;
    } else if (writing == Writing::Vertical) {
        if (!(cur.rect.width() <= cur.fontSize * 0.1f
              || prev.rect.width() <= prev.fontSize * 0.1f)) {
            const float left = std::max(cur.rect.l, mCurLineRect.l);
            const float right = std::min(cur.rect.r, mCurLineRect.r);
            if (right <= left)
                return isLineEndHyphen(curChar) ? Gen::Hyphen : Gen::LineBreak;
        }
    }

    const int lastWidthPm = charWidthPm(prev.font.get(), prevLast.code);
    const int thisWidthPm = charWidthPm(cur.font.get(), curFirst.code);
    const float lastPos = prev.textX(prevLast);
    const float lastWidth = std::fabs(lastWidthPm * prev.fontSize / 1000.f);
    const float thisWidth = std::fabs(thisWidthPm * cur.fontSize / 1000.f);
    float threshold = std::max(lastWidth, thisWidth) / 4.f;
    if (!prev.matrix.invertible())
        return Gen::None;
    const Map2D prevReverse = prev.matrix.inverted();
    const Vec2 pos = prevReverse.apply(cur.pos); // 本对象起点在上一对象文本空间里的位置
    if (lastWidth < thisWidth)
        threshold = xScale(prevReverse) * threshold;

    bool newline = false;
    if (writing == Writing::Horizontal) {
        const Area rect = normalized(prev.rect);
        if ((rect.empty() && prev.rect.height() > 5.f)
            || ((pos.y > threshold * 2.f || pos.y < threshold * -3.f)
                && (std::fabs(pos.y) >= 1.f || std::fabs(pos.y) > std::fabs(pos.x)))) {
            newline = true;
            if (prev.count() > 1
                && mToView.a > 0.9f && mToView.b < 0.1f && mToView.c < 0.1f && mToView.d < -0.9f
                && prev.matrix.b < 0.1f && prev.matrix.c < 0.1f) {
                // 分栏之类的大间距：两个起点互相落在对方的行带里就不算换行
                if (Area(0.f, prev.rect.t, 1000.f, prev.rect.b).contains(cur.pos)
                    || Area(0.f, cur.rect.t, 1000.f, cur.rect.b).contains(prev.pos))
                    newline = false;
            }
        }
    }
    if (newline)
        return isLineEndHyphen(curChar) ? Gen::Hyphen : Gen::LineBreak;
    if (cur.count() == 1 && isHyphenCode(curChar) && isLineEndHyphen(curChar))
        return Gen::Hyphen;
    if (curChar == U' ')
        return Gen::None;
    const char32_t preChar = prevLast.unicode ? prevLast.unicode : prevLast.code;
    if (preChar == U' ')
        return Gen::None;

    float threshold2 = static_cast<float>(std::max(lastWidthPm, thisWidthPm));
    threshold2 = normalizeThreshold(threshold2, 400.f, 700.f, 800.f);
    if (lastWidthPm >= thisWidthPm) {
        threshold2 *= std::fabs(prev.fontSize);
    } else {
        threshold2 *= std::fabs(cur.fontSize);
        threshold2 = xScale(cur.matrix) * threshold2;
        threshold2 = xScale(prevReverse) * threshold2;
    }
    threshold2 /= 1000.f;
    if ((threshold2 > 1.4879f && threshold2 < 1.4881f) || (threshold2 > 1.38999f && threshold2 < 1.39001f))
        threshold2 *= 1.5f;
    return gapIsSpace(pos, lastPos, thisWidth, lastWidth, threshold2) ? Gen::Space : Gen::None;
}

void TextFlowBuilder::processObject(TextObject &obj)
{
    const TextCmd &cmd = *obj.cmd;
    const float fs = obj.fontSize;
    const float th = obj.hScale;

    Gen result = Gen::None;
    if (mPrev) {
        result = insertDecision(obj);
        mCurLineRect = result == Gen::LineBreak ? obj.rect : unionOf(mCurLineRect, obj.rect);
        switch (result) {
        case Gen::Space: { // 与上一个对象之间推断出一个空格
            if (auto space = generatedChar(U' ')) {
                mLineText += U' ';
                mLine.push_back(*space);
            }
            break;
        }
        case Gen::LineBreak: // 换行：收行并补换行符
            closeLine();
            if (!mText.empty()) {
                appendGenerated(U'\r');
                appendGenerated(U'\n');
            }
            break;
        case Gen::Hyphen: {
            if (obj.count() == 1) {
                const GlyphItem &g = cmd.glyphs.front();
                if (isHyphenCode(g.unicode ? g.unicode : g.code))
                    return; // 只有一个连字符的对象：丢弃
            }
            while (!mLineText.empty() && mLineText.back() == U' ') {
                mLineText.pop_back();
                mLine.pop_back();
            }
            if (!mLine.empty()) {
                mLineText.pop_back(); // 连字符自己不再出现在文字里
                mLineText += kPlaceholder;
                mLine.back().unicode = 0x2;
                mLine.back().kind = Kind::Hyphen;
            }
            break;
        }
        default:
            break;
        }
    } else {
        mCurLineRect = obj.rect;
    }
    joinLine();

    obj.id = mNextObjectId++;

    // 字距对"词间距"的贡献：有字距时 TJ 位移与字距之和的最小值
    float baseSpace = 0.f;
    if (cmd.charSpace != 0.f && obj.items >= 3) {
        const float spacing = xScale(obj.matrix) * cmd.charSpace;
        baseSpace = spacing;
        bool allChar = true;
        for (const GlyphItem &g : cmd.glyphs) {
            if (!g.segmentStart)
                continue;
            baseSpace = std::min(baseSpace, g.shiftEm * fs * th + spacing);
            allChar = false;
        }
        if (baseSpace < 0.f || (obj.items == 3 && !allChar))
            baseSpace = 0.f;
    }

    float spacing = 0.f;
    for (size_t k = 0; k < cmd.glyphs.size(); ++k) {
        const GlyphItem &g = cmd.glyphs[k];
        const FontFace *font = fontOf(g);
        if (g.segmentStart) // TJ 定位项：间距从这里重新累计（没有数字时为 0）
            spacing = g.shiftEm * fs * th;
        if (cmd.charSpace > 0.001f)
            spacing += xScale(obj.matrix) * cmd.charSpace;
        else if (cmd.charSpace < -0.001f)
            spacing -= xScale(obj.matrix) * std::fabs(cmd.charSpace);
        spacing -= baseSpace;
        const Vec2 origin = g.trm.apply(Vec2(0.f, 0.f));

        // 对象的首字符之前不推断空格
        if (spacing != 0.f && k > 0) {
            const float fontsizeH = fs * th;
            float threshold = 0.f;
            // 字体里有空格这个字符时，阈值取空格宽度的一半（过宽的空格不算数）
            const int spaceWidth =
                font && font->unicodeForCode(32).find(U' ') != std::u32string::npos
                    ? font->charWidthPermille(32)
                    : 0;
            if (spaceWidth > 0) {
                threshold = fontsizeH * spaceWidth / 1000.f;
                if (threshold > fontsizeH / 3.f)
                    threshold = 0.f;
                else
                    threshold /= 2.f;
            }
            if (threshold == 0.f) {
                threshold = fontsizeH
                            * normalizeThreshold(static_cast<float>(charWidthPm(font, g.code)),
                                                 300.f, 500.f, 700.f)
                            / 1000.f;
            }
            if (threshold != 0.f && spacing >= threshold) {
                // 对象内推断出的空格：零宽，纵贯整行高，起点在下一个字形处
                CharInfo space;
                space.kind = Kind::Generated;
                space.unicode = U' ';
                space.code = TextFlow::kNoCode;
                space.object = obj.id;
                space.font = obj.font.get();
                space.fontSize = fs;
                space.origin = origin;
                space.box = Area(origin.x, origin.y, origin.x, origin.y);
                space.box.unset = false;
                // 松框：纵贯该对象的行高；宽度沿用的是对象字体里 0 号码位的字宽
                // （与阅读器过去的表现一致：只有 PDF 明确给出 0 号码位宽度时才非零）
                const FontFace *objFont = obj.font.get();
                const int ascent = objFont ? objFont->ascentPermille() : 800;
                const int descent = objFont ? objFont->descentPermille() : -200;
                const int code0Width = objFont && objFont->hasPdfWidth(0)
                                           ? objFont->charWidthPermille(0)
                                           : 0;
                if (objFont && ascent != descent) {
                    const float scale = cmd.ctm.a * fs / static_cast<float>(ascent - descent);
                    const float width = cmd.ctm.a * code0Width * fs / 1000.f;
                    space.looseBox = Area(origin.x, origin.y + ascent * scale, origin.x + width,
                                          origin.y + descent * scale);
                } else {
                    space.looseBox = space.box;
                }
                space.looseBox.unset = false;
                mLineText += U' ';
                mLine.push_back(space);
            }
        }
        spacing = 0.f;

        std::u32string uni;
        bool noUnicode = false;
        if (g.unicode) {
            uni = g.unicode;
            uni += g.moreUnicode; // 一个字形对应多个字符（连字）：每个字符一项，共用同一矩形
        } else if (g.code) {
            uni = g.code;
            noUnicode = true;
        }
        CharInfo ci;
        ci.code = g.code;
        ci.kind = noUnicode ? Kind::Unmapped : Kind::Normal;
        ci.object = obj.id;
        ci.font = font;
        ci.fontSize = fs;
        ci.origin = origin;
        ci.box = tightBox(obj, g);
        ci.looseBox = looseBox(obj, g, obj.matrix.a);
        if (uni.empty()) {
            ci.unicode = 0;
            mLine.push_back(ci);
            mLineText += kPlaceholder;
            continue;
        }

        // 伪粗体等：与最近的字符同码位、同字体且位置几乎相同 → 不重复收录
        bool duplicate = false;
        const float near = xScale(obj.matrix) * 0.07f * fs;
        const size_t recent = std::min(mLine.size(), static_cast<size_t>(7));
        for (size_t n = mLine.size(); n > mLine.size() - recent; --n) {
            const CharInfo &o = mLine[n - 1];
            if (o.code == g.code && o.font == font && std::fabs(o.origin.x - origin.x) < near
                && std::fabs(o.origin.y - origin.y) < near) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            for (char32_t u : uni) {
                ci.unicode = u;
                mLine.push_back(ci);
                mLineText += u ? u : kPlaceholder;
            }
        } else if (k == 0 && !mLineText.empty() && mLineText.back() == U' ') {
            mLineText.pop_back();
            mLine.pop_back();
        }
    }
    mPrev = obj;
}

bool TextFlow::CharInfo::printable() const
{
    if (kind == Kind::Hyphen)
        return false;
    return (unicode != 0 && !isControl(*this)) || (unicode == 0 && code != 0);
}

std::unique_ptr<TextFlow> TextFlow::build(const DrawList *list, const Map2D &toView, float pageWidth,
                                         float pageHeight)
{
    auto flow = std::unique_ptr<TextFlow>(new TextFlow());
    if (!list)
        return flow;
    TextFlowBuilder builder(toView, pageWidth, pageHeight);
    builder.run(*list, flow.get());
    return flow;
}

std::vector<Area> TextFlow::charRects(int start, int count, bool skipGenerated) const
{
    std::vector<Area> rects;
    const int n = static_cast<int>(mChars.size());
    if (start < 0 || start >= n || count == 0)
        return rects;
    if (count < 0 || start + count > n)
        count = n - start;
    int curObject = -2;
    Area rect(0.f, 0.f, 0.f, 0.f);
    bool open = false;
    int pos = start;
    int left = count;
    while (left > 0) {
        const CharInfo &ci = mChars[static_cast<size_t>(pos)];
        ++pos;
        if (ci.generated()) {
            if (skipGenerated)
                ++left; // 不占名额
            --left;
            continue;
        }
        --left;
        if (ci.box.width() < kSizeEpsilon || ci.box.height() < kSizeEpsilon)
            continue;
        if (curObject == -2)
            curObject = ci.object;
        if (curObject != ci.object) {
            rects.push_back(rect);
            curObject = ci.object;
            open = false;
        }
        if (!open) {
            rect = normalized(ci.box);
            open = true;
        } else {
            rect = unionOf(rect, ci.box);
        }
    }
    rects.push_back(rect);
    return rects;
}

std::u32string TextFlow::textInArea(const Area &area) const
{
    std::u32string out;
    float posY = 0.f;
    bool containedBefore = false;
    bool addLineFeed = false;
    for (const CharInfo &ci : mChars) {
        if (overlaps(area, ci.box)) {
            if (std::fabs(posY - ci.origin.y) > 0.f && !containedBefore && addLineFeed) {
                posY = ci.origin.y;
                if (!out.empty())
                    out += U"\r\n";
            }
            containedBefore = true;
            addLineFeed = false;
            // 没有 Unicode 的字符只在缓冲里占位，不输出
            if (ci.unicode && ci.unicode != kPlaceholder)
                out += ci.unicode;
        } else if (ci.unicode == U' ') {
            if (containedBefore) {
                out += U' ';
                containedBefore = false;
            }
        } else {
            containedBefore = false;
            addLineFeed = true;
        }
    }
    return out;
}

std::u32string TextFlow::textFrom(int start, int count) const
{
    const int n = static_cast<int>(mChars.size());
    if (start < 0 || start >= n || count <= 0 || mText.empty())
        return std::u32string(); // 个数不是正数时给出空串（与旧实现相同）
    const int textStart = mTextIndex[static_cast<size_t>(start)];
    if (textStart < 0)
        return std::u32string(); // 起点是不取词的字符（行尾连字符）：给出空串
    count = std::min(count, n - start);
    int last = start + count - 1;
    int textLast = mTextIndex[static_cast<size_t>(last)];
    while (textLast < 0) { // 终点落在不取词的字符上：退到前一个
        if (last < textStart)
            return std::u32string();
        textLast = mTextIndex[static_cast<size_t>(--last)];
    }
    if (textLast < textStart)
        return std::u32string();
    std::u32string out = mText.substr(static_cast<size_t>(textStart),
                                      static_cast<size_t>(textLast - textStart + 1));
    // 没有 Unicode 的字符只在缓冲里占位，不输出
    out.erase(std::remove(out.begin(), out.end(), kPlaceholder), out.end());
    return out;
}

std::vector<TextFlow::Hit> TextFlow::search(const std::u32string &needle, bool matchCase,
                                            bool wholeWords) const
{
    std::vector<Hit> hits;
    if (needle.empty() || mText.empty())
        return hits;
    const std::vector<std::u32string> pieces = splitKeyword(matchCase ? needle : lowered(needle));
    if (pieces.empty())
        return hits;
    const std::u32string hay = matchCase ? mText : lowered(mText);
    const size_t npos = std::u32string::npos;

    auto hitOf = [&](size_t resStart, size_t resEnd) {
        const int a = mCharOfText[resStart];
        const int b = mCharOfText[resEnd];
        if (a < 0 || b < a)
            return false;
        Hit h;
        h.start = a;
        h.count = b - a + 1;
        hits.push_back(h);
        return true;
    };

    size_t nextStart = 0;
    while (nextStart < hay.size()) {
        size_t start = nextStart;
        size_t resStart = 0, resultPos = 0;
        bool spaceStart = false;
        bool failed = false;
        int i = 0;
        while (i < static_cast<int>(pieces.size())) {
            const std::u32string &piece = pieces[static_cast<size_t>(i)];
            if (piece.empty()) {
                if (i == static_cast<int>(pieces.size()) - 1) { // 末段为空：其后必须是空白
                    if (start < hay.size() && isBlank(hay[start])) {
                        resultPos = start + 1;
                        break;
                    }
                    i = -1; // 从头重新匹配
                } else if (i == 0) {
                    spaceStart = true;
                }
                ++i;
                continue;
            }
            const size_t found = hay.find(piece, start);
            if (found == npos) {
                failed = true;
                break;
            }
            resultPos = found;
            const size_t end = found + piece.size() - 1;
            if (i == 0)
                resStart = found;
            bool match = true;
            if (i != 0 && !spaceStart) {
                // 各段之间只允许隔着空白
                if (start == found && !splitsKeyword(pieces[static_cast<size_t>(i) - 1].back())
                    && !splitsKeyword(piece.front()))
                    match = false;
                for (size_t d = start; d < found && match; ++d) {
                    if (!isBlank(hay[d]))
                        match = false;
                }
            } else if (spaceStart) {
                if (found > 0) {
                    if (!isBlank(hay[found - 1])) {
                        match = false;
                        resStart = found;
                    } else {
                        resStart = found - 1;
                    }
                }
            }
            if (wholeWords && match)
                match = wholeWordMatch(hay, found, end);
            start = end + 1;
            if (!match) {
                i = -1; // 从头重新匹配
                start = resStart + pieces[static_cast<size_t>(spaceStart ? 1 : 0)].size();
            }
            ++i;
        }
        if (failed)
            break;
        const size_t resEnd = resultPos + pieces.back().size() - 1;
        if (!hitOf(resStart, resEnd))
            break;
        if (resEnd + 1 <= nextStart)
            break;
        nextStart = resEnd + 1;
    }
    return hits;
}

} // namespace dpeng
