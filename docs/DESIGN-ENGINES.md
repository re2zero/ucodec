# DESIGN-ENGINES：FFmpeg 适配层替换（0.5.x 引擎批次规范）

> 状态：已定（2026-11-21 会话 11，用户拍板四项决策）。
> 范围：解除 libav\* 依赖的引擎抽象与直连路线；**软解引擎从零自研
> （方案 B）明确后置**——抽象层保证该决定兑现时只换引擎行、其余
> 一切不动。历史批次见 DESIGN.md §3.11-§3.13；本文是 0.5.x 的规范
> 输入，与 DESIGN.md 同级、不折叠。

## 0. 定性：FFmpeg 在本库是适配层，不是引擎

全部 libav 接触面 = 11 个文件、约 2.2k 行业务代码。硬件路径上
libavcodec 只是驱动 API 的包装（VAAPI 走 generic hwaccel、
NVENC/cuvid 走 dlopen 驱动库）；真正的编解码在 GPU 驱动里。替换
的对象是包装层，不是编解码器本身。项目历史上 FFmpeg 层的三次
"适配层撒谎"（get_format 静默软解假阳性、原生 `av1` 解码器
hwaccel-only 桩、协商层默认取软格式——DESIGN §3.12）在直调架构里
结构性消失，这是本路线的额外收益，不只是依赖清理。

## 1. 已拍板决策（2026-11-21，勿翻案）

1. **过渡期 libav 残留形态**：SW 解码的 h264/hevc 两个引擎行保留
   FFmpeg 原生解码器（引擎 id `ff-h264`/`ff-hevc`）——无独立上游
   库可直链（openh264 仅 H.264 且规格不及；HEVC 无主流独立解码
   库），这是最小残留。VP9/AV1 SW 解码与全部 SW 编码直链上游
   （E2）。
2. **FFmpeg 适配器的去留**：直连引擎逐位交叉验证完成后，
   FFmpeg 适配器以 `UCODEC_ENABLE_FFENGINE=OFF`（默认关）的
   对照引擎保留一个版本周期，再评估删除。
3. **NVDEC dmabuf**（E1 支线）：cuvidMapVideoFrame + EGL-CUDA
   导出自行实现（~300 行），解锁 DESIGN §3.6 记录的
   libavutil 6.1 无 CUDA→DRM_PRIME 映射死路。
   **E1 评估结论（2026-11-21）**：cuvid 的输出面是解码器内部分配，
   无法直接导出；可行路径 = 解码输出 →（GPU 侧一次拷贝）→
   cuMemCreate 可导出分配 → cuMemExportToShareableHandle →
   EGL import，约 400-600 行且需 EGL-CUDA 消费端配合。**改判 E5**
   （届时 E3 的 dmabuf 机制已就位、VAAPI 直调已完成，可复用同一
   导出层）；E1 直调解码按 RAM 契约交付（与 wrapper 等价）。
4. **probe JSON**：per-engine 明细进 `codecs[]` 数组元素内，顶层
   兼容字段（`has_vaapi` 等）不动（e2e 脚本 grep 依赖）。

## 2. 分层架构

```
ucodec.h（公共 C API，冻结）
────────────────────────────────
encoder.cpp / decoder.cpp   会话状态机、回退链、在线切换、extradata 中继
────────────────────────────────
src/engine/                 L3 引擎契约 + 注册表（E0 落地）
  IEncoderImpl/IDecoderImpl + engine_id()（契约名沿用，见 §3 注）
  EngineDesc 注册行；链 = codec_table 行内引擎 id 有序列表
────────────────────────────────
L2 引擎适配器（一引擎一文件）
  E0：8 个 libav 包装适配器（现 impl 平移挂契约）
  E1+：nvenc/cuvid 直调、x264/x265/vpx/dav1d 直链、
        va 直调（E4 编码 / E5 解码）；未来 d3d11/mft/vt
────────────────────────────────
L1 平台与码流服务（引擎无关，一次实现处处复用）
  parse/（annexb、h264/hevc 参数集解析、av1 OBU、extradata）
  hw/va/（va_device surface 池、va_drmio 导出/导入）
  hw/nv/（nv_dl dlopen 桩——保住"无 CUDA SDK 硬依赖"§3.5 立场）
────────────────────────────────
libva · nvEncodeAPI/libnvcuvid(驱动自带) · x264/x265/libvpx/dav1d
（过渡期另有 libavcodec，仅供 §1 决策 1 的两个引擎行）
```

