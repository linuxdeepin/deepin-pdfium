// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_SELFTEST_COMMON_H
#define DPENG_SELFTEST_COMMON_H

#include <string>
#include <vector>

// 引擎自测的公共部分：断言计数与最小 PDF 组装。
// 测试本体在 engine_selftest.cpp（解析层与冒烟）和 render_regress.cpp（渲染链路回归）。

namespace selftest {

extern int g_pass;
extern int g_fail;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) {                                                            \
            ++::selftest::g_pass;                                              \
        } else {                                                               \
            ++::selftest::g_fail;                                              \
            std::printf("FAIL: %s (line %d)\n", msg, __LINE__);                \
        }                                                                      \
    } while (0)

// PDF 的一个间接对象。普通对象只有 body（完整对象文本，不含 "N 0 obj"）；
// 流对象 isStream 为真，body 为字典条目（以空格开头，不含 /Length），stream 为流数据。
struct Obj {
    std::string body;
    std::string stream;
    bool isStream = false;
};

// 组装经典 xref 表的 PDF 字节：对象号为下标 + 1，/Root 为 1 0 R
std::string buildPdf(const std::vector<Obj> &objs);

// zlib 压缩
std::string flate(const std::string &in);

// 写到临时文件，返回是否成功
bool writeTempFile(const std::string &path, const std::string &data);

// 渲染链路回归测试（render_regress.cpp）。filter：只跑名字含该子串的项（空 = 全部）
void runRenderRegressionTests(const char *filter = nullptr);

} // namespace selftest

#endif // DPENG_SELFTEST_COMMON_H
