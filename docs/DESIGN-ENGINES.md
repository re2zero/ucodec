# 直调引擎契约（当前状态）

> 状态：**当前有效（2026-11-30）**。
> 全部链位均为直调引擎；不存在 libavcodec/libavformat/libavutil 适配器。
> 需要追溯历史批次（E0-E6、旧对照引擎、旧版本行为）时查 git 历史。
> 代码（`src/engine/`、`src/hw/`、`src/sw/`、`src/plugin/`、
> `src/common/codec_table.cpp`）是最终权威；文档与实现冲突时以代码为准
> 并修文档。
>
> **P0-5 provenance 注记（2026-11-28）：** `src/parse/` 的 H.264/HEVC/VP9
> 解析与 MP4→AnnexB 已按公开规范重写；本文 §5 中出现的 FFmpeg 对照、
> “形状/语义移植”等表述是当时 ABI/行为取证的历史记录，不再代表当前代码
> 来源。当前规范条款映射与验证证据见
> [PROVENANCE.md](PROVENANCE.md)。

## 1. 分层

```
ucodec.h                    公共 C API（冻结的 ABI 面）
encoder.cpp / decoder.cpp   会话状态机、创建期回退、解码运行期回退
src/engine/                 EngineDesc 注册表 + gate + 工厂 + 插件加载器
src/hw/va/                  VAAPI 直调编解码
src/hw/nv/                  NVENC/NVDEC 直调（驱动 SDK dlopen）
src/sw/                     libvpx/dav1d/OpenH264/libde265/SVT-AV1 直调
src/plugin/                 GPL x264/x265 伴生插件（单独 .so）
src/parse/                  NAL/参数集/DPB/MP4->Annex-B 等共享码流服务
```

引擎契约只有两个接口：`IEncoderImpl` / `IDecoderImpl`。每个实现通过
`engine_id()` 报告自己填充的链槽 id；注册表在创建期与 `codec_table`
行的链 id 交叉核对，防止表/注册表漂移。

## 2. 引擎注册表

| id | kind | path | 编码 | 解码 |
|---|---|---|---|---|
| `va` | PlatformHw | VAAPI | H.264 8-bit、HEVC Main / Main 10 8/10-bit | H.264 8-bit、HEVC Main/Main10、VP9 P0/P2 |
| `nvenc` | VendorHw | NVENC | H.264 8-bit、HEVC 8/10-bit、AV1 8/10-bit | — |
| `cuvid` | VendorHw | NVDEC | — | H.264/HEVC/VP9 8/10-bit；AV1 8/10-bit；dmabuf 导出（P1-9） |
| `x264` | Software | SW | H.264 8-bit（GPL 插件） | — |
| `x265` | Software | SW | HEVC 8/10-bit（GPL 插件） | — |
| `vpx-vp9` | Software | SW | VP9 Profile0/2 8/10-bit | VP9 8/10-bit |
| `vpx-vp8` | Software | SW | VP8 8-bit | VP8 8-bit |
| `dav1d` | Software | SW | — | AV1 8/10-bit |
| `svt-av1` | Software | SW | AV1 8/10-bit | — |
| `openh264` | Software | SW | — | H.264 8-bit |
| `de265` | Software | SW | — | HEVC 8/10-bit |

NVENC/NVDEC 只在 `-DUCODEC_ENABLE_NVENC=ON` 构建中编译；未启用时注册表
形状不变，gate 跳过/工厂返回空，链自然落到软件。驱动库始终 dlopen，
不产生 CUDA SDK 硬依赖。

`x264`/`x265` 是唯一不在核心 `.so` 里的软件引擎：它们由独立 GPL 模块
`libucodec-26x.so` 导出（`ucodec_plugin_entries_v1`，ABI v1，见
`src/engine/plugin_api.h`）。核心加载器按序扫描 `UCODEC_PLUGIN_PATH`、
`$XDG_DATA_HOME/ucodec/plugins`（或 `~/.local/share/...`）、
`<libdir>/ucodec/plugins` 与构建树 `plugins/`，`dlopen` 成功且 ABI 匹配才
注册真实工厂；否则注册表保留占位行，创建返回 `UNSUPPORTED`，原因写明
`ucodec-26x` 未安装。核心 `libucodec.so` 的 `NEEDED` 不含
libx264/libx265。

应用侧下载由 `ucodec_plugin_query()`（包名/模块名/加载路径）、
`ucodec_plugin_rescan()`（安装后刷新）和 `ucodec_plugin_set_missing_cb()`
（缺失通知）承载；库不做网络 I/O、不校验发行版签名。插件永不卸载，
重扫只追加新 id，因此已返回的描述符/字符串在进程内保持有效。

插件命名约定（后续插件沿用）：Debian 包 `ucodec-<family>`、模块
`libucodec-<family>.so`、安装到同一 `<libdir>/ucodec/plugins/`、构建开关
`UCODEC_BUILD_<FAMILY>_PLUGIN`。加载器按目录扫描所有 `.so`，不绑定固定
文件名，因此新增插件只需导出自己的 `ucodec_plugin_entries_v1` 条目。

## 3. 链（有序 = 创建尝试顺序）

```
h264: enc {"va","nvenc","x264"}        dec {"va","cuvid","openh264"}
hevc: enc {"va","nvenc","x265"}        dec {"va","cuvid","de265"}
vp9:  enc {"nvenc","vpx-vp9"}          dec {"va","cuvid","vpx-vp9"}
vp8:  enc {"vpx-vp8"}                  dec {"vpx-vp8"}
av1:  enc {"nvenc","svt-av1"}          dec {"cuvid","dav1d"}
```

链是 `codec_table` 行数据，状态机不硬编码跳序。软件槽居尾；
`allow_sw_fallback=0` 禁止 `kind==Software` 的槽，不禁止 hw→hw。

## 4. 门控与创建

