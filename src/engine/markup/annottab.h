// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_ANNOTTAB_H
#define DPENG_ANNOTTAB_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "base/geom.h"
#include "format/pdfvar.h"

namespace dpeng {

class DocumentCtx;
struct PageSnapshot;

// 页面注释表：与页字典 /Annots 数组一一对应的条目序列（增删改的定位依据）。
class AnnotTable {
public:
    struct Entry {
        uint32_t objNum = 0;      // 注释对象号（inline 字典时 0）
        // 注释字典，与文档对象树共享；增删改直接作用在它上面，保存时随页树重序列化
        std::shared_ptr<PdfDict> obj;
        std::string subtype;      // /Subtype 原始文本
        int mapped = 0;           // 对外类型：1=Text 2=Highlight 3=Link 6=Circle 7=Widget 0=Unknown
        Area rect;                // /Rect（用户空间，y 向上）
        std::string contents;     // /Contents 解码后的 UTF-8 文本
        bool hasColor = false;
        float color[3] = {1, 1, 0};
        float ca = 1.f;           // /CA
        std::vector<Vec2> quads;  // /QuadPoints（四点一组，用户空间）
        // 链接
        int linkKind = 0;         // 0=none 1=uri 2=remote 3=goto
        std::string uri;
        std::string filePath;
        int destPage = -1;        // Goto 目标页；-1 = 尚未解析或没有可达的目标
        bool destResolved = false;
        bool destHasXY = false;
        float destX = 0, destY = 0;
    };

    // 条目与 /Annots 严格同序；无注释返回空表（非 null）
    static std::unique_ptr<AnnotTable> load(DocumentCtx *ctx, const PageSnapshot *snap);

    const std::vector<Entry> &entries() const { return mEntries; }
    int pageIndex() const { return mPageIndex; }

    // 解析 Goto 目标（延时）：数组目标与命名目标（/Dests 字典、名称树）。
    // 已解析过的直接返回上次的结果。
    bool resolveGoto(DocumentCtx *ctx, Entry &e);

    // ---- 写操作（直接修改文档对象树，保存时序列化） ----
    // 返回新注释在表中的下标；失败 -1
    int addHighlight(DocumentCtx *ctx, const PageSnapshot *snap, const std::vector<Area> &lines,
                     const std::string &contents, float r, float g, float b, float ca);
    int addTextNote(DocumentCtx *ctx, const PageSnapshot *snap, const Area &rect,
                    const std::string &contents);
    bool updateEntry(DocumentCtx *ctx, size_t index, const std::string *contents,
                     const float *rgb, float ca, const Area *newRect);
    // 删除：从 /Annots 数组移除并从表中移除
    bool removeAt(DocumentCtx *ctx, const PageSnapshot *snap, size_t index);

private:
    static int mapSubtype(const std::string &s);
    // 页的 /Annots 为间接数组时把它标脏（inline 时随页字典重序列化，无需处理）
    void markAnnotsDirty(DocumentCtx *ctx);

    std::vector<Entry> mEntries;
    int mPageIndex = -1;
};

class DrawList;

// 构建注释外观绘制命令并附加进 DrawList：有 /AP 外观流的按规范绘制（按比例居中放进 /Rect），
// 没有的按类型回退绘制（高亮、文字标记、形状、线条、墨迹、便签图标）。
// fullPage：整页渲染为 true；切片渲染不画表单域注释（含签章），与旧实现一致
void appendAnnotOverlay(DocumentCtx *ctx, const PageSnapshot *snap, const AnnotTable &table,
                        DrawList *list, bool fullPage);

} // namespace dpeng

#endif // DPENG_ANNOTTAB_H
