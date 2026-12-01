# ucodec 设计（当前状态）

> 状态：**当前有效（2026-11-30）**。
> 本文只描述现有实现与已定不变式，不记录历史批次、旧分支或旧版本行为。
> 需要追溯历史设计时查 git 历史。
> 代码与公共头 `include/ucodec/ucodec.h` 是最终权威；文档与实现冲突时以代码
> 为准并修文档。

## 1. 定位

Linux 上的硬件优先、软件自动回退的 H.264/HEVC/VP8/VP9/AV1 编解码公共库。
纯 C++17 库体 + C11 公共 API；CMake 构建；debhelper 标准 Debian 出包。

目标平台：deepin/UOS（X11 与 Wayland 采集/会话环境），当前验证 fleet
为 Linux x86-64。

## 2. 能力边界

| 调用方 | 复用 | 不进库 |
|---|---|---|
| 远程协助被控端 | 编码（RAM / DMA-BUF 输入，低延迟） | ACK 背压、QoS、网络 |
| 远程协助控制端 | 解码 + EGL 渲染 | 同上 |
| 录屏 | 编码（连续、允许 B 帧） | 封装、UI、分辨率协商 |
| 播放器 | 解码 + EGL 渲染子集 | 解复用、时钟、seek、A/V 同步 |

编解码范围（当前实现）：

| 能力 | 硬件 | 软件 |
|---|---|---|
| H.264 编码 | VAAPI 8-bit 4:2:0、NVENC 8-bit | x264 8-bit |
| H.264 解码 | VAAPI 8-bit 4:2:0 渐进、NVDEC 8/10-bit 4:2:0 | OpenH264 8-bit |
| HEVC 编码 | VAAPI Main/Main10 8/10-bit、NVENC 8/10-bit | x265 8/10-bit |
| HEVC 解码 | VAAPI Main/Main10 8/10-bit 4:2:0、NVDEC 8/10-bit | libde265 8/10-bit |
| VP9 编码 | —（NVENC 无 VP9 编码） | libvpx Profile0/2 8/10-bit |
| VP9 解码 | VAAPI Profile0 8-bit / Profile2 10-bit 4:2:0、NVDEC 8/10-bit | libvpx 8/10-bit |
| VP8 编码 | —（未声明直调硬件引擎） | libvpx 8-bit 4:2:0 |
| VP8 解码 | —（未声明直调硬件引擎） | libvpx 8-bit 4:2:0 |
| AV1 编码 | NVENC 8/10-bit | SVT-AV1 8/10-bit |
| AV1 解码 | NVDEC 8/10-bit | dav1d 8/10-bit |

不在当前能力面：H.264 10-bit、12-bit、4:2:2/4:4:4、场编码、
VP9 Profile1/3、AV1 Profile1/2、VAAPI VP9/AV1 编码、VAAPI AV1 解码。
VP8 仅 8-bit 4:2:0，且没有 in-band 色彩描述（色彩由容器承载）。
其中硬件门槛项登记在 [TECH-DEBT.md](TECH-DEBT.md)；非硬件缺口见
[API.md](API.md) 的“已知限制”。

## 3. 架构

```
include/ucodec/ucodec.h        公共 C API（POD，无第三方编解码头依赖）
include/ucodec/ucodec_egl.h    EGL 辅助 API（独立 libucodec-egl.so）

src/encode/encoder.cpp         编码会话状态机、创建期回退链
src/decode/decoder.cpp         解码会话状态机、创建期回退 + 运行期错误回退
src/engine/                    引擎契约 + 注册表（id/kind/path/create/gate）
src/common/                    probe、codec_table、handle_registry、format、log
src/hw/va/                     直调 VAAPI 编解码（h264/hevc 编码；
                               h264/hevc/vp9 解码）
src/hw/nv/                     直调 NVENC/NVDEC（驱动 SDK dlopen）
src/sw/                        直调上游软件引擎
src/parse/                     NAL/参数集/DPB/MP4->Annex-B 等码流服务；
                               公共层色彩描述解析（color_info.cpp）
src/dmabuf/                    EGLImage 导入辅助（独立 .so）
```