每个引擎可提供 `enc_gate`/`dec_gate`，输入 probe 结果与该 codec 的能力位：

- `Skip`：静默跳过（例如未构建 NVENC）；
- `NotSupported`：记录 reason 后继续（例如 probe 位 0）；
- `Try`：尝试创建。

创建失败：硬件跳记录 `enc_fail_prefix`/`dec_fail_prefix` + 具体 reason，
继续下一跳；软件槽最多尝试一次。链尽按 `allow_sw_fallback` 与 probe 是否
见过硬件返回 `HW_FAILED`/`NO_DEVICE`/`SW_FAILED`。

**运行期续链（P1-4，TD-21 关闭）**：引擎可能到首个参数集/首帧才发现
“这个流形状不是我的”（VA 无 Main10/Main12/4:4:4 profile、cuvid 拒绝
4:2:2/12-bit、软件引擎的各自契约），创建期看不到。解码状态机在解码调用
返回 `UNSUPPORTED` 时继续该 codec 行的有序链，条件是：

- **尚无帧交付**（`frames_total==0`）：此前返回 OK 但零输出的包按引擎
  实际看到的字节（LP 会话为转换后的 Annex-B）缓存为前缀，替换会话先
  重放前缀、再重试触发包；被拒形状没有解码任何画面，不构成重复消费。
  有帧之后再拒（流中途换形状）保持 `UNSUPPORTED` 终态（reason 记
  `chain-continue denied: frames already delivered`），重启会丢调用方
  已见的画面。
- 候选资格与创建期同一套策略：`allow_sw_fallback=0` 只封软件槽，
  hw→hw 仍可；DMABUF 输出无软件跳；`prefer_hw=0` 跳过硬件。
- 前缀上限 1 MiB / 64 包，超限则拒绝续链（不静默截断）。
- 逐跳 reason：`run-unsupported(<engine>): <detail>`、
  `chain-continue(<from>-><to>)`、`chain-stopped(...)`、
  `chain-exhausted(<engine>)`。链尽时保留原会话与 `UNSUPPORTED`
  终态，后续包仍由该引擎诚实回答。
- 引擎的**交付面**同样属于形状契约（TD-31，2026-11-26 关闭）：软件
  交付只覆盖公开格式，越界画面在出帧点（vpx/dav1d）或首个 SPS
  （OpenH264）即报 `UNSUPPORTED` 并粘性化；续链因此不会落到
  “OK + 0 帧”的健康会话，而是同一 `chain-exhausted` 终态。

## 5. 各引擎形状契约（当前）

### 5.1 VAAPI

编码：

- H.264 High profile、8-bit 4:2:0、one slice/picture、CABAC；输入
  YUV420P/NV12（库内交织为 NV12），要求偶数尺寸；低延迟/录屏 bf=0。
- HEVC Main / Main 10 profile、8/10-bit 4:2:0、one slice/picture；iHD
  对齐 CTU 32、transform 3/3、SAO/符号隐藏关闭、surface 16 对齐 +
  conformance window。10-bit（P1-5d）：`VAProfileHEVCMain10`、P010
  surface 与 VAImage（`VA_RT_FORMAT_YUV420_10`）、打包 VPS/SPS 的
  `profile_idc=2` 与 `bit_depth_minus8=2`；输入 P010（直通）或
  YUV420P10（引擎内 `<<6` + 交织）。驱动无 Main10 编码入口 → 创建期
  `UNSUPPORTED`，链继续。
- 关键帧请求（P1-1）：下一帧改写为 IDR。H.264：`idr_pic_flag=1`、
  `frame_num=0`、切片头带 `idr_pic_id`（IDR 后自增）、POC/参考链重置；
  HEVC：`IDR_W_RADL`(nal 19)、POC=0、显式 RPS 清空、VPS/SPS/PPS 随
  IDR 重发。请求按次排队，`vaEndPicture` 接受后消费一个。
- 动态码率（P1-2）：misc 速率控制/HRD 缓冲逐帧重建，下一帧即按新目标
  编码；不重启会话、不产生额外 IDR。H.264 打包 SPS 的 level 随下一个
  IDR 更新（结构化 sequence buffer 每帧携带新 level）。
- 不提供 4:2:2/4:4:4、VP9/AV1 编码；H.264 仍只 8-bit（10-bit 不在
  公开契约）。
- 运行期回退（P1-3）：本引擎运行期错误返回 `HW_FAILED`，公共层重建到
  软件腿。VA 恒 `dts==pts`，续传段若落到 x264/x265 录屏（首包
  `pts-2`，实测）会触发公共层常量偏移（Intel 实测
  `dts bias +2 across the path switch`）。

解码：

- H.264：8-bit 4:2:0 渐进；场编码/PAFF/MBAFF → `UNSUPPORTED`。
- HEVC：Main/Main10 8/10-bit 4:2:0；SPS/PPS 扩展实载荷、12-bit、
  4:2:2/4:4:4、显式隔行 → `UNSUPPORTED`。
- VP9：Profile0 8-bit / Profile2 10-bit 4:2:0；P1/P3/12-bit →
  `UNSUPPORTED`。
- RAM 交付 NV12（8-bit）/P010（10-bit）；DMABUF 交付
  `DRM_FORMAT_NV12`/`DRM_FORMAT_P010`，按驱动 layer 形态展平。
- VP9 PTS（TD-14/P0-3b，显示位规则）：第 k 个显示子帧 = 包 `pts + k`；
  `show_existing_frame` 用**显示包**的时间戳，被引用槽只提供画面。依据
  libvpx conformance `vp90-2-10-show-existing-frame`：槽内 PTS 规则实测
  `0 1 1 3 3 3 6 6 7 9 10 9 10`（重复 + 尾部回退），显示位规则 0..12。
