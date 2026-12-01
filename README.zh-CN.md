# ucodec

[English](README.md) · 简体中文

Linux 硬件优先、软件自动回退的 **H.264/HEVC/VP8/VP9/AV1 编解码公共库**。
纯 C++17 库体 + C11 公共 API，CMake 构建，deb 出包。

版本发布历史见 [debian/changelog](debian/changelog)。仓库状态：`main` 跟踪 `origin/main`。

## 许可证

本项目按 **GNU Lesser General Public License, version 3 or later**
（**LGPL-3.0-or-later**）发布：

- [LICENSE](LICENSE)
- [LICENSES/LGPL-3.0-or-later.txt](LICENSES/LGPL-3.0-or-later.txt)
- [LICENSES/GPL-3.0-or-later.txt](LICENSES/GPL-3.0-or-later.txt)（LGPL-3.0 引用）

全部源文件带 SPDX 头；`src/parse/` 按公开码流规范实现，规范条款映射、
重写过程限制与项目负责人验收记录见
[docs/PROVENANCE.md](docs/PROVENANCE.md)。

**产物许可现实（工程梳理，非法律意见）：** 核心 `libucodec` 共享库是
LGPL-3.0-or-later，**不直链 x264/x265**。GPL-2+ 的 x264/x265 编码器放在
独立的 `ucodec-26x` 插件包里，只有安装后核心才会 `dlopen` 它。
加载该插件会使组合进程成为 **GPL-3.0-or-later**；不安装时，
H.264/HEVC 软件编码诚实返回 `UNSUPPORTED`。详见
[开源合规摘要](#开源合规摘要工程梳理非法律意见)。

## 架构

![architecture](docs/architecture.svg)

## 能力面

| 应用 | 复用 | 不进库 |
|---|---|---|
| 远程桌面 · 被控端 | 编码（RAM / DMA-BUF 输入，低延迟） | ACK 背压、QoS、网络 |
| 远程桌面 · 控制端 | 解码 + EGL 渲染 | 同上 |
| 屏幕录制应用 | 编码（连续码流，B 帧） | 封装、UI、分辨率协商 |
| 播放器 / 媒体应用 | 解码 + EGL 渲染子集 | 解复用、时钟、seek、音视频同步 |

回退链显式且全程留痕：`ucodec_probe` 每进程一次核验能力
（逐 DRM 节点 `vaInitialize` + 试编/试解），会话按该 codec 的有序链
（VA-API → NVENC → SW，按 codec 提供）逐跳创建，每跳写入
`get_path_reason()`——绝不静默降级。`ucodec_probe_nodes()` 暴露每个
节点自己的 codec 试用矩阵；`ucodec_enc_config.render_node` /
`ucodec_dec_config.render_node` 可把会话钉到某个 VAAPI 节点（空 = 按
codec 自动选最佳；显式节点不可用会如实记录并拒绝，不静默换 GPU）。

### 当前 codec 矩阵

| Codec | 编码 | 解码 |
|---|---|---|
| H.264 | VAAPI 8-bit、NVENC 8-bit、x264 8-bit（GPL 插件） | VAAPI 8-bit 渐进、NVDEC 8/10-bit、OpenH264 8-bit |
| HEVC | VAAPI Main/Main10 8/10-bit、NVENC 8/10-bit、x265 8/10-bit（GPL 插件） | VAAPI Main/Main10 8/10-bit、NVDEC 8/10-bit、libde265 8/10-bit |
| VP9 | libvpx Profile0/2 8/10-bit（NVENC 无 VP9 编码） | VAAPI P0 8-bit / P2 10-bit、NVDEC 8/10-bit、libvpx 8/10-bit |
| VP8 | libvpx 8-bit | libvpx 8-bit |
| AV1 | NVENC 8/10-bit、SVT-AV1 8/10-bit | NVDEC 8/10-bit、dav1d 8/10-bit |

当前不支持：H.264 10-bit、12-bit、4:2:2/4:4:4、场编码、
VP9 P1/P3、AV1 P1/P2、VAAPI VP9/AV1 编码、VAAPI AV1 解码。
VP8 为纯软件路径：未声明 VA-API/NVDEC 直调引擎，能力位保持 0；VP8
本身只有 8-bit 4:2:0，且没有 in-band 色彩描述（色彩在容器里）。10-bit 编码由
x265/SVT-AV1（软件）、libvpx（VP9 Profile 2）、VAAPI（HEVC Main 10）与
NVENC（HEVC Main 10 / AV1，按驱动能力位）提供；驱动无 10-bit 编码器时
诚实 `UNSUPPORTED` 并继续沿链。未完成项（硬件 / 上游 / 发行版）见
[docs/TECH-DEBT.md](docs/TECH-DEBT.md) 与下文
[未完成项](#未完成项技术债)；API 级限制见
[docs/API.md](docs/API.md#已知限制当前)。

## 技术栈与迁移性

- 语言：C++17（库内部）/ C11（公共头）
- 构建：CMake，组件化安装，标准 Debian 打包（见下）
- **不依赖 FFmpeg / libavcodec / libavformat / libavutil。**
  每个链位都是直调引擎：
  - VA-API VLD 解码 H.264 / HEVC / VP9，直调 VA 编码 H.264 / HEVC
    （`src/hw/va/`）；
  - NVENC / NVDEC 经驱动 SDK，运行时 dlopen（可选构建，
    `src/hw/nv/`）；
  - 上游软件引擎：SVT-AV1 编码、OpenH264 / libde265 解码、libvpx VP8/VP9
    编解、dav1d AV1 解码（`src/sw/`）；x264 / x265 编码在独立的 GPL
    插件里（`src/plugin/`），安装 `ucodec-26x` 后运行时加载。
  核心库直接链接上述非 GPL 编解码库；仅 libva / libdrm / EGL / GLESv2
  不进公共头。
- 能力位只声明有直调引擎的形状：VA-API VP9 / AV1 编码与 VA-API AV1
  解码不提供（无直调引擎），链自动落到 NVENC / 软件，probe 如实报 0。
  缺口与解锁硬件条件登记在 [docs/TECH-DEBT.md](docs/TECH-DEBT.md)。
- libva / libdrm / EGL / GLESv2：运行时动态链接，公共头零泄漏
- NVENC/NVDEC：可选构建（`-DUCODEC_ENABLE_NVENC=ON`），驱动
  运行时 dlopen——deb 无硬依赖，无驱动机器诚实拒绝回退

## 开源合规摘要（工程梳理，非法律意见）

| 面 | 状态 |
|---|---|
| 本库一方代码 | LGPL-3.0-or-later |
| 依赖许可证 | libva / libdrm：MIT。libvpx / dav1d / OpenH264 / SVT-AV1：BSD 系。libde265：LGPL-3+。**x264 / x265 为 GPL-2+，只由独立的 `ucodec-26x` 插件链接；核心 `libucodec` 对它们没有链接期依赖。** |
| LGPL 构建 | **已提供。** 核心可在无 x264/x265 时构建安装（`-DUCODEC_BUILD_26X_PLUGIN=OFF`，关闭测试）；`readelf -d libucodec.so` 无 x264/x265 NEEDED 项。GPL 编码器通过 `ucodec-26x` 包按需安装。 |
| 插件 ABI | `src/engine/plugin_api.h`（ABI v1，符号 `ucodec_plugin_entries_v1`）。加载器扫描 `UCODEC_PLUGIN_PATH`、`$XDG_DATA_HOME/ucodec/plugins`（或 `~/.local/share/ucodec/plugins`）、`<libdir>/ucodec/plugins` 与构建树 `plugins/`；缺失或 ABI 不匹配的插件会被跳过，`x264`/`x265` 行以 `UNSUPPORTED` + 原因诚实拒绝。`ucodec_plugin_query()` 上报待下载的包名/模块名，`ucodec_plugin_rescan()` 重新扫描新装插件，`ucodec_plugin_set_missing_cb()` 通知应用；库本身不做任何网络 I/O。加载 GPL 插件会使组合进程成为 GPL-3.0-or-later。 |
| Provenance | `src/parse/` 为按公开规范实现（ITU-T H.264/H.265、VP9 Bitstream & Decoding Process Specification、ISO/IEC 14496-15），当前源码不含 FFmpeg 源码。逐文件规范条款、表来源与验证证据见 [docs/PROVENANCE.md](docs/PROVENANCE.md)；项目负责人已于 2026-11-28 确认接受该 provenance，过程限制见文档。 |
| 专利池 | H.264：中（单一池、约 $0.20/台、年首 10 万台免、核心专利到期中）；HEVC：**高**（三池叠加、无免费内容豁免，商用前需 FTO）；AV1：免版税池（AOMedia）；MP4 容器：低（MPEG-4 Systems 专利基本到期——且本库不含复用器） |
| deb | 每个 binary 包均带 `/usr/share/doc/<pkg>/copyright` |

## 构建与验证

```bash
cmake -B build && cmake --build build -j
cd build && ctest        # GBM/EGL 可用时 38 项；硬件腿诚实 SKIP
```

门禁：默认 / NVENC+Werror / ASan 构建（测试数随构建形状变化）；
soak 长稳（fd/RSS 漂移双门禁）；性能门禁 1080p ≥ 60 FPS；ABI 导出面
（`abi_exports`）；五个解析器目标的 libFuzzer smoke
（`-DUCODEC_BUILD_FUZZERS=ON` + clang，见
[docs/TESTING.md](docs/TESTING.md) §4.6）。CI 在
`.github/workflows/ci.yml`（hosted runner）与 `hardware.yml`（自托管
`ucodec-hw` runner）。NVENC/NVDEC 机器上 GPU/soak **必须串行**；
`-jN` 可能触发已知 NVDEC init latch。详见
[docs/TESTING.md](docs/TESTING.md)。

## 打包（deb）

标准 Debian 打包（debhelper / dpkg）：

```bash
dpkg-buildpackage -us -uc -b
# -> libucodec0 / libucodec-dev 两个 deb 生成在源码树旁
```

包：`libucodec0`（运行时：`libucodec.so`、零拷贝 `libucodec-egl.so`
辅助、`ucodec-probe` CLI）· `libucodec-dev`（头文件 + CMake
`find_package(ucodec)` config 与导入目标 + `pkg-config` 文件）·
`ucodec-26x`（可选 GPL x264/x265 插件，装到
`/usr/lib/<triplet>/ucodec/plugins/`；`$XDG_DATA_HOME/ucodec/plugins`
下的用户本地副本也会被发现）。`libucodec0` 只 `Suggests`
该插件，默认安装保持 LGPL。EGL 辅助仍是独立 `.so`（核心库不链
EGL/GLESv2），随同一运行时包发布。纯 C 消费者可用
`cc app.c $(pkg-config --cflags --libs ucodec)` 构建；两个共享库只导出
公共 C 符号（隐藏默认可见性 + 链接器版本脚本）。

binary 包名跟 SONAME 主版本走：当前 major = **0**，运行时包即
`libucodec0`。未来主版本升级是刻意发布决策，需同步 Debian 包名
重命名；本树不预先声明 1.x 包名。

出包后的内容门禁（无需 root）与安装后冒烟：

```bash
tests/packaging/check_debs.sh ..   # dpkg-deb/readelf/nm 内容门禁
autopkgtest ../libucodec0_*.deb ../libucodec-dev_*.deb \
    ../ucodec-26x_*.deb . -- null  # core-smoke + plugin-smoke
```

`core-smoke` 只装运行时（不装插件）：VP9 编解码回环，并断言 H.264/HEVC
软编诚实返回 `UNSUPPORTED`；`plugin-smoke` 装 `ucodec-26x`，验证经安装
布局 `<libdir>/ucodec/plugins` 发现插件，并回环 H.264/HEVC。包/许可
边界、依赖规则与完整门禁见 [docs/PACKAGING.md](docs/PACKAGING.md)。

## 未完成项（技术债）

以下缺口登记在 [docs/TECH-DEBT.md](docs/TECH-DEBT.md)。没有占位实现：
probe 如实报 0，会话链要么落到下一个真实引擎，要么以 `UNSUPPORTED`
诚实拒绝。

| ID | 缺口 | 阻塞条件 | 当前行为 |
|---|---|---|---|
| TD-01 | VA-API VP9 编码 | 硬件：Intel Gen11+（Ice Lake/Tiger Lake 及更新）或 AMD VCN，出现 `VAProfileVP9Profile0` + `VAEntrypointEncSlice` | `vp9` 编码落到 libvpx（NVENC 在 SDK 12.1 无 VP9 编码器） |
| TD-02 | VA-API AV1 编码 | 硬件：Intel DG2/Arc 或 AMD RDNA3+（VCN4），出现 `VAProfileAV1Profile0` + `VAEntrypointEncSlice` | `av1` 编码落到 SVT-AV1 |
| TD-03 | VA-API AV1 解码 | 硬件：Intel DG2/Arc 或 AMD RDNA2+（VCN3），出现 `VAProfileAV1Profile0` + `VAEntrypointVLD` | `av1` 解码落到 dav1d |
| TD-05 | 12-bit / 4:2:2 / 4:4:4 公开格式面 | 具备对应编解码单元的硬件 + 可分发测试内容；先定公共格式面 | 越界形状返回 `UNSUPPORTED`（RTX 5090 的 AV1 4:4:4 编码实测 `UNSUPPORTED`） |
| TD-06 | I010-only VA-API 驱动交付 | fleet 尚未出现只暴露 I010 surface 的 VA-API 驱动 | 直调 VA 解码按 P010 交付；无证据时不加 I010 分支 |
| TD-28 | libde265 无视 `pic_output_flag` | 上游缺陷，libde265 1.1.3 复验仍在（输出 66 帧 vs 49 张 flag=1 图片） | 交叉验证按 pts 逐图对比并钉 49；不把 de265 输出集合当权威 |
| TD-33 | OpenH264 解码线程 | 上游线程输出不确定（2.7.0 复验：2/4 线程逐次运行不同，且与单线程不同） | 在调用线程内解码；`ucodec_decoder_set_threads` 返回 `UNSUPPORTED` |
| TD-35 | libde265 1.0.16 读未初始化堆 | 上游 1.1.3 已修复；当前发行版候选仍是 1.0.16 | 发行版升级前软件 HEVC 输出仍受约束；测试侧使用 `HeapFillScope` |

NVIDIA 硬件**不能**关闭 VA-API 条目：fleet 的 RTX 5090 没有 VA-API。
其 AV1 8/10-bit 编解码与 VP9 解码已验证（TD-04/TD-31/TD-32 已关闭）；
NVENC 在 SDK 12.1 下没有 VP9 编码器。

## 已知限制（当前）

- 10-bit 编码由 x265 / SVT-AV1（软件）、libvpx（VP9 Profile 2）、
  VAAPI（HEVC Main 10）与 NVENC（HEVC Main 10 / AV1，按驱动能力位）提供；
  H.264 10-bit、12-bit、4:2:2/4:4:4、场编码解码不在当前契约。
- NVDEC 的 DMA-BUF 输出走「线性 GBM 缓冲 + EGL 映射进 CUDA」：桌面
  NVIDIA 不能把 CUDA 分配导出成 dma-buf
  （`CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED=0`），解码面由 `cuMemcpy2D`
  在 GPU 内拷贝，不经过主机内存；无 libgbm 的构建诚实返回
  `UNSUPPORTED`。NVDEC 中途分辨率变化仍不支持。
- 解码 PTS 按显示位交付；多帧包规则（VP9 超帧/show_existing、dav1d 多 TU、
  B 帧重排）均有测试钉死，语义见 API.md「PTS 语义」。
- 编码器运行期回退会把失败的硬件会话重建到同一 codec 行的软件引擎
  （每会话一次；未交付的那一帧重新提交，不丢帧；续传首帧为关键帧，
  `dts` 跨切换严格递增；失败会话内部缓冲的帧会丢失、产生流不连续，语义
  见 API.md）。DMA-BUF 输入会话不回退。关键帧请求与动态码率
  （`ucodec_encoder_set_bitrate`，按引擎原地改参或内部会话重启）已提供；
  无 framerate/RC-mode 重配。色彩元数据
  （`ucodec_encoder_set_color_info` / `ucodec_decoder_get_color_info`）
  已提供：SDR 三要素/range 覆盖除 VP8 外的各引擎（VP8 的色彩在容器里，
  任何请求都 `UNSUPPORTED`）；HDR10 静态元数据（mastering display +
  content light level）由 x265、SVT-AV1、VAAPI h264/hevc 承载，
  x264/libvpx VP8/VP9/NVENC（SDK 12.1）对无法承载的描述返回
  `UNSUPPORTED`（见 API.md）。
- 每会话线程预算与码率控制已提供：`ucodec_encoder_set_sw_tuning`
  （x264/x265/libvpx VP8/VP9 的 preset/threads/lookahead/bframes/vbv_ms，
  SVT-AV1 的 preset/threads）与 `ucodec_decoder_set_threads`
  （libde265/dav1d/libvpx），均在首帧/首包前调用。预算是上限，且不改变
  解码画面。低延迟软件会话是 CBR（1 秒 VBV：libvpx/SVT-AV1 原生 CBR，
  x264/x265 用 ABR+VBV 的 CBR 形状），录屏会话保持 VBR/ABR，`vbv_ms`
  可选地给摆幅加上限；SVT-AV1 1.7 没有 VBV 旋钮。软件录屏档位默认内存
  有界（x264/x265 帧线程按帧池预算、SVT-AV1 最多 4 个逻辑处理器与
  默认 `enc_mode 9`：1080p 约 53–62 fps / 1.4–1.5 GB，可 1080p30 实时；
  4K 仍非实时，需硬件编码）。OpenH264 与硬件会话没有解码线程旋钮
  （`UNSUPPORTED`）；dav1d 默认的帧线程会缓冲若干张图，最低延迟请传
  `1`（见 API.md）。
- 核心库是 LGPL-3.0-or-later，不链 x264/x265。H.264/HEVC 软件编码需要
  可选的 GPL `ucodec-26x` 插件；未安装时对应链位返回 `UNSUPPORTED`
  并在原因里指明包名。加载插件会使组合进程成为 GPL-3.0-or-later。
- `src/parse/` 已按公开规范重写（P0-5/TD-36）；规范条款、过程限制与
  验收记录见 [docs/PROVENANCE.md](docs/PROVENANCE.md)。

## 文档

- [DESIGN](docs/DESIGN.md) — 当前架构与不变式
- [DESIGN-ENGINES](docs/DESIGN-ENGINES.md) — 当前直调引擎契约
- [TECH-DEBT](docs/TECH-DEBT.md) — 未完成项与技术债（硬件 / 上游）
- [API](docs/API.md) — 公共 API 语义与已知限制
- [TESTING](docs/TESTING.md) — 当前测试矩阵、边界清单与门禁
- [PROVENANCE](docs/PROVENANCE.md) — parse 层规范条款映射、表来源与
  clean-room 限制
- [PACKAGING](docs/PACKAGING.md) — deb 包划分、许可/依赖边界、内容门禁
  与 autopkgtest 冒烟
