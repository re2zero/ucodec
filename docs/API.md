# ucodec API 参考（当前状态）

> 状态：**当前有效（2026-11-30）**。
> 公共头：`ucodec/ucodec.h`（C 兼容，`extern "C"` 可选）。所有入口返回
> `ucodec_status`，不跨 C 边界抛异常。链接：`-lucodec`。
> 版本变更历史见 `debian/changelog`；需要追溯旧 API 时查 git 历史。

## 错误码

| 码 | 含义 |
|---|---|
| `UCODEC_OK` | 成功 |
| `UCODEC_ERR_INVALID_ARG` | NULL 参数、非法配置、已销毁/非法句柄 |
| `UCODEC_ERR_NO_DEVICE` | 无可用 GPU 节点且禁止软件回退；或 DMABUF 输出且无硬件 |
| `UCODEC_ERR_UNSUPPORTED` | 能力真实缺失（不伪造支持） |
| `UCODEC_ERR_HW_FAILED` | 硬件路径失败且无法恢复（禁止回退 / DMABUF 输入无软件腿 / 回退也失败）；DMABUF 硬件链尽 |
| `UCODEC_ERR_SW_FAILED` | 软件路径运行期错误 |
| `UCODEC_ERR_DMABUF` | DMA-BUF 导入/导出失败 |
| `UCODEC_ERR_INTERNAL` | 内部错误（表/注册表漂移等） |

`ucodec_status_str(status)` 返回稳定的英文短名（`ok` / `invalid-arg` /
`no-device` / `unsupported` / `hw-failed` / `sw-failed` / `dmabuf-failed` /
`internal`；枚举外返回 `unknown`），便于日志与诊断，不替代数值契约。

## probe

```c
ucodec_status ucodec_probe(ucodec_probe_result* out);
ucodec_status ucodec_probe_nodes(ucodec_node_caps* out, int capacity,
                                 int* count);
const char* ucodec_probe_last_reason(void);
```

每进程一次缓存，不崩溃。`codec_caps[]` 恒枚举内建 codec 行
（`h264/hevc/vp8/vp9/av1`）；位只在直调引擎真机试用成功后为 1，0 表示
“未验证/不支持”。VP8 的编解码链都是软件直调引擎，没有 VAAPI/NVDEC 试探，
因此其四位恒 0，不代表“不可用”。

- `vaapi_enc/vaapi_dec`：直调 VAAPI 试编码/试解码。
- `nvenc/nvdec`：仅 `UCODEC_ENABLE_NVENC=ON` 构建有意义；未启用恒 0。
- `has_vaapi/has_nvenc/has_nvdec`：各行位的 OR。
- `render_node`：自动选中的 `/dev/dri/renderD*`（首个 VAAPI 可用节点，
  保持历史行为）；`va_driver`：驱动串（可能被 64 字节字段截断）。
- `last_reason()`：人类可读决策链，静态存储，进程内有效。

`ucodec_probe_nodes()`（P1-10）返回**每个**枚举节点的能力行：
`node`/`driver`/`vaapi` 加上与 `codec_caps[]` 同序的
`codec_caps[].vaapi_enc/vaapi_dec`。`capacity` 限制写入行数，`*count`
始终返回节点总数；`out=NULL` 仅允许 `capacity=0`（只取数量）。每行
`n_codec_caps` 与 probe 结果一致；`vaapi=0` 的行 codec 位全 0。
命令行等价物：`ucodec-probe` 的 `nodes` 数组。

环境覆盖：`UCODEC_RENDER_NODE`（路径或 `none`）、`UCODEC_FORCE_NO_HW=1`、
`UCODEC_FORCE_HW_FAIL=1`。`UCODEC_RENDER_NODE` 会收窄枚举结果，因此它
也优先于每会话的 `render_node`（测试钩子语义）。

### 每会话节点选择（P1-10）

`ucodec_enc_config.render_node` / `ucodec_dec_config.render_node`（加性
字段，尾部追加）把 VAAPI 会话钉到指定节点：

- `NULL`/`""`：自动选——该 codec 试用位为 1 的第一个节点；没有这样的
  节点时退回首个 VAAPI 可用节点（随后由 gate 按试用位决定是否创建）。
- 显式路径：只在该节点上尝试。路径未枚举、`vaInitialize` 失败或该
  codec 试用位为 0 时，VAAPI 跳被明确拒绝，`get_path_reason()` 记录
  节点名与原因（如 `render-node(/dev/dri/renderD128) no VAAPI h264
  encode (trial)`），随后按 `allow_sw_fallback` 继续/失败；**绝不静默
  换到另一块 GPU**。
- 成功时 reason 形状仍为 `hw-ok(<node>)`。
- NVENC/NVDEC 会话忽略该字段（它们寻址 CUDA 设备，不是 DRM 节点）。

## encoder

```c
typedef void (*ucodec_packet_cb)(const uint8_t* data, int size, int64_t pts,
                                 int64_t dts, int key, void* user);

ucodec_status ucodec_encoder_create(const ucodec_enc_config*, ucodec_encoder**);
ucodec_status ucodec_encoder_encode_ram(ucodec_encoder*, const ucodec_frame*,
                                        ucodec_packet_cb, void*);
ucodec_status ucodec_encoder_encode_dmabuf(ucodec_encoder*,
                                           const ucodec_dmabuf_frame*,
                                           ucodec_packet_cb, void*);
ucodec_status ucodec_encoder_flush(ucodec_encoder*, ucodec_packet_cb, void*);
ucodec_status ucodec_encoder_request_keyframe(ucodec_encoder*);
ucodec_status ucodec_encoder_set_bitrate(ucodec_encoder*, int64_t bps);
ucodec_status ucodec_encoder_set_sw_tuning(ucodec_encoder*,
                                           const ucodec_sw_tuning*);
ucodec_status ucodec_encoder_set_color_info(ucodec_encoder*,
                                            const ucodec_color_info*);
ucodec_path     ucodec_encoder_get_path(ucodec_encoder*);
const char*     ucodec_encoder_get_path_reason(ucodec_encoder*);
void            ucodec_encoder_destroy(ucodec_encoder*);
```

### 配置

| 字段 | 语义 |
|---|---|
| `codec` | `h264`/`hevc`/`vp8`/`vp9`/`av1` 或标准 tag（`avc1/hvc1/hev1/vp08/vp09/av01`） |
| `width/height` | >0，≤8192 |
| `fps` | 1..240 |
| `bitrate` | bits/s，>0 |
| `low_latency` | 1=低延迟（无 B、`dts==pts`、软件档位 CBR + 1 s VBV）；0=录屏（允许 B；软件档位默认 `veryfast` + 前视 10 帧 + 按帧池预算限线程，VBR/ABR 无 VBV，见「软件编码调参（P1-7 / P1-8）」） |
| `prefer_hw` | 1=先试硬件；0=直接软件 |
| `allow_sw_fallback` | 0=禁止软件腿（不禁止 hw→hw）；运行期硬件失败时的软件重建也受它约束（见「运行期回退（P1-3）」） |
| `bit_depth` | 0/8=8-bit（历史默认）；10=10-bit 会话（P1-5，加性字段）；其他值 `INVALID_ARG` |
| `render_node` | P1-10 加性字段：`/dev/dri/renderD*` 钉住 VAAPI 节点；`NULL`/`""`=按 codec 自动选最佳；显式不可用节点不静默换 GPU（见「每会话节点选择」）；create 期拷贝 |