- SPS/几何变化：H.264/HEVC/VP9 重建池（VP9 几何变化可能先报包错再重建）。
  H.264 同尺寸 SPS **内容**变化的会话语义（TD-29，2026-11-26 定案）：驱动
  上下文缓存创建时的 SPS（POC/frame_num 标度、DPB 深度、profile），只换
  `active_sps_` 会让后续 P/B 帧按旧上下文解码（iHD 实测：VA 段后接 x264
  录屏段，第 11 帧起像素偏差、最差 21）。规则：
  - **IDR 锚定**的内容变化：先把旧序列队列 drain + 投递（跨段未 flush 的
    重排尾巴不丢），再拆面重建会话；新 IDR 在干净上下文起步。
  - 非 IDR 锚定：保留会话与参考（立即重建会丢掉开 GOP 仍要用的参考图），
    延迟到下一个 IDR 重建；期间按旧上下文解码并日志留痕。契约：参数集
    内容变化在下一个 IDR 边界生效。
  - 输出域在关键图/MMCO5 处重锚（`next_outputed_poc_` 归零，DPB 层），
    跨参数集与周期 IDR 的 POC 重启不再被判“乱序”丢弃。HEVC 走序列号域
    （`clear_refs()` + `bump_seq_decode()`），无此问题。
  - **IDR 跨序列状态重置**（TD-30，2026-11-26）：每个 IDR 在 `start_frame`
    入口按 FFmpeg `idr()` 语义清空参考表并重置 frame_num/POC 连续性
    （`prev_frame_num=0`、`prev_frame_num_offset=0`、`prev_poc_msb=1<<16`、
    `prev_poc_lsb=-1`、`last_pocs[]=INT_MIN`）。缺此重置时，上一序列末帧
    `frame_num`（如 3）与 IDR 的 0 之间会走 gap 逻辑伪造 filler（别名旧
    surface），filler 进入 `short_ref_` 后污染新 GOP 的参考列表：周期
    IDR+B 帧流实测 pts 6/7/8/9 与 12/13 画面相同、仅 11/20 与 ffmpeg
    一致。重置后 IDR 的 POC = 65536（与 FFmpeg `h264_parse.c` 的
    `ff_h264_init_poc` 逐行为准），输出域仍按关键图重锚。

### 5.2 NVENC / NVDEC

编码：

- H.264 8-bit、HEVC/AV1 8/10-bit 4:2:0；输入 NV12（库内交织
  YUV420P）或 10-bit 的 P010（半平面 16-bit、10 bit 在高位；
  YUV420P10 在引擎内 `<<6` + 交织）。
- 同步模式（`enableEncodeAsync=0`）；提交序交付，dts 由提交 pts FIFO
  推算；低延迟 CBR、录屏 VBR；H.264 录屏 bf=3，HEVC/AV1 bf=0（表行数据）。
- 关键帧请求（P1-1）：`NV_ENC_PIC_FLAG_FORCEIDR` 作用于下一次提交；
  dts 仍按提交序 FIFO 推算（LL delay=0 保持 `dts==pts`；录屏 bf=3 下
  强制 IDR 不改变时间戳算术，P600 已实测 dts 严格递增）。
- 动态码率（P1-2）：`nvEncReconfigureEncoder`（`reInitEncoder=0`、
  `resetEncoder=0`、`forceIDR=0`）原地更新 `rcParams.averageBitRate` 与
  VBV（CBR 一帧、VBR 2 秒目标）；无重启、无额外 IDR、dts FIFO 不变
  （P600 实测 LL 与 bf=3 录屏均通过）。
- 10-bit（P1-5e）：HEVC 用 `NV_ENC_HEVC_PROFILE_MAIN10_GUID` +
  `pixelBitDepthMinus8=2`；AV1 Main profile + `inputPixelBitDepthMinus8=2`
  + `pixelBitDepthMinus8=2`。驱动
  `NV_ENC_CAPS_SUPPORT_10BIT_ENCODE` 为 0 → 创建期 `UNSUPPORTED`
  （P600 实测 hevc=1、h264=0；Pascal 无 AV1 编码器；RTX 5090 实测
  AV1 Main 8/10-bit 创建/码流/软解全通过）。输入缓冲为
  `NV_ENC_BUFFER_FORMAT_YUV420_10BIT`（nvEncodeAPI.h：MSB 10 bit，
  即 P010 布局）。
- 无 VP9 编码、无 DMA-BUF 输入；H.264 10-bit 不在公开契约。
- 运行期回退（P1-3）：运行期错误返回 `HW_FAILED`，公共层重建到软件腿。
  低延迟无缓冲，重提失败帧即不丢帧；录屏 bf=3 最多丢一个重排窗口
  （P600 实测前缀连续、间隙 ≤ 重排深度）。NVENC 续传首包
  `pts-(frameIntervalP-1)` 不低于失败会话最后 dts，偏移通常为 0。
  拆除仍编码中的会话前先按契约发 EOS 并等 bitstream 完成再释放缓冲
  （nvEncodeAPI.h：destroy 前必须 flush；ASan+RTX 5090 实测未 flush 时
  在 `nvEncDestroyEncoder` 内 SEGV）。

解码：

- 4:2:0 8/10-bit；cuvid parser 负责 NAL/DPB/参考；host 只 plumb 回调。
- VP9 profile 门（TD-31）：`CUVIDEOFORMAT` 不带 VP9 profile（parser 恒报
  4:2:0），驱动对 Profile1/3（4:4:4）不产图且每次 decode 都答 OK；引擎在
  喂 parser 前读未压缩帧头前三位，P1/P3 → `UNSUPPORTED`（不等 64 包
  静默看门狗）。
- 8-bit 交付 NV12，10-bit 交付 P010（P016 高位对齐）。
- PTS：使用 parser 回传的 `CUVIDPARSERDISPINFO::timestamp`，显示回调是
  显示序且时间戳随画面穿过 DPB（P600/580.173.02，x264/x265 bframes=3
  实证输出 0..N-1）。**不要**改成 decode 期按 `CurrPicIdx` 建档：parser
  会把一个 AU 推迟到下一包才 decode，映射会整体错位到后继 PTS。
