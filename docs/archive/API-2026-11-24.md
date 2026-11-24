# ucodec API 参考 (API.md)

公共头：`ucodec/ucodec.h`（C 兼容，`extern "C"` 可选）。所有入口返回
`ucodec_status`，不跨边界抛异常。链接：`-lucodec`。

## 错误码

| 码 | 含义 |
|---|---|
| `UCODEC_OK` | 成功 |
| `UCODEC_ERR_INVALID_ARG` | NULL 参数、非法配置、已销毁/非法句柄 |
| `UCODEC_ERR_NO_DEVICE` | 无可用 GPU 节点且禁止软件回退；或 `output=DMABUF` 且无任何硬件 |
| `UCODEC_ERR_UNSUPPORTED` | 能力真实缺失（不伪造支持），如非 VAAPI 会话的 encode_dmabuf、多 object dma-buf、非 NV12 dmabuf 输入；HEVC 软解不支持的流形状（chroma≠4:2:0 或位深∉{8,10}） |
| `UCODEC_ERR_HW_FAILED` | 硬件路径失败且 `allow_sw_fallback=0`；或硬件会话运行期错误；或 `output=DMABUF` 时硬件链尽（SW 无法承载 DMABUF 输出） |
| `UCODEC_ERR_SW_FAILED` | 软件路径运行期错误（如坏包） |
| `UCODEC_ERR_DMABUF` | DMA-BUF 导入/导出失败（S3+） |
| `UCODEC_ERR_INTERNAL` | 内部错误 |

## probe

```c
ucodec_status ucodec_probe(ucodec_probe_result* out);
const char* ucodec_probe_last_reason(void);
```

每进程一次缓存，且绝不崩溃。能力面是 **per-codec 矩阵**
`codec_caps[] + n_codec_caps`：矩阵恒枚举库内建的全部 codec 行
（0.1.3 起为 `"h264"/"hevc"/"vp9"/"av1"`，即 `*_config.codec` 的
合法取值；矩阵行为随 codec 表增长，调用方按 `n_codec_caps` 迭代），
无硬件机器上各行位全 0（"未验证"，绝不伪造）。每位含义：
`vaapi_enc/vaapi_dec` 由试探码流/帧验证（试编 64x64 灰帧、试解
内嵌码流；HEVC 试探码流为 256x256——NVDEC 拒绝低于其 144x144
硬件最小分辨率的 HEVC 输入）；`nvenc/nvdec` 仅
`-DUCODEC_ENABLE_NVENC=ON` 构建有意义（nvenc 为 256x256 sysmem
NV12 试编、nvdec 为内嵌码流试解），未启用时恒 0 且 reason 记
`nvenc-not-built`。路径级 `has_nvenc/has_nvdec` 是各 codec 行
`nvenc/nvdec` 位的 OR；`has_vaapi` 为 0 时所有 `vaapi_*` 位必为 0。
`render_node` 为选中节点，`va_driver` 为驱动串。`last_reason()`
返回人类可读决策链（静态存储，进程内有效）。

NVENC/NVDEC 试探与 VAAPI 链独立探测（NVIDIA 机器常无 VAAPI 驱动
但有 render 节点），且 **per-codec**：回退链的 NVENC/NVDEC 跳按
本 codec 的矩阵位进/跳过（试探未过的 codec 跳过时留
`nvenc <codec> encode not supported (trial)` 类 reason，不静默）。
0.1.2 起 `ucodec_probe_result` 布局重构（旧四个命名
`has_vaapi_*` 字段退役为矩阵，DESIGN §3.11）。**0.3.0 直调化**：
试探位由直调引擎的真实试编/试解产生（无 libavcodec get_format
中间层），生产 VAAPI 会话与试探走同一条直调路径；无直调引擎的
形状（VAAPI VP9/AV1 编码、VAAPI AV1 解码）如实报 0，链自动落到
NVENC / 软件。缺口与解锁硬件条件见 `TECH-DEBT.md`。

命令行等价物：`ucodec-probe`（JSON 输出，`"codecs"` 数组即矩阵）。

## encoder