### 回调契约

- `on_packet` 不可为 NULL；`data` 仅在回调内有效。
- 包按**解码顺序**输出，`dts` 单调递增；`low_latency=1` 恒 `dts==pts`。
- `pts` 与输入帧同单位；`key` 是编码器真实关键帧标志。
- `ucodec_encoder_flush` 在从未提交过帧的会话上快速返回 `UCODEC_OK`
  （零包），会话之后仍可正常编码；有帧的会话按引擎排空（SVT-AV1
  1.7 的零帧 EOS 路径会永久阻塞，引擎自行短路）。
- h264/hevc 输出 Annex-B；vp8/vp9 输出裸帧序列；av1 输出 low-overhead OBU。

### 帧输入

- `frame->width/height` 必须等于配置值。
- 位深是**会话契约**，由 `bit_depth` 选择；跨位深提交一律
  `INVALID_ARG`（不静默截断、不静默升位）：
  - 8-bit 会话：h264 接受 YUV420P/NV12；hevc/vp8/vp9/av1 仅 YUV420P。
    VAAPI/NVENC：接受 YUV420P/NV12，内部交织为 NV12；要求偶数尺寸。
  - 10-bit 会话（P1-5）：接受 `UCODEC_FMT_YUV420P10`（planar、10 bit
    在低位）与 `UCODEC_FMT_P010`（2 plane、10 bit 在高位、UV 交织）；
    要求偶数宽高。
- 引擎位深能力（`create` 时按链选择；`UCODEC_ERR_UNSUPPORTED` 表示该
  形状在本机不可服务，不是路径失败）：
  - **x265**：HEVC 8/10-bit（multilib `x265_api_get(10)`；链接的库没有
    10-bit API 时 10-bit 请求诚实 `UNSUPPORTED`）。
  - **SVT-AV1**：AV1 8/10-bit（`encoder_bit_depth=10`、`EB_TEN_BIT`）。
  - **libvpx（vpx-vp9）**：VP9 Profile2 8/10-bit（`g_profile=2`、
    `VPX_IMG_FMT_I42016`、`VPX_CODEC_USE_HIGHBITDEPTH`）；链接库无
    `CONFIG_VP9_HIGHBITDEPTH` 时 10-bit 请求 `UNSUPPORTED`。
  - **libvpx（vpx-vp8）**：VP8 只有 8-bit 4:2:0；10-bit 请求在 create 期
    `UNSUPPORTED`，输入只接受 YUV420P。
  - **VAAPI（hevc）**：HEVC Main/Main10 8/10-bit（P010 surface/VAImage，
    打包 VPS/SPS 位深字段）；驱动无 Main10 编码入口时 `UNSUPPORTED`，
    链继续。
  - **NVENC（hevc/av1）**：HEVC Main/Main10 与 AV1 Main 8/10-bit；
    `NV_ENC_CAPS_SUPPORT_10BIT_ENCODE` 为 0 时 `UNSUPPORTED`
    （P600 实测 HEVC 10-bit=1、H.264 10-bit=0、无 AV1 编码器；
    RTX 5090 实测 AV1 Main 8/10-bit，TD-32 已关闭）。
  - x264 与 H.264 10-bit 不在契约：h264 的 10-bit 创建整体
    `UNSUPPORTED`。
  - **x264/x265 来自可选 GPL 插件**（`ucodec-26x`）。未安装插件
    （或 ABI 不匹配）时，h264/hevc 的软件编码槽不可用：硬件不可用且
    允许软回退的创建返回 `UNSUPPORTED`，`get_path_reason()` 注明
    `ucodec-26x`；已安装时行为与内置引擎一致。插件是显式安装选择，
    加载它使组合进程成为 GPL-3.0-or-later。
- 8-bit 会话拒绝 P010/YUV420P10；10-bit 会话拒绝 YUV420P/NV12。

### GPL 插件发现与应用侧下载（P0-4）

库只负责发现和上报，**不做网络下载/安装**。搜索顺序：

1. `UCODEC_PLUGIN_PATH`（冒号分隔，显式覆盖）
2. `$XDG_DATA_HOME/ucodec/plugins`（未设置时
   `$HOME/.local/share/ucodec/plugins`；按 XDG 规范忽略相对路径）
3. `<dir-of-libucodec>/ucodec/plugins`（安装布局）
4. `<dir-of-libucodec>/plugins`（构建树）

应用可按下述流程做下载/更新 UI：

```c
ucodec_plugin_info info;
if (ucodec_plugin_query("x264", &info) == UCODEC_OK && !info.loaded) {
    /* 用 info.package / info.module 走应用自己的下载或包管理器；
     * 安装完成后刷新并重试 create。 */
    ucodec_plugin_rescan();
    retry_encoder_create();
}
```

- `ucodec_plugin_query(engine_id, &info)`：已知插件引擎返回 `OK`
  （`loaded=0` 表示未安装）；未知 id 返回 `UNSUPPORTED`；NULL 参数
  `INVALID_ARG`。字符串由库持有，进程生命周期内有效；`loaded_path`
  仅在已加载时非 NULL。
- `ucodec_plugin_rescan()`：重新扫描目录。新安装的插件无需重启即可
  生效；已加载的 id 不会被替换（插件更新在下次进程生效）。
- `ucodec_plugin_set_missing_cb(cb, user)`：插件引擎缺失时在调用
  create 的线程上通知；回调不持有库锁，**不得重入 create**，应调度
  下载后再 `ucodec_plugin_rescan()` 并重试。传 NULL 清除。
- 插件加载会使组合进程成为 GPL-3.0-or-later；是否安装/加载由应用
  或用户显式决定。库不校验发行版签名，包管理器/应用负责来源与完整性。


### DMA-BUF 输入

`encode_dmabuf` 当前仅 VAAPI 会话支持：8-bit 会话收 `DRM_FORMAT_NV12`，
10-bit 会话收 `DRM_FORMAT_P010`（二者都是 2 plane 半平面形）；要求
`plane_count==2`、所有 plane 共享同一 fd、尺寸与会话一致。成功时零拷贝
导入；格式与会话位深不匹配/多 object → `UNSUPPORTED`；结构坏输入 →
`INVALID_ARG`；导入失败 →
`UCODEC_ERR_DMABUF`。SW/NVENC 返回 `UNSUPPORTED`，不隐式下载。

### 关键帧请求（P1-1）

`ucodec_encoder_request_keyframe(enc)` 是加性 API（不改任何结构/签名，
SOVERSION 0）：每次调用**排队一个强制 IDR**，在下一次
`encode_ram`/`encode_dmabuf` 提交时消费；两次调用 = 接下来两帧各一个
IDR。提交被引擎拒绝（参数/尺寸错误等）时请求不消费，留给下一次成功提交。
NULL/已销毁/非法句柄 → `INVALID_ARG`；引擎没有该开关时
`UNSUPPORTED`（原因进日志；当前编码引擎均实现，该分支是后续引擎槽的
诚实兜底）。会话 API 单线程，勿与 encode/destroy 并发。