- 固定 `ulMaxNumDecodeSurfaces=16`；中途分辨率变化不重建。
- 序列回调拒绝形状（chroma ≠ 4:2:0、位深 ∉ {8,10}）时，即使
  `cuvidParseVideoData` 返回 `CUDA_ERROR_*` 也先按形状判定
  `UNSUPPORTED`（RTX 5090 的 AV1 4:4:4 实测），P1-4 才能继续到 dav1d
  的诚实拒绝，而不是把契约拒绝误报成 `HW_FAILED`。
- DMA-BUF 导出（P1-9，关闭 TD-20）：桌面 NVIDIA **不能**把 CUDA 分配
  导出成 dma-buf——P600 与 RTX 5090（驱动 580）实测
  `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED=0`、
  `cuMemGetHandleForAddressRange`（VMM/cuMemAlloc/cuvid 映射指针）均
  `CUDA_ERROR_NOT_SUPPORTED`，`cuMemExportToShareableHandle` 的 POSIX
  fd 指向 `/dev/nvidiactl`（CUDA IPC，不是 dma-buf）。可行的驱动形态
  是反方向：GBM 分配**线性** dma-buf → `eglCreateImageKHR` →
  `cuGraphicsEGLRegisterImage` → `cuGraphicsResourceGetMappedEglFrame`
  拿到 plane 指针 → `cuMemcpy2D` 从 cuvid 映射面拷入（GPU→GPU，无
  DtoH）。8-bit 直接分配线性 NV12；10-bit P010 用**双倍宽线性 NV12**
  的同尺寸分配按 P010 解释（dma-buf 无格式语义，只有 stride/offset；
  NVIDIA GBM 不提供 10-bit 格式）。公开描述符恒为
  `DRM_FORMAT_MOD_LINEAR`、两平面，plane 1 offset 用 GBM 的填充值
  （8-bit）或 `stride*coded_h`（P010）。构建期需要 EGL + gbm
  （`UCODEC_NV_DMABUF`）；缺失或 EGL device 不可用时 create 失败并
  记录原因，绝不降级成 RAM。P600 实测 H.264/HEVC 8-bit/VP9 NV12 与
  HEVC Main10 P010 的 EGL 导入采样非黑，fd 回调内有效/回调后关闭。
  实现：`src/hw/nv/nv_dmabuf.{h,cpp}`。
- AV1 8/10-bit 已在 RTX 5090 对 dav1d 逐像素（TD-04）。

### 5.3 软件引擎

| 引擎 | 输入/输出 | 备注 |
|---|---|---|
| x264 | YUV420P/NV12 → Annex-B | 码率控制（P1-8）：低延迟 **CBR**（x264 公共 API 没有 `X264_RC_CBR`，CBR 形状 = ABR + VBV 且峰值率等于目标；1 s 缓冲），录屏 ABR（`vbv_ms` 可加 VBV 限摆幅）；bf=0/3 由会话决定 |
| x265 | YUV420P / YUV420P10 / P010 → Annex-B | 8/10-bit（P1-5a）：10-bit 由 `x265_api_get(10)` 选 multilib API、`internalBitDepth=10`，输入为 planar 16-bit（10 bit 在低位）；P010（高位、UV 交织）在引擎内 `>>6` + 解交织；无 10-bit API 的库 → `UNSUPPORTED`。帧线程：低延迟 1，录屏 = x265 自动值再被帧池预算封顶（P1-7，见 5.5）；码率控制（P1-8）同 x264：低延迟 CBR（`rc.vbvMaxBitrate` = 目标、`rc.vbvBufferSize` = 1 s），录屏 ABR + 可选 VBV |
| vpx-vp9 | YUV420P / YUV420P10 / P010 → 裸帧 | 8/10-bit 编码（P1-5c）：10-bit 走 Profile 2（`g_profile=2` 必须显式设置——libvpx 默认 profile 0 在 `enc_init` 直接拒绝高比特深，实测报 “Codec high bit-depth not supported in profile < 2”）、`g_bit_depth=VPX_BITS_10`、`VPX_CODEC_USE_HIGHBITDEPTH`、`VPX_IMG_FMT_I42016`；输入为 planar 16-bit 低位，P010 引擎内 `>>6` + 解交织；链接库无 `CONFIG_VP9_HIGHBITDEPTH` → `UNSUPPORTED`。码率控制（P1-8）：低延迟 `VPX_CBR`、录屏 `VPX_VBR`，`rc_buf_sz` 以毫秒表达（默认 1 s）；flush 的 EOS **分阶排空**（1.7 实测：300 帧录屏第一次 EOS 出 18 包、第二次 6 包、第三次 0，单次调用会丢重排尾帧）。解码 8/10-bit；先按超帧索引自行拆分再逐帧喂 libvpx（其解码器每次调用只有一个输出槽，超帧里除最后一帧的可见帧会被静默丢弃）；PTS 按包内显示序 `pts+k`；交付面 I420 8/10-bit，I422/I444 → `UNSUPPORTED`（粘性，TD-31） |
| vpx-vp8 | YUV420P → 裸帧 | 8-bit 4:2:0 only（VP8 无 10-bit/profile 概念）；编码复用 vpx-vp9 的形状：`g_timebase=1/fps`、`kf_max_dist=GOP`、低延迟 `g_lag_in_frames=0` + `VPX_CBR`、录屏 `VPX_VBR`、`VP8E_SET_CPUUSED` 8/4、`VPX_EFLAG_FORCE_KF` 关键帧；无 B 帧（`bframes>0` → `UNSUPPORTED`）；无 in-band 色彩描述（任何 `set_color_info` → `UNSUPPORTED`）；flush 同样分阶 EOS 排空。解码单线程（libvpx VP8 的 frame-parallel 会跨调用移动输出图，破坏逐包 PTS 规则），PTS 按包内显示序 `pts+k`；交付面 I420 8-bit，其他形状 → 粘性 `UNSUPPORTED`（TD-31） |
| dav1d | OBU → YUV420P/YUV420P10 | 8/10-bit I420；其他布局/位深 → `UNSUPPORTED` 终态（粘性，TD-31）；`EAGAIN` 按 dav1d.h 的 send→get→retry 循环处理（引用不丢、不泄漏）；一包多帧同时间戳时首帧包 PTS、后续 +1 |
| OpenH264 | Annex-B → YUV420P/NV12 | 8-bit；SPS 形状门：High10/High422/High444/CAVLC444 及非 8-bit 4:2:0 的 high-family SPS 在首个 SPS 即 `UNSUPPORTED`（粘性，TD-31）；`DECODING_STATE` 可恢复位只记日志，硬失败仅 OOM/参数错误；PTS 用回传时间戳（解码序喂入时按显示序排列、不递增）；flush 先 EOS 再排空重排尾部；**IDR 排空按版本分路**：<2.4 在每个 IDR 处 EOS+FlushFrame 排空（2.3.1 重排队列按裸 POC lsb 排序且无序列边界重置，周期 IDR 的 lsb 复用会丢 GOP 尾帧/重复画面，TD-30）；2.4+ 交给解码器自身的序号感知重排、不强制排空——2.4 的 `pSetUnRef` 在输出图仍被持有时延迟解引用，强制排空会让 B-pyramid 流耗尽 `iNumRefFrames+2` 的 DPB（`PrefetchPic ERROR`，2026-11-30 实测） |
| libde265 | Annex-B → YUV420P/YUV420P10 | 8/10-bit 4:2:0；其他形状拒绝；默认 `min(cpu, 4)` 个 worker 线程（P1-7，见 5.5） |
| SVT-AV1 | YUV420P / YUV420P10 / P010 → low-overhead OBU | 8/10-bit（P1-5b）：`encoder_bit_depth=10`、输入 `EB_TEN_BIT`（planar 16-bit 低位）；P010 在引擎内转换。**`EbSvtIOFormat` 的 stride 单位是采样数**（1.7 的 `copy_input_buffer` 按 uint16_t 行偏移；FFmpeg libsvtav1 对 10-bit 除 2），按字节传会隔行取样。`send_picture` 内部同步拷贝输入，引擎不保留帧（RSS 不随帧数增长）；零帧会话的 flush 快速返回（1.7 的 EOS 路径在该形状永不就绪）。码率控制（P1-8）：低延迟 `SVT_AV1_RC_MODE_CBR`、录屏 `SVT_AV1_RC_MODE_VBR`（目标 `target_bit_rate`）；1.7 没有 VBV 缓冲旋钮（`vbv_bufsize` 在 1.5 移除），`vbv_ms` 请求整单 `UNSUPPORTED` |

