// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_ESTATUS_H
#define DPENG_ESTATUS_H

namespace dpeng {

// 引擎内部状态码：与 DPdfDoc::Status 的映射由 Qt 适配层完成
enum class OpenStatus {
    Ok = 0,
    FileNotFound,   // 路径不存在或不可读
    FileError,      // 读取失败 / IO 错误
    FormatError,    // 不是合法 PDF 或结构损坏到无法解析
    NeedPassword,   // 加密文档，需要口令
    WrongPassword,  // 提供的口令不正确
    SecurityError,  // 加密方案不支持（公钥、自定义 handler 等）
    OutOfRange,     // 页码等参数越界
    Unsupported,    // 功能暂不支持（占位实现）
    Internal        // 引擎内部错误
};

} // namespace dpeng

#endif // DPENG_ESTATUS_H
