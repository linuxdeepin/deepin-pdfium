// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_TEXTFLOW_H
#define DPENG_TEXTFLOW_H

#include <memory>
#include <string>
#include <vector>

#include "base/geom.h"
#include "content/drawlist.h"
#include "fonts/fontface.h"

namespace dpeng {

// 页面字符链：按阅读顺序排好的字符及各自的矩形，供选取、复制、搜索使用。
//
// 规则与阅读器一直沿用的文本层保持一致：
//  - 文本对象（一次 Tj / TJ）先按"显示方向上的同一行"归拢，行内按横向位置排序再处理；
//  - 松框（选区高亮用）高度为字号 × 文本矩阵的横轴比例，上下按字体的上、下伸缩部分配，
//    不随文字旋转；紧框是字形在字体程序里的包围盒，随文字矩阵旋转；
//  - 词间空格由间距推断：对象内看 TJ / Tc 累积的间距，对象之间看起点距离；
//    行与行之间插入换行符 \r、\n；行尾连字符并入上一行；
//  - 同一位置重复绘制的文字（伪粗体、描边加填充）只取一次；连字（ﬁ 等）展开成普通字母。
class TextFlow {
public:
    enum class Kind {
        Normal,    // 普通字符
        Unmapped,  // 字体没有给出 Unicode，直接以码位作字符
        Generated, // 推断生成的空格 / 换行
        Hyphen,    // 行尾连字符（并入上一行，不参与取词）
        Piece      // 连字展开后的一个字母
    };

    static constexpr uint32_t kNoCode = 0xffffffffu;

    struct CharInfo {
        char32_t unicode = 0;
        Kind kind = Kind::Normal;
        uint32_t code = 0;             // 原始码位；生成的字符为 kNoCode
        Vec2 origin;                   // 页面用户空间
        Area box;                      // 紧框（字形包围盒）
        Area looseBox;                 // 松框（选区高亮）
        int object = -1;               // 所属文本对象序号；行间生成的字符为 -1
        const FontFace *font = nullptr; // 所属文本对象的内容字体
        float fontSize = 0;            // Tf 字号

        bool generated() const { return kind == Kind::Generated; }
        // 计入页面文字的字符（按索引取文字时逐个对应到文字缓冲）
        bool printable() const;
    };

    // toView：页面用户空间 → 视图（显示方向，y 向下）的线性部分，用来判断"同一行"；
    // pageWidth / pageHeight：视图尺寸，判断整页文字的流向用
    static std::unique_ptr<TextFlow> build(const DrawList *list, const Map2D &toView, float pageWidth,
                                           float pageHeight);

    const std::vector<CharInfo> &chars() const { return mChars; }

    // 页面文字：计入了可取词的字符、推断的空格与换行；没有 Unicode 的字符记作 U+FFFE
    const std::u32string &text() const { return mText; }

    // 选区矩形：[start, start + count) 里的字符按文本对象分组、组内合并。
    // 生成的字符跳过（skipGenerated 为 true 时不占名额），没有可见范围的字符也跳过。
    std::vector<Area> charRects(int start, int count, bool skipGenerated) const;

    // 与矩形相交的字符的文字（词间保留空格，换行处插入 \r\n；没有 Unicode 的字符不输出）
    std::u32string textInArea(const Area &area) const;

    // 自 [start] 起的文字（最多 count 个字符；count 不是正数时为空串，与旧实现相同）。
    // start 落在不可取词的字符上时给出空串；没有 Unicode 的字符不占文字
    std::u32string textFrom(int start, int count) const;

    // 搜索：返回各命中在字符链中的位置（起始下标 + 字符数，含其间的生成字符）。
    // 关键词按空白拆成若干段，段与段之间只允许隔着空白（推断的空格、换行）；
    // 不区分大小写时两侧统一转小写；整词匹配时命中两侧不能紧挨字母或数字
    struct Hit {
        int start = 0;
        int count = 0;
    };
    std::vector<Hit> search(const std::u32string &needle, bool matchCase, bool wholeWords) const;

private:
    friend class TextFlowBuilder;

    std::vector<CharInfo> mChars;
    std::u32string mText;
    std::vector<int> mTextIndex;  // 字符下标 → 文字下标（不可取词的为 -1）
    std::vector<int> mCharOfText; // 文字下标 → 字符下标
};

} // namespace dpeng

#endif // DPENG_TEXTFLOW_H