10-bit 编码（P1-5）的公共契约：`ucodec_enc_config.bit_depth`（0/8=8-bit，
10=10-bit）在 **create 期**决定链上第一跳；引擎工厂带 `status` 出参，
`UNSUPPORTED` 表示该形状在本机永不可服务（create 直接返回
`UCODEC_ERR_UNSUPPORTED`，不是 `SW_FAILED`）。位深绑定会话：10-bit
会话只接受 `UCODEC_FMT_YUV420P10`（直通）与 `UCODEC_FMT_P010`（引擎内
转目标布局），8-bit 帧 `INVALID_ARG`；8-bit 会话反向亦然。10-bit 由
x265 / SVT-AV1 / libvpx VP9 / VAAPI(HEVC) / NVENC(HEVC,AV1) 服务，x264、
VP8 与 H.264 10-bit 不在契约；`prefer_hw=1` 的 10-bit 会话按链落到第一个能
服务该位深的引擎，`path_reason` 保留逐跳拒绝原因。

关键帧请求（P1-1）落点：x264 `X264_TYPE_IDR`、x265 `X265_TYPE_IDR`、
libvpx `VPX_EFLAG_FORCE_KF`（不是 `VP8_EFLAG_*`）、SVT-AV1 **会话重启**
（1.7 的会话级 `force_key_frames` 只允许 RA+CRF/CQP，单帧 `pic_type`
被忽略；重建前先把旧会话 EOS 排空，新会话首帧即 key）。libvpx 低延迟
会话显式 `g_lag_in_frames=0`（默认 25 会让实时会话也缓冲，P1-1 实测
5 帧 0 包）；录屏保留默认 lag 以保画质。SVT-AV1 保留 PPCS 流水线
（preset 10 约 2 帧延迟），key 仍落在目标帧的包位。

动态码率（P1-2）：libvpx 用 `vpx_codec_enc_config_set` 原地改目标
（实测 pts/DPB 连续、不强制关键帧）。x264/x265/SVT-AV1 的库均不支持
运行期 ABR 改目标（实测三个 reconfig/set_parameter 调用都返回成功但
输出不变；x264 上游只覆盖 VBV/CBR 与 CRF，x265 无 VBV 时
`reconfigureRC()` 不更新目标），引擎因此在**下一次提交**时排空旧会话、
用新目标重开，该帧成为新会话首帧（关键帧）；不丢帧、`dts` 单调、
LL 仍 `dts==pts`。

运行期回退目标（P1-3）：公共层只重建到本表的软件引擎槽。重建后
**首帧天然是关键帧**（x264/x265 IDR、libvpx keyframe、SVT-AV1 key），
未交付的失败帧因此可以直接重提而不丢帧；录屏形态的续传首包 `dts`
实测 x264/x265 为 `pts-2`（VA 失败会话最后 dts 为 `pts-1`，公共层
补 +2 偏移）。已交付的失败帧不重提，下一帧由
`request_keyframe()` 强制为 IDR。