## 3. 引擎契约与注册表（E0 形态）

**契约名沿用 `IEncoderImpl`/`IDecoderImpl`**——重命名无行为收益，
churn 风险大于价值；契约唯一新增 = `engine_id()`（注册表槽位身份，
链创建时与注册行 id 交叉核对，即表/注册表漂移守卫）。

注册行（`src/engine/engine_registry.{h,cpp}`）：

```cpp
enum class EngineKind { Software, PlatformHw, VendorHw };
enum class EngineGate { Skip, NotSupported, Try };

struct EngineDesc {
    const char* id;            /* "va" "nvenc" "cuvid" "x264" "ff-h264"... */
    EngineKind  kind;
    ucodec_path path;          /* 公共路径位，由引擎派生 */
    EngineVerdict (*enc_gate)(const ProbeDetail&, const ucodec_codec_caps&,
                              const std::string& codec);   /* nullptr=恒 Try */
    EngineVerdict (*dec_gate)(...);
    /* 统一工厂签名：engine_id + 配置 + probe（va 取 render_node）+ reason */
    std::unique_ptr<IEncoderImpl> (*create_encoder)(const char* id, ...);
    std::unique_ptr<IDecoderImpl> (*create_decoder)(const char* id, ...);
    const char* enc_fail_prefix;  /* "vaapi session create failed" 等留痕前缀 */
    const char* dec_fail_prefix;
};
```

**链 = codec_table 行数据**（`enc_engines`/`dec_engines`，有序、
nullptr 结尾、SW 引擎居尾）。状态机迭代行内链；`allow_sw_fallback=0`
从"封末跳"的位置语义升级为**"禁入 kind==Software 的引擎"**——
每 codec 可有自己的链序，跨平台行（`{"d3d11","mft",...}`）零状态机
改动。DMABUF 输出无 SW 跳的规则（§3.6/S3）平移为引擎 kind 判定。

**语义继承**：probe 门控位逐条平移为引擎 gate（含
`UCODEC_FORCE_HW_FAIL` 只作用于 va gate 的既有形状）；reason
字符串保字面（`"hw-ok(<node>)"` / `"nvenc-ok"` / `" -> sw"` /
`"not supported (trial)"` ——单测与 harness 依赖）；hw→hw failover
在 prefer_hw 内、SW 封禁不扩到 hw 跳（S2 决策）不变式保持。

## 4. 引擎清单与链（E0 注册表）

| id | kind | path | E0 底层（libav 包装） | 直连批次 |
|---|---|---|---|---|
| va | PlatformHw | VAAPI | generic hwaccel 解码 + `*_vaapi` 编码 + hwcontext | E4 编码 / E5 解码 |
| nvenc | VendorHw | NVENC | `h264/hevc/vp9/av1_nvenc` | E1 |
| cuvid | VendorHw | NVDEC | `*_cuvid` | E1（含 dmabuf 支线） |
| x264 / x265 / vpx-vp9 / svt-av1 | Software | SW | libx264/libx265/libvpx-vp9/libsvtav1 | E2 |
| ff-h264 / ff-hevc | Software | SW | FFmpeg 原生 h264/hevc 解码 | **保留（决策 1）** |
| vpx-vp9 / dav1d | Software | SW | FFmpeg 原生 vp9 / libdav1d | E2 |

行链（有序 = create 尝试序）：

