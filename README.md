# deepin-pdfium

deepin 平台的 PDF 开发库，供 deepin-reader 等应用使用。

自 2.0.0 起引擎完全自研（纯 C++17 实现），不再内嵌 PDFium 源码；
编解码、字体与色彩能力全部由系统库提供，仓库内不含任何第三方源码。

仓库里有四份由公开数据生成的数据表（均已提交，构建时不需要任何外部数据，
许可说明见 `debian/copyright`）：

| 数据表 | 内容 | 公开数据来源 | 生成脚本 |
| --- | --- | --- | --- |
| `src/engine/fonts/predef_cmap_data.cpp` | 中/日/韩预置编码表（GBK-EUC-H、UniGB-UCS2-H、90ms-RKSJ-H 等） | Adobe 公开发的 CMap 资源 | `tools/gen_predef_cmaps.py` |
| `src/engine/fonts/stdmetrics_data.cpp` | 标准 14 号字体的宽度、编码、字形名 | pdf.js 随源码公开的数据文件（Apache-2.0），内容是 Adobe 核心字体的公开度量 | `tools/gen_std_metrics.py` |
| `src/engine/text/bidi_data.cpp` | 从右向左文字的表现形式展开、字符方向区间 | Unicode 字符数据库（Unicode-3.0） | `tools/gen_bidi_data.py` |
| `src/engine/filters/fax_tables_data.cpp` | CCITT G3/G4 传真压缩的游程码表 | ITU-T T.4 国际标准；脚本用 libtiff 的编解码器逐个实测并复核 | `tools/gen_fax_tables.py` |

### 功能

- PDF 解析（经典 xref / xref 流 / 对象流 / 修订链 / 损坏回退）；页树、框数组等
  被改坏的文件按宽容方式恢复（走不出的页用空白页占位，页码不错位）
- 页面渲染（路径 / 文本 / 图像 / 渐变 / 透明度组 / 剪裁 / 混合模式 / 软蒙版，支持切片）；
  图像缩小时做面积平均，文字渲染模式 Tr 0–7、从右向左文字、竖排文字、任意角度的文字与
  `/Rotate` 旋转的页面均已支持
- 图案：平铺图案（有色 / 无色，填充与描边；格子光栅成位图后平铺、无接缝，步长不是整像素时
  几格合成一张超采样贴图，周期与真实步长一致）与
  渐变图案（轴向 / 径向 / 网格 ShadingType 2–7，含续片）；模板图像（ImageMask）可用图案着色
- 色彩空间：DeviceGray/RGB/CMYK、CalGray/CalRGB、Lab、ICCBased（lcms2）、Indexed、
  Separation / DeviceN；基于 XYZ 的空间按白点做色适应后编码到 sRGB
- 扫描件图像解码：CCITT G3（MH、MR）/ G4，含 /EncodedByteAlign、BlackIs1 等参数；
  JPEG / JPX / CCITT 图像可作软蒙版
- 文本提取与搜索（含 CJK 与预置 CMap，生成空格与选区矩形语义对齐旧版）；
  非嵌入的标准 14 号字体按规范内置度量排布，替代字体的字形按 PDF 声明的字宽适配；
  竖排文字取字体的竖排字形变体（「ー」「、」等的竖排写法，读字体自带的 GSUB 表）
- 注释（高亮 / 便签）增删改与写回保存
- 加密文档：标准安全处理器 R2–R6（RC4-40/128、AES-128、AES-256），
  口令校验、解密阅读；保存时保持原加密参数重加密
- 对外 API（`include/dpdf*.h`）与 deepin-reader 所需接口保持兼容，
  并导出阅读器直接链接的一组 PDFium C 接口
  （`FPDF_LoadDocument` / `FPDF_LoadPage` / `FPDFPage_CountObjects` / `FPDFPage_GetObject` /
  `FPDFPageObj_GetType` / `FPDFPageObj_GetBounds` / `FPDFPage_GetRotation` / `FPDF_GetPageWidthF` /
  `FPDF_GetPageHeightF`，见 `src/fpdf_compat.cpp`）

### Build dependencies

- cmake
- qt6-base-dev
- pkg-config
- zlib1g-dev
- libjpeg-dev
- libpng-dev
- liblcms2-dev
- libopenjp2-7-dev
- libfreetype6-dev
- libfontconfig-dev（旧版发行版里叫 libfontconfig1-dev）
- libssl-dev
- libchardet-dev

### Build from source code

```
$ cd /path/to/your/source/code
$ cmake -B build -DCMAKE_BUILD_TYPE=Release
$ cmake --build build -j$(nproc)
```

可选：`-DBUILD_ENGINE_SELFTEST=ON` 构建引擎自测二进制 `engine-selftest`
（另需 `libpng-dev`）。它包含解析、渲染链路回归、文本、注释往返、加密、CCITT 解码等共 657 项断言，
逐项隔离运行用 `engine-selftest --only <用例名子串>`；也可用作真实 PDF 的诊断工具，
子命令有 `render`（整页渲染成 PNG）、`boxes`（叠加字符框与搜索框）、`text`、
`res`（绘制列表）、`fonts`、`stream`、`obj` 等，不带参数运行即执行全部断言。

### 打包

```
$ dpkg-buildpackage -b -us -uc
```

产出 `libdeepin-pdfium`（运行库）与 `libdeepin-pdfium-dev`（头文件、
pkg-config、CMake Config）。

## Getting help

- [Official Forum](https://bbs.deepin.org/) for generic discussion and help.
- [Developer Center](https://github.com/linuxdeepin/developer-center) for BUG report and suggestions.
- [Wiki](https://wiki.deepin.org/)

## Getting involved

We encourage you to report issues and contribute changes

- [Contribution guide for developers](https://github.com/linuxdeepin/developer-center/wiki/Contribution-Guidelines-for-Developers-en) (English)

## License

deepin-pdfium is licensed under LGPL-3.0-or-later (see the SPDX headers in the sources).