软件引擎输出不承诺与任何外部实现逐位一致；交叉验证以“逐像素/帧数/PTS”
为门禁，不比较码流字节。

### 5.4 色彩元数据（P1-6）

公共描述 `ucodec_color_info` 按各 codec 的 in-band 语法落到引擎；库只做
传递，不做色彩空间转换。写入点与能力：

| 引擎 | SDR 三要素 + range | HDR10（MDCV/CLL） | 写法 |
|---|---|---|---|
| x264 | ✔ | ✘ `UNSUPPORTED` | SPS VUI `video_signal_type` / `colour_description`（build 160 无 MDCV/CLL 参数） |
| x265 | ✔ | ✔ | SPS VUI + SEI 137/144；MDCV 字符串 `G(..)B(..)R(..)WP(..)L(..)`、`maxCLL`/`maxFALL` |
| vpx-vp8 | ✘ `UNSUPPORTED` | ✘ `UNSUPPORTED` | VP8 没有 in-band 色彩语法；描述由容器（WebM/Matroska `Colour`）承载 |
| vpx-vp9 | 严格枚举表 | ✘ `UNSUPPORTED` | 未压缩头 `color_space` + `color_range`；三元组不在表内即拒绝 |
| SVT-AV1 | ✔ | ✔ | sequence header `color_config` + HDR_CLL / HDR_MDCV metadata OBU |
| VAAPI h264 | ✔ | ✔ | 自写 SPS VUI + `VAEncPackedHeaderRawData` 的 SEI 137/144（随 IDR） |
| VAAPI hevc | ✔ | ✔ | 同上（NAL 39） |
| NVENC h264/hevc/av1 | ✔ | ✘ `UNSUPPORTED` | H.264/HEVC VUI 字段、AV1 `colorConfig`；SDK 12.1 无 mastering/CLL 字段 |

细节：

- **VP9 枚举**：`color_space` 是 3-bit 组合枚举，不是 H.273 三元组。编码
  映射：`(2,2,2)→0 CS_UNKNOWN`、`(1,1,1)→2 BT709`、`(5,6,5)→1 BT601`、
  `(6,6,6)→3 SMPTE170`、`(7,7,7)→4 SMPTE240`、`(9,14,9)→5 BT2020`；其他
  三元组 → `UNSUPPORTED`。解码反向映射另含 `7 CS_SRGB → (1,13,0)`：
  matrix 0 是 identity（GBR），getter 可返回，setter 不接受（4:2:0 面）。
  VP9 in-band 没有 PQ/HLG 区分，HDR 语义在容器 Colour 元素里。
- **AV1 定点**：`color_config` 的 H.273 三值 + `color_range` 直写；
  HDR_MDCV 的色度 0.16 定点、max 24.8、min 18.14，HDR_CLL 16-bit。库在
  SEI 单位与 AV1 定点间四舍五入，并把 API 的 G,B,R 顺序重排为 OBU 的
  R,G,B。sRGB identity 组合（BT.709/sRGB/identity）的 `color_range` 与
  4:4:4 子采样是**隐含**的，解码侧不读这两组位（读位会吞掉后续语法）。
  SVT 的 `mastering_display` 结构是**大端字节镜像**（反汇编为
  `rol $0x8` 存储），CLL 字段却是主机序（SVT 直接 memcpy）——两者写法
  不同；FFmpeg 6.1 `ffprobe` 逐值交叉验证（red 34000/50000、
  max_luminance 10000000/10000、CLL 1000/400）。
- **VAAPI**：SEI 走 `VAEncPackedHeaderRawData`，创建期用
  `VA_ENC_PACKED_HEADER_RAW_DATA` 能力位门控（不支持则 HDR 描述
  `UNSUPPORTED`）。SEI 与 SPS 一起只在 IDR 提交：首帧即 IDR（流头可见），
  周期 IDR 重复。Intel iHD 24.2.2 实测 H.264/HEVC 的 ffprobe side data
  与写入值逐项一致。
- **NVENC**：SDK 12.1 的 H.264/HEVC VUI 与 AV1 `colorConfig` 只有三要素、
  range 与 `videoFormat`，没有 mastering/CLL 字段；HDR 请求在初始化前
  拒绝，不产出“有 PQ VUI、无 MDCV”的半 HDR 流。
- **SDR 边界**：`matrix=0`（identity/GBR）不在 setter 契约内；
  `primaries/transfer/matrix=2` 是显式 unspecified。未调用 setter 时引擎
  不写任何色彩字段；VA 只是在驱动支持时把 RAW_DATA 加进配置掩码，未提交
  就不产生输出字节。

### 5.5 线程预算与录屏形状（P1-7）

公共面：编码器 `ucodec_encoder_set_sw_tuning()`（`fields` 位掩码选择
preset / threads / lookahead / bframes 中哪些是本次请求；零初始化 = 什么都
不改）与解码器 `ucodec_decoder_set_threads()`，均为加性 API、首帧/首包前
调用。`threads` 是**上限**：引擎用不满时按自己的上限
钳制（x264 128、x265 16、libde265 32 个 worker、dav1d 256）而不是拒绝。
公共层只做范围校验与时机校验，旋钮是否存在由引擎回答（没有 →
`UNSUPPORTED`，什么都不改）。