```
h264: enc {"va","nvenc","x264"}        dec {"va","cuvid","ff-h264"}
hevc: enc {"va","nvenc","x265"}        dec {"va","cuvid","ff-hevc"}
vp9:  enc {"va","nvenc","vpx-vp9"}     dec {"va","cuvid","vpx-vp9"}
av1:  enc {"va","nvenc","svt-av1"}     dec {"va","cuvid","dav1d"}
```

引擎 id 命名**未来的直连引擎**（槽位身份）；E0 底层是过渡包装，
E1/E2/E4/E5 原位换底层、id 与链不动。

## 5. 批次路线（每批独立闭环，双构建开关并存）

| 批 | 内容 | 新增 LOC | 门禁 |
|---|---|---|---|
| **E0** | 契约 + 注册表 + 表驱动链；8 impl 挂契约**底下仍调 libav**；帧/包类型占位 | ~1k | 纯重构：26/26 ×3，行为零变化（reason 字符串逐字面保真） |
| **E1** | NVENC/NVDEC 直调 + `nv_dl` dlopen 桩 | ~2.4k | **nvenc_crossval 达成**：LL/录制（bf=3）码流**逐位一致**、cuvid 解码**逐像素一致**+pts 序列一致（同机同驱动，对照=ff-nvenc/ff-cuvid）；26+1skip/27+1skip 三树 + r600 27/27 |
| **E2** | SW 直链：x264/x265/vpx/dav1d | ~1k | 同上逐位；deb Depends 换链入批 |
| **E3** | `parse/`（annexb+extradata）+ `va_drmio`：bsf 中继与 dmabuf 出入脱离 libavutil | ~2k | **PktsBsfx 双 codec 码流逐位一致**（vs libavcodec bsf 同输入）；B2 语义单测原样绿；r600 真机 dmabuf 全腿（导出/EGL 采样/导入编码回路）28/28 |
| **E4** | VAAPI 编码直调：SPS/PPS 头写入器 + 参数缓冲 + RC；iHD bf=0（§3.10）平移为引擎参数 | ~3k | **已落地（§5.9，会话 13）**：解码回环无损 + probe 双向 + r600/iHD 双机矩阵 |
| **E5** | VAAPI 解码直调（VLD host 层：解析/DPB/slice 参） | ~6-8k | conformance 向量集先行独立门禁 |
| **E6** | 跨平台缝：per-OS 帧形态扩展头（仿 `ucodec_egl.h` 模式）+ d3d11/mft/vt 引擎行 | +4-7k | 各 OS 硬件矩阵；`parse/` 复用是 Windows 腿便宜的前提 |

E0-E5 合计 ~14.5-17.5k 行。每批：三构建门禁（默认 / NVENC+Werror /
ASan）+ 双节点 probe 矩阵 + 直调/FFmpeg 双路径并存交叉验证——
**码流级可逐位对比是双路径并存的红利**，验证强度高于单路径。

**版本节拍（会话 13 起，DESIGN §3.10）**：E4b/E5/E6 起批次一律
patch 增长（0.9.x），次版本号与 1.0.0 只在里程碑收口的刻意决策时
递增（1.0.0 = SONAME/包名翻转保留位）。

## 5.5 E1 实证记录（2026-11-21，P600 + 580.173.02 + SDK 12.1 头）

直调引擎 = libavcodec wrapper 的实证形态复刻（全部实源/实测驱动
结论，不凭记忆写 ABI）：

- **管线模型**：`enableEncodeAsync=0`（异步模式本机被驱动拒：
  "invalid param"；wrapper n6.1 实源同为 0）。EncodePicture 返回
  NEED_MORE_INPUT = 管线缓冲（非错误）、返回 SUCCESS = 此前全部
  pending 已出流 → pending→ready 队列、阻塞锁 doNotWait=0。
  交付序 = 提交序（显示序），dts = 提交 pts FIFO 出队 −
  (frameIntervalP−1)，与 wrapper 在 1/fps 时基下的算术逐位一致。
- **陷阱一**：`nvEncUnlockBitstream` 签名是裸指针（非 lock 结构
  体地址）——传错即驱动内 SEGV。