语义是**提交序承诺**：被请求的那一帧编码为 IDR。低延迟（无 B）会话里
x264/x265/vpx-vp8/vpx-vp9 的下一个回调包就是它；SVT-AV1 保留自己的 PPCS 流水线
（preset 10 实测约 2 帧延迟），key 仍落在目标帧的包位。录屏（B 帧/前视）
会话里重排窗口内已提交的包仍先交付，IDR 出现在目标帧自己的包位
（`pts` 不变）。`dts` 单调性与 `low_latency=1 ⇒ dts==pts` 恒等式都不因
强制 IDR 改变。

引擎实现：x264 `X264_TYPE_IDR`、x265 `X265_TYPE_IDR`、libvpx
`VPX_EFLAG_FORCE_KF`（低延迟会话同时显式 `g_lag_in_frames=0`；默认 25
会让实时会话也缓冲，P1-1 实测）、NVENC `NV_ENC_PIC_FLAG_FORCEIDR`、
VA h264/hevc 自写 IDR 切片头（frame_num/POC/RPS 重置，参数集随 IDR
重发）。SVT-AV1 1.7 的会话级 `force_key_frames` 只允许 RA+CRF/CQP、
单帧 `pic_type` 被忽略，引擎用**会话重启**实现（先 EOS 排空旧会话，
再新开会话，首帧即 key）。

### 动态码率（P1-2）

`ucodec_encoder_set_bitrate(enc, bps)` 是加性 API（不改结构/签名，
SOVERSION 0）；`bps` 取 1..2147483647 bits/s（每个引擎的 RC 字段都能精确
承载）。新目标从**下一次提交**开始生效，已提交的帧仍按旧目标编码；帧
尺寸/fps/GOP、会话对象与 `get_path()` 都不变。NULL/已销毁/非法句柄或
越界 `bps` → `INVALID_ARG`；引擎没有该开关 → `UNSUPPORTED`（当前 7 个
编码引擎全部实现，作为后续引擎槽的诚实兜底）。会话 API 单线程。

- **原地改参**：libvpx `vpx_codec_enc_config_set`（pts/DPB 连续，不强制
  关键帧）；NVENC `nvEncReconfigureEncoder`（`resetEncoder=0`、
  `forceIDR=0`，提交 FIFO 与 dts 算术不动）；VA h264/hevc 每帧重发
  `VAEncMiscParameterRateControl`/HRD 缓冲（下一帧即生效；H.264 打包
  SPS 的 level 随下一个 IDR 更新）。
- **会话重启**：x264/x265/SVT-AV1 的库不支持运行期 ABR 改目标——实测
  2026-11-25 `x264_encoder_reconfig`、`x265_encoder_reconfig`、
  `svt_av1_enc_set_parameter` 都返回成功却不改变输出（x264 上游 reconfig
  只覆盖 VBV/CBR 与 CRF；x265 无 VBV 时 `reconfigureRC()` 不更新目标；
  SVT 的 set_parameter 是 init 前参数）。引擎在下一次提交时先把旧会话
  排空（缓冲包按提交序交给回调），再用新目标重开会话；该帧作为新会话
  首帧编码为**关键帧**，RC 状态重置。不丢帧，`dts` 单调，
  `low_latency=1` 仍 `dts==pts`。重启请求在被实际执行时失败（下一次
  encode）→ 该次 encode 返回 `SW_FAILED`；原地改参失败 →
  `set_bitrate` 返回 `HW_FAILED`/`SW_FAILED`（NVENC/libvpx 恢复旧目标
  后返回）。

### 软件编码调参（P1-7 / P1-8）

`ucodec_encoder_set_sw_tuning(enc, const ucodec_sw_tuning*)` 是加性 API
（新的函数与结构，SOVERSION 0 不变），给直调软件编码器一个**按会话**覆盖
编码档位、线程预算、内存形状与码率控制缓冲的入口：

```c
enum {
    UCODEC_SW_TUNING_PRESET    = 1u << 0,
    UCODEC_SW_TUNING_THREADS   = 1u << 1,
    UCODEC_SW_TUNING_LOOKAHEAD = 1u << 2,
    UCODEC_SW_TUNING_BFRAMES   = 1u << 3,
    UCODEC_SW_TUNING_VBV       = 1u << 4    /* P1-8 */
};
typedef struct {
    uint32_t fields;    /* 哪些成员是本次请求（UCODEC_SW_TUNING_*） */
    const char* preset; /* 引擎预设名                          */
    int threads;        /* 线程上限 0..256；0=引擎默认           */
    int lookahead;      /* 前视帧 0..250；0=关闭                 */
    int bframes;        /* B 帧 0..16；0=关闭                    */
    int vbv_ms;         /* VBV 缓冲时长 1..10000 ms（P1-8）      */
} ucodec_sw_tuning;
```

**`fields` 决定语义**：只有置位的成员生效；零初始化（`{0}`）等于“什么都
不改”并返回 `OK`。填了值却忘置位、置了位却没有合法值（比如 `PRESET` 位 +
`NULL`）、或带了未知位，都是 `INVALID_ARG`——宁可报错，也不静默调成别的
形状。例：

```c
ucodec_sw_tuning t = {.fields = UCODEC_SW_TUNING_THREADS |
                                UCODEC_SW_TUNING_LOOKAHEAD,
                      .threads = 4, .lookahead = 10};
```

（`0` 是个合法请求值（关闭前视/B 帧），因此它也必须显式置位；不置位就是
“不请求这个字段”。）

**引擎与旋钮**（请求里含有该引擎没有的旋钮 → 整个请求 `UNSUPPORTED`，
什么都不改）：

| 引擎 | `preset` | `threads` | `lookahead` | `bframes` | `vbv_ms` |
|---|---|---|---|---|---|
| x264 | 预设名（`ultrafast`..`placebo`） | 帧线程 | `rc-lookahead` | `i_bframe` | ✔ |
| x265 | 预设名 | 帧线程 | `rc-lookahead` | `bframes` | ✔ |
| SVT-AV1 | `enc_mode`，十进制 `"0"`..`"13"` | `logical_processors` | ✘ | ✘ | ✘（1.7 无 VBV 旋钮） |
| libvpx VP9 | `cpu-used`，十进制 `"0"`..`"8"` | `g_threads` | `g_lag_in_frames` | ✘（`0` 视作成立：VP9 无 B 帧） | ✔ |
| libvpx VP8 | `cpu-used`，十进制 `"0"`..`"8"` | `g_threads` | `g_lag_in_frames` | ✘（`0` 视作成立：VP8 无 B 帧） | ✔ |

