// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "textstr.h"

namespace dpeng {

namespace {

// PDFDocEncoding 的 0x80..0x9F 段：拉丁字母与排版符号（Latin-1 没有定义的一段）
const uint32_t kDocEncHigh[32] = {
    0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044, 0x2039, 0x203A, 0x2212,
    0x2030, 0x201E, 0x201C, 0x201D, 0x2018, 0x2019, 0x201A, 0x2122, 0xFB01, 0xFB02, 0x0141,
    0x0152, 0x0160, 0x0178, 0x017D, 0x0131, 0x0142, 0x0153, 0x0161, 0x017E, 0xFFFD,
};
// PDFDocEncoding 的 0x18..0x1F 段：间隔符
const uint32_t kDocEncLow[8] = {0x02D8, 0x02C7, 0x02C6, 0x02D9, 0x02DD, 0x02DB, 0x02DA, 0x02DC};

void appendUtf8(std::string &out, uint32_t cp)
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        cp = 0xFFFD;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// 取出一个 UTF-16 码元；越界返回 -1
int nextUnit(const std::string &s, size_t &i, bool bigEndian)
{
    if (i + 1 >= s.size())
        return -1;
    const unsigned char hi = static_cast<unsigned char>(s[bigEndian ? i : i + 1]);
    const unsigned char lo = static_cast<unsigned char>(s[bigEndian ? i + 1 : i]);
    i += 2;
    return (hi << 8) | lo;
}

} // namespace

std::string textStringToUtf8(const std::string &raw)
{
    std::string out;
    if (raw.empty())
        return out;
    const unsigned char b0 = static_cast<unsigned char>(raw[0]);
    const unsigned char b1 = raw.size() > 1 ? static_cast<unsigned char>(raw[1]) : 0;

    if (b0 == 0xFE && b1 == 0xFF) {
        size_t i = 2;
        for (int u; (u = nextUnit(raw, i, true)) >= 0;) {
            if (u >= 0xD800 && u <= 0xDBFF) {
                const size_t save = i;
                const int low = nextUnit(raw, i, true);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    appendUtf8(out, 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00));
                } else {
                    i = save; // 孤立的高代理项：低半部分留待下一轮按普通码元处理
                    appendUtf8(out, 0xFFFD);
                }
            } else {
                appendUtf8(out, static_cast<uint32_t>(u));
            }
        }
        return out;
    }
    if (b0 == 0xFF && b1 == 0xFE) {
        size_t i = 2;
        for (int u; (u = nextUnit(raw, i, false)) >= 0;) {
            if (u >= 0xD800 && u <= 0xDBFF) {
                const size_t save = i;
                const int low = nextUnit(raw, i, false);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    appendUtf8(out, 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00));
                } else {
                    i = save;
                    appendUtf8(out, 0xFFFD);
                }
            } else {
                appendUtf8(out, static_cast<uint32_t>(u));
            }
        }
        return out;
    }

    out.reserve(raw.size());
    for (char ch : raw) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 0x80 && u < 0xA0)
            appendUtf8(out, kDocEncHigh[u - 0x80]);
        else if (u >= 0x18 && u < 0x20)
            appendUtf8(out, kDocEncLow[u - 0x18]);
        else if (u == 0x7F || u == 0xAD)
            appendUtf8(out, 0xFFFD); // PDFDocEncoding 未定义的码位
        else
            appendUtf8(out, u);
    }
    return out;
}

std::string utf8ToPdfTextString(const std::string &utf8)
{
    std::string out = "\xFE\xFF";
    size_t i = 0;
    auto cont = [&](size_t k) -> int {
        return i + k < utf8.size() ? static_cast<unsigned char>(utf8[i + k]) : -1;
    };
    while (i < utf8.size()) {
        uint32_t cp = 0xFFFD;
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0) {
            const int c1 = cont(1);
            if (c1 < 0x80 || c1 > 0xBF || c < 0xC2)
                i += 1;
            else {
                cp = ((c & 0x1Fu) << 6) | (c1 & 0x3Fu);
                i += 2;
            }
        } else if ((c & 0xF0) == 0xE0) {
            const int c1 = cont(1), c2 = cont(2);
            if (c1 < 0x80 || c1 > 0xBF || c2 < 0x80 || c2 > 0xBF || (c == 0xE0 && c1 < 0xA0)
                || (c == 0xED && c1 >= 0xA0)) {
                i += 1;
            } else {
                cp = ((c & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
                i += 3;
            }
        } else if ((c & 0xF8) == 0xF0) {
            const int c1 = cont(1), c2 = cont(2), c3 = cont(3);
            if (c1 < 0x80 || c1 > 0xBF || c2 < 0x80 || c2 > 0xBF || c3 < 0x80 || c3 > 0xBF
                || (c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90) || c > 0xF4) {
                i += 1;
            } else {
                cp = ((c & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6)
                     | (c3 & 0x3Fu);
                i += 4;
            }
        } else {
            i += 1;
        }
        if (cp > 0xFFFF) { // 代理对
            const uint32_t v = cp - 0x10000;
            const uint32_t hi = 0xD800 + (v >> 10), lo = 0xDC00 + (v & 0x3FF);
            out.push_back(static_cast<char>(hi >> 8));
            out.push_back(static_cast<char>(hi & 0xFF));
            out.push_back(static_cast<char>(lo >> 8));
            out.push_back(static_cast<char>(lo & 0xFF));
        } else {
            out.push_back(static_cast<char>(cp >> 8));
            out.push_back(static_cast<char>(cp & 0xFF));
        }
    }
    return out;
}

} // namespace dpeng