- **陷阱二**：`hwEncodeStatus` 不可作闸——本驱动对有效输出也报
  NV_ENC_ERR_UNSUPPORTED_DEVICE（独立最小探针实证：码流 ffprobe
  认 High profile）；wrapper 从不读它。
- **陷阱三**：preset 取用必须 Ex 变体；P4+UNDEFINED 被驱动拒——
  wrapper 默认实为 **tune=HIGH_QUALITY**（选项表实源）、profile=
  MAIN。LL 形态 = P1+ULL + CBR，recording = P4+HQ + 默认 VBR +
  set_vbr 初始 QP（P=26/I=18/B=33）。
- **wrapper dressing 复刻**（交叉验证逐位的前提）：MAIN profile
  强制、repeatSPSPPS=1、idrPeriod=gopLength、CBR 缓冲期 SEI、
  图时序 SEI、multiPass=DISABLED、vbvBufferSize=rc_buffer_size
  **原值传递**（libavcodec 字节直入驱动的位域——wrapper 的真实
  行为）。
- **cuvid 直调**：parser 回调宿主纯 plumbing（CodecSpecific 由
  parser 填）；序列回调**返回 surface 数（>1）覆盖 parser DPB**——
  不返回则 CurrPicIdx 越界（DecodePicture/MapVideoFrame 双
  INVALID_VALUE）；创建参数 = wrapper 形态（PreferCUVID、
  surfaces=min+3、显式 display/target rect）；交付显示尺寸
  （display_area 裁切，如 640x360 流跑在 640x368 编码栅格上）。
- **顺手修的公共 bug**：`ucodec_format_plane_count` 对
  NV12/NV16 返回 3，与头契约（"1 packed, 2 NV12, 3 YUV420"）矛盾；
  半平面帧的第三面遍历会读越界（交叉验证测试的堆损坏即此暴露，
  此前靠 libavcodec 帧的数据布局侥幸存活）。修为 2。

## 5.6 E2 实证记录（2026-11-21，x264 0.160 / x265 3.5 / vpx 1.12 / dav1d 1.2.1）

SW 直调 = wrapper 有效形态复刻；本轮最重的发现是 **avctx 量化字段
全为 -1 哨兵**（qmin/qmax/max_qdiff/qcompress/i_quant_factor/
b_quant_factor/refs/keyint_min 实测打印）——wrapper 内的全部条件
解析跳过，有效参数 = preset + bitrate/keyint/bframes 三个直传项。
据此：

- **x264**：param_default + default_preset(veryfast+zerolatency /
  medium) + ABR kbps + keyint/bframes + b_open_gop（**实证：bf>0
  会话 wrapper 有效形态为 closed GOP**，选项串 open_gop=0）+
  fps；**无 vbv**（rc_buffer_size 是 VAAPI/NVENC 会话字段，SW
  wrapper 从不设）；b_annexb 保持 x264 默认 1（NAL 即 Annex-B，逐
  字交付）；flush 循环条件 = **x264_encoder_delayed_frames**（首包
  空判会在 lookahead 缓冲期提前退出）；**open 一次**——双重 open
  （init 急切 + encode 惰性）曾致 6MB/会话泄漏（soak 抓获）。
- **x265**：param_default_preset + ABR kbps + keyint/bframes（经
  param_parse）+ internalCsp=I420 + **VUI/GOP 强制项**（
  bEnableVideoSignalTypePresentFlag=1 无条件、bOpenGOP=1、
  bEnablePsnr=0——**VUI 位在 SPS 里，缺了头就不一致**）+
  frameNumThreads=**1**（通用编码层把未设 thread_count 解析为 1，
  SEI 串实证）+ **logLevel=INFO（日志级别会写进 info SEI 改变码
  流）** + key 判定用输出 NAL 类型集合（含 CRA/BLA，wrapper
  is_keyframe 形态）+ pts/dts 直取 pic_out。
- **dav1d**：settings 全默认（all_layers=0 为 wrapper 选项默认）；
  惰性无 EOS 包——flush = get_picture 排干；包数据自带拷贝 + 释放
  回调（dav1d 可能跨调用持有）。