公共头不包含 libva/libdrm/EGL/GLESv2/NV 头；这些依赖只出现在实现和
`.so` 的 `NEEDED` 中。核心库不链 EGL/GLESv2；`libucodec-egl.so` 才链。

## 4. 关键不变式

1. **能力诚实**：probe 位只在该直调引擎真机试用成功后置 1；无直调引擎的
   形状如实报 0，链落到下一跳。不伪造能力、不静默软解。
2. **回退显式**：创建期按 codec 行的有序引擎链尝试；每次跳过/失败都写入
   `get_path_reason()`。`allow_sw_fallback=0` 只禁止 `kind==Software`
   的引擎，不禁止 hw→hw 跳。运行期硬件失败同样可重建到软件腿（编码器
   P1-3、解码器错误机），切换原因与“丢失/不连续”语义都写入
   `get_path_reason()`。
3. **RAM 统一底座**：软件/硬件 RAM 输出都填同一 `ucodec_frame`
   （format/linesize/plane 指针）。VAAPI/NVDEC 的 RAM 模式显式下载；不做
   隐藏转换。
4. **DMA-BUF 显式**：`output=DMABUF` 只走能导出的硬件路径（VAAPI 解码；
   NVDEC 解码经 GBM 线性 dma-buf + EGL-CUDA interop，P1-9）；不做隐式
   下载，不伪造 SW 跳。NVDEC 的导出是 GPU 侧 `cuMemcpy2D` 拷贝，RAM
   回调不会触发；构建期无 EGL/gbm 时诚实失败，不降级。编码输入 DMA-BUF
   当前仅 VAAPI + NV12 + 单 object。
5. **错误语义**：无设备 `NO_DEVICE`；能力真实缺失 `UNSUPPORTED`；硬件
   路径失败且禁止回退 `HW_FAILED`；软件运行期失败 `SW_FAILED`；导入/导出
   失败 `DMABUF`；非法参数/句柄 `INVALID_ARG`。错误不跨 C 边界抛异常。
6. **句柄安全**：live-handle registry 使 destroy 后调用返回
   `INVALID_ARG` 而不是解引用已释放内存；destroy 幂等。指针地址被新会话
   复用时与新会话不可区分（与任何 opaque C handle 相同）。
7. **生命周期**：回调里的帧/包/描述符只在回调期间有效；DMA-BUF fd 由库
   持有到回调返回，调用方不得 close。`extradata` 在 create 时拷贝。
8. **线程**：`ucodec_probe` 每进程一次（`call_once` 缓存）；同一
   encoder/decoder handle 不得并发调用；不同 handle 之间库不做全局串行化，
   调用方负责共享资源同步。软件引擎的 worker 线程数是每会话可配置的
   上限（`ucodec_encoder_set_sw_tuning` / `ucodec_decoder_set_threads`，
   首帧/首包前；录屏档位的默认按帧池预算有界），线程数不改变解码结果；
   引擎细节与实测见 `DESIGN-ENGINES.md` 5.5。
9. **版本**：公共头版本宏与 CMake `project(VERSION)` 在 configure 期强校验；
   版本号变更由发布决策拍板，修复提交不自动 bump。
10. **色彩元数据引擎无关**：编码描述在首帧前绑定到会话（引擎参数集/头
    一旦写出不可回改），解码查询由公共层直接解析基本流（不依赖当前引擎），
    因此 P1-3/P1-4 的路径变化不改变 `get_color_info` 的答案。引擎承载
    不了的描述返回 `UNSUPPORTED`，不部分写入（见 DESIGN-ENGINES §5.4）。

## 5. 会话状态机

### 5.1 编码器

`ucodec_encoder_create`：

1. 校验 codec/尺寸/fps/bitrate；
2. 从 `codec_table` 取该 codec 的 `enc_engines` 链；
3. 逐引擎过 probe gate，`prefer_hw=0` 跳过硬件；
4. 工厂创建失败记录 reason 继续；软件槽最多尝试一次；
5. 链尽：禁止 SW 时按 probe 是否见过硬件返回 `HW_FAILED`/`NO_DEVICE`，
   否则返回 `SW_FAILED`。

