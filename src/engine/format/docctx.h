// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_DOCCTX_H
#define DPENG_DOCCTX_H

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/bytesrc.h"
#include "base/estatus.h"
#include "format/pdfvar.h"
#include "format/xref.h"
#include "security/sechandler.h"

namespace dpeng {

// 页快照：页字典 + 页树继承属性（MediaBox/CropBox/Resources/Rotate）
struct PageSnapshot {
    std::shared_ptr<PdfDict> dict;
    PdfVar mediaBox;   // 数组或 null
    PdfVar cropBox;
    PdfVar resources;  // 字典或引用
    int rotate = 0;    // 度（0/90/180/270）
    // 占位页：页树里这一项坏了或缺页，页面对象读不出。它只占着页号（页数、后面的页码与
    // 文件声明的一致），对上层是无效页——没有内容、注释、链接可取
    bool unresolved = false;
};

// 文档上下文：文件字节 + 交叉引用 + 对象解析缓存 + 页面树。
// 对象树按需解析、共享持有；注释写回（markup/writer）直接修改缓存中的对象。
class DocumentCtx {
public:
    struct Metrics {
        int majorVer = 1;
        int minorVer = 7;
        bool linearized = false;
    };

    // 不带口令打开：加密文档（包括空口令就能打开的）需要口令时返回空、st 为 NeedPassword
    static std::unique_ptr<DocumentCtx> loadFile(const std::string &path, OpenStatus &st,
                                                 std::string *note = nullptr);
    // 带口令打开：口令不对返回空、st 为 NeedPassword；加密方案不支持为 SecurityError
    static std::unique_ptr<DocumentCtx> loadFile(const std::string &path, const std::string &password,
                                                 OpenStatus &st, std::string *note = nullptr);

    const ByteSource &bytes() const { return m_bytes; }
    XrefTable &xref() { return m_xref; }
    const XrefTable &xref() const { return m_xref; }
    const Metrics &metrics() const { return m_metrics; }

    // 对象解析（带缓存）；缺失/失败返回 null 值
    PdfVar object(uint32_t num);
    // 按交叉引用表读不出对象时的补救，各只做一次：
    //  表里缺条目 → 扫描一次只补缺的；偏移对不上 → 全文件扫描重建后重读
    bool recoverObject(uint32_t num);
    // 引用穿透；非引用原样返回
    PdfVar resolve(const PdfVar &v);
    template <typename Fn>
    PdfVar resolveDeep(PdfVar v, Fn &&visit, int maxHop = 16)
    {
        for (int i = 0; i < maxHop; ++i) {
            if (const RawRef *r = varAsRef(v)) {
                if (!visit(*r))
                    break;
                v = object(r->id);
            } else {
                break;
            }
        }
        return v;
    }

    // 文档结构
    const PdfDict *catalog();
    const PdfDict *infoDict();
    int pageCount();
    const PdfDict *pageDictAt(int index);
    const PageSnapshot *pageSnapshotAt(int index);
    // 页对象（ref 形式）在页树中的序号；inline 页字典按指针匹配；找不到返回 -1
    int indexOfPage(const PdfVar &refOrDict);

    // trailer /ID 数组第 0 项的十六进制小写字符串；无 /ID 返回空
    std::string permanentFileId();

    // 命名目标：目录 /Dests 字典（PDF 1.1 风格）与 /Names 下的 /Dests 名称树。
    // 返回目标数组（已穿透引用）；找不到返回 null
    PdfVar namedDestination(const std::string &name);

    // 文档带 /Encrypt 且口令已校验通过
    bool encrypted() const { return m_encrypted; }
    // 标准安全处理器（未加密的文档为空）
    SecurityHandler *security() { return m_security.get(); }
    const SecurityHandler *security() const { return m_security.get(); }
    // 流在解密之后、过滤器之前的原始数据，len 带回长度。
    // 未加密时直接指向文件里的那段字节；加密时解密一次后缓存在流对象里
    const uint8_t *streamBytes(const StreamPayload &sp, size_t *len);
    // 对象在交叉引用表里的代号（写回时 xref 表与加密密钥都要用）
    uint16_t objectGeneration(uint32_t num) const;

    // 修改标记（writer 据此决定重序列化哪些对象）
    void markDirty(uint32_t num);
    const std::vector<uint32_t> &dirtyList() const { return m_dirty; }
    bool isDirty(uint32_t num) const { return m_dirtySet.count(num) > 0; }

    // 新对象注入（注释写回）：分配编号 + 缓存 + 标脏
    uint32_t addNewObject(PdfVar v);
    // 可变页字典（注释写回需要修改 /Annots）
    PdfDict *pageDictMut(int index);

    // ---- 派生对象缓存 ----
    // 字体、色彩空间这类解析代价高的对象，按"源对象身份"只构建一次
    // （内容流里每个 Tf、每个 cs 都会重复请求同一对象）。
    // source 为解析后的直接对象（字典 / 数组）；slot 区分种类。
    enum DerivedSlot { DerivedFont = 0, DerivedColorSpace = 1, DerivedSlotCount = 2 };

    // 命中返回缓存对象的指针（对象本身可能为空 = 已知构建失败），未命中返回 nullptr
    const std::shared_ptr<void> *derivedFind(DerivedSlot slot, const PdfVar &source) const;
    void derivedStore(DerivedSlot slot, const PdfVar &source, std::shared_ptr<void> obj);

private:
    bool afterLoad(const std::string &password, OpenStatus &st, std::string *note);
    bool expandPages(const std::shared_ptr<PdfDict> &node, const PageSnapshot &inherited,
                     std::unordered_set<const PdfDict *> &visited, int depth);
    bool expandObjStm(uint32_t holderNum);

    // 缓存条目持有源对象，保证其在缓存期内不被释放（地址键不会被复用）
    struct DerivedEntry {
        PdfVar source;
        std::shared_ptr<void> obj;
    };

    ByteSource m_bytes;
    XrefTable m_xref;
    std::unordered_map<uint32_t, std::shared_ptr<PdfVar>> m_objCache;
    std::unordered_set<uint32_t> m_expandedStreams;
    std::vector<PageSnapshot> m_pages;                   // 展开的页快照
    std::unordered_map<uint32_t, int> m_refToPageIndex;  // 页对象号 → 页序号
    std::unordered_map<uint64_t, DerivedEntry> m_derived[DerivedSlotCount];
    std::shared_ptr<PdfDict> m_catalog;
    std::shared_ptr<PdfDict> m_info;
    std::vector<uint32_t> m_dirty;
    std::unordered_set<uint32_t> m_dirtySet;
    Metrics m_metrics;
    bool m_encrypted = false;
    std::unique_ptr<SecurityHandler> m_security;   // 口令校验通过后的加解密接口
    uint32_t m_encryptObject = 0;                  // /Encrypt 字典所在的对象号（它自己不加密）
    bool m_pagesExpanded = false;
    bool m_fillTried = false;               // 为缺条目的对象做过一次扫描没有
    bool m_recoverTried = false;            // 读不出对象时全文件扫描重建只做一次
    std::vector<uint32_t> m_failedObjects;  // 按表读不出、缓存成空值的对象：重建后清掉重读
};

} // namespace dpeng

#endif // DPENG_DOCCTX_H
