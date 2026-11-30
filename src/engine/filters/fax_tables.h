// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_FAX_TABLES_H
#define DPENG_FAX_TABLES_H

#include <cstddef>
#include <cstdint>

namespace dpeng {

// CCITT G3/G4 游程码表（ITU-T T.4）。数据见 fax_tables_data.cpp（tools/gen_fax_tables.py 生成）
struct FaxCode {
    int run;      // 游程长度（像素）
    uint32_t code; // 码字，高位在前
    int len;      // 码长（位）
};

extern const FaxCode kFaxWhiteTerm[];   // 白色终止码：0–63
extern const size_t kFaxWhiteTermCount;
extern const FaxCode kFaxWhiteMakeup[]; // 白色加长码：64 的倍数，以及 1792–2560
extern const size_t kFaxWhiteMakeupCount;
extern const FaxCode kFaxBlackTerm[];
extern const size_t kFaxBlackTermCount;
extern const FaxCode kFaxBlackMakeup[];
extern const size_t kFaxBlackMakeupCount;

} // namespace dpeng

#endif // DPENG_FAX_TABLES_H