运行期：`encode_ram` 交给当前 impl，外包一层包计数/时间戳包装器。硬件
会话返回 `HW_FAILED`/`SW_FAILED` 且 `allow_sw_fallback=1` 时，按同一
codec 行的软件引擎槽**重建一次**（P1-3）：

- 本帧未交付 → 把同一帧提交给新会话（新会话首帧即关键帧）；
- 本帧已交付 → 不重提，下一帧被强制为关键帧；
- 失败会话缓冲的帧随会话丢失（流不连续，reason 记录）；
- 续传段整体加常量 `dts` 偏移，保证解码序严格递增（`low_latency=1`
  偏移为 0，`dts==pts` 不变）；
- `encode_dmabuf` 不参与回退（软件会话无法导入描述符），失败原样返回。

`flush` 排干编码器内部延迟帧，不触发回退。语义细节见 API.md
「运行期回退（P1-3）」。

### 5.2 解码器

`ucodec_decoder_create` 与编码器同构，另外：

- `output=DMABUF` + `prefer_hw=0` 在配置校验期拒绝；
- DMABUF 模式无 SW 跳；硬件链尽返回 `HW_FAILED`/`NO_DEVICE`；
- length-prefixed 会话在公共层经 `parse::Mp4ToAnnexb` 转换，impl 只看到
  elementary form；
- 运行期错误机：连续错误达 `max_consecutive_errors` 或最近 32 次中
  ≥24 次失败，且允许 SW、RAM 输出、当前是硬件路径时，重建到该 codec 的
  软件引擎槽；reason 留痕。
- 无输出看门狗：硬件 + RAM 会话连续 64 个非 flush 包零帧（“OK 但什么
  都不交付”的驱动锁死形状）按同一条重建路径处理（reason
  `no-output-watchdog=64 -> sw fallback`）；禁止 SW 时返回 `HW_FAILED`
  并在 reason 追加 `no-output-watchdog=64 (silent hw)`。帧计数由库内部的
  回调包装器完成，用户回调原样转发。

## 6. probe

`ucodec_probe` 每进程一次：

1. 枚举 `/dev/dri/renderD*`（或 `UCODEC_RENDER_NODE`）；
2. 逐节点 `vaInitialize`，对**每个**成功节点跑完整 codec 试用矩阵
   （P1-10；节点能力独立保存，`ucodec_probe_nodes()` 可查）；
3. 进程级结果取首个成功节点（历史 first-wins 行为，供无 codec 上下文
   的调用者）；
4. CUDA 试探独立运行（NVENC/NVDEC 构建）；
5. 结果写入 `ucodec_probe_result.codec_caps[]`，位只在试用成功后置 1。

`has_vaapi/has_nvenc/has_nvdec` 是路径级汇总；`render_node`/`va_driver`
是进程级默认节点。会话创建时 `ucodec_*_config.render_node` 为空则按
codec 试用位选第一个可用节点（没有则退回首个 VAAPI 节点）；显式路径
只在该节点尝试，拒绝原因记录节点名。无设备/权限不足/驱动损坏都只是
位 0，不崩溃。

## 7. 构建与打包

- CMake 3.16+，C++17；默认 `RelWithDebInfo`。
- 依赖：libva、libdrm、EGL、GLESv2；libvpx、dav1d、OpenH264、libde265、
  SVT-AV1（硬依赖）。x264/x265 只由独立的 GPL 插件目标
  `ucodec_26x` 使用，核心库不链接它们；找不到 x264/x265 开发文件时
  核心仍可配置构建（`-DUCODEC_BUILD_26X_PLUGIN=OFF`）。
- 可选：`-DUCODEC_ENABLE_NVENC=ON` 编入 NVENC/NVDEC（驱动库仍 dlopen）。
- 门禁开关：`UCODEC_WERROR`、`UCODEC_ENABLE_ASAN`、
  `UCODEC_BUILD_TESTS/EXAMPLES`。
