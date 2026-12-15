// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "flatedec.h"

#include <cstring>

#include <zlib.h>

namespace dpeng {

namespace {

bool runInflate(const uint8_t *src, size_t len, std::vector<uint8_t> &out, int windowBits)
{
    z_stream zs;
    std::memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, windowBits) != Z_OK)
        return false;

    zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(src));
    zs.avail_in = static_cast<uInt>(len);

    std::vector<uint8_t> chunk(64 * 1024);
    bool ok = false;
    int ret = Z_OK;
    while (true) {
        zs.next_out = reinterpret_cast<Bytef *>(chunk.data());
        zs.avail_out = static_cast<uInt>(chunk.size());
        ret = inflate(&zs, Z_NO_FLUSH);
        if (zs.avail_out < chunk.size())
            out.insert(out.end(), chunk.data(), chunk.data() + (chunk.size() - zs.avail_out));
        if (ret == Z_STREAM_END) {
            ok = true;
            break;
        }
        if (ret != Z_OK) {
            // 数据不完整但已产出内容时按部分结果接受（容错：截断的流）
            ok = !out.empty();
            break;
        }
        if (zs.avail_in == 0 && zs.avail_out == chunk.size()) {
            // 无输入也无产出，终止
            ok = !out.empty();
            break;
        }
    }
    inflateEnd(&zs);
    return ok;
}

} // namespace

bool inflateZlib(const uint8_t *src, size_t len, std::vector<uint8_t> &out, bool tryRawFallback)
{
    if (!src || len == 0)
        return false;
    out.clear();
    if (runInflate(src, len, out, 15)) // zlib 头
        return true;
    out.clear();
    if (runInflate(src, len, out, -15)) // 裸 deflate（容错）
        return true;
    out.clear();
    if (tryRawFallback && runInflate(src, len, out, 47)) // 自动探测 gzip/zlib
        return true;
    out.clear();
    return false;
}

} // namespace dpeng