```c
/* S7 签名：pts + dts + key（ucodec_packet_cb） */
typedef void (*ucodec_packet_cb)(const uint8_t* data, int size, int64_t pts,
                                 int64_t dts, int key, void* user);
ucodec_status ucodec_encoder_create(const ucodec_enc_config*, ucodec_encoder**);
ucodec_status ucodec_encoder_encode_ram(ucodec_encoder*, const ucodec_frame*,
                                        ucodec_packet_cb, void*);
ucodec_status ucodec_encoder_flush(ucodec_encoder*, ucodec_packet_cb, void*);
ucodec_status ucodec_encoder_encode_dmabuf(...);   /* S4：VAAPI 零拷贝 */
ucodec_path     ucodec_encoder_get_path(ucodec_encoder*);
const char*     ucodec_encoder_get_path_reason(ucodec_encoder*);
void            ucodec_encoder_destroy(ucodec_encoder*);
```

- `enc_config`：`codec`（规范名，同 `ucodec_probe_result
  .codec_caps[].codec`，或其标准容器 tag：`avc1/hvc1/hev1/vp09/av01`
  等别名同被接受）、`width/height/fps`(>0)、
  `bitrate`(bits/s，>0)、`low_latency`(1=远程协助 zerolatency、无 B 帧、
  **dts==pts**；0=录屏默认 medium preset、允许 B 帧)、`prefer_hw`、
  `allow_sw_fallback`。
- 回调约束：`on_packet` 不可为 NULL；`data` 仅在回调内有效；h264/hevc
  输出 Annex-B、vp9 输出裸帧序列、av1 输出 low-overhead OBU（码流封装
  形态是 codec 表行数据，DESIGN §3.12）；**包按解码顺序输出，dts 单调递增**；`pts` 为呈现时间戳
  （与输入帧同单位，fps 配速下即帧序，B 帧下与输出顺序不同）；
  `key` 为编码器的真实关键帧标志（非首包猜测）。`low_latency=1`
  会话恒 `dts==pts`（RA 腿依赖此不变式）。B 帧策略见 DESIGN §3.10：
  SW 录屏 bf=3，NVENC 仅 h264 bf=3（HEVC Pascal 无 B 帧保持 0）；
  **VAAPI 双 codec bf=0**（iHD VCE open 接受 bf 但运行期首 B 帧失败
  ——h264/hevc 同形实证，故不请求）。
- 帧约束：`frame->width/height` 必须等于配置值；格式（软编接受集为
  表行数据）：软编 h264 接受 YUV420P/NV12，hevc/vp9/av1 仅 YUV420P
  （x265/libvpx/SVT 均无 NV12 输入）；VAAPI 路径接受 YUV420P/NV12
  （内部交织为 NV12，要求偶数尺寸）；NVENC 路径同为 YUV420P/NV12
  （内部交织为 NV12 后由驱动注册 sysmem 输入，同样要求偶数尺寸）。
- **encode_dmabuf（S4）**：VAAPI 会话上零拷贝——`ucodec_dmabuf_frame`
  经库内 VAAPI 导入（`vaCreateSurface` 的 DRM_PRIME_2 / DRM_PRIME
  属性）直接成为 VA surface，无任何 hwupload/hwdownload（r600 实测
  逐字节内容一致）。输入约束：
  `drm_format==DRM_FORMAT_NV12`、`plane_count==2`、**所有 plane 共享
  同一个 fd**（VAAPI 单 object 导入；多 object 返回
  `UNSUPPORTED`）、宽高与会话一致；`modifier` 原样透传，
  `DRM_FORMAT_MOD_INVALID` 按线性导入（与无 modifier 扩展时的 EGL
  导入同一假设）。fd 由调用方所有：VA 导入取内核引用，导入后调用方
  关闭 fd 不影响编码。非 VAAPI 会话（SW/NVENC 系统内存直入）返回
  `UNSUPPORTED`——调用方决定是否改走 RAM 编码，**库不隐式下载**；
  结构性坏输入（负 fd/零 stride/尺寸不符）返回 `INVALID_ARG`；
  导入失败返回 `UCODEC_ERR_DMABUF`。
