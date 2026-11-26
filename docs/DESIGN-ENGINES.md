# 直调引擎契约（当前状态）

> 状态：**当前有效（2026-11-26，0.3.2）**。
> 全部链位均为直调引擎；不存在 libavcodec/libavformat/libavutil 适配器。
> 历史批次（E0-E6、旧对照引擎、旧版本行为）已归档到
> [docs/archive/](archive/)，**非当前行为依据**。
> 代码（`src/engine/`、`src/hw/`、`src/sw/`、`src/common/codec_table.cpp`）
> 是最终权威；文档与实现冲突时以代码为准并修文档。

## 1. 分层

```
ucodec.h                    公共 C API（冻结的 ABI 面）
encoder.cpp / decoder.cpp   会话状态机、创建期回退、解码运行期回退
src/engine/                 EngineDesc 注册表 + gate + 工厂
src/hw/va/                  VAAPI 直调编解码
src/hw/nv/                  NVENC/NVDEC 直调（驱动 SDK dlopen）
src/sw/                     x264/x265/libvpx/dav1d/OpenH264/libde265/SVT-AV1
src/parse/                  NAL/参数集/DPB/MP4->Annex-B 等共享码流服务
```

引擎契约只有两个接口：`IEncoderImpl` / `IDecoderImpl`。每个实现通过
`engine_id()` 报告自己填充的链槽 id；注册表在创建期与 `codec_table`
行的链 id 交叉核对，防止表/注册表漂移。

## 2. 引擎注册表

| id | kind | path | 编码 | 解码 |
|---|---|---|---|---|
| `va` | PlatformHw | VAAPI | H.264 8-bit、HEVC Main / Main 10 8/10-bit | H.264 8-bit、HEVC Main/Main10、VP9 P0/P2 |
| `nvenc` | VendorHw | NVENC | H.264 8-bit、HEVC 8/10-bit、AV1 8-bit（AV1 10-bit 实现未实证，TD-32） | — |
| `cuvid` | VendorHw | NVDEC | — | H.264/HEVC/VP9 8/10-bit；AV1 8-bit（10-bit 未实证） |
| `x264` | Software | SW | H.264 8-bit | — |
| `x265` | Software | SW | HEVC 8/10-bit | — |
| `vpx-vp9` | Software | SW | VP9 Profile0/2 8/10-bit | VP9 8/10-bit |
| `dav1d` | Software | SW | — | AV1 8/10-bit |
| `svt-av1` | Software | SW | AV1 8/10-bit | — |
| `openh264` | Software | SW | — | H.264 8-bit |
| `de265` | Software | SW | — | HEVC 8/10-bit |

NVENC/NVDEC 只在 `-DUCODEC_ENABLE_NVENC=ON` 构建中编译；未启用时注册表
形状不变，gate 跳过/工厂返回空，链自然落到软件。驱动库始终 dlopen，
不产生 CUDA SDK 硬依赖。

## 3. 链（有序 = 创建尝试顺序）