| 引擎 | 编码映射 | 默认（未指定预算） | 过程变量 |
|---|---|---|---|
| x264 | `i_threads` | 录屏：帧池预算反推（`sw_profile.h`）；低延迟：auto（zerolatency = sliced 线程） | `UCODEC_ENC_THREADS` |
| x265 | `frameNumThreads` | 录屏：`0`（x265 自动值）在 open 后读回，超过帧池预算则按预算重开；低延迟：1 | `UCODEC_ENC_THREADS` |
| SVT-AV1 | `logical_processors` | 录屏：`min(cpu, 4)`；低延迟：0（SVT 自定） | `UCODEC_ENC_THREADS` |
| libvpx VP9 | `g_threads` | CPU 数 | `UCODEC_ENC_THREADS` |
| libvpx VP8 | `g_threads` | CPU 数 | `UCODEC_ENC_THREADS` |
| libde265 | `de265_start_worker_threads()` | `min(cpu, 4)` | `UCODEC_DEC_THREADS` |
| dav1d | `Dav1dSettings.n_threads` | 0（每 CPU 一线程） | — |
| libvpx VP9 解码 | `vpx_codec_dec_cfg_t.threads` | CPU 数 | `UCODEC_ENC_THREADS`（历史） |
| libvpx VP8 解码 | 无（`supports_threads()==false`） | 1（frame-parallel 会跨调用移动输出图，破坏逐包 PTS） | — |
| OpenH264 | 无（见下） | 调用线程内解码 | — |

会话预算优先于过程变量，过程变量优先于默认。

**实测（16 核 / P600 桌面，2026-11-27）**：

- **x265 帧线程**。交错 A/B（16 核桌面在用，移动画面）：录屏 1080p
  （medium）1 → 4 帧线程 = 41.6 → 62.3 fps（1.50×），峰值 415 → 490 MB；
  4K = 11.5 → 16.1 fps（1.40×），1356 → 1640 MB；16 核上 x265 的自动值
  恰为 4。
  **低延迟上帧线程 >1 破坏“逐帧出包”**：1080p 零延迟会话 2 个帧线程时
  240 帧里 0 帧在自己的调用内交付（157 fps 对 111），所以 x265 低延迟
  会话对 `threads>1` 回 `INVALID_ARG`。x265 的 `encoder_open` 对
  `frameNumThreads>16` 返回 NULL——第一版 setter 先关掉可用编码器再重开，
  失败后会话每次 encode 都失败；现在先钳到 16。
- **SVT-AV1 逻辑处理器与录屏档位**。录屏内存按每 4 个处理器成阶上跳、
  吞吐不随之增长（交错 A/B，移动画面）：1080p preset 6（旧默认）峰值
  RSS 16 → 2.54 GB、4 → 1.44 GB，fps 12.9 → 12.3；4K 6.4 GB → 3.6 GB，
  1.5 → 2.0 fps。线程数本身也很可观：320x240 录屏会话
  4 个处理器约 170 个 OS 线程，16 个约 350。低延迟档位内存小（1080p
  243 MB / 91 fps，4K 584 MB / 43 fps），保持 SVT 自动值。
  **录屏默认 preset 改为 9（2026-11-29）**：1080p 在 4 个处理器上
  实测 53–62 fps / 峰值 1.4–1.5 GB（旧 preset 6 为 14–17 fps），保住
  1080p30 实时；preset 10 更快但同码率低约 1 dB，4K 各档仍低于实时
  （preset 9 约 11.5 fps / 3.9 GB）。
  `look_ahead_distance` 低于 mini-GOP 会改变编码形状（1080p preset 6，
  旧默认：默认/32/40 帧 23 fps，≤20 帧 13 fps 且码流不同），不作为旋钮
  暴露。
- **libvpx VP9**：`g_threads` 不改变输出（1/4/16 线程码流字节相同）、
  内存不随线程增长（1080p 288 → 307 MB），吞吐在 4 饱和；默认不变。
- **libde265 worker**（交错 A/B）：1080p WPP + B 帧流 0 worker →
  58 fps，4 → 118；4K 19 → 36；libde265 自己把上限钳在 32。堆确定
  （`MALLOC_PERTURB_`）时 0/1/2/4/8 worker 的输出哈希一致并与 FFmpeg
  原生解码器逐像素相同——worker 线程逐位精确。但 libde265 1.0.16 读未
  初始化堆（B 帧时域 MV 预测），worker 一开，被回收的字节随时序变化，
  这个上游读就从“每个进程形状一次”变成“逐次运行不同”（TD-35）。上游
  libde265 1.1.3 已修复该读取（2026-11-29 复验：120 帧 B-pyramid 语料
  单线程与 4 worker 均与 FFmpeg 逐像素一致）；当前发行版仍是 1.0.16。
- **dav1d**：1/2/4/8/16/auto 线程与 `max_frame_delay` 0/1 的输出哈希
  一致；帧线程带来吞吐（交错 A/B，1080p 4 tile：1 线程 140 fps，auto
  254 fps；4K 36 → 61）但缓冲最多 `dav1d_get_frame_delay()` 张图（16 线程为 4），纯 tile
  线程（`max_frame_delay=1`）反而比单线程慢。库不替调用方改 dav1d 的
  帧延迟：默认保持引擎默认，`threads=1` 是“当次调用内出帧”的保证。
- **libvpx 解码**：tile 级并行，任意线程数下首帧都在喂入它的调用内交付；
  worker 数由流的 tile 数决定（320x240 单 tile：预算 2 与 4 都只起 1 个）。
- **OpenH264 2.3.1**：`DECODER_OPTION_NUM_OF_THREADS` 只能在
  `Initialize()` 之前设置，之后调用 `SetOption` 直接 SIGSEGV；线程解码的
  输出不可复现（720p 8-slice 流：4 线程两次运行有 3 帧的 Y 平面成块
  不同，最大差 120；与单线程输出每帧都不同；单线程逐次运行逐字节稳定）。
  逐像素交叉验证会随机红，所以该引擎没有线程旋钮（TD-33）。

### 5.6 软件编码码率控制（P1-8）

公共面：`ucodec_sw_tuning` 新增 `UCODEC_SW_TUNING_VBV` 位与 `vbv_ms`
（1..10000 ms）。低延迟会话默认 **CBR**（1 s VBV 缓冲），录屏会话保持
**VBR/ABR**（默认无 VBV，`vbv_ms` 给它加缓冲上限）。缓冲是**时长**而
不是比特数：P1-2 改目标时引擎按新目标重算 kbit 字段（libvpx 直接以
毫秒表达，无需重算），1 s 模型在整段会话里保持一致。

