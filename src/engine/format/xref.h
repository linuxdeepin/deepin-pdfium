// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_XREF_H
#define DPENG_XREF_H

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "format/pdfvar.h"

namespace dpeng {

class ByteSource;
class LexReader;

// 单个间接对象的定位信息
struct XrefSlot {
    enum class Loc : uint8_t { Free, AtOffset, InStream, Missing };

    Loc loc = Loc::Missing;
    uint16_t gen = 0;
    size_t offset = 0;   // AtOffset：对象头 "N G obj" 的文件偏移
    uint32_t holder = 0; // InStream：所在 ObjStm 的对象编号
    uint32_t slotIdx = 0; // InStream：在 ObjStm 内的序号
    uint32_t rev = 0;    // 登记时所在的修订序号（越小越新；全文件扫描重建的条目为 0）
};

// 交叉引用表：经典 xref 表 / xref 流 / 修订链 / 损坏回退线性扫描
class XrefTable {
public:
    XrefTable();

    // 主构建流程（startxref 链）。至少需要一个可用修订才返回 true。
    bool build(const ByteSource &src);

    // 损坏回退：全文件扫描 "N G obj" 并寻找 trailer（build 失败时调用）
    bool repair(const ByteSource &src);

    const XrefSlot *slot(uint32_t num) const;

    // 最新修订的 trailer 字典（含 Root/Encrypt/ID/Info；跨修订由 PDF 语义
    // 决定：仅最新修订的 trailer 生效，但 Root 缺失时回退旧修订）
    const PdfDict *trailer() const { return m_trailer.get(); }
    PdfDict *trailerMut() { return m_trailer.get(); }
    void setTrailer(std::shared_ptr<PdfDict> t) { m_trailer = std::move(t); }

    bool repaired() const { return m_repaired; }
    uint32_t maxObject() const { return m_maxObj; }
    void bumpMax(uint32_t num) { if (num > m_maxObj) m_maxObj = num; }

    // 登记一个槽位（repair / writer 重建时使用）：无条件覆盖
    void put(uint32_t num, const XrefSlot &s);

    // 表已建成、但有的对象按表里的偏移读不出（或表里缺了条目）时的补救：
    //  adoptCompressed：按扫描重建的表（repair 的结果）补回扫描找不到的条目——压缩在
    //                  对象流里的对象；trailer 也以另一张表为准
    //  fillMissing：扫描全文件，只给还没有条目的对象补上位置，已有的条目不动
    void adoptCompressed(const XrefTable &built);
    void fillMissing(const ByteSource &src);

private:
    // 登记修订链上的槽位。修订链从新到旧处理：已有条目属于更新的修订时不动它
    // （增量保存后的文档，各对象取最新修订里的版本；最新修订标为 free 的对象保持 free）；
    // 同一修订之内后登记的优先——经典表之后的 /XRefStm 交叉流覆盖表里的条目。
    void putRevision(uint32_t num, const XrefSlot &s);

public:

private:
    bool loadRevision(const ByteSource &src, size_t xrefOff, int depth);
    bool parseClassicTable(const ByteSource &src, size_t off, int depth);
    bool parseStreamXref(const ByteSource &src, size_t off, int depth);
    void mergeTrailer(std::shared_ptr<PdfDict> candidate);

    std::unordered_map<uint32_t, XrefSlot> m_slots;
    std::shared_ptr<PdfDict> m_trailer;
    std::unordered_set<size_t> m_seenOffsets; // /Prev 防环
    uint32_t m_revStamp = 0;                   // 当前正在处理的修订序号
    uint32_t m_maxObj = 0;
    bool m_repaired = false;
    bool m_filled = false; // fillMissing 是否补进过条目
};

} // namespace dpeng

#endif // DPENG_XREF_H