- 路径：`get_path()` 返回 VAAPI/NVENC/SW；硬件优先级为 **VAAPI →
  NVENC → SW**（NVENC 仅在启用构建且 probe 通过时参与）。`allow_sw_fallback=0`
  只禁止最后一跳 SW，VAAPI 失败后仍会尝试 NVENC；全链尽且禁止回退时，
  probe 见到过硬件返回 `HW_FAILED`，否则 `NO_DEVICE`。
- `get_path_reason()` 给出逐跳决策链（`;` 分隔，如
  "no VAAPI device: ...;nvenc-ok" / "hw-ok(/dev/dri/renderD128)" /
  "vaapi session create failed: ...;nvenc session create failed: ... -> sw"）。
- destroy 幂等；destroy 后所有调用返回 `INVALID_ARG`。

## decoder

```c
ucodec_status ucodec_decoder_create(const ucodec_dec_config*, ucodec_decoder**);
ucodec_status ucodec_decoder_decode(ucodec_decoder*, const uint8_t* data,
                                    int size, int64_t pts);
ucodec_status ucodec_decoder_flush(ucodec_decoder*);
void ucodec_decoder_set_ram_cb(ucodec_decoder*,
    void (*)(const ucodec_frame*, void*), void*);
void ucodec_decoder_set_dmabuf_cb(...);           /* S3：DMABUF 会话 */
ucodec_path     ucodec_decoder_get_path(ucodec_decoder*);
const char*     ucodec_decoder_get_path_reason(ucodec_decoder*);
void            ucodec_decoder_destroy(ucodec_decoder*);
```

- 输入按 codec 的码流封装形态（表行数据）：h264/hevc 为 **Annex-B**
  访问单元（一个包一个 AU 或整段均可）、vp9 为裸帧序列、av1 为
  low-overhead OBU（`packet_format=0`，默认）。
- **`packet_format=UCODEC_PKTS_LENGTH_PREFIXED`（0.1.4 落地）**：直接
  吃解复用器的 MP4/Matroska 逐样本包——h264/hevc 由库内表行 bsf
  （`h264/hevc_mp4toannexb`）转换、参数集从 `extradata`（avcC/hvcC，
  该模式下必填，create 期拷贝）注入；vp9/av1 两模式恒等直通（样本本
  就是裸流形态，extradata 可选不消费）。校验：非法 `packet_format` 值
  与 LP+h264/hevc 缺 extradata → `INVALID_ARG`；bsf 对畸形 extradata
  只警告（创建通过）——**转换期拒绝**（包/数据与声明形态不符）返回
  `INVALID_ARG`（延迟配置错，不喂错计数机器、不触发回退升级）。
  一次 `decode()` 调用无论转换出多少 AU 均记一次结果位（密度窗）。
  播放器集成收敛为一次 create：demuxer 报什么 codec tag 传什么、样本
  选 LP + 附 extradata，其余交给 probe 矩阵与回退链。坏包：返回 `*_FAILED` 并计数，两个触发器
  命中任一即在线切换 SW 路径（get_path 立即反映，此后应从下一
  关键帧续传）：① 连续错误达 `max_consecutive_errors`（默认 32）；
  ② **S7 错误密度窗**——最近 32 次解码中 ≥24 次失败（针对被间隔回
  OK 清零而永不触发① 的锁死会话，cuvid 实测 87% 密度，DESIGN §3.9/
  §3.10）；reason 分别留痕 "consecutive-errors=..." /
  "error-density>=24/32"。
- **DMABUF 输出（S3，仅 VAAPI 会话）**：`output=UCODEC_OUTPUT_DMABUF`
  时帧经 `set_dmabuf_cb` 回调（`ucodec_dmabuf_frame`），fd 仅回调内
  有效。语义要点：`prefer_hw=0` 组合直接 `INVALID_ARG`；**没有 SW
  跳**——硬件链尽（无 VAAPI、或 NVDEC 被拒）返回 `HW_FAILED`
  （probe 见过硬件）/`NO_DEVICE`（无硬件），`allow_sw_fallback`
  不参与；连续错误在线切换在此模式禁用（SW 接不住 DMABUF），错误
  持续上报。NVDEC 侧拒绝原因留痕见 DESIGN §3.6。