| 引擎 | 低延迟（CBR） | 录屏（VBR/ABR） | `vbv_ms` |
|---|---|---|---|
| x264 | `X264_RC_ABR` + `i_vbv_max_bitrate` = 目标 + `i_vbv_buffer_size`（1 s）；x264 公共 API 没有 `X264_RC_CBR`，这就是它的 CBR 形状（CLI 的 `--bitrate X --vbv-maxrate X --vbv-bufsize X`） | 纯 ABR | 有（峰值率 = 目标） |
| x265 | 同上（`rc.vbvMaxBitrate`/`rc.vbvBufferSize`/`rc.vbvBufferInit`）；x265 3.5 的枚举同样只有 ABR/CQP/CRF | 纯 ABR | 有 |
| libvpx VP9 | `VPX_CBR` + `rc_buf_sz`/`rc_buf_initial_sz`/`rc_buf_optimal_sz` | `VPX_VBR`（libvpx 默认缓冲模型） | 有 |
| libvpx VP8 | 同 vpx-vp9（`VPX_CBR` + 毫秒缓冲） | 同 vpx-vp9（`VPX_VBR`） | 有 |
| SVT-AV1 | `SVT_AV1_RC_MODE_CBR` | `SVT_AV1_RC_MODE_VBR` | ✘（1.7 移除 `vbv_bufsize`；请求整单 `UNSUPPORTED`） |

**60 s 窗口实测（320x240@30、800 kbps、块状纹理、16 核桌面，
2026-11-27）**：

| 引擎 | 平均 | 峰值 1 s 窗 | 最低 1 s 窗 |
|---|---|---|---|
| x264 | 805 kbps（+0.6%） | 841（1.05x） | 755（0.94x） |
| x265 | 802（+0.3%） | 843（1.05x） | 681（0.85x） |
| libvpx VP9 | 800（±0%） | 949（1.19x） | 714（0.89x） |
| SVT-AV1 | 801（+0.1%） | 939（1.17x） | 710（0.89x） |

VP8 复用同一 libvpx 码率控制形状，但其跟踪范围明显窄于 VP9：320x240
硬内容上 800 kbps 目标实测约 1.66 Mbps、4 Mbps 目标饱和在 1.3–1.8 Mbps；
独立直调 `vpx_codec_vp8_cx` harness 同样复现，属上游行为。因此严格的
±20% 摆幅与 2x retarget 门禁只覆盖 x264/x265/VP9/AV1；VP8 只钉
`set_bitrate` 的会话语义（原地改参、不丢帧、路径不变、整段可解）与
低延迟逐帧出包、录屏 flush 排空、回环。

对照：同一内容、同一目标、无 VBV 的纯 VBR 在 libvpx 上跑 1221 kbps
（1.53x）、SVT 1153（1.44x）——低延迟 CBR 的可观测差别就在这里，
`uc-test-encoder-ram` 按平均 ±15% / 峰值 1.6x / 最低窗 0.6x 断言。
缓冲不改变低延迟契约：x264/x265/libvpx 每个提交帧都在自己的调用内出包
且 `dts==pts`（SVT 保留 PPCS 流水线，包数仍等于帧数）。

**flush 修复**：libvpx 1.7 的 EOS 是**分阶**的——300 帧录屏会话第一次
`vpx_codec_encode(NULL)` 出 18 包、第二次 6 包、第三次 0；引擎原先只调
一次，重排尾部的 6 帧永远不交付（P1-8 的录屏 VBV 用例抓到）。现在
flush 循环调用直到某次不再出包（与 x264/x265 的 drain 同形状）。

## 6. 能力矩阵（probe 位含义）

`ucodec_probe_result.codec_caps[]` 恒枚举全部 codec 行：

| codec | vaapi_enc | vaapi_dec | nvenc | nvdec |
|---|---|---|---|---|
| h264 | 直调 VA encode trial | 直调 VA decode trial | NVENC trial | NVDEC trial |
| hevc | 直调 VA encode trial | 直调 VA decode trial | NVENC trial | NVDEC trial |
| vp9 | 0（无直调引擎） | 直调 VA decode trial | 0（NVENC 无 VP9 编码） | NVDEC trial |
| av1 | 0（无直调引擎） | 0（无直调引擎） | NVENC trial | NVDEC trial |

位只在该引擎真机试用成功后置 1；0 = 未验证/不支持，不是猜测。
`has_vaapi/has_nvenc/has_nvdec` 是各行位的 OR。P1-10 起每个枚举节点都有
自己的 VAAPI 试用行（`ucodec_probe_nodes()`）；进程级 `render_node` 是
首个可用节点，会话可用 `ucodec_*_config.render_node` 钉住节点，空值则按
目标 codec 的试用位自动选。`UCODEC_RENDER_NODE` 仍可收窄枚举（测试钩子）。

## 7. 硬件门槛债（未解锁不实现）

| ID | 缺口 | 解锁条件 |
|---|---|---|
| TD-01 | VAAPI VP9 编码 | `vainfo` 出现 `VAProfileVP9Profile0` + `EncSlice` |
| TD-02 | VAAPI AV1 编码 | `VAProfileAV1Profile0` + `EncSlice` |
| TD-03 | VAAPI AV1 解码 | `VAProfileAV1Profile0` + `VLD` |
| TD-05 | 12-bit/4:2:2/4:4:4 公开面 | 对应硬件 + 可分发内容 |
| TD-06 | I010-only VAAPI 驱动 | fleet 出现仅 I010 的驱动 |

详见 [TECH-DEBT.md](TECH-DEBT.md)。没有真机 `vainfo`/`nvidia-smi` 证据，
不写占位引擎、不翻 probe 位、不把“代码路径存在”当能力声明。