**码率控制（P1-8）**：`low_latency=1` 的会话是 **CBR**（x264/x265 的
公共 API 没有 CBR 枚举，CBR 形状 = ABR + VBV 且峰值率等于目标；libvpx
用 `VPX_CBR`、SVT-AV1 用 `SVT_AV1_RC_MODE_CBR`），默认缓冲 1 秒；
`low_latency=0`（录屏）会话保持 **VBR/ABR**，默认无 VBV，`vbv_ms` 给它
加一个缓冲上限（只压缩摆幅，不把码率钉死）。缓冲按**时长**表达：P1-2
改目标时引擎按新目标重算 kbit 字段，1 秒模型保持。SVT-AV1 1.7 在 1.5.0
移除了 `vbv_bufsize`，`vbv_ms` 请求在该引擎上整单 `UNSUPPORTED`。
VBV 不增加帧延迟：低延迟契约（无 B、`dts==pts`）不变。

- SVT-AV1 的预测结构由 `pred_structure` + `hierarchical_levels` 固定，
  `look_ahead_distance` 压到 mini-GOP 以下会改变编码形状而不是只换质量
  （1080p preset 6，当时的默认：默认/32/40 帧前视 23 fps，≤20 帧 13 fps
  且工具集不同），所以两者都不作为旋钮暴露。低延迟会话本来就无前视、
  无 B：在这类会话上请求 `lookahead=0`/`bframes=0` 视作成立。
- **`threads` 是上限**：引擎用不完时按自己的上限钳制而不是拒绝（x264
  128、x265 16；x265 的 `encoder_open` 对 >16 直接返回 NULL）。
- **录屏档位的默认形状**（`low_latency=0` 且软件引擎）内存有界：
  - x264 用 `veryfast`，前视固定 10 帧，帧线程按帧池预算（400 MiB、每
    线程约 8 个常驻全尺寸帧）反推：4K 落在 4 个帧线程，实测常驻 ~0.9 GB；
    改动前的 `medium` + 40 帧前视 + 自动线程（16 核上 24 个帧线程）在 4K
    稳定在 ~3 GB。1080p 约 0.35 GB。
  - x265 从它自己的自动帧线程数出发，再被同一帧池预算封顶（16 核上自动
    为 4）：交错 A/B 实测 1080p 录屏 42 → 62 fps，4K 11.5 → 16 fps，每多
    一个帧线程约多 8 个常驻帧。
  - SVT-AV1 录屏默认 `enc_mode 9`：1080p 在 4 个逻辑处理器上
    实测 53–62 fps、峰值 RSS 1.4–1.5 GB，满足 1080p30 实时；旧的
    preset 6 只有 14–17 fps。preset 10 更快但同码率低约 1 dB。4K 各档
    都低于实时（preset 9 约 11.5 fps / 3.9 GB）。
  - SVT-AV1 录屏最多 4 个 `logical_processors`：吞吐在 4 之后不再增长，
    内存却按每 4 个处理器成阶上跳（1080p preset 6 旧默认、移动画面：
    16 个 12.9 fps / 2.5 GB，4 个 12.3 fps / 1.4 GB；4K 峰值
    6.4 GB → 3.6 GB）。
  - libvpx VP9 的内存不随线程变化，保持默认（CPU 数）。
  - `UCODEC_ENC_THREADS` 保留原有的进程级覆盖语义，显式调参优先于它。
- **时机**：必须在第一帧提交前调用（preset/前视/线程要重开库会话，只有
  尚未编码时无损）；之后调用 → `INVALID_ARG` 且不改变任何东西。x264 在
  首帧惰性打开；x265/SVT-AV1/libvpx 在 create 时打开，setter 会重建并
  重开（尚无图像，无损；排队的关键帧请求与待生效码率目标保留）。
- **取值**：`threads` 0..256、`lookahead` 0..250、`bframes` 0..16、`vbv_ms`
  1..10000（只对置位的字段校验），越界或空 preset 字符串 → `INVALID_ARG`；
  引擎不认识的 preset（名字或数值范围）→ `INVALID_ARG`，会话保持原形状。
  `low_latency=1` 的会话契约是无 B、逐帧出包、`dts==pts`：请求
  `lookahead>0`/`bframes>0` → `INVALID_ARG`；x265 上 `threads>1` 同样
  `INVALID_ARG`（x265 帧线程会把当前图像压到后续调用才出包：1080p 零延迟
  会话 2 个帧线程时 240 帧里 0 帧在自己的调用内交付）。x264（zerolatency
  用 sliced 线程）、SVT-AV1 与 libvpx 的任意线程数都不增加延迟。`vbv_ms`
  只改变码率/缓冲，不改变出包时序。
- **引擎范围**：上表四个软件引擎实现；硬件会话（VAAPI/NVENC）回答
  `UNSUPPORTED` 且不改任何东西。被接受的调参随 `EncConfig` 进入 P1-3
  软件重建。会话 API 单线程，勿与 encode/destroy 并发。

### 运行期回退（P1-3）

创建期之外，硬件编码会话在中途失败时也会重建到该 codec 的**软件引擎
槽**（同一有序链的 SW 行，不是临时引擎）。触发条件全部满足才动作：

- 当前 `path` 是 VAAPI/NVENC，且本次 `encode_ram` 返回 `HW_FAILED` 或
  `SW_FAILED`（每次提交都会判断，**首次失败即触发**——编码器是推送
  管线，一帧失败就已经丢了一帧；不像解码那样有“可容忍的坏包”形态）；
- `allow_sw_fallback=1`；每个会话最多重建一次。

**没有丢帧，也没有重复帧**：库包装了包的转发计数，按 `pts` 判断本次
提交的**这一帧**是否已经交付。

| 失败点 | 动作 | 返回值 |
|---|---|---|
| 引擎尚未交付该帧（`HW_FAILED` 且本帧 0 包） | 重建软件会话，**把同一帧提交给新会话**；新会话首帧天然是关键帧 | `UCODEC_OK` |
| 引擎已交付该帧（例如 NVENC 先排空就绪帧、随后 lock 失败） | **不重提**（避免重复帧）；对新会话 `request_keyframe()`，下一帧作为续传关键帧 | `UCODEC_OK` |
| 禁止回退 / 软件槽重建失败 | 不动现有会话，reason 追加说明（`sw fallback denied` / `sw fallback failed: ...`） | 原错误码 |

`get_path()` 变为 `UCODEC_PATH_SW`，`get_path_reason()` 记录
`hw-failed(<engine> @ pts=<P>): <detail> -> sw fallback`——这是路径切换
的**通知通道**（`encode_ram` 返回 `OK` 表示这一帧已经交给编码器；流在
切换处存在不连续，见下）。

**不连续语义（写进契约）**：

- 失败会话内部**已缓冲但尚未交付**的帧随会话一起丢失（坏掉的编码器
  没有排空路径）；录屏形态（B 帧/前视）最多丢一个重排窗口，低延迟
  形态通常为 0。日志与 `path_reason` 都会说明。
- 续传段从**关键帧**开始（重提帧是新会话首帧，或下一帧被强制为 IDR），
  解码器/封装器可在该处重新加入。