```
h264: enc {"va","nvenc","x264"}        dec {"va","cuvid","openh264"}
hevc: enc {"va","nvenc","x265"}        dec {"va","cuvid","de265"}
vp9:  enc {"nvenc","vpx-vp9"}          dec {"va","cuvid","vpx-vp9"}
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
  （P600 实测 hevc=1、h264=0；Pascal 无 AV1 编码器）。输入缓冲为
  `NV_ENC_BUFFER_FORMAT_YUV420_10BIT`（nvEncodeAPI.h：MSB 10 bit，
  即 P010 布局）。
- 无 VP9 编码、无 DMA-BUF 输入；H.264 10-bit 不在公开契约。
- 运行期回退（P1-3）：运行期错误返回 `HW_FAILED`，公共层重建到软件腿。
  低延迟无缓冲，重提失败帧即不丢帧；录屏 bf=3 最多丢一个重排窗口
  （P600 实测前缀连续、间隙 ≤ 重排深度）。NVENC 续传首包
  `pts-(frameIntervalP-1)` 不低于失败会话最后 dts，偏移通常为 0。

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
- 无 DMA-BUF 导出；10-bit AV1 未在 fleet 实证。

### 5.3 软件引擎

| 引擎 | 输入/输出 | 备注 |
|---|---|---|
| x264 | YUV420P/NV12 → Annex-B | ABR，无 VBV；bf=0/3 由会话决定 |
| x265 | YUV420P / YUV420P10 / P010 → Annex-B | 8/10-bit（P1-5a）：10-bit 由 `x265_api_get(10)` 选 multilib API、`internalBitDepth=10`，输入为 planar 16-bit（10 bit 在低位）；P010（高位、UV 交织）在引擎内 `>>6` + 解交织；无 10-bit API 的库 → `UNSUPPORTED`。默认 `frameNumThreads=1`；ABR，无 VBV |
| vpx-vp9 | YUV420P / YUV420P10 / P010 → 裸帧 | 8/10-bit 编码（P1-5c）：10-bit 走 Profile 2（`g_profile=2` 必须显式设置——libvpx 默认 profile 0 在 `enc_init` 直接拒绝高比特深，实测报 “Codec high bit-depth not supported in profile < 2”）、`g_bit_depth=VPX_BITS_10`、`VPX_CODEC_USE_HIGHBITDEPTH`、`VPX_IMG_FMT_I42016`；输入为 planar 16-bit 低位，P010 引擎内 `>>6` + 解交织；链接库无 `CONFIG_VP9_HIGHBITDEPTH` → `UNSUPPORTED`。解码 8/10-bit；先按超帧索引自行拆分再逐帧喂 libvpx（其解码器每次调用只有一个输出槽，超帧里除最后一帧的可见帧会被静默丢弃）；PTS 按包内显示序 `pts+k`；交付面 I420 8/10-bit，I422/I444 → `UNSUPPORTED`（粘性，TD-31） |
| dav1d | OBU → YUV420P/YUV420P10 | 8/10-bit I420；其他布局/位深 → `UNSUPPORTED` 终态（粘性，TD-31）；`EAGAIN` 按 dav1d.h 的 send→get→retry 循环处理（引用不丢、不泄漏）；一包多帧同时间戳时首帧包 PTS、后续 +1 |
| OpenH264 | Annex-B → YUV420P/NV12 | 8-bit；SPS 形状门：High10/High422/High444/CAVLC444 及非 8-bit 4:2:0 的 high-family SPS 在首个 SPS 即 `UNSUPPORTED`（粘性，TD-31）；`DECODING_STATE` 可恢复位只记日志，硬失败仅 OOM/参数错误；PTS 用回传时间戳（解码序喂入时按显示序排列、不递增）；flush 先 EOS 再排空重排尾部；**每个 IDR 处同样 EOS+FlushFrame 排空**（2.3.1 重排队列按裸 POC lsb 排序且无序列边界重置，周期 IDR 的 lsb 复用会丢 GOP 尾帧/重复画面，TD-30） |
| libde265 | Annex-B → YUV420P/YUV420P10 | 8/10-bit 4:2:0；其他形状拒绝 |
| SVT-AV1 | YUV420P / YUV420P10 / P010 → low-overhead OBU | 8/10-bit（P1-5b）：`encoder_bit_depth=10`、输入 `EB_TEN_BIT`（planar 16-bit 低位）；P010 在引擎内转换。**`EbSvtIOFormat` 的 stride 单位是采样数**（1.7 的 `copy_input_buffer` 按 uint16_t 行偏移；FFmpeg libsvtav1 对 10-bit 除 2），按字节传会隔行取样。`send_picture` 内部同步拷贝输入，引擎不保留帧（RSS 不随帧数增长）；零帧会话的 flush 快速返回（1.7 的 EOS 路径在该形状永不就绪） |

10-bit 编码（P1-5）的公共契约：`ucodec_enc_config.bit_depth`（0/8=8-bit，
10=10-bit）在 **create 期**决定链上第一跳；引擎工厂带 `status` 出参，
`UNSUPPORTED` 表示该形状在本机永不可服务（create 直接返回
`UCODEC_ERR_UNSUPPORTED`，不是 `SW_FAILED`）。位深绑定会话：10-bit
会话只接受 `UCODEC_FMT_YUV420P10`（直通）与 `UCODEC_FMT_P010`（引擎内
转目标布局），8-bit 帧 `INVALID_ARG`；8-bit 会话反向亦然。10-bit 由
x265 / SVT-AV1 / libvpx / VAAPI(HEVC) / NVENC(HEVC,AV1) 服务，x264 与
H.264 10-bit 不在契约；`prefer_hw=1` 的 10-bit 会话按链落到第一个能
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

## 6. 能力矩阵（probe 位含义）

`ucodec_probe_result.codec_caps[]` 恒枚举全部 codec 行：

| codec | vaapi_enc | vaapi_dec | nvenc | nvdec |
|---|---|---|---|---|
| h264 | 直调 VA encode trial | 直调 VA decode trial | NVENC trial | NVDEC trial |
| hevc | 直调 VA encode trial | 直调 VA decode trial | NVENC trial | NVDEC trial |
| vp9 | 0（无直调引擎） | 直调 VA decode trial | 0（NVENC 无 VP9 编码） | NVDEC trial |
| av1 | 0（无直调引擎） | 0（无直调引擎） | NVENC trial | NVDEC trial |

位只在该引擎真机试用成功后置 1；0 = 未验证/不支持，不是猜测。
`has_vaapi/has_nvenc/has_nvdec` 是各行位的 OR；`render_node` 是当前选中
的 VAAPI 节点（first-wins，可用 `UCODEC_RENDER_NODE` 覆盖）。

## 7. 硬件门槛债（未解锁不实现）

| ID | 缺口 | 解锁条件 |
|---|---|---|
| TD-01 | VAAPI VP9 编码 | `vainfo` 出现 `VAProfileVP9Profile0` + `EncSlice` |
| TD-02 | VAAPI AV1 编码 | `VAProfileAV1Profile0` + `EncSlice` |
| TD-03 | VAAPI AV1 解码 | `VAProfileAV1Profile0` + `VLD` |
| TD-04 | AV1 10-bit NVDEC | RTX 30/40 或同代 NVDEC |
| TD-05 | 12-bit/4:2:2/4:4:4 公开面 | 对应硬件 + 可分发内容 |
| TD-06 | I010-only VAAPI 驱动 | fleet 出现仅 I010 的驱动 |

详见 [TECH-DEBT.md](TECH-DEBT.md)。没有真机 `vainfo`/`nvidia-smi` 证据，
不写占位引擎、不翻 probe 位、不把“代码路径存在”当能力声明。

## 8. 历史

E0-E6 批次记录、FFmpeg 适配层过渡、旧版本验证矩阵已归档到
[docs/archive/DESIGN-ENGINES-E0-E6-2026-11-24.md](archive/DESIGN-ENGINES-E0-E6-2026-11-24.md)。
该文件只用于追溯设计与真机证据，**不描述当前实现**。
