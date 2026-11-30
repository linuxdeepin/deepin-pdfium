// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_RASTERDEV_H
#define DPENG_RASTERDEV_H

#include "base/geom.h"
#include "content/drawlist.h"
#include "raster/pixbuf.h"

namespace dpeng {

// DrawList → PixelBuffer 光栅化器。
// pageMatrix：PDF 用户空间 → 目标像素坐标（含 CropBox 平移、/Rotate、
// 缩放与切片平移；由 pagerender 构建）。
class RasterDevice {
public:
    void render(const DrawList &list, PixelBuffer &buf, const Map2D &pageMatrix);

private:
    // 像素级合成：源（sr,sg,sb,sa）按混合模式 blend 合成到非预乘 BGRA 目标像素上。
    // 混合色 Cr = (1 − αb)·Cs + αb·B(Cb, Cs)：背景越透明越接近源色
    void blendPixel(uint8_t *dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa,
                    BlendMode blend);
    void drawFill(const FillCmd &c, const Map2D &full, PixelBuffer &buf, BlendMode blend,
                  float extraAlpha);
    void drawStroke(const StrokeCmd &c, const Map2D &full, PixelBuffer &buf);
    void drawImage(const ImageCmd &c, const Map2D &full, PixelBuffer &buf);
    void drawText(const TextCmd &c, const Map2D &pageMatrix, PixelBuffer &buf);
    void drawShade(const ShadeCmd &c, const Map2D &full, PixelBuffer &buf);
    void drawMeshShade(const ShadeCmd &c, const Map2D &full, PixelBuffer &buf);
    // 平铺图案：一格画成位图，按步长铺满被着色区域。格子位图里带着相邻格伸进来的部分，
    // 各格的像素范围首尾相接，格子之间不留缝
    void drawTiles(const TileCmd &c, const Map2D &pageMatrix, PixelBuffer &buf);
    // 顺序执行绘制命令。clipMasks / softMasks 是当前的剪裁层与软蒙版栈（平铺图案逐格
    // 直接画时沿用外层的剪裁）
    void run(const DrawList &list, PixelBuffer &buf, const Map2D &pageMatrix,
             std::vector<std::vector<uint8_t>> &clipMasks,
             std::vector<std::vector<uint8_t>> &softMasks);
    // 透明度组：离屏渲染后以常量不透明度与混合模式整体合成。
    // 隔离组画在透明画布上；非隔离组里的混合要看到底下的内容，画布先铺一份背景，
    // 画完后只把动过的像素合成回去（mTouch 记下动过的像素）
    void compositeGroup(const GroupCmd &group, PixelBuffer &buf, const Map2D &pageMatrix);
    // 像素遮蔽系数（0..1）：各剪裁层掩码的交集 × 栈顶软蒙版；合成时乘到源 alpha 上
    float pixelCoverage(int px, int py) const;
    // 当前是否有遮蔽（剪裁掩码或软蒙版）。没有时 pixelCoverage 恒为 1，
    // 逐像素循环据此跳过掩码查询。
    bool masked() const
    {
        return (mGate.clipMasks && !mGate.clipMasks->empty()) || mGate.softMask != nullptr;
    }

    // 遮蔽门（render 期间设置）。每层剪裁一张独立掩码，逐层取交；
    // softMask 指向软蒙版栈顶（空指针 = 无软蒙版）。
    struct Gate {
        const std::vector<std::vector<uint8_t>> *clipMasks = nullptr;
        const std::vector<uint8_t> *softMask = nullptr;
        int width = 0;
    } mGate;

    // 写过的像素的记录（合成非隔离组时启用）：每像素一字节的位图、画布行首与其每行像素数，
    // 以及写过的范围。按像素调用，只有启用时才付出代价
    uint8_t *mTouch = nullptr;
    const uint8_t *mTouchBase = nullptr;
    size_t mTouchRow = 0;
    int mTouchX0 = 0, mTouchY0 = 0, mTouchX1 = -1, mTouchY1 = -1;
};

} // namespace dpeng

#endif // DPENG_RASTERDEV_H