- RAM 回调帧格式：软解 YUV420P（典型）；VAAPI RAM 模式为显式
  hwdownload 后的 NV12/YUV420P；NVDEC（直调 cuvid）8-bit 直接输出
  NV12、10-bit 输出 P010。**10-bit（0.2.0，E5d；
  NVDEC 面会话 19 补齐）**：VAAPI 直调与 NVDEC 均交付 P010
  （`UCODEC_FMT_P010`，10 bit 在 16-bit 字的高位），软解面为
  `UCODEC_FMT_YUV420P10`（10 bit 在低位、planar）——两者是同一画面
  的不同布局，比较/转换按位移处理。越界深度/色度（12-bit、
  4:2:2/4:4:4）在 hw-first 路径诚实返回 `UNSUPPORTED`；**0.3.2 起
  软件路径同形**：lp 会话从 hvcC（Annex-B extradata 亦可）解析
  VPS/SPS，`chroma_format_idc != 1` 或位深 ∉ {8,10} 时
  `ucodec_decoder_create` 直接返回 `UCODEC_ERR_UNSUPPORTED`；Annex-B
  裸流在首包前拿不到 SPS 时 create 允许成功，但首个 VCL 解码返回
  `UCODEC_ERR_UNSUPPORTED`（参数集缺失为 `SW_FAILED`），原因同时
  追加到 `get_path_reason()`。**不存在“OK + 0 帧”的静默形态**，
  也不再交付 `UCODEC_FMT_NONE` 帧。4:2:0 8/10-bit 的
  YUV420P/YUV420P10 交付路径不变。create 期拒绝按 API 约定不返回
  句柄（原因经 `UCODEC_LOG=warn` 输出同一串）；已创建会话的运行期
  拒绝则可从 `get_path_reason()` 读取。
  `pts` 透传输入包的 pts。
- **EOF/显示序语义（0.3.2）**：`flush` 交付全部待输出帧（含重排
  尾巴），RAM 帧按**显示序**到达、`pts` 单调递增。含 B 帧的 HEVC
  流输入 N 个访问单元得到 N 帧——此前 EOS 时输出队列中的第二帧
  被误释放，表现为 N-1（ten/reg/eight 等有重排尾巴的流；无尾巴的
  loop 流与 H.264/OpenH264 不受影响）。单帧 HEVC 与 10-bit 4:2:0
  同样精确。
- **已知限制（libde265 1.0.16）**：libde265 在部分 B 帧时域 MVP 路径
  会读取未初始化堆。进程内尚未初始化 libva 时（常见软件回退路径）
  输出正确且可复现；若同一进程已创建过 VAAPI 会话，回收堆的脏字节
  可能让个别非参考 B 帧重建漂移。直调 VAAPI 解码不受影响。测试参考
  路径用零填充分配消除该不确定性（TESTING §软件参考确定性）；对
  该库缺陷的根治需上游修复。
- 帧缓冲仅回调内有效；给 DMABUF 会话设 ram 回调（或反之）不报错
  但记 warn，回调永不触发。

## frame 描述与格式

`ucodec_frame.format` 取 `UCODEC_FMT_*`（库内定义，非第三方解码器数值）；
`ucodec_format_plane_count(fmt)` 返回平面数（未知 0）。0.2.0 增补
10-bit 两面（加性 ABI）：`UCODEC_FMT_P010`（2 平面，Y + 交织 UV，
MSB 对齐——VAAPI 交付）与 `UCODEC_FMT_YUV420P10`（3 平面，LSB 对齐
——软解输出与 conformance 参考 yuv）。

`ucodec_dmabuf_frame`（S3 定形）：`fd[4]` 为 per-plane dma-buf fd
（多数导出共享同一 fd，多 object 形态则各持），`plane_count` +
`offset[]`/`stride[]` 描述布局，`drm_format` 为整帧 fourcc
（DRM_FORMAT_NV12/YUV420/BGRA…），`modifier` 为布局修饰
（DRM_FORMAT_MOD_INVALID=未知）。驱动差异（单 layer NV12 vs r600 的
R8+GR88 双 layer）在库内展平，调用方看到统一形态。fd 回调范围内
有效，勿 close。