- 包：`libucodec0`（libucodec.so + libucodec-egl.so + ucodec-probe）、
  `libucodec-dev`（头 + CMake config + 未版本化链接）、
  `ucodec-26x`（可选 GPL x264/x265 插件，装到
  `<libdir>/ucodec/plugins/`；`$XDG_DATA_HOME/ucodec/plugins` 用户副本
  也参与发现）。后续插件沿用 `ucodec-<family>` /
  `libucodec-<family>.so` 命名；加载器按目录扫描，不绑定固定模块名。
  应用通过 `ucodec_plugin_query()` / `ucodec_plugin_rescan()` /
  `ucodec_plugin_set_missing_cb()` 自行下载和刷新，库不做网络 I/O。
  包名由 SONAME major 推导；当前 major = 0。
- 核心库 `NEEDED`：libva/libva-drm + 直链编解码库 + C++ 运行库；不得出现
  EGL/GLESv2、任何 `libav*` 或 libx264/libx265。EGL 只在
  `libucodec-egl.so`；x264/x265 只在 `libucodec-26x.so`。

## 8. 已知限制（当前）

- 10-bit 编码由 x265 / SVT-AV1 / libvpx（VP9 P2）/ VAAPI（HEVC
  Main10）/ NVENC（HEVC Main10；AV1 10-bit 需驱动能力位）提供；H.264
  10-bit、12-bit/4:2:2/4:4:4、场编码、VP9 P1/P3、AV1 P1/P2 不在能力面。
- VAAPI VP9/AV1 编码、VAAPI AV1 解码无直调引擎（TECH-DEBT TD-01/02/03）。
- NVDEC 无 DMA-BUF 导出；NVDEC 中途分辨率变化不支持。
- 解码 PTS 按显示位规则交付（超帧/show_existing/多 TU/B 帧重排），
  语义与证据见 API.md「PTS 语义」。
- 编码器运行期回退只重建到软件腿（不试链上下一个硬件引擎），失败会话
  缓冲的帧丢失并产生流不连续；动态码率由 `ucodec_encoder_set_bitrate`
  提供（见 API.md「动态码率（P1-2）」），无 framerate/RC-mode 重配。
- 色彩元数据（P1-6）由 `ucodec_encoder_set_color_info` /
  `ucodec_decoder_get_color_info` 提供（见 API.md）。HDR10 静态元数据
  编码只有 x265 / SVT-AV1 / VAAPI h264/hevc 支持；x264、libvpx、NVENC
  （SDK 12.1）返回 `UNSUPPORTED`。VP9 in-band 只有 `color_space` 枚举。
- 核心库是 LGPL-3.0-or-later，不链 x264/x265；H.264/HEVC 软件编码需
  可选 GPL 插件 `ucodec-26x`，未安装时对应链位返回 `UNSUPPORTED`
  并在原因中指明包名。加载插件使组合进程成为 GPL-3.0-or-later。
- `parse/` 的 H.264/HEVC/VP9 解析与 MP4→AnnexB 已按公开规范重写
  （P0-5/TD-36）；规范条款映射、表来源与验证证据见
  `docs/PROVENANCE.md`。项目负责人已于 2026-11-28 确认接受该
  provenance，过程限制保留在文档中。

## 9. 文档权威性

| 文档 | 作用 |
|---|---|
| `README.md` / `README.zh-CN.md` | 当前对外能力、构建、打包 |
| `docs/API.md` | 当前公共 API 语义与已知限制 |
| `docs/DESIGN.md`（本文） | 当前架构与不变式 |
| `docs/DESIGN-ENGINES.md` | 当前引擎契约、链、能力矩阵 |
| `docs/TECH-DEBT.md` | 当前技术债与未完成项（硬件 / 上游） |
| `docs/TESTING.md` | 当前测试矩阵、边界清单、门禁 |
| `docs/PROVENANCE.md` | parse 层规范条款映射、表来源与 clean-room 限制 |
| `debian/changelog` | 版本发布历史 |

历史分支已全部删除，仓库只有 `main`；任何旧文档中的 branch/HEAD/版本号
均为历史记录，不代表当前状态。
