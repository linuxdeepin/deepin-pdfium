// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_LEXIO_H
#define DPENG_LEXIO_H

#include <cstdint>
#include <string>
#include <vector>

#include "base/bytesrc.h"

namespace dpeng {

// PDF 词法记号
struct LexToken {
    enum class Kind {
        End,        // 流结束
        Name,       // /Name（#XX 已解码，不含前导斜杠）
        Integer,    // 123
        Real,       // 1.5
        Str,        // (..) 或 <..>，原始字节
        ArrayOpen,  // [
        ArrayClose, // ]
        DictOpen,   // <<
        DictClose,  // >>
        Keyword     // true/false/null/R/obj/endobj/stream/... 及内容流操作符
    };

    Kind kind = Kind::End;
    int64_t i = 0;
    double d = 0.0;
    std::string s;
};

// 词法读取器：在 ByteSource 上移动的光标，支持单记号回退（间接引用 "N G R"
// 的三记号前瞻需要）。
class LexReader {
public:
    explicit LexReader(const ByteSource &src, size_t startPos = 0);

    size_t pos() const { return m_pos; }
    void setPos(size_t p) { m_pos = p; m_pushed.clear(); }
    const ByteSource &source() const { return m_src; }

    // 读取下一个记号；到达末尾返回 End
    LexToken next();

    // 回退一个记号（仅保留少量历史，足够前瞻使用）
    void pushBack(const LexToken &t);

    // 内容流模式：数字与紧随的 regular 字符之间不做分隔（如 "1j" 应读作 1 + j）
    void setOperatorFusion(bool on) { m_fuseOps = on; }

private:
    LexToken lexName();
    LexToken lexNumber(bool negative);
    LexToken lexLiteralString();
    LexToken lexHexString();
    void skipTrivia();

    const ByteSource &m_src;
    size_t m_pos = 0;
    std::vector<LexToken> m_pushed;
    bool m_fuseOps = false;
};

} // namespace dpeng

#endif // DPENG_LEXIO_H
