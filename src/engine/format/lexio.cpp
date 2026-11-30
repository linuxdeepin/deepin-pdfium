// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "lexio.h"

#include <cstdlib>

namespace dpeng {

namespace {

inline bool isSpaceByte(uint8_t c)
{
    return c == 0x00 || c == 0x09 || c == 0x0a || c == 0x0c || c == 0x0d || c == 0x20;
}

inline bool isDelimByte(uint8_t c)
{
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{'
           || c == '}' || c == '/' || c == '%';
}

inline bool isRegularByte(uint8_t c) { return !isSpaceByte(c) && !isDelimByte(c); }

inline int hexVal(uint8_t c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

LexReader::LexReader(const ByteSource &src, size_t startPos) : m_src(src), m_pos(startPos) {}

void LexReader::pushBack(const LexToken &t)
{
    m_pushed.push_back(t);
}

void LexReader::skipTrivia()
{
    while (m_pos < m_src.size()) {
        uint8_t c = m_src.byteAt(m_pos);
        if (isSpaceByte(c)) {
            ++m_pos;
        } else if (c == '%') {
            // 注释：至行尾
            while (m_pos < m_src.size()) {
                uint8_t ch = m_src.byteAt(m_pos);
                ++m_pos;
                if (ch == '\n' || ch == '\r')
                    break;
            }
        } else {
            break;
        }
    }
}

LexToken LexReader::next()
{
    if (!m_pushed.empty()) {
        LexToken t = m_pushed.back();
        m_pushed.pop_back();
        return t;
    }

    skipTrivia();
    LexToken t;
    if (m_pos >= m_src.size()) {
        t.kind = LexToken::Kind::End;
        return t;
    }

    uint8_t c = m_src.byteAt(m_pos);
    switch (c) {
    case '[':
        m_pos++;
        t.kind = LexToken::Kind::ArrayOpen;
        return t;
    case ']':
        m_pos++;
        t.kind = LexToken::Kind::ArrayClose;
        return t;
    case '(':
        return lexLiteralString();
    case '<':
        if (m_src.byteAt(m_pos + 1) == '<') {
            m_pos += 2;
            t.kind = LexToken::Kind::DictOpen;
        } else {
            return lexHexString();
        }
        return t;
    case '>':
        if (m_src.byteAt(m_pos + 1) == '>') {
            m_pos += 2;
            t.kind = LexToken::Kind::DictClose;
            return t;
        }
        // 孤立的 '>'：容错跳过，读下一个记号
        m_pos++;
        return next();
    case '/':
        return lexName();
    case '+':
    case '-':
    case '.':
        if (isRegularByte(m_src.byteAt(m_pos + 1)) || m_src.byteAt(m_pos + 1) == '.'
            || (c != '.' && m_src.byteAt(m_pos + 1) == '.'))
            return lexNumber(c == '-');
        m_pos++;
        return next();
    default:
        if (c >= '0' && c <= '9')
            return lexNumber(false);
        if (isRegularByte(c)) {
            // keyword / 操作符：读完整 regular 序列（true/false/null/R/obj/BT/TJ...）
            t.kind = LexToken::Kind::Keyword;
            while (m_pos < m_src.size() && isRegularByte(m_src.byteAt(m_pos))) {
                t.s.push_back(static_cast<char>(m_src.byteAt(m_pos)));
                ++m_pos;
            }
            return t;
        }
        // 未知分隔符：跳过
        m_pos++;
        return next();
    }
}

LexToken LexReader::lexName()
{
    LexToken t;
    t.kind = LexToken::Kind::Name;
    m_pos++; // 跳过 '/'
    while (m_pos < m_src.size()) {
        uint8_t c = m_src.byteAt(m_pos);
        if (isSpaceByte(c) || isDelimByte(c))
            break;
        if (c == '#') {
            int h1 = hexVal(m_src.byteAt(m_pos + 1));
            int h2 = hexVal(m_src.byteAt(m_pos + 2));
            if (h1 >= 0 && h2 >= 0) {
                t.s.push_back(static_cast<char>((h1 << 4) | h2));
                m_pos += 3;
                continue;
            }
        }
        t.s.push_back(static_cast<char>(c));
        ++m_pos;
    }
    return t;
}

LexToken LexReader::lexNumber(bool negative)
{
    LexToken t;
    bool isReal = false;
    std::string text;
    if (negative)
        text.push_back('-');
    if (m_src.byteAt(m_pos) == '+' || m_src.byteAt(m_pos) == '-')
        m_pos++; // 前导符号（lexNumber 由 caller 处理负号，这里兼容直接调用）

    while (m_pos < m_src.size()) {
        uint8_t c = m_src.byteAt(m_pos);
        if (c >= '0' && c <= '9') {
            text.push_back(static_cast<char>(c));
            ++m_pos;
        } else if (c == '.') {
            if (isReal) // 第二个小数点：截断（容错 "1.2.3"）
                break;
            isReal = true;
            text.push_back('.');
            ++m_pos;
        } else if (c == '-' || c == '+') {
            // "4 0-9" 这类病态输入：符号结束当前数字
            break;
        } else if (isRegularByte(c)) {
            if (m_fuseOps) {
                // 内容流模式：数字必须在此截断，后续字符作为操作符
                break;
            }
            // 对象层容错："1and" 这类——直接吞掉 regular 字符继续（极少见）
            text.push_back(static_cast<char>(c));
            ++m_pos;
        } else {
            break;
        }
    }

    if (isReal) {
        t.kind = LexToken::Kind::Real;
        t.d = std::strtod(text.c_str(), nullptr);
        t.i = static_cast<int64_t>(t.d);
    } else {
        t.kind = LexToken::Kind::Integer;
        t.i = std::strtoll(text.c_str(), nullptr, 10);
        t.d = static_cast<double>(t.i);
    }
    return t;
}

LexToken LexReader::lexLiteralString()
{
    LexToken t;
    t.kind = LexToken::Kind::Str;
    m_pos++; // 跳过 '('
    int depth = 1;
    while (m_pos < m_src.size()) {
        uint8_t c = m_src.byteAt(m_pos);
        if (c == '\\') {
            uint8_t e = m_src.byteAt(m_pos + 1);
            m_pos += 2;
            switch (e) {
            case 'n': t.s.push_back('\n'); break;
            case 'r': t.s.push_back('\r'); break;
            case 't': t.s.push_back('\t'); break;
            case 'b': t.s.push_back('\b'); break;
            case 'f': t.s.push_back('\f'); break;
            case '(': t.s.push_back('('); break;
            case ')': t.s.push_back(')'); break;
            case '\\': t.s.push_back('\\'); break;
            case '\r':
                // 行继续；\r\n 一起吞
                if (m_src.byteAt(m_pos) == '\n')
                    ++m_pos;
                break;
            case '\n': break; // 行继续
            default: {
                if (e >= '0' && e <= '7') {
                    int v = e - '0';
                    int digits = 1;
                    while (digits < 3 && m_pos < m_src.size()) {
                        uint8_t d = m_src.byteAt(m_pos);
                        if (d < '0' || d > '7')
                            break;
                        v = v * 8 + (d - '0');
                        ++m_pos;
                        ++digits;
                    }
                    t.s.push_back(static_cast<char>(v));
                } else {
                    t.s.push_back(static_cast<char>(e));
                }
                break;
            }
            }
            continue;
        }
        if (c == '(') {
            ++depth;
        } else if (c == ')') {
            --depth;
            if (depth == 0) {
                ++m_pos;
                break;
            }
        }
        t.s.push_back(static_cast<char>(c));
        ++m_pos;
    }
    return t;
}

LexToken LexReader::lexHexString()
{
    LexToken t;
    t.kind = LexToken::Kind::Str;
    m_pos++; // 跳过 '<'
    int hi = -1;
    while (m_pos < m_src.size()) {
        uint8_t c = m_src.byteAt(m_pos);
        if (c == '>') {
            ++m_pos;
            break;
        }
        int v = hexVal(c);
        if (v >= 0) {
            if (hi < 0) {
                hi = v;
            } else {
                t.s.push_back(static_cast<char>((hi << 4) | v));
                hi = -1;
            }
        }
        ++m_pos;
    }
    if (hi >= 0) // 奇数位容错：末位补 0
        t.s.push_back(static_cast<char>(hi << 4));
    return t;
}

} // namespace dpeng
