// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gsubvert.h"

#include <algorithm>

namespace dpeng {

namespace {

constexpr uint32_t kTagVert = 0x76657274; // "vert"
constexpr uint32_t kTagVrt2 = 0x76727432; // "vrt2"

// 大端顺序读取，越界即置错，之后一律读出 0
struct Reader {
    const uint8_t *p;
    size_t n;
    size_t pos = 0;
    bool ok = true;

    uint32_t u16()
    {
        if (!ok || pos + 2 > n) {
            ok = false;
            return 0;
        }
        const uint32_t v = (static_cast<uint32_t>(p[pos]) << 8) | p[pos + 1];
        pos += 2;
        return v;
    }
    uint32_t u32()
    {
        const uint32_t hi = u16(), lo = u16();
        return (hi << 16) | lo;
    }
};

// 覆盖表（Coverage）里列出的字形号，按升序追加到 out
bool readCoverage(const uint8_t *data, size_t n, size_t at, std::vector<uint32_t> *out)
{
    Reader r{data, n, at};
    const uint32_t format = r.u16();
    if (format == 1) {
        const uint32_t count = r.u16();
        if (!r.ok || r.pos + static_cast<size_t>(count) * 2 > n)
            return false;
        out->reserve(out->size() + count);
        for (uint32_t i = 0; i < count; ++i)
            out->push_back(r.u16());
        return r.ok;
    }
    if (format == 2) {
        const uint32_t count = r.u16();
        if (!r.ok || r.pos + static_cast<size_t>(count) * 6 > n)
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t first = r.u16(), last = r.u16();
            r.u16(); // 起始覆盖下标，这里用不到
            if (!r.ok || last < first)
                return false;
            out->reserve(out->size() + (last - first) + 1);
            for (uint32_t g = first; g <= last; ++g)
                out->push_back(g);
        }
        return r.ok;
    }
    return false;
}

// 单替换子表（类型 1）：格式 1 是加一个差值，格式 2 是逐个给出替换后的字形号
bool readSingle(const uint8_t *data, size_t n, size_t at, VertSingle *out)
{
    Reader r{data, n, at};
    const uint32_t format = r.u16();
    const uint32_t coverageOffset = r.u16();
    std::vector<uint32_t> inputs;
    if (!readCoverage(data, n, at + coverageOffset, &inputs))
        return false;
    if (format == 1) {
        const uint32_t delta = r.u16();
        if (!r.ok)
            return false;
        out->outputs.reserve(inputs.size());
        for (uint32_t g : inputs)
            out->outputs.push_back((g + delta) & 0xFFFFu);
    } else if (format == 2) {
        const uint32_t count = r.u16();
        if (!r.ok || count != inputs.size())
            return false;
        out->outputs.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
            out->outputs.push_back(r.u16());
        if (!r.ok)
            return false;
    } else {
        return false;
    }
    out->inputs = std::move(inputs);
    return true;
}

// 一个查找表（Lookup）里能当单替换用的子表。类型 7 是扩展子表，真正的子表在它后面
bool readLookup(const uint8_t *data, size_t n, size_t at, std::vector<VertSingle> *out)
{
    Reader r{data, n, at};
    const uint32_t type = r.u16(), flags = r.u16(), subCount = r.u16();
    if (!r.ok || subCount > 64)
        return false;
    std::vector<uint32_t> subOffsets;
    for (uint32_t i = 0; i < subCount; ++i)
        subOffsets.push_back(r.u16());
    if (!r.ok)
        return false;
    if (flags & 0x10u)
        r.u16(); // 标记过滤集，与这里无关
    bool any = false;
    for (uint32_t offset : subOffsets) {
        if (offset == 0 || at + offset >= n)
            continue;
        const size_t sub = at + offset;
        VertSingle single;
        if (type == 1) {
            if (readSingle(data, n, sub, &single)) {
                out->push_back(std::move(single));
                any = true;
            }
        } else if (type == 7) {
            Reader e{data, n, sub};
            if (e.u16() == 1) { // 扩展子表自己的格式号
                const uint32_t innerType = e.u16();
                const uint32_t innerOffset = e.u32();
                if (e.ok && innerType == 1 && innerOffset < n - sub
                    && readSingle(data, n, sub + innerOffset, &single)) {
                    out->push_back(std::move(single));
                    any = true;
                }
            }
        }
    }
    return any;
}

} // namespace

bool VertSubstitutions::load(const uint8_t *data, size_t size)
{
    mTables.clear();
    if (!data || size < 10)
        return false;
    Reader r{data, size};
    const uint32_t major = r.u16(), minor = r.u16();
    r.u16(); // 脚本表的偏移：vert / vrt2 在各脚本里引用的是同一批查找表，不必逐个脚本走
    const uint32_t featureList = r.u16(), lookupList = r.u16();
    if (!r.ok || major != 1 || minor > 1 || featureList + 2 > size || lookupList + 2 > size)
        return false;

    // 特性表：先收 vrt2 引用的查找表，再收 vert 的（vrt2 是给竖排专用的替换，优先）
    std::vector<std::pair<uint32_t, uint32_t>> features; // 特性标签、特性表偏移
    {
        Reader f{data, size, featureList};
        const uint32_t count = f.u16();
        if (!f.ok || count > 4096)
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t tag = f.u32();
            const uint32_t offset = f.u16();
            if (!f.ok)
                return false;
            if (tag == kTagVrt2 || tag == kTagVert)
                features.emplace_back(tag, offset);
        }
    }
    if (features.empty())
        return false;

    std::vector<uint32_t> lookups;
    for (uint32_t wanted : {kTagVrt2, kTagVert}) {
        for (const auto &feature : features) {
            if (feature.first != wanted)
                continue;
            Reader fr{data, size, featureList + feature.second};
            fr.u16(); // 特性参数，与替换无关
            const uint32_t count = fr.u16();
            if (!fr.ok)
                continue;
            for (uint32_t i = 0; i < count && fr.ok; ++i) {
                const uint32_t index = fr.u16();
                if (fr.ok && std::find(lookups.begin(), lookups.end(), index) == lookups.end())
                    lookups.push_back(index);
            }
        }
    }

    Reader l{data, size, lookupList};
    const uint32_t count = l.u16();
    if (!l.ok || count > 4096)
        return false;
    std::vector<uint32_t> offsets;
    for (uint32_t i = 0; i < count; ++i)
        offsets.push_back(l.u16());
    if (!l.ok)
        return false;
    for (uint32_t index : lookups) {
        if (offsets[index] == 0 || lookupList + offsets[index] >= size)
            continue;
        readLookup(data, size, lookupList + offsets[index], &mTables);
    }
    return !mTables.empty();
}

uint32_t VertSubstitutions::substitute(uint32_t gid) const
{
    for (const VertSingle &single : mTables) {
        const auto it = std::lower_bound(single.inputs.begin(), single.inputs.end(), gid);
        if (it != single.inputs.end() && *it == gid)
            return single.outputs[static_cast<size_t>(it - single.inputs.begin())];
    }
    return gid;
}

} // namespace dpeng