## EGL 辅助（S3，独立模块 libucodec-egl）

```c
int  ucodec_egl_create_texture_from_dmabuf(EGLDisplay,
    const ucodec_dmabuf_frame*, GLuint* texture, EGLImageKHR* image);
void ucodec_egl_destroy(EGLDisplay, GLuint texture, EGLImageKHR image);
```

链接 `-lucodec-egl`（0.3.1 起随运行时包 libucodec0 发布；仍是独立
`.so`，仅依赖 EGL/GLESv2，与核心库解耦）。整帧单 EGLImage 导入（EGL_EXT_image_dma_buf_import，
modifier 走 EGL_EXT_image_dma_buf_import_modifiers），纹理目标为
**GL_TEXTURE_EXTERNAL_OES**——用 samplerExternalOES 采样，驱动完成
YUV→RGB。要求 dpy 上有当前 GLES2 上下文。显示端无 modifier 扩展
且帧非线性（tiled）时返回 0（不假装线性导入）；不做 shader detile。
失败一律返回 0 不崩溃；destroy 幂等。

**10-bit（P010）**：导入路径按 `ucodec_dmabuf_frame.drm_format` 透传
fourcc，不做格式白名单——`DRM_FORMAT_P010`（VAAPI/NVDEC 直调 10-bit
导出面）与 NV12 同为两平面描述符。会话 19 真机门禁（Intel iHD/Mesa：
12/12 导入 + samplerExternalOES 采样灰度）见 DESIGN-ENGINES §5.15；
无 modifier 通道且非线性时仍诚实返回 0。

## 安装与 find_package（S7）

dev 包（libucodec-dev）携带 CMake package config：
`lib/cmake/ucodec/{ucodecConfig,ucodecConfigVersion,ucodecTargets}.cmake`。

```cmake
find_package(ucodec REQUIRED)   # CONFIG 模式自动命中
target_link_libraries(app PRIVATE ucodec::ucodec)          # 核心
target_link_libraries(app PRIVATE ucodec::ucodec-egl)      # dmabuf 渲染（可选）
```

- 版本文件 `SameMajorVersion` 兼容（同主版本互装）；当前 0.3.2。
- **零 find_dependency**（设计立场）：公共头是自包含 C，真实依赖
  （libva/libdrm、x264/x265/libvpx/dav1d/OpenH264/libde265/SVT-AV1、
  EGL/GLESv2）全部由已装 .so 的 NEEDED 项承载——与
  deb 的 dpkg-shlibdeps 同一立场，消费者无需在 config 时刻复找任何
  传递依赖（E2E `e2e_dev_config` 全闭环把关）。
- NVENC 构建的 deb 版本带 `+nvenc` 后缀（如 `0.3.0+nvenc`）：SONAME
  与默认构建相同（`libucodec.so.0`），但分发物不可混淆；dpkg 版本序
  `0.2.0 < 0.3.0+nvenc`（升级即切换构建形态）。dev 包 Depends 钉
  `libucodec0 (= <含后缀版本>)`。

## 日志

`UCODEC_LOG=debug|info|warn|error`（默认 info；未知值提级 debug），
stderr，格式 `[ucodec][level] file:line: msg`。

| 级别 | 内容 | 典型来源 |
|---|---|---|
| debug | 逐节点 open/vaInitialize 失败细节、VA/驱动错误串展开 | probe 枚举、会话内部错误路径 |
| info | probe 决策链、每跳回退原因、会话路径选定 | probe、encoder/decoder create |
| warn | 配置被拒、禁止回退的失败、hwdownload 丢帧、连续错误在线切换 | 公共 API 入口 |
| error | 软件兜底不可用、句柄误用 | encoder/decoder create、destroy 后调用 |

回退可观测性双通道：`ucodec_*_get_path_reason()`（会话粒度、程序化）
与 `UCODEC_LOG=info`（进程粒度、运维排障），二者文本同源。