- **vpx**：enc = config_default + timebase/kbps/kf_max_dist/threads +
  VP8E_SET_CPUUSED(8/4) + deadline realtime/good；dec = threads +
  NULL-decode 排干；img 填充 = wrapper 形态（img_wrap 哑指针 +
  手动 planes/stride）。vp9 编码对照在本发行版 libavcodec 缺席
  （B1 记录）→ crossval 诚实 skip。
- **构建接线**：UCODEC_ENABLE_SWDIRECT + UCODEC_SW_DEPS_PREFIX
  （无 root 的 dpkg-deb -x 抽取树，**dev 包 + 运行时包都要抽**——
  dev 包里的 .so 符号链接悬空，find_library 会落到静态库）；缺依赖
  时链槽透明回退 wrapper（SW 是诚实基线，永不 stub）。
- **交叉验证基础设施**：crossval_util.h 共享（E1/E2 两测试文件）；
  decode_with 按 codec 分喂入模式（Annex-B 切分 vs 整流传入）。

## 5.7 E3 实证记录（2026-11-21）

- **bsf 复刻的字节级细节**：count_or_copy 的起始码三态（包内首个
  NAL 4 字节、参数集 4 字节、其余 **3 字节 = 00000001 的后三字节**）
  ——首版取了前三字节（000000）被 PktsBsfx 当场抓获；hevc 侧每 NAL
  恒 4 字节 + `nalu_size < 2` 拒收；h264 跨包状态机（new_idr/
  sps_seen/pps_seen）+ flush 复位；avcC 悬空（SPS 空表）时 junk
  avcC → length_size=1 → 误帧 → 转换期拒绝（INVALID_ARG）= B2 语义
  的机制链。
- **avctx 字段哨兵惯例的又一例**：libx264.c 顺带发现 wrapper 会话
  qmin=-1 等（§5.6）——所有条件解析都依赖哨兵判定。
- **va_drmio**：libva 2.22 **无公共 vaCreateSurfaces2 符号**——
  vaCreateSurfaces 即全功能 8 参变体；PRIME_2 导入的属性指针必须
  传 **VADRMPRIMESurfaceDescriptor**（逐对象 modifier 在里面；
  VASurfaceAttribExternalBuffers 无 modifier 字段，r600 按错误布局
  读 → 内容错，真机字节回路抓获）；属性必须带
  VA_SURFACE_ATTRIB_SETTABLE；外部缓冲经
  VASurfaceAttribExternalBufferDescriptor 的指针属性传递（union
  双层 value.value.p）；prime2 拒绝时 legacy-PRIME 回退（libavutil
  双路形态）。**导出交付显示尺寸**（非对齐 surface 尺寸）——
  e2e expect-h 360 抓获。
- **旧驱动形态**：r600 导出 = 2 层 R8+GR88 单 object 线性
  （mod=0），vaExportSurfaceHandle 与 libavutil map_to_drm 的
  descriptor 逐字段一致（§3.7 记录的形状）。

## 5.8 E4 部分完成记录（2026-11-22，iHD 24.2.2 + r600 矩阵）

**已落地并验证**：
- `src/hw/va/va_enc_h264.cpp` + `bitwriter.h`：完整会话生命周期
  （vaGetDisplayDRM → vaCreateConfig（**RC 查询回填的是支持掩码，
  config 须选单一模式**，组合掩码被 iHD 拒）→ surface 双池 →
  vaCreateContext）→ NV12 上传（**libva 2.22 无 vaMapImage，经
  image.buf 走通用 vaMapBuffer + vaPutImage**）→ 每帧提交（**缓冲序
  = seq → misc → picture → packed 头 → slice param（FFmpeg 形态；
  picture 参数先行建立编码上下文**））→ vaSyncBuffer（coded buffer
  完成语义，优于 vaSyncSurface(input)）→ VACodedBufferSegment 链
  读回（**`next` 是 void\* 需逐段转型**）。
