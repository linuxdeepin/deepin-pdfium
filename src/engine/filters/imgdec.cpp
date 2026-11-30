// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "imgdec.h"

#include <cstdio>
#include <cstring>
#include <csetjmp>

#include <jpeglib.h>
#include <openjpeg.h>

namespace dpeng {

namespace {

struct JpegErrMgr {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
};

void jpegErrExit(j_common_ptr cinfo)
{
    JpegErrMgr *e = reinterpret_cast<JpegErrMgr *>(cinfo->err);
    longjmp(e->jb, 1);
}

} // namespace

bool decodeDct(const uint8_t *src, size_t len, DecodedImage &out)
{
    if (!src || len == 0)
        return false;

    jpeg_decompress_struct cinfo;
    JpegErrMgr jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrExit;

    if (setjmp(jerr.jb)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, const_cast<unsigned char *>(src), static_cast<unsigned long>(len));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK)
        return false;

    // 通道策略：3→RGB；4→CMYK（Adobe YCCK 由 libjpeg 处理）；其余→GRAY
    if (cinfo.num_components == 3)
        cinfo.out_color_space = JCS_RGB;
    else if (cinfo.num_components == 4)
        cinfo.out_color_space = JCS_CMYK;
    else
        cinfo.out_color_space = JCS_GRAYSCALE;

    if (!jpeg_start_decompress(&cinfo))
        return false;

    out.width = static_cast<int>(cinfo.output_width);
    out.height = static_cast<int>(cinfo.output_height);
    out.comps = cinfo.output_components;
    if (out.width <= 0 || out.height <= 0 || out.comps <= 0)
        return false;

    out.data.resize(static_cast<size_t>(out.width) * out.height * out.comps);
    size_t rowBytes = static_cast<size_t>(out.width) * out.comps;
    std::vector<uint8_t> rowBuf(rowBytes);
    JSAMPROW row = rowBuf.data();
    while (cinfo.output_scanline < cinfo.output_height) {
        if (jpeg_read_scanlines(&cinfo, &row, 1) != 1)
            break;
        std::memcpy(out.data.data() + static_cast<size_t>(cinfo.output_scanline - 1) * rowBytes,
                    rowBuf.data(), rowBytes);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

namespace {

void jpxWarn(const char *msg, void * /*client*/)
{
    (void)msg;
}

void jpxError(const char *msg, void * /*client*/)
{
    (void)msg;
}

void jpxInfo(const char *msg, void * /*client*/)
{
    (void)msg;
}

// 内存输入流回调（openjpeg 2.5 无内置便捷内存流）
struct MemInput {
    const uint8_t *data;
    OPJ_SIZE_T len;
    OPJ_SIZE_T pos;
};

OPJ_SIZE_T memRead(void *buf, OPJ_SIZE_T count, void *ud)
{
    MemInput *m = static_cast<MemInput *>(ud);
    if (m->pos >= m->len)
        return static_cast<OPJ_SIZE_T>(-1);
    OPJ_SIZE_T avail = m->len - m->pos;
    if (count > avail)
        count = avail;
    std::memcpy(buf, m->data + m->pos, count);
    m->pos += count;
    return count;
}

OPJ_OFF_T memSkip(OPJ_OFF_T delta, void *ud)
{
    MemInput *m = static_cast<MemInput *>(ud);
    OPJ_OFF_T target = static_cast<OPJ_OFF_T>(m->pos) + delta;
    if (target < 0)
        return -1;
    if (static_cast<OPJ_SIZE_T>(target) > m->len) {
        m->pos = m->len;
        return static_cast<OPJ_OFF_T>(m->len) - (target - delta);
    }
    m->pos = static_cast<OPJ_SIZE_T>(target);
    return delta;
}

OPJ_BOOL memSeek(OPJ_OFF_T offset, void *ud)
{
    MemInput *m = static_cast<MemInput *>(ud);
    if (offset < 0 || static_cast<OPJ_SIZE_T>(offset) > m->len)
        return OPJ_FALSE;
    m->pos = static_cast<OPJ_SIZE_T>(offset);
    return OPJ_TRUE;
}

} // namespace

bool decodeJpx(const uint8_t *src, size_t len, DecodedImage &out)
{
    if (!src || len == 0)
        return false;

    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    opj_codec_t *codec = opj_create_decompress(OPJ_CODEC_JP2);
    if (!codec)
        return false;
    opj_set_warning_handler(codec, jpxWarn, nullptr);
    opj_set_error_handler(codec, jpxError, nullptr);
    opj_set_info_handler(codec, jpxInfo, nullptr);

    MemInput mem{src, static_cast<OPJ_SIZE_T>(len), 0};
    opj_stream_t *stream = opj_stream_create(static_cast<OPJ_SIZE_T>(len), true);
    if (!stream) {
        opj_destroy_codec(codec);
        return false;
    }
    opj_stream_set_read_function(stream, memRead);
    opj_stream_set_skip_function(stream, memSkip);
    opj_stream_set_seek_function(stream, memSeek);
    opj_stream_set_user_data(stream, &mem, nullptr);
    opj_stream_set_user_data_length(stream, static_cast<OPJ_UINT64>(len));

    opj_image_t *image = nullptr;
    bool ok = false;
    do {
        if (!opj_setup_decoder(codec, &params))
            break;
        if (!opj_read_header(stream, codec, &image))
            break;
        if (!opj_decode(codec, stream, image))
            break;
        if (!opj_end_decompress(codec, stream))
            break;

        int w = static_cast<int>(image->x1 - image->x0);
        int h = static_cast<int>(image->y1 - image->y0);
        int n = static_cast<int>(image->numcomps);
        if (w <= 0 || h <= 0 || n <= 0)
            break;
        // 通道数裁剪：>4（多光谱）取前 4；1/3/4 直通
        if (n > 4)
            n = 4;

        out.width = w;
        out.height = h;
        out.comps = n;
        out.data.resize(static_cast<size_t>(w) * h * n);

        for (int c = 0; c < n; ++c) {
            opj_image_comp_t &comp = image->comps[c];
            int cw = static_cast<int>(comp.w ? comp.w : w);
            int ch = static_cast<int>(comp.h ? comp.h : h);
            for (int y = 0; y < h; ++y) {
                if (y >= ch)
                    break;
                for (int x = 0; x < w; ++x) {
                    if (x >= cw)
                        continue;
                    int v = comp.data[static_cast<size_t>(y) * cw + x];
                    // 分量精度归一到 8 位
                    if (comp.prec > 8)
                        v >>= (comp.prec - 8);
                    out.data[(static_cast<size_t>(y) * w + x) * n + c] =
                        static_cast<uint8_t>(v & 0xff);
                }
            }
        }
        ok = true;
    } while (false);

    if (image)
        opj_image_destroy(image);
    opj_stream_destroy(stream);
    opj_destroy_codec(codec);
    return ok;
}

} // namespace dpeng
