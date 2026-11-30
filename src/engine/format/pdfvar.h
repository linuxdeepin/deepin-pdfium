// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_PDFVAR_H
#define DPENG_PDFVAR_H

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace dpeng {

struct PdfArray;
struct PdfDict;
struct StreamPayload;

// 名称对象（/Name，#XX 已解码）
struct PdfName {
    std::string text;
    bool operator==(const PdfName &o) const { return text == o.text; }
};

// 字节串（literal string 与 hex string 的统一载体）
struct ByteStr {
    std::string bytes;
};

// 间接引用记号 "12 0 R"
struct RawRef {
    uint32_t id = 0;
    uint16_t gen = 0;
    bool operator==(const RawRef &o) const { return id == o.id && gen == o.gen; }
};

// PDF 对象值。null 用 monostate 承载；bool/int/real 为标量；容器与流以
// shared_ptr 共享（注释写回需要对象树可变共享）。
// 注意：PdfArray/PdfDict/StreamPayload 的完整定义在 PdfVar 之后——variant
// 的 alternative 里 shared_ptr<不完整类型> 合法，从而打破相互依赖。
using PdfVar = std::variant<std::monostate, bool, int64_t, double, ByteStr, PdfName, RawRef,
                            std::shared_ptr<PdfArray>, std::shared_ptr<PdfDict>,
                            std::shared_ptr<StreamPayload>>;

struct PdfArray {
    std::vector<PdfVar> items;
};

struct PdfDict {
    // 保持插入顺序：保真序列化与阅读顺序友好；条目数通常很小，线性查找足够
    std::vector<std::pair<std::string, PdfVar>> entries;

    const PdfVar *find(const std::string &key) const;
    PdfVar *find(const std::string &key);
    void set(const std::string &key, PdfVar v); // 已存在则原位替换
    void remove(const std::string &key);
    size_t size() const { return entries.size(); }
};

// 流对象：字典 + 原始（未解码）字节区间 + 解码缓存
struct StreamPayload {
    PdfDict dict;
    size_t rawBegin = 0;
    size_t rawEnd = 0;
    std::shared_ptr<std::vector<uint8_t>> decoded; // 惰性填充
    // 所在对象的对象号与代号（加密文档按它们派生密钥；写回时也要用）
    uint32_t objNum = 0;
    uint16_t objGen = 0;
    // 加密文档：rawBegin..rawEnd 是密文，解密后的原始数据（过滤器之前）缓存在这里
    mutable std::shared_ptr<std::vector<uint8_t>> plain;
};

// ---------- 访问辅助 ----------
inline bool varIsNull(const PdfVar &v) { return v.index() == 0; }
inline bool varIsRef(const PdfVar &v) { return std::holds_alternative<RawRef>(v); }
inline const RawRef *varAsRef(const PdfVar &v) { return std::get_if<RawRef>(&v); }

inline PdfArray *varAsArray(PdfVar &v)
{
    auto p = std::get_if<std::shared_ptr<PdfArray>>(&v);
    return p ? p->get() : nullptr;
}
inline const PdfArray *varAsArray(const PdfVar &v)
{
    auto p = std::get_if<std::shared_ptr<PdfArray>>(&v);
    return p ? p->get() : nullptr;
}

inline PdfDict *varAsDict(PdfVar &v)
{
    auto p = std::get_if<std::shared_ptr<PdfDict>>(&v);
    return p ? p->get() : nullptr;
}
inline const PdfDict *varAsDict(const PdfVar &v)
{
    auto p = std::get_if<std::shared_ptr<PdfDict>>(&v);
    return p ? p->get() : nullptr;
}

inline StreamPayload *varAsStream(PdfVar &v)
{
    auto p = std::get_if<std::shared_ptr<StreamPayload>>(&v);
    return p ? p->get() : nullptr;
}
inline const StreamPayload *varAsStream(const PdfVar &v)
{
    auto p = std::get_if<std::shared_ptr<StreamPayload>>(&v);
    return p ? p->get() : nullptr;
}

inline const PdfName *varAsName(const PdfVar &v) { return std::get_if<PdfName>(&v); }
inline const ByteStr *varAsStr(const PdfVar &v) { return std::get_if<ByteStr>(&v); }

// 数值提取（int/real 互促，null 返回默认）
double varNumber(const PdfVar &v, double fallback = 0.0);
int64_t varInteger(const PdfVar &v, int64_t fallback = 0);

// 便捷构造
inline PdfVar makeName(const char *n) { return PdfVar(PdfName{n}); }
inline PdfVar makeInt(int64_t i) { return PdfVar(i); }
inline PdfVar makeReal(double d) { return PdfVar(d); }
inline PdfVar makeStr(const std::string &s) { return PdfVar(ByteStr{s}); }
inline PdfVar makeRef(uint32_t id, uint16_t gen = 0) { return PdfVar(RawRef{id, gen}); }
inline PdfVar makeBool(bool b) { return PdfVar(b); }
PdfVar makeNull();

inline PdfVar newDict()
{
    return PdfVar(std::make_shared<PdfDict>());
}
inline PdfVar newArray()
{
    return PdfVar(std::make_shared<PdfArray>());
}
// 便捷：initializer_list 构造数组
inline PdfVar arrayFromList(std::initializer_list<PdfVar> items)
{
    auto a = std::make_shared<PdfArray>();
    a->items.assign(items);
    return PdfVar(std::move(a));
}

// 字典取值（不解引用；间接引用由 DocumentCtx::resolve 处理）
const PdfVar *dictGet(const PdfDict *d, const char *key);
PdfVar *dictGetMut(PdfDict *d, const char *key);
double dictNumber(const PdfDict *d, const char *key, double fallback = 0.0);
int64_t dictInteger(const PdfDict *d, const char *key, int64_t fallback = 0);
const std::string *dictNameText(const PdfDict *d, const char *key); // 值为 Name 时返回其文本
const std::string *dictStrBytes(const PdfDict *d, const char *key); // 值为 Str 时返回字节

class LexReader;

// 从读取器解析一个完整对象（数组/字典/流/标量/间接引用均可）
PdfVar parseTopLevelObject(LexReader &r);

} // namespace dpeng

#endif // DPENG_PDFVAR_H
