// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_CMAPTAB_H
#define DPENG_CMAPTAB_H

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "format/pdfvar.h"

namespace dpeng {

class DocumentCtx;
struct StreamPayload;
struct PdfDict;

// CID 字符集（Adobe 的字符集名，即 CIDSystemInfo 的 Ordering）
enum class CidCollection : uint8_t { None = 0, GB1, CNS1, Japan1, Japan2, Korea1 };

// 字符集名（"GB1"、"Adobe-Japan1" 等）→ CID 字符集；不认识返回 None
CidCollection cidCollectionFromOrdering(const std::string &ordering);

// 某字符集里 CID 对应的 Unicode；没有对应的返回 0
uint32_t cidToUnicode(CidCollection collection, uint32_t cid);

// 编码 CMap：从字节串里取码，并把码映射到 CID。
// 三种来源共用：Identity（码即 CID）、预置（按名字，查内置数据）、嵌入（解析 CMap 流）。
// 经 usecmap 引用另一个 CMap 时，自有映射优先，查不到再问被引用者。
class CidMap {
public:
    // 取码方式
    enum class Scheme : uint8_t {
        Plain = 0, // 按码空间：各字节数的码位区间
        Ucs2,      // 固定两字节，码位即 Unicode
        Utf16,     // UTF-16BE，代理对折算成一个 Unicode 标量
        Utf8,      // UTF-8 序列
        Utf32,     // 固定四字节，码位即 Unicode
    };

    CidMap() = default;

    // Identity-H / Identity-V
    static CidMap identity(bool vertical);
    // 按名字取预置 CMap（GBK-EUC-H、UniGB-UCS2-H ……）；没有这个名字返回 false
    static bool predefined(const std::string &name, CidMap *out);
    // 解析嵌入的 CMap 流（PostScript 文本）。一个码位都没映射到、也没有可引用的
    // 预置 CMap 时返回 false
    static bool parse(const std::string &text, CidMap *out);

    bool valid() const { return mValid; }
    Scheme scheme() const { return mScheme; }
    bool vertical() const { return mVertical; }
    // 所属字符集：自己没给出时取被引用者的
    CidCollection collection() const;
    void setCollection(CidCollection c) { mCollection = c; }
    void setVertical(bool v) { mVertical = v; }

    // 从字节串取下一个码：返回取走的字节数（0 = 没有可取的），*code 得到码。
    // 末尾不足一个码的字节按缺的补 0 取完；非法序列（码空间之外的、残缺的 UTF-8）
    // 只取头一个字节
    int nextCode(const uint8_t *p, size_t n, uint32_t *code) const;

    // 码 → CID；没有定义返回 0
    uint32_t cidOf(uint32_t code) const;

private:
    // 把预置表里下标为 tableIndex 的一项包成 CidMap（连同它引用的 CMap）；
    // depth 防止坏数据里的循环引用
    static CidMap wrapPredef(size_t tableIndex, int depth);

    bool mValid = false;
    bool mVertical = false;
    CidCollection mCollection = CidCollection::None;
    Scheme mScheme = Scheme::Plain;
    std::vector<uint32_t> mSpaces; // 每项三个数：字节数、lo、hi；按字节数升序
    std::vector<uint32_t> mRanges; // 每项三个数：lo、hi、起始 CID；升序、互不重叠
    // 预置 CMap 的条目留在静态数据里：记下它在预置表里的下标与条目数
    int32_t mStaticIndex = -1;
    uint32_t mStaticCount = 0;
    std::shared_ptr<CidMap> mParent; // usecmap 引用的 CMap

    // 码空间；自己没有时取被引用者的
    const std::vector<uint32_t> *spaces() const;
    uint32_t lookup(uint32_t code) const;
};

// ToUnicode CMap：码位 → UTF-32 串
class Utf32Map {
public:
    // 未命中返回空
    const std::u32string *lookup(uint32_t code) const;

    void put(uint32_t code, std::u32string text);
    // bfrange：[lo..hi] 依次映射到 base 起始的递增 UTF-32
    void putRising(uint32_t lo, uint32_t hi, char32_t base);

    static bool parse(const std::string &text, Utf32Map &out);

    bool empty() const { return mMap.empty(); }

private:
    std::unordered_map<uint32_t, std::u32string> mMap;
};

// 工具：解码 /ToUnicode 流为 Utf32Map
bool loadToUnicodeMap(DocumentCtx *ctx, const PdfVar &toUnicodeVar, Utf32Map &out);

} // namespace dpeng

#endif // DPENG_CMAPTAB_H