- **CAVLC bit writer**（u/ue/se/rbsp_trailing/EP 插入）：SPS/PPS/
  slice header 语法经 FFmpeg trace_headers（CBS）逐位验证**全部
  正确**。
- **已排除的陷阱清单**（全部实证）：①`nvEncUnlockBitstream` 类比
  ——VA 侧 Unlock 系列参数各异；②preset 取用必须 Ex 变体；③RC
  掩码回填；④**NAL 头位宽 = 1+2+5**（ref_idc 2 位不是 3 位——
  首版按 3/3/2 切分被 BAD_BITSTREAM 拒）；⑤**se(0) 映射**：spec
  9.1 v=0 → 0（首版 `2|v|-1` 在 v=0 时 uint 下溢写超长码）；
  ⑥**High profile PPS 必有 second_chroma_qp_index_offset**
  （缺位 = CBS 解析失败 → pic_init_qp 垃圾 → 全流 QP 错）；
  ⑦packed header 数据含起始码 + EP 字节（has_emulation_bytes=1）；
  ⑧**缓冲渲染序** = seq → misc → picture → packed（picture 先行）。

**卡点**：驱动产出的 CABAC slice data 与 packed slice header 的
**数据约定**——头语法（CBS 验证）与 vslice 参数（与 wrapper trace
逐字段对齐）均正确，slice data 解码仍错位（非法 intra 模式）。
已做形态矩阵：POC2/POC0、pic_fields 设/不设、deblock 1/0、
direct_spatial、reference_pic_flag 1/2——均未消解。**需要驱动侧
证据**（media-driver 的 slice data 布局要求）或抓取驱动 trace 对比
成功会话的逐字节差异。

**E4b 入口**：flip 一行 dispatch（engine_registry 的 va_enc_create）
+ 上表形态矩阵续查。全部基础设施就绪。（→ 会话 13 攻坚落地，见 §5.9）

## 5.9 E4b 攻坚记录（2026-11-22，E4 落地：iHD 24.2.2/CML 解码回环无损）

会话 12 的"数据约定错位"在会话 13 攻破。**根因 = 两个 bug 叠加**，
单修任何一个都不解除症状（这正是上一会话形态矩阵无法消解的原因）：

- **bug ①（驱动状态位，会话 13 前半修）**：`vpic.pic_fields` 整体
  留零。libva 头注释与 DDI 实源（media_ddi_encode_avc.cpp
  ParsePicParams）证实 iHD 从 pic_fields.bits 配置**熵引擎
  （entropy_coding_mode_flag）、残差变换（transform_8x8）、帧型
  （idr_pic_flag/reference_pic_flag）与 frame_num**——不解析
  packed 头。修复 = 从 packed PPS 语义逐位拷贝（wrapper
  init_sequence_params 同形）+ 每帧 idr/reference/frame_num。实证：
  输出从 86KB/30 帧（CAVLC/4x4 体量）变 229KB（CABAC/8x8 体量），
  解码错误串从 "intra4x4 mode"（CAVLC 路径）变 "intra mode"（CABAC
  路径）——驱动确实消费了这些位。
- **bug ②（根因，PPS 字段序）**：`second_chroma_qp_index_offset`
  写在了 deblocking/constrained/redundant **之前**；spec 7.3.2.2 的
  位置在 more_rbsp 段末尾（transform_8x8、scaling 之后）。错位使
  解码器把我们的 PPS 尾部读成 `transform_8x8=0、scaling_matrix=1`，
  而驱动按 pic_fields 8x8=1 编码 **I_8x8 mb_type**——解码器视其为
  非法 → "illegal intra mode" 于首 MB。**splice 实验定案**：我们的
  slice data 在 wrapper 的 SPS/PPS/头下完美解码（0 错），wrapper 的
  数据在我们的头下失败——数据合法、声明错位。§5.8 的"CBS 语法验证
  通过"是**假阴性**：错位后每个字段恰好落在合法值域（deblock 读到
  second_chroma 的 se(0)、scaling 读到 8x8 位等）。