- `dts` 在切换前后保持**严格递增**：新软件会话从自己的重排窗口推导
  `dts`（如 x264/x265 录屏为 `pts-2`），可能落在失败会话最后交付的
  `dts` 之下（VA 恒 `dts==pts`）；库对续传段整体加一个常量偏移补足
  差值（日志 `dts bias +N across the path switch`），段内间距不变。
  `low_latency=1` 恒等式仍然成立（偏移恒为 0）。
- 切换时**排队中的关键帧请求**由续传关键帧一并满足（折叠为一个 IDR，
  见「关键帧请求（P1-1）」）；之后的请求照常排队。
- `flush` 不触发回退（失败会话已无帧可编，状态原样返回）；
  **DMA-BUF 输入不触发回退**（软件会话无法导入描述符）：`encode_dmabuf`
  的 `HW_FAILED` 原样返回，reason 追加
  `dmabuf input has no sw fallback` 说明。

测试钩子见 `docs/TESTING.md`：`UCODEC_INJECT_ENCODE_HW_FAIL`,
`UCODEC_INJECT_ENCODE_FAIL_AFTER_OUTPUT`。两者只注入“硬件会话坏了”这一
形状，不改变上面的语义。

### 色彩元数据（P1-6）

`ucodec_encoder_set_color_info(enc, &info)` 是加性 API（不改结构/签名，
SOVERSION 0）。`ucodec_color_info`（`ucodec.h`）使用 H.273 code point 与
SEI 单位，调用方不需要自己换算：

| 字段 | 语义 |
|---|---|
| `primaries` / `transfer` / `matrix` | H.273 `colour_primaries` / `transfer_characteristics` / `matrix_coefficients`，1..255 |
| `range` | 0=limited（`video_full_range_flag=0`），1=full |
| `mastering_display_present` | 非 0 = 携带 HDR10 MDCV |
| `display_primaries_x/y[3]` | API 顺序 **G,B,R**；单位 0.00002（SEI 原值，0..65535） |
| `white_point_x/y` | 同上 |
| `max_luminance` / `min_luminance` | 0.0001 cd/m²（SEI 原值，≥0） |
| `content_light_level_present` | 非 0 = 携带 CLL |
| `max_content_light_level` / `max_pic_average_light_level` | cd/m²，0..65535 |

setter 只接受 H.273 三要素 1..255；getter 还可能返回 `matrix=0`
（identity/GBR）：VP9 `CS_SRGB` 与 AV1 sRGB identity 序列头在码流里就是
这个组合（H.273 matrix 0），解码侧如实上报，编码侧不接受 0（4:2:0 面
没有这种输入）。

- 必须在**首帧提交之前**调用；首帧之后再调 → `INVALID_ARG`（引擎在首帧
  已写参数集/开编码器，改描述只能重启会话，会破坏流连续性）。参数非法
  （三要素越界、`range` 非 0/1、MDCV 色度越界、亮度为负、CLL 越界）→
  `INVALID_ARG`，会话状态不变。同一会话可多次调用（首帧前），最后一次
  生效；上一描述里的 HDR 组若新描述未给，会被清掉（不会残留）。
- `UNSUPPORTED` 表示**当前引擎**承载不了该描述，且保证不部分写入
  （见 `docs/DESIGN-ENGINES.md` 的引擎矩阵）：SDR 三要素 7 个编码引擎全
  支持；HDR10 只有 x265、SVT-AV1、VAAPI h264/hevc 支持。x264（build 160
  无 MDCV/CLL 字段）、libvpx（VP9 头只有 3-bit `color_space` + range）、
  NVENC SDK 12.1（无 mastering/CLL 字段）对 HDR10 返回 `UNSUPPORTED`；
  失败时不会写出 PQ 的 VUI 却没有 MDCV 的“半 HDR”码流。
- 写入位置：h264/hevc 的 SPS VUI `video_signal_type` +
  `colour_description`；HDR10 另写 SEI 137（MDCV）与 144（CLL），与参数集
  一起在 IDR 前发送。AV1 写 sequence header `color_config` 与
  HDR_CLL/HDR_MDCV metadata OBU（定点换算；OBU 内色度顺序 R,G,B 由库
  重排）。VP9 写未压缩头的 `color_space`/`color_range`（枚举映射见
  `DESIGN-ENGINES.md`）。
- 会话运行期回退（P1-3）时描述随 `EncConfig` 进入软件重建会话；若软件槽
  承载不了（如 HDR h264 回退到 x264），重建以 `UNSUPPORTED` 失败、原因进
  `get_path_reason()`，不会静默编出无元数据的续传段。
- 不调用 setter 时所有引擎不写任何色彩 VUI/SEI，编码时序与历史一致；
  VA 会话在驱动支持时会把 `VA_ENC_PACKED_HEADER_RAW_DATA` 声明进配置
  掩码（供首帧前的 setter 使用），没有提交就不会产生任何输出字节。
  `get_path()` 与包时序都不因 set 调用改变。

### 路径与销毁

`get_path()` 返回 VAAPI/NVENC/SW（解码另有 NVDEC）。`get_path_reason()`
记录逐跳决策（`;` 分隔）。`destroy` 幂等；destroy 后调用返回
`INVALID_ARG`。硬件会话中途失败时按「运行期回退（P1-3）」重建到软件
引擎并更新 `get_path()`/`get_path_reason()`；无法恢复时按 `HW_FAILED`
返回，调用方需重建。

## decoder

```c
ucodec_status ucodec_decoder_create(const ucodec_dec_config*, ucodec_decoder**);
ucodec_status ucodec_decoder_decode(ucodec_decoder*, const uint8_t* data,
                                    int size, int64_t pts);
ucodec_status ucodec_decoder_flush(ucodec_decoder*);
void ucodec_decoder_set_ram_cb(ucodec_decoder*,
    void (*)(const ucodec_frame*, void*), void*);
void ucodec_decoder_set_dmabuf_cb(ucodec_decoder*,
    void (*)(const ucodec_dmabuf_frame*, void*), void*);
ucodec_path     ucodec_decoder_get_path(ucodec_decoder*);
const char*     ucodec_decoder_get_path_reason(ucodec_decoder*);
ucodec_status   ucodec_decoder_get_color_info(ucodec_decoder*,
                                              ucodec_color_info*);
ucodec_status   ucodec_decoder_set_threads(ucodec_decoder*, int threads);
void            ucodec_decoder_destroy(ucodec_decoder*);
```

### 配置

| 字段 | 语义 |
|---|---|
| `codec` | 同上 |
| `prefer_hw` | 1=先试硬件；0=软件 |
| `allow_sw_fallback` | 0=禁止软件腿 |
| `max_consecutive_errors` | >0；默认 32 |
| `output` | `UCODEC_OUTPUT_RAM` / `UCODEC_OUTPUT_DMABUF` |
| `packet_format` | `UCODEC_PKTS_ANNEXB`（默认）/ `UCODEC_PKTS_LENGTH_PREFIXED` |
| `extradata/size` | LP+h264/hevc 必填 avcC/hvcC；create 期拷贝；`size > 0` 必须带非 NULL 指针，`size < 0` 拒绝 |
| `render_node` | P1-10 加性字段：VAAPI 节点选择，语义同编码器；NVDEC 忽略；create 期拷贝 |

