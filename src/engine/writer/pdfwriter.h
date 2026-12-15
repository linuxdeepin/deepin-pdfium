// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_PDFWRITER_H
#define DPENG_PDFWRITER_H

#include <cstdint>
#include <set>
#include <string>

namespace dpeng {

class DocumentCtx;

// 全量保存（对齐旧引擎 FPDF_NO_INCREMENTAL 语义）：
// - 未修改对象按原始字节保真拷贝（流不重压缩）
// - 脏对象与页树链（注释增删直接修改的字典）重新序列化
// - xref 表与 trailer 重建，/Root /Info /ID 保留
bool saveDocument(DocumentCtx *ctx, const std::string &outPath);

} // namespace dpeng

#endif // DPENG_PDFWRITER_H
