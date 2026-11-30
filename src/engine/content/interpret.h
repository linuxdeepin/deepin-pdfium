// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_INTERPRET_H
#define DPENG_INTERPRET_H

#include <memory>
#include <string>

#include "content/drawlist.h"
#include "format/docctx.h"

namespace dpeng {

// 解释页面内容流（含 Form XObject 递归）构建绘制列表。
// resourcesVar：页字典 /Resources（快照继承链已合并，可能为空）
// extraContent：附加内容（注释 /AP 外观流，M3 用）
std::shared_ptr<DrawList> interpretContent(DocumentCtx *ctx, const PdfVar &contentVar,
                                           const PdfVar &resourcesVar,
                                           const std::vector<std::string> &extraContents);

// 解释一个 Form XObject 流本身（注释 /AP 外观流）：以默认图形状态起步，内容裁剪到它的 /BBox。
// baseCtm：外观流坐标系 → 页面用户空间的线性部分，由调用方给出
// （注释外观：把 /BBox 按比例居中放进注释的 /Rect）。
// pageResources：外观流没有自带 /Resources 时沿用的页面资源。
// 失败返回 nullptr。
std::shared_ptr<DrawList> interpretAppearance(DocumentCtx *ctx, const StreamPayload &sp,
                                               const Map2D &baseCtm,
                                               const PdfVar &pageResources);

} // namespace dpeng

#endif // DPENG_INTERPRET_H