`output` 是封闭枚举：只接受 `UCODEC_OUTPUT_RAM(0)` /
`UCODEC_OUTPUT_DMABUF(1)`，其它值（含负数）返回 `INVALID_ARG`。

### 尺寸上限（P2-3）

`UCODEC_MAX_DIMENSION`（8192，单位 luma 采样）是公共面的一条硬上限：

- 编码：`width/height` 超过上限 → `create` 返回 `INVALID_ARG`；
- 解码：SPS 声明的编码图（coded picture）任一方向超过上限 → 公共层在
  把包交给引擎之前返回 `UCODEC_ERR_UNSUPPORTED`，`path_reason` 记录
  `... coded picture (limit 8192 per side)`；LP 会话的 avcC/hvcC
  extradata 在 create 期就按同一规则拒绝。流后续若改发合规 SPS，拒绝
  状态清除、解码继续（恶意头没有机会分配 surface）。8192 覆盖 8K
  （7680x4320）与 DCI 8K（8192x4320）。

### 包格式

- 默认：h264/hevc Annex-B 访问单元；vp8/vp9 裸帧序列；av1 low-overhead OBU。
- `UCODEC_PKTS_LENGTH_PREFIXED`：MP4/Matroska 逐样本形式；h264/hevc 在
  公共层经 `Mp4ToAnnexb` 转换并注入 extradata 参数集；vp8/vp9/av1 两模式
  恒等直通。
- LP+h264/hevc 缺 extradata、非法 `packet_format` → `INVALID_ARG`。
- 畸形 extradata：create 可能通过，转换期拒绝 → `INVALID_ARG`（不触发
  错误回退机器）。

### 输出

- RAM：`set_ram_cb`；帧只在回调内有效。
- DMABUF：`set_dmabuf_cb`；VAAPI 与 NVDEC 会话可交付；`prefer_hw=0`
  组合 `INVALID_ARG`；无 SW 跳；硬件链尽返回 `HW_FAILED`/`NO_DEVICE`。
  NVDEC 侧（P1-9）：桌面 NVIDIA 不能把 CUDA 分配导出成 dma-buf
  （`CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED=0`，
  `cuMemGetHandleForAddressRange` 返回 `NOT_SUPPORTED`），库改用
  **线性 GBM dma-buf + EGLImage + CUDA-EGL interop**，解码面经
  `cuMemcpy2D` 做 GPU 侧拷贝（无 DtoH），fd 仍只在回调内有效。
  8-bit 交 NV12；10-bit 交 P010（双倍宽线性 NV12 的等价内存布局，
  NVIDIA GBM 无 10-bit 格式）。该路径在构建期需要 EGL + gbm；缺失时
  create 失败并记录原因，不会降级成 RAM 会话。
- 8-bit 交付 NV12（硬件）/YUV420P（软件）；10-bit 交付 P010（硬件）/
  YUV420P10（软件）。
- 给 DMABUF 会话设 RAM 回调（或反之）不报错但记 warn，回调不会触发。

### 错误与回退

坏包/截断包计数；连续错误达阈值，或最近 32 次中 ≥24 次失败，且允许 SW、
RAM 输出、当前是硬件路径时，重建到该 codec 的软件引擎；`get_path()`
立即反映，reason 留痕。此后应从下一关键帧续传。DMABUF 模式不做在线
切换。

无输出看门狗：硬件会话连续 64 个非 flush 包返回 OK 却没有交付任何帧
（驱动锁死形状）时，同样按健康失败处理——允许 SW 时重建到软件引擎，
reason 为 `no-output-watchdog=64 -> sw fallback`；不允许（或 DMABUF）
时该包返回 `HW_FAILED`，reason 追加 `no-output-watchdog=64 (silent hw)`。
触发包本身已消费，调用方应从下一关键帧续传。

运行期形状续链（P1-4）：引擎在首个参数集/首帧才发现“这个流形状不是我的”
时返回 `UNSUPPORTED`（如 VA 无 Main10、cuvid 拒绝 4:2:2）。若该会话尚未
交付任何帧，库会把此前零输出的包作为前缀重放到链上的下一个引擎，并重试
触发包——续链成功时该次 `decode` 返回 `OK`，`get_path()` 变为新引擎，
`get_path_reason()` 记录逐跳轨迹：`run-unsupported(<engine>): <detail>`、
`chain-continue(<from>-><to>)`、`chain-stopped(...)`、`chain-exhausted`。
候选资格与创建期一致（`allow_sw_fallback=0` 只封软件、DMABUF 无软件跳、
`prefer_hw=0` 跳过硬件）。已交付帧之后再拒（流中途换形状）保持
`UNSUPPORTED` 终态，不重启会话；链尽同样保留原会话并返回 `UNSUPPORTED`。
前缀超过 1 MiB / 64 包时拒绝续链。

### 色彩元数据（P1-6）

`ucodec_decoder_get_color_info(dec, &info)` 是加性 API（SOVERSION 0 不变）。
它**不依赖当前解码引擎**：公共层从输入的基本流包解析色彩描述，因此 P1-3
软硬回退、P1-4 运行期续链都不改变答案。解析面：

- h264/hevc：Annex-B 参数集 VUI 的 `video_signal_type` +
  `colour_description`，以及 SEI 137（mastering display）与 144（content
  light level）；SPS 更新时以最新参数集为准。
- vp9：未压缩帧头的 `color_space`（3-bit）与 `color_range`。
- vp8：暂无 in-band 色彩解析，恒返回 `UNSUPPORTED`（色彩信息取容器
  Colour/Matroska 元素，播放器侧自行传入渲染）。
- av1：sequence header `color_config` 与 HDR_CLL/HDR_MDCV metadata OBU；
  定点值换算回 SEI 单位，OBU 的 R,G,B 顺序重排为 API 的 G,B,R。

返回 `UNSUPPORTED` = 还没看到可解析的色彩描述（首包前，或流里确实没写）；
此时 `info` 不被修改。参数集/帧头不带色彩描述时返回成功 + H.273
“unspecified”（三要素 = 2、range = 0、HDR 组清零），不是错误。VP9 只有
3-bit `color_space` 枚举，库按常见约定映射成完整三元组（见
`DESIGN-ENGINES.md`）；VP9 in-band 没有 PQ/HLG 区分，VP9 HDR 流的权威
色彩信息应在容器（WebM/Matroska `Colour`）。

软件交付面形状门（TD-31）：公开输出面只覆盖 4:2:0 8/10-bit。`vpx-vp8`/
`vpx-vp9`/`dav1d` 只交付 I420（VP8 8-bit；VP9 Profile1/3、AV1 High
profile 的 4:2:2/4:4:4 等在出帧点返回 `UNSUPPORTED`）；H.264 软件腿
（OpenH264）在首个 SPS 拒绝 High10/High422/High444/CAVLC444 及非 8-bit
4:2:0 的 high-family SPS；NVDEC 的 VP9 在首次 decode 按未压缩帧头拒绝
P1/P3。判定是**粘性**的：
后续包与 `flush` 继续返回 `UNSUPPORTED`，不会出现“`OK` + 0 帧”的健康
会话；P1-4 续链落到这些引擎时同样以 `chain-exhausted` 收口。需要
I422/I444 输出属于公共格式面扩展（TECH-DEBT TD-05），当前不支持。

