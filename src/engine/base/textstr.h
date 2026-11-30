// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_TEXTSTR_H
#define DPENG_TEXTSTR_H

#include <string>

namespace dpeng {

// PDF 文本串（text string）→ UTF-8。
// 带 BOM 的按 UTF-16BE / UTF-16LE 解码（代理对合并，孤立代理项按替换字符处理）；
// 否则按 PDFDocEncoding——它与 Latin-1 只在 0x18..0x1F 与 0x80..0x9F 两段不同，
// 而这两段正是弯引号、破折号、省略号等排版常用符号。
std::string textStringToUtf8(const std::string &raw);

// UTF-8 → 写入 PDF 的文本串：带 BOM 的 UTF-16BE（不做字符串转义，转义由写出器负责）。
// 输入里的非法 UTF-8 序列按替换字符处理。
std::string utf8ToPdfTextString(const std::string &utf8);

} // namespace dpeng

#endif // DPENG_TEXTSTR_H