- **连锁修复（同批，全部实源/实证驱动）**：misc FrameRate 约定 =
  `(den<<16)|num`（iHD DDI 按 low16×100/high12 解算帧率；原
  `fps*1000` 被解读为 30000fps）；ReferenceFrames 全 16 项显式
  INVALID（零初始化的 picture_id=0 是活 surface，会注册成幽灵
  DPB 引用）；surface attrs 补 `VA_SURFACE_ATTRIB_SETTABLE`（E3
  §5.7 同坑复发，flags=0 时驱动忽略 PixFmt/UsageHint）；context
  渲染目标 nrt=0（wrapper 形态，recon 经 picture params 注册）；
  POC 归范 = 2×frame_num（type-2 规范推导，wrapper 同形）；
  vslice.pic_order_cnt_lsb 同步（POC type 2 下无语法意义，取
  wrapper 等效值）。

**黑盒排除矩阵**（全部实测不影响错误形态，下会话勿重做）：
wrapper 形态提交（misc/seq/SPS+PPS 每会话一次）；RC 三态（VBR/
AVBR——wrapper 实际创建的是 AVBR 0x800/CQP）；HRD 有无；上传后
vaSyncSurface；probe 污染（绕过 discovery 的最小进程仍错）；内容
（ffmpeg testsrc 原始 YUV 喂直调仍错）；MP4 复用（annexb 直解仍
错）；slice data 移位 0-4 字节扫描；熵模式对照（PPS+pic_fields 同
切 CAVLC）。另：发行版 libva 2.22 **trace 设施编译被禁**
（LIBVA_TRACE 无文件产出），取证走自建 LD_PRELOAD interposer。

**取证工具（一次性，不入库）**：LD_PRELOAD 版
`vaRenderPicture` interposer（缓冲原文 + 会话/上传/同步调用 +
coded segment size/status dump）、按 `va_enc_h264.h` 布局的逐字段
解码器、NAL/slice header 解析器、绕过 probe 的最小直调进程、
头/数据交换与移位判决脚本。复现结论已固化在本文档，脚本随会话
清理。

**门禁结果（2026-11-22，iHD 24.2.2/CML）**：公共 API 双形状
（LL 320p30、录制 1080p30@110fps）ffmpeg CLI 独立解码 **0 错误**；
五腿矩阵与三构建门禁见会话验证记录。hevc 编码腿保持 wrapper
（§5.8 已注）。

## 6. 风险与验证要点

- **E5 是风险大头**：H.264/HEVC 的 SPS/PPS 解析 + DPB/参考帧管理
  host 化（VLD 模型驱动只吃 slice）。conformance 向量集（JCT-VT 等）
  先行建独立门禁；r600 双 layer / iHD 单 layer 形态差异的实证方法论
  复用（§3.9/§3.12 遗留证据）。
- **quirk 平移台账**：iHD VCE bf=0、NVENC 尺寸下限 256、NVDEC
  HEVC 最小 144、cuvid latch 密度窗（S7）——全部转为引擎参数/闸，
  probe 试探照旧逐引擎实证。
- **license 链可见化**：E2 后 deb Depends 从 libavcodec60 换为直链
  库；GPL 组合问题跟随引擎选择而显式化（x264/x265 GPL、
  dav1d/libvpx BSD）——不再是"发行版 libav 构建意外带入"。
- **`parse/` 的中立性是双重投资**：VAAPI（VA 参数缓冲）与未来
  D3D11VA（DXVA_PicParams_H264 ≈ VAPictureParameterBufferH264）共享
  解析层；同时它就是后置"软解全自研"的前半身（解析半体），执行半体
  （运动补偿/CABAC）才是将来缺的那块。

## 7. 与 DESIGN.md 的关系

本文管引擎时代（0.5.x）；DESIGN.md §1-§5 仍是库定位与既有决策
权威。冲突时以本文为准（仅限引擎/适配层话题），并在 DESIGN.md §3.14
留指针。