### 线程预算（P1-7）

`ucodec_decoder_set_threads(dec, threads)` 是加性 API（SOVERSION 0 不变），
给软件解码器一个**按会话**的线程上限。必须在**第一个包**（或 flush）之前
调用：引擎在打开时建线程池，setter 用新预算重建当前引擎（尚未解码，无损），
预算进入会话配置。之后调用 → `INVALID_ARG`。NULL/已销毁句柄或 0..256 之外
的值 → `INVALID_ARG`。

| `threads` | 语义 |
|---|---|
| `0` | 引擎默认：libde265 `min(cpu, 4)` 个 worker（P1-7 之前是在调用线程内解码）；dav1d、libvpx 每个 CPU 一个线程。`UCODEC_DEC_THREADS` 进程级覆盖仍对未指定预算的 libde265 会话生效 |
| `1` | 单线程：图像在喂入它的那次调用内解出，没有 worker 线程缓冲——延迟最低的形状 |
| `n` | 至多 `n` 个线程；用不满的引擎按自己的上限钳制（libde265 最多 32 个 worker）而不是拒绝。256 是最宽的引擎上限（dav1d） |

**线程数不改变解码结果**：每个受支持引擎在任意预算下产出逐像素相同的帧
（libde265 在堆确定的前提下 0/1/2/4/8 worker 哈希一致且与 FFmpeg 原生
解码器逐像素相同；dav1d 1/2/4/8/16/auto 一致；libvpx 1/2/4/8/16 一致）。

| 引擎 | 映射 | 线程带来的延迟 |
|---|---|---|
| libde265（hevc） | worker 线程（WPP/任务并行） | 无：图像在各自的 AU 内完成 |
| dav1d（av1） | `n_threads`：`n≥2` 时 dav1d 自行拆成帧线程 + tile 线程 | **有**：帧线程会缓冲最多 `dav1d_get_frame_delay()` 张图（16 线程为 4）。低延迟场景请用 `threads=1` |
| libvpx（vp9） | 解码器 `threads`（tile 级并行） | 无 |
| libvpx（vp8） | 无（单线程） | 无：VP8 没有 tile；frame-parallel 会跨调用移动输出图并破坏逐包 PTS |
| OpenH264、VAAPI、NVDEC | 无旋钮 → `UNSUPPORTED` | — |

预算是**引擎级**属性：硬件会话上回 `UNSUPPORTED` 且不记录，所以这种会话
之后回退到软件引擎（运行期回退/续链）时用的是软件引擎的默认线程数。需要
限定软件解码线程的低延迟场景，请用 `prefer_hw=0` 创建会话后再设置。

OpenH264 2.3.1 的 `DECODER_OPTION_NUM_OF_THREADS` 故意不暴露：该选项只能在
`Initialize()` 之前设置（之后调用 `SetOption` 会 SIGSEGV），且线程解码的
输出不可复现（同一流 4 线程两次运行有 3 帧的 Y 平面块不同），见
`TECH-DEBT.md` TD-33。会话 API 单线程，勿与 decode/destroy 并发。

### PTS 语义

- 输入 `pts` 随包传入，单位由调用方定（约定：**一个单位 = 一个显示帧
  间隔**）。解码器按显示序交付帧。
- 一包一帧（容器常态）：每帧携带该包自己的 `pts`；有 B 帧重排或线程
  延迟也不影响（帧记录的是自己那张画面的显示时间）。
- 一包多显示帧（超帧 / 一包多 AU）时按显示序号续排：
  - VP9 超帧：第 k 个显示帧（k 从 0 起）= 包 `pts + k`；
  - VP9 `show_existing_frame`：重新显示槽内画面，但**占用当前包的显示
    位**，因此携带当前包 `pts + k`，不是被引用画面的原始 PTS
    （vp90-2-10 conformance 向量实测：本规则 0..12；"复用槽内 PTS" 规则
    得到 `0 1 1 3 3 3 6 6 7 9 10 9 10`，重复且尾部回退）；
  - dav1d 一包多帧（多个 temporal unit 一个 buffer）：首帧用包 `pts`，
    后续每帧 +1。
- 一包多可见帧的帧数也受保护：libvpx 解码器每次调用只有一个输出槽，
  会静默丢弃超帧里除最后一帧之外的可见帧，vp9 软解引擎因此先按超帧索引
  自行拆分再逐帧喂入（超帧里所有可见帧都会交付）。
- 已实证：NVDEC（P600 580.173.02，x264/x265 bframes=3，输出 0..N-1 严格
  递增、逐像素与软解一致）、OpenH264（2.3.1，重排后回传画面自身时间戳，
  EOS flush 交付重排尾部）、VP9 VA + libvpx（vp90-2-10 /
  show-existing-frame2 / intra-only 向量，显示序 0..N-1 且逐像素一致）、
  dav1d（多 TU 包首帧包 PTS、后续 +1，另含"一包一帧 PTS 原样"回环）。
- 已知边界：本轮未覆盖 VP9 `show_existing` 与 10-bit 组合的独立向量；
  超帧/多帧规则要求调用方用"帧间隔"作 PTS 单位（容器时间戳照抄即可）。

## frame 与格式

```c
typedef struct { uint8_t* data[4]; int linesize[4]; int format;
                 int width, height; int64_t pts; } ucodec_frame;
```

`ucodec_format_plane_count(fmt)`：YUV420P=3、NV12/NV16/P010=2、
YUV422P/YUV420P10=3、BGRA=1、未知=0。

当前生产/消费的格式：

| 格式 | 生产 | 消费 |
|---|---|---|
| `UCODEC_FMT_YUV420P` | 软解/VA RAM | 软编/硬编 |
| `UCODEC_FMT_NV12` | VA/NV RAM | x264/VA/NV 编码 |
| `UCODEC_FMT_P010` | VA/NV 10-bit | x265/SVT-AV1/libvpx 10-bit 会话（转换）、VA(hevc)/NVENC 10-bit 会话（直通） |
| `UCODEC_FMT_YUV420P10` | 软解 10-bit | x265/SVT-AV1/libvpx 10-bit 会话（直通）、VA(hevc)/NVENC 10-bit 会话（转换） |
| `UCODEC_FMT_BGRA/YUV422P/NV16` | 无 | 无（保留占位枚举；没有引擎接受或产出，传入即 `INVALID_ARG`；数值在 1.0 前保持稳定） |

`ucodec_dmabuf_frame`：per-plane `fd[4]`、`plane_count`、`offset/stride`、
整帧 `drm_format`（DRM_FORMAT_*）、`modifier`、显示宽高、pts。fd 只在
回调内有效，调用方不得 close。VAAPI 导出可能带驱动 modifier（单层
NV12 或 r600 的 R8+GR88 双 layer 已被展平）；NVDEC 导出恒为线性
（`DRM_FORMAT_MOD_LINEAR`）两平面 NV12/P010，plane 1 的 offset 可能
包含 GBM 的高度对齐填充，消费方必须使用描述符里的 offset/stride。

## EGL 辅助（独立 `.so`）

```c
int  ucodec_egl_create_texture_from_dmabuf(EGLDisplay,
    const ucodec_dmabuf_frame*, GLuint* texture, EGLImageKHR* image);
void ucodec_egl_destroy(EGLDisplay, GLuint texture, EGLImageKHR image);
```

整帧单 EGLImage 导入；纹理目标 `GL_TEXTURE_EXTERNAL_OES`（用
`samplerExternalOES` 采样，驱动做 YUV→RGB）。需要当前 GLES2 上下文。
无 modifier 扩展且帧非线性时返回 0（不假装线性）；不做 shader detile。
失败返回 0，不崩溃；destroy 幂等。链接 `-lucodec-egl`（随 `libucodec0`
发布，仍是独立 `.so`）。

## 安装与 find_package

dev 包携带 `lib/cmake/ucodec/{ucodecConfig,ucodecConfigVersion,
ucodecTargets}.cmake`：

```cmake
find_package(ucodec REQUIRED)
target_link_libraries(app PRIVATE ucodec::ucodec)      # 核心
target_link_libraries(app PRIVATE ucodec::ucodec-egl)  # dmabuf 渲染（可选）
```

config 零 `find_dependency`：公共头自包含，真实依赖由 `.so` 的 NEEDED
承载。版本文件 `SameMajorVersion`。

同一 dev 包也安装 pkg-config 文件（P2-1）：

```sh
pkg-config --cflags --libs ucodec        # -I.../include -L... -lucodec
pkg-config --cflags --libs ucodec-egl    # 另加 -lucodec-egl
cc app.c $(pkg-config --cflags --libs ucodec) -o app
```

`.pc` 的 `prefix` 由 `${pcfiledir}` 反推，`cmake --install --prefix` 的
暂存树（以及 DESTDIR 打包）会指向自己的前缀，不依赖配置期路径。
`ucodec-egl.pc` 通过 `Requires: egl glesv2` 带出 EGL/GLES 头路径。

导出面只有公共 C 符号：两个 `.so` 都以隐藏默认可见性编译并带版本脚本，
`nm -D --defined-only` 只应看到 `ucodec_*`（29 个）与
`ucodec_egl_*`（2 个）；内部 C++ 符号不进入动态表（P2-1，
`abi_exports` 门禁逐符号比对）。

## 日志

`UCODEC_LOG=debug|info|warn|error`（默认 info），stderr，格式
`[ucodec][level] file:line: msg`。回退可观测性双通道：`get_path_reason()`
（会话级）与 `UCODEC_LOG=info`（进程级）。

## 已知限制（当前）

- 10-bit 编码由 x265（HEVC）、SVT-AV1（AV1）、libvpx（VP9 Profile2）、
  VAAPI（HEVC Main10）与 NVENC（HEVC Main10 / AV1，按驱动能力位）提供；
  H.264 10-bit、12-bit、4:2:2/4:4:4、场编码、VP9 P1/P3、AV1 P1/P2
  不在能力面。VP8 只有 8-bit 4:2:0，没有 10-bit/其他采样面。
- VP8 复用 libvpx 的 CBR/VBR，但 libvpx VP8 的码率跟踪范围明显窄于
  VP9：320x240 硬内容上 800 kbps 目标的实测约 1.66 Mbps，4 Mbps 目标
  饱和在 1.3–1.8 Mbps（独立直调 `vpx_codec_vp8_cx` 同样复现，属上游
  行为）。`ucodec_encoder_set_bitrate` 的会话语义仍成立（原地改参、
  不丢帧、不换路径），但不要把它当作严格 CBR 传输使用。
- VAAPI VP9/AV1 编码、VAAPI AV1 解码无直调引擎（TECH-DEBT TD-01/02/03）；
  VP8 的 VAAPI/NVDEC 直调引擎也未声明，编解码都走软件 `vpx-vp8`。
- NVDEC DMA-BUF 导出为线性 GBM NV12/P010（P1-9，EGL-CUDA 互操作）；NVDEC
  中途分辨率变化不支持。
- 单帧任一方向超过 `UCODEC_MAX_DIMENSION`（8192 luma 采样）的流被
  `UNSUPPORTED` 拒绝（P2-3，见「尺寸上限」）。
- 编码器运行期回退只落到**软件腿**（重建到同一 codec 行的 SW 引擎），
  不尝试链上的下一个硬件引擎；失败会话缓冲的帧会丢失、产生流不连续
  （见「运行期回退（P1-3）」）。动态码率由 `ucodec_encoder_set_bitrate`
  提供（见上文「动态码率（P1-2）」），无 framerate/RC-mode 重配。
- 色彩元数据由 `ucodec_encoder_set_color_info` / `ucodec_decoder_get_color_info`
  提供（见上文「色彩元数据（P1-6）」）。HDR10（MDCV/CLL）编码只有 x265、
  SVT-AV1、VAAPI h264/hevc 支持；x264/libvpx/NVENC 返回 `UNSUPPORTED`，
  无法产出 HDR10 码流。VP9 只能携带 `color_space` 枚举，不能表达完整的
  原色/传递函数三元组或 in-band HDR 元数据。
- 解码线程预算（`ucodec_decoder_set_threads`）只有 libde265 / dav1d /
  libvpx 实现；OpenH264 与硬件会话（VAAPI/NVDEC）回答 `UNSUPPORTED`
  （见上文「线程预算（P1-7）」）。dav1d 的默认（每 CPU 一线程）会缓冲若干
  张图，最低延迟需显式 `threads=1`。
- AV1 录屏默认 `enc_mode 9`（随机访问结构）：1080p 在 4 个逻辑处理器上
  实测 53–62 fps、峰值 1.4–1.5 GB，可 1080p30 实时；4K 仍非实时（约
  11.5 fps / 3.9 GB），要 4K 实时请走硬件编码。preset 10 更快但同码率
  低约 1 dB；preset 6（旧默认）1080p 只有 14–17 fps。门禁见
  `docs/TESTING.md` 的 `UCODEC_AV1_RECORD_GATE`。
- libde265 1.0.16 在 B 帧时域 MV 预测里读未初始化堆：堆里有回收数据时，
  GOP 尾部的非参考 B 帧会与参考解码不一致（FFmpeg 原生解码器仲裁，
  TECH-DEBT TD-35）。上游 1.1.3 已修复该读取（2026-11-29 复验：两套
  120 帧语料单线程/4 worker 均与 FFmpeg 逐像素一致），发行版升级前
  当前构建仍受影响。库内不改进程的分配器行为。
- 默认构建的 `libucodec.so` 不链 x264/x265；GPL 编码器只在可选的
  `ucodec-26x` 插件中，未安装时对应链位返回 `UNSUPPORTED`。
- `parse/` 已按公开规范重写（P0-5/TD-36），provenance、过程限制与
  验收记录见 `docs/PROVENANCE.md`。
- 解码 PTS 的上述路径偏差。
