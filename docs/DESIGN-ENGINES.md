# DESIGN-ENGINES：直调引擎契约（0.3.0 完成，原 FFmpeg 适配层替换规范）

> 状态：**已完成（0.3.0，2026-11-24）**——全部链位直调，libav* 依赖、
> 适配代码与对照引擎已删除。本文保留 2026-11-21 的拍板决策与
> E1-E6 批次记录；其中"过渡期保留 ff-h264/ff-hevc"等条款已被
> 0.3.0 收尾取代（见 §5.16）。
> 范围：解除 libav\* 依赖的引擎抽象与直连路线；**软解引擎从零自研
> （方案 B）明确后置**——抽象层保证该决定兑现时只换引擎行、其余
> 一切不动。历史批次见 DESIGN.md §3.11-§3.13；本文是引擎批次的
> 规范输入，与 DESIGN.md 同级、不折叠。

## 0. 定性：FFmpeg 在本库是适配层，不是引擎

全部 libav 接触面 = 11 个文件、约 2.2k 行业务代码。硬件路径上
libavcodec 只是驱动 API 的包装（VAAPI 走 generic hwaccel、
NVENC/cuvid 走 dlopen 驱动库）；真正的编解码在 GPU 驱动里。替换
的对象是包装层，不是编解码器本身。项目历史上 FFmpeg 层的三次
"适配层撒谎"（get_format 静默软解假阳性、原生 `av1` 解码器
hwaccel-only 桩、协商层默认取软格式——DESIGN §3.12）在直调架构里
结构性消失，这是本路线的额外收益，不只是依赖清理。

> 0.3.0 结果：上述 11 个文件与全部 libav* 引用已从构建、运行时
> NEEDED、测试、示例、脚本中移除；直调引擎成为唯一实现。

## 1. 已拍板决策（2026-11-21，勿翻案）

1. **过渡期 libav 残留形态**：SW 解码的 h264/hevc 两个引擎行保留
   FFmpeg 原生解码器（引擎 id `ff-h264`/`ff-hevc`）——无独立上游
   库可直链（openh264 仅 H.264 且规格不及；HEVC 无主流独立解码
   库），这是最小残留。VP9/AV1 SW 解码与全部 SW 编码直链上游
   （E2）。**已由 0.3.0 取代**：h264/hevc 软解槽分别绑定 OpenH264 /
   libde265，`ff-h264`/`ff-hevc` 删除（§5.16）。
2. **FFmpeg 适配器的去留**：直连引擎逐位交叉验证完成后，
   FFmpeg 适配器以 `UCODEC_ENABLE_FFENGINE=OFF`（默认关）的
   对照引擎保留一个版本周期，再评估删除。**已执行**：0.3.0 直接
   删除适配器与开关，未保留对照引擎。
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
  E1-E5 已全部落地：nvenc/cuvid 直调、x264/x265/vpx/dav1d 直链、
  openh264/de265/svt-av1 直链、va 直调（编码 + 解码）；
  无 libav 包装适配器
────────────────────────────────
L1 平台与码流服务（引擎无关，一次实现处处复用）
  parse/（annexb、h264/hevc 参数集解析、av1 OBU、extradata）
  hw/va/（va_device surface 池、va_drmio 导出/导入）
  hw/nv/（nv_dl dlopen 桩——保住"无 CUDA SDK 硬依赖"§3.5 立场）
────────────────────────────────
libva · nvEncodeAPI/libnvcuvid(驱动自带) ·
x264/x265/libvpx/dav1d/OpenH264/libde265/SVT-AV1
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

## 4. 引擎清单与链（0.3.0 定形）

| id | kind | path | 实现（0.3.0） |
|---|---|---|---|
| va | PlatformHw | VAAPI | 直调 `va_enc_h264/hevc` + `va_dec_h264/hevc/vp9` |
| nvenc | VendorHw | NVENC | 直调 NVENC（驱动 SDK dlopen） |
| cuvid | VendorHw | NVDEC | 直调 cuvid（驱动 SDK dlopen） |
| x264 / x265 | Software | SW | 直调 libx264 / libx265 编码 |
| vpx-vp9 | Software | SW | 直调 libvpx VP9 编解 |
| svt-av1 | Software | SW | 直调 SVT-AV1 编码 |
| dav1d | Software | SW | 直调 dav1d AV1 解码 |
| openh264 | Software | SW | 直调 OpenH264 H.264 解码 |
| de265 | Software | SW | 直调 libde265 HEVC 解码 |

行链（有序 = create 尝试序）：

```
h264: enc {"va","nvenc","x264"}        dec {"va","cuvid","openh264"}
hevc: enc {"va","nvenc","x265"}        dec {"va","cuvid","de265"}
vp9:  enc {"nvenc","vpx-vp9"}          dec {"va","cuvid","vpx-vp9"}
av1:  enc {"nvenc","svt-av1"}          dec {"cuvid","dav1d"}
```

引擎 id 即槽位身份，链与注册表在创建期交叉核对。E1-E5 原位换上直调
底层后 id 与链未变；0.3.0 删除 `ff-h264`/`ff-hevc`，h264/hevc 软解槽
分别改绑 openh264/de265（§5.16）。

链里缺席的三条 VAAPI 形状（VP9 编码、AV1 编码、AV1 解码）不是
永久放弃，而是**硬件门槛技术债**：实现落点、解锁硬件与验收门禁
统一登记在 `TECH-DEBT.md`（TD-01/02/03），硬件进入 fleet 前不实现、
不声明能力位。

## 5. 批次路线（每批独立闭环，双构建开关并存）

| 批 | 内容 | 新增 LOC | 门禁 |
|---|---|---|---|
| **E0** | 契约 + 注册表 + 表驱动链；8 impl 挂契约**底下仍调 libav**；帧/包类型占位 | ~1k | 纯重构：26/26 ×3，行为零变化（reason 字符串逐字面保真） |
| **E1** | NVENC/NVDEC 直调 + `nv_dl` dlopen 桩 | ~2.4k | **nvenc_crossval 达成**：LL/录制（bf=3）码流**逐位一致**、cuvid 解码**逐像素一致**+pts 序列一致（同机同驱动，对照=ff-nvenc/ff-cuvid）；26+1skip/27+1skip 三树 + r600 27/27 |
| **E2** | SW 直链：x264/x265/vpx/dav1d | ~1k | 同上逐位；deb Depends 换链入批 |
| **E3** | `parse/`（annexb+extradata）+ `va_drmio`：bsf 中继与 dmabuf 出入脱离 libavutil | ~2k | **PktsBsfx 双 codec 码流逐位一致**（vs libavcodec bsf 同输入）；B2 语义单测原样绿；r600 真机 dmabuf 全腿（导出/EGL 采样/导入编码回路）28/28 |
| **E4** | VAAPI 编码直调：SPS/PPS 头写入器 + 参数缓冲 + RC；iHD bf=0（§3.10）平移为引擎参数 | ~3k | **已落地（§5.9，会话 13）**：解码回环无损 + probe 双向 + r600/iHD 双机矩阵 |
| **E5** | VAAPI 解码直调（VLD host 层：解析/DPB/slice 参） | ~6-8k | **E5a 落地（§5.10，会话 14）**：h264 直调 + probe h264 腿；conformance 139 向量门禁绿（126 过/11 契约排除/1 容量桶/0 败）。**E5b 落地（§5.11，会话 15）**：hevc 直调 + probe hevc 腿翻转。**E5c 落地（§5.12，会话 16）**：vp9 直调 + probe vp9 腿翻转 + av1 评估（不做的决策入档）。**契约放开落地（§5.13，会话 17）**：hevc 子层 PTL + PPS 扩展位级镜像，conformance 翻至 186/188（排除 2 = FFmpeg 同拒）|
| **E5d** | 10-bit 解码面：hevc Main10 + vp9 Profile2（VA Main10/P2 profile + P010 交付面 + `UCODEC_FMT_P010` 公共面） | ~1.5-2k | **落地（§5.14，会话 18，0.2.0）**：两个 10-bit 公开面（P010 / YUV420P10）+ hevc Main10（8/10-bit 双深）+ vp9 Profile2 + 10-bit qmul 表；conformance 15 个 Main 10-profile 向量全部直调逐像素（11×10-bit + 4×8-bit）+ vp92 conformance 向量；NUT×2 尾部顺序精修关闭 §5.13 开口项（r600/P600 诚实 SKIP）。**补齐（§5.15，会话 19，0.2.0）**：EGL P010 导入真机门禁（解码 dmabuf → 同 GPU EGL 导入+采样）+ 直调 NVDEC 10-bit（P016→P010；P600 HEVC Main10 / VP9 P2 逐像素）+ 越界形状 UNSUPPORTED 边界测试 |
| **E6** | 跨平台缝：per-OS 帧形态扩展头（仿 `ucodec_egl.h` 模式）+ d3d11/mft/vt 引擎行 | +4-7k | **Park（§5.13 决策，会话 17）**：fleet 全 Linux、无 d3d11/mft/vt 硬件可实证；立项条件 = 出现目标 OS 硬件或消费方。`parse/` 复用前提已就位 |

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

## 5.10 E5a 记录（2026-11-22，h264 解码直调落地：三机矩阵绿）

**E5 切分**：E5 全量 6-8k 按引擎分批——E5a = h264 VLD host + probe h264
腿 + conformance 门禁（本批）；E5b = hevc（复用 host 框架）→ vp9 →
av1，probe 其余腿随各 codec 直调落地翻转。

**落地内容**：
- `src/parse/bitreader.h`：u/ue/se 位读 + Annex-B NAL 切分（起始码
  三态/尾零归属）+ RBSP 去 EP（零拷贝路径：无 EP 时别名原缓冲）。
- `src/parse/h264_ps.{h,cpp}`：SPS/PPS 全解析（FFmpeg n6.1 h264_ps.c
  镜像）：高档分支 chroma/bit_depth/scaling、VUI 逐位跳过（仅收
  bitstream_restriction/num_reorder）、**无 VUI restriction 时
  reorder 窗按 level MaxDpbMbs 推导**（wrapper 输出延迟形状）、PPS
  终版 scaling lists（无显式 = flat16，VA IQ matrix 直拷）、
  second_chroma 位置（E4 教训兑现：spec 7.3.2.2 末位）。
- `src/parse/h264_slice.{h,cpp}`：切片头全解析（7.3.3）——rplm
  ops、pred_weight_table（**非 B 切片只读 list0**，FFmpeg break 形
  状——首版漏了被 x264 weighted-pred 语料当场抓获）、dec_ref_pic_
  marking（MMCO 全 ops）、slice_data_bit_offset = 8+NAL 头后位偏
  （va.h 契约：驱动去 EP 后计数）。
- `src/parse/h264_dpb.{h,cpp}`：POC 三型推导（ff_h264_init_poc 镜
  像）+ DPB（sliding window/MMCO/参考列表构建与 reorder/缺失帧）+
  输出策略（h264_select_output_frame 镜像：last_pocs 越序启发、
  adaptive reorder 增长、key/mmco 边界截断、recovery 门禁、越序丢
  弃）。**缺帧 = DPB 记账 entry 别名前一参考 surface**（FFmpeg
  hwaccel 的 ff_thread_ref_frame 同形：共享缓冲非内容拷贝），filler
  进 short-ref 但**不出队**（decoded==delivered 的 RA 数学不变）。
  **ready 队列持有语义**：已发射未交付的 entry 不可回收（首版被
  语料门禁抓出 poc 被覆写）。
- `src/hw/va/va_dec_h264.cpp`：VA 会话惰性建（首 SPS 定 profile/池
  形）——VLD entrypoint（Baseline→Main 回退，libva 2.22 弃用
  Baseline profile）、surface 池 ref+10（clamp 16..32）、
  vaBeginPicture→pic/iq 参数→逐切片 slice param+slice data（**原始
  NAL：含 NAL 头字节、EP 保真、无起始码**）→vaEndPicture→按需
  vaSyncSurface→交付。RAM = vaGetImage→staging（NV12、stride 64 对
  齐）；DMABUF = `export_dmabuf_surface`（E3 va_drmio 抽出
  surface 级函数，wrapper 路径同函数委托）。SPS 变更 = 同几何仅换
  结构 / 异几何换池重建。输出策略逐帧即交（held 不堆积）。
- **dispatch**：va_dec_create h264 → 直调（init 恒成功、首包才碰
  设备；失败形状 = 逐包 HW_FAILED 走错误机），hevc/vp9/av1 保持
  wrapper。**probe h264 dec 腿 = 直调 trial**（production 即直调，
  B1 假阳性教训的制度化）；hevc/vp9/av1 试探与全部 enc 试探待 E5b。
- 测试：`test_va_h264_host`（8 用例，无 GPU）+ `test_va_direct`
  （crossval：直调 va 槽 vs ff-h264 软解逐像素+pts；公共 API 回
  环；DMABUF 腿）。

**ABI 实源钉死记录**（FFmpeg n6.1 + iHD media-driver 双侧）：
decode slice_type = spec 枚举 P=0/B=1/I=2（`ff_h264_get_slice_type`
与 media_ddi_decode_avc.cpp `IntraPicFlag==(2)` 互证）；slice 数据
缓冲 = `nal->raw_data/raw_size`（h264dec.c 的 hwaccel 调用点）；
slice_data_bit_offset 按 va.h 原文（EP 去除后计数）；DPB→
ReferenceFrames = short 后 long（fill_vaapi_ReferenceFrames 序），
frame_idx = long_ref ? pic_id : frame_num；iq matrix = PPS 六条 4x4
+ 两条 8x8 luma。

**真机抓获并修复（2026-11-22 当日）**：
- **iHD 多切片拒绝**：逐切片 vaRenderPicture 在 iHD 上多切片帧解码
  异步失败（"internal decoding error"，r600 双形态皆收）。FFmpeg
  issue 形态 = **切片缓冲全部累积、EndPicture 前一次
  vaRenderPicture(slice_buffers, 2*nb_slices)**——按此改写后 iHD
  全形态绿。单切片流两形态等价（此前的单切片语料全部照常通过，
  该坑只被多切片语料踩出——语料矩阵的"多切片"形态正是为这类差异
  而设）。
- **E4 遗留缺口补齐**：直调编码器缺 encode_dmabuf（wrapper 有、
  直调 UNSUPPORTED——Intel 节点 S4 契约回归被 enc_dmabuf_input 抓
  获）。补齐 = E3 prime2/legacy 双路 vaCreateSurfaces 导入 + 喂管
  线，零拷贝，S4 校验语义逐条对齐（负 fd/尺寸不符 INVALID_ARG、
  多 object/非 NV12 UNSUPPORTED）。
- **交付失败升级语义**：解码成功但交付失败（sync/download/export
  失败丢帧）不得静默——连续 8 帧不可交付 → 会话返回 HW_FAILED →
  错误机接管（不静默降级不变式）。
- crossval 语义：直调（NV12）vs ff-h264 软解（YUV420P）= 等价布局
  差，compare_frames 跨格式逐像素（Y 行直接比、UV 去交错比）；
  喂入 = AU 分组（参数集挂随图片），per-NAL 喂入是 wrapper 容忍
  形态、直调契约是整 AU。

**门禁结果（2026-11-22 终版）**：
| 门禁 | 结果 |
|---|---|
| 本机默认 / NVENC+Werror / ASan | **30/30 ×3**（egl 腿 Skip 诚实形状） |
| conformance 139 向量 | passed=126 / contract-excluded=11（场型）/pool_limited=1（MR3：15 ref+密集 gap 触 32 项 DPB 上限——FFmpeg 同顶、回退链接管=设计行为）/failed=0 |
| x264 语料九形态 | 全绿（POC 0/2、CABAC/CAVLC、ref4/b3、多切片、裁剪高度） |
| 远程 r600（UVD）默认 | **30/30**（crossval 逐像素含 NV12↔YUV420P 跨格式） |
| 远程 Intel 节点（iHD 24.2.2/CML） | **27/30**（3 红 = 已知跨设备 EGL 拓扑，与 0.1.9 时代形态一致）；probe h264 dec 腿 = 直调 trial ok；VCE 编码/dmabuf 导入腿全绿 |

**已知限制（与 wrapper 的形状差）**：场编码（PAFF/MBAFF）→ 会话
级 UNSUPPORTED 走回退链；>8-bit/4:2:2/4:4:4 → SPS 拒绝走回退链；
切片跨包续传不支持（AU 原子交付为契约）；SEI recovery point 不解
析（mid-GOP join 直调侧等下一个 IDR，wrapper 侧同形丢帧）；缺帧
concealment = 别名前一参考（wrapper hwaccel 同形共享缓冲）。

**E5b 入口**：hevc 解码直调（VA 会话/池/输出全部就绪，host 层换
hevc 语法：CTB/slice segment/STMVP + VA 解码 hevc 参数缓冲族）→
probe hevc 腿翻转 → vp9（未压缩头解析 + 8 槽 ref 环）→ av1 评估。

## 5.11 E5b 记录（2026-11-22，hevc 解码直调落地：E5a 框架复用）

**落地内容**：
- `src/parse/hevc_ps.{h,cpp}`：VPS（有效性位）/SPS/PPS 全解析（FFmpeg
  n6.1 hevc_ps.c 镜像）：PTL 子层续载位级形状（两旗交错 + 剩余层
  reserved + 逐层 PTL 复读）、ST-RPS 预测形式（SPS 逐项 / 切片
  delta_idx 双形）、LT-RPS MSB 折叠、scaling lists（含 spec 缺省
  矩阵 + 对角扫描）、tiles（uniform spacing 推导）、VUI 逐位跳过
  （含 FFmpeg 的"备用 VUI"检测形状）、SPS 去重（memcmp 语义、相同
  重发不落地、变更落 PPS）、PPS SCC/multilayer/3d 扩展 = Contract
  拒绝（wrapper 接管、conformance 分账）。POC 推导
  （ff_hevc_compute_poc 镜像，pocTid0 种子）。
- `src/parse/hevc_slice.{h,cpp}`：slice segment 头全解析（7.3.6.1
  + hls_slice_header 语义）：dependent 段短头、RPL modification、
  pred weight table（绝对值解析，VA 侧转 delta）、entry points 解析
  （位定位，VA 不传 = wrapper 记录形状）、slice_data_byte_offset =
  (bit_pos+1+7)/8（含 2 字节 NAL 头、EP 去除后、+1 对齐位——
  vaapi_hevc 的 (get_bits_count+1+7)/8 形状）。
- `src/parse/hevc_dpb.{h,cpp}`：DPB[32] + RPS 引擎（五列表
  ST_CURR_BEF/AFT/ST_FOLL/LT_CURR/LT_FOLL）+ bump/output 政策
  （ff_hevc_output_frame 镜像：num_reorder 窗、IRAP no-rasl 先前图
  bump/丢弃、sequence 计数器、seq_output 推进）+ slice rpl 构建
  （cand 拼接顺序 L0: BEF/AFT/LT、L1: AFT/BEF/LT）+ 缺失 RPS 参考
  = 别名前一参考 surface（§5.10 隐瞒策略、invalid sequence 一帧
  生命周期同 FFmpeg unref_missing_refs）。
- `src/hw/va/va_dec_hevc.cpp`：E5a 会话骨架全复用（惰性建、池 =
  max_dec_pic_buffering+10 clamp 8..32、SETTABLE 属性、RAM
  vaGetImage→NV12 staging、DMABUF E3 导出、交付失败升级）。差异
  面：VAProfileHEVCMain（契约 = Main/Main-Still 8-bit 4:2:0 渐进
  单层，其余 UNSUPPORTED 落 wrapper）、pic param 15 项
  ReferenceFrames（DPB 序 + rps_type 位，surface+POC 回查索引）、
  IQ matrix（scaling 启用时发送，PPS 数据优先 SPS 缺省）、切片参数
  累积 + EndPicture 前一次 render（E5a issue 形状）+ 末切片
  LastSliceOfPic 置位（wrapper 的 last_buffer 延迟形状的等价物）、
  dependent 段继承上一独立段解码值（FFmpeg SliceHeader 持久形）、
  EOS/EOB = sequence bump + max_ra 重置、RASL join 跳帧（max_ra
  机制镜像）、entry points 不传（wrapper 记录形状，iHD/r600 由
  conformance 实证裁决）。
- **dispatch**：`va_dec_create` hevc → 直调（init 失败落 wrapper）；
  **probe hevc dec 腿 = 直调 trial**（与 h264 同制度化）。
- 测试：`test_va_hevc_host`（10 用例：合成 VPS/SPS/PPS/切片 writer
  回环 + IP 流/POC 重排窗/缺帧别名/IDR 重置/CRA join RASL 跳帧/
  EOS 语义/SPS 换链/PPS Contract 分账 + x265 语料六形态）；
  `test_va_direct` 增 hevc 三腿（crossval 逐像素 vs ff-hevc、公共
  API 回环、DMABUF 腿）；crossval_util 增 hevc AU 分组器（6-bit
  NAL 类型 + first_slice 探测——h264 版本的 5-bit/first_mb 探测
  在 hevc 上是错的，此为 E5b 实证抓获的第三处 h264 形状残留）。

**ABI 实源钉死记录**（FFmpeg n6.1 vaapi_hevc.c + hevc_refs.c）：
slice 数据缓冲 = 原始 NAL（2 字节 NAL 头含、EP 保真、无起始码）；
ReferenceFrames[15] 按 DPB 数组序填（当前图排除——SCC 契约外），
flags = RPS 类别位（BEFORE 0x10/AFTER 0x20/LT 0x40）+ 长期参考位
0x8；切片 RefPicList 存 ReferenceFrames 索引（surface+POC 匹配，
0xFF 无效）；pred weight 全 delta 形（值 - 1<<denom），I 切片或无
加权时全零；st_rps_bits = 切片级 ST-RPS 位宽（SSP 索引形态为 0）；
pic_param 的 RapPicFlag/IdrPicFlag/IntraPicFlag 取首切片 NAL 类型
（IS_IRAP = [16..22]）；num_entry_point_offsets wrapper 恒 0。
**首版抓获**：parse_slice_header 与调用方双重解析 NAL 头（吃掉
16 个 payload 位）——调用方越过 2 字节头后传入，解析器不再复读；
split_annexb 的 5-bit 类型字段对 hevc 无效，适配层/harness 一律
(byte0>>1)&0x3f 本地推导；slice_data_byte_offset 首版漏加 2 字节
头的 16 位（FFmpeg GetBitContext 从 NAL 头起算）→ iHD 全帧
"internal decoding error"，+16 修正后消除；**emit 持有权 bug**：
非参考帧（仅 OUTPUT 标志）emit 时 unref_pic 释放了 slot 而该
entry 还在 ready 队列待交付 → 每 mini-GOP 丢一帧（wrapper 侧是
av_frame_ref 持 surface 后再丢 DPB 标志）——修为 held entry 持有
slot、frame_rps 尾部跳过 held（E5a "ready 队列持有语义"教训的
hevc 形复发，被 Intel 真机 crossval 抓获；本机 host harness 因
pts 是图片序数而无法暴露此差异——真机逐像素+pts 门禁的必要性
再证）。DPB 诊断走 UCODEC_HEVC_DPB_DBG 门控打印（源内取证工具，
与 §5.9 的 LD_PRELOAD interposer 同立场）。

**契约排除**（会话级 UNSUPPORTED 落 wrapper，同 E5a 形状）：
Main10/12/REXT/SCC（profile_idc、bit_depth、扩展标记三层闸）；
4:2:2/4:4:4 与 separate_colour_plane；隔行（PTL 源标记）；
max_sub_layers>1（时间子层）；多 layer（nuh_layer_id!=0 NAL 跳过
= FFmpeg 形状，流面仍按单层解）。tiles/WPP 保持（pic param 传
tile 几何，entry points 不传，真机 conformance 裁决）。

**已知限制**：CRA 之后 IDR 已出现过时 FFmpeg 同形不解 RASL 跳帧
（max_ra 已被 IDR 钉为 INT_MIN——FFmpeg 原语义，非偏差）；缺帧
concealment = 别名前一参考（§5.10 政策延续）；切片跨包续传不支持
（AU 原子交付契约延续）。

**E5c 入口**：vp9（未压缩头解析 + 8 槽 ref 环，无参数集家族——
host 形状与 h264/hevc 不同族）→ av1 评估；probe vp9/av1 腿随各
codec 直调翻转。

## 5.12 E5c 记录（2026-11-23，vp9 解码直调落地：无参数集家族）

**落地内容**：
- `src/parse/vp9_frame.{h,cpp}`：未压缩帧头全解析（FFmpeg n6.1
  vp9.c decode_frame_header 镜像：frame marker/profile 三位形状、
  show_existing 早退、kf sync 0x498342、inter found_ref 链从槽位取
  尺寸、loopfilter deltas + 缺省 {1,0,-1,-1} 携带、量化 s(4)/s(8)
  反号序、segmentation（7 tree probs + 3 pred probs、present 位缺省
  255、feat 携带）、tile info min/max 推导、decode012 = {0:0,10:1,
  11:2}）；seg 参数推导（qmul = dc/ac qlookup、lflvl 六格推导，钳位
  = av_clip_uintp2 形状——负中间值钳 0 而非回绕）；帧定界 =
  vp9_superframe_split_bsf 镜像（marker 0xc0-0df 尾字节 + 头部回
  显 + 尺寸场），**普通包 = 整包一帧**（VP9 帧带内不可自定界：末
  tile 尺寸从不在流内、尾 tile 吃到缓冲尾——IVF 剥壳拼接流带内切
  不开的实证：帧1 带内推算 191B 而真实 5745B）。
- `src/parse/vp9_refs.{h,cpp}`：8 槽刷新环（FFmpeg VP9SharedContext
  refs[] 镜像）：refreshrefmask 逐槽换新 + 未遮槽携带，invisible
  帧同刷新（alt-ref 机制本身）；槽按 **引用计数** 持有（kf 一次刷
  新把同一表面放进多槽——首版单持有计数在 slot0 换新时把仍被槽
  1-7 引用的表面放回池，解码跑进 GOLDEN/ALT 内容：f2 局部 ±1 漂移
  （x≥256 一条 SB 边界带）、f3+ 链式崩塌，被 hw-vs-sw crossval 抓
  获；真机逐像素门禁的必要性三证）；alloc 初始引用在 refresh 后
  由 adapter 释放（mask 漏掉的帧交付后即回池）。
- `src/hw/va/va_dec_vp9.cpp`：E5a/E5b 会话骨架全复用（惰性建、
  NV12 staging、DMABUF E3 导出、交付失败升级）。差异面：
  VAProfileVP9Profile0 + VLD（契约 = Profile0 8-bit 4:2:0，其余
  UNSUPPORTED 落 wrapper；iHD 能力 = Profile0/2 VLD，Profile1/3 不
  报）；**压缩头与 tile 数据驱动自解**（pic param 只传
  frame_header_length_in_bytes（u8，未压缩头 ≤255B 守卫）+
  first_partition_size；iHD BSD 对象从 UncompressedHeaderLength 偏
  移读 partition 0 起——slice data 缓冲 = 整帧从第一字节起，
  BSBytesInBuffer = 帧全长）；**每帧恰一个 slice data + 一个 slice
  param**（iHD DDI 忽略多余的）；mcomp_filter_type = FFmpeg
  `filtermode ^ (filtermode <= 1)`（VA 值 = libvpx INTERP_FILTER
  编号；**缺省必须是 FILTER_8TAP_SMOOTH=0**——kf 不读 filter 场，
  SWITCHABLE 缺省使 iHD 解码状态 INCOMPLETE、vaSyncSurface 恒
  HW_BUSY，pic-param shim 逐字节 diff 定位的一字节差异）；seg 特征
  推导进 VASliceParameterBufferVP9.seg_param[8]（禁用时仅 [0] 有
  效）。几何变更 = 会话重建（refs 空 → 包错走错误机）。
- **dispatch**：`va_dec_create` vp9 → 直调（失败落 wrapper）；
  **probe vp9 dec 腿 = 直调 trial**（制度化延续）。h264/hevc/vp9
  三 codec 的 va 槽与 probe 腿全直调。
- 测试：`test_va_vp9_host`（10 用例：合成头 writer 回环 + 槽刷新
  语义/超帧切分/坏索引拒绝/seg 推导 + libvpx 语料六形态（default/
  altref/tiles2/lossless/er/odd_size——altref 语料实证 libvpx 为每
  个 invisible alt-ref 发 show_existing，交付数 = 编码帧数）+
  conformance 向量门禁）；`test_va_direct` 增 vp9 三腿（crossval
  逐像素 vs ff-vp9 六形态、公共 API 回环、DMABUF）；crossval_util
  增 vp9 IVF 逐块喂入（容器给帧界）。

**conformance 门禁（FATE vp9-test-vectors，2026-11-23）**：
passed=226 / failed=0（2028 帧，quantizer 64 形、sharpness 7、size
矩阵 ~130、resize、lf_deltas、show-existing×2、segkey、
segmentation×3、intra-only、tiling、vp91/92/93 全 profile 头——host
层语法解析一次全绿）。向量暂存 ~/work/e5-conformance-vp9（.webm 经
EBML 剥 SimpleBlock→IVF；ffmpeg -c copy 对部分向量失效——
vp90-2-16-intra-only 的 webm 直接 remux 产空文件，按 ffprobe 包位
置切包重建）；测试经 UCODEC_VP9_CONFORMANCE_DIR 挂接。

**ABI 实源钉死记录**（FFmpeg n6.1 vaapi_vp9.c + iHD
media_ddi_decode_vp9.cpp + codechal_decode_vp9.cpp）：slice data =
整帧（含未压缩头）；frame_header_length_in_bytes 为 u8（真实头 ~30B
上限余量大）；压缩头（partition 0，布尔编码）由驱动自解——host 不
需要 range decoder；seg_param[8] 的 qmul/lflvl 是 host 推导产物
（量化表查 dc/ac qlookup）；mcomp XOR 映射逐位验证（wrapper 侧
0x248b pic_fields 逐字段对照）。**捕获工具**：UCODEC_VP9_DBG 门控
打印 pic/slice param 十六进制原文（与 §5.9 interposer 同立场）——
与 wrapper 同流对照一次定位 mcomp 一字节差。

**当日抓获（勿重做）**：① mcomp 缺省（SWITCHABLE→iHD 恒
HW_BUSY，表面实际 Synced——vaQuerySurfaceStatus=0x4 与
vaSyncSurface=HW_BUSY 并存的驱动形状）；② seg 参数未推导（
seg_param 全零 = 驱动拿 q=0 解码）；③ 槽引用计数单持有形态
（GOLDEN/ALT 表面被复用覆盖）；④ alloc 初始引用泄漏（每帧泄一个
表面，18 帧后池耗尽——正确性修复后由包错暴露）。

**av1 评估（§5 批次表收尾项，决策入档）**：**不做 host**。VA av1
硬位本 fleet 全 0（CML UHD630 无 AV1 解码单元、r600/CAICOS 无、
P600 无 VA——vaQueryConfigProfiles 实证），dav1d 已直链（E2），
AV1 的 va 链槽 = wrapper（其 libav 原生解码器本就是 hwaccel-only
桩、会诚实失败走回退链）；等 fleet 出现 AV1 硬件（DG2/RDNA2+）
再按 E5c 形状立项（~2-3k 行，OBU 解析 + film grain 契约面）。
probe av1 腿维持 wrapper trial（B1 形状不变）。

**已知限制**：10/12-bit（Profile2/3，iHD 有能力位）未放开——
契约 = Profile0 8-bit，NV12 交付面；scalable/SVC（超帧多帧 + 帧
间参考扩展）与 profile1 4:4:4 落 wrapper；几何变更走会话重建，
重建期引用空缺按包错走错误机（wrapper 侧为在线重建，形状差）。

**验证矩阵（2026-11-23 终版）**：
| 门禁 | 结果 |
|---|---|
| 本机默认 / NVENC+Werror / ASan | **32/32 ×3**（串行；egl Skip 诚实形状）|
| conformance 226 向量（FATE vp9-test-vectors） | passed=226 / failed=0 |
| libvpx 语料六形态 crossval | 逐像素 + pts 全绿（Intel iHD 真机） |
| 远程 r600（UVD） | **32/32**（vp9 crossval 腿诚实 SKIP——CAICOS 无 VP9） |
| 远程 Intel（iHD 24.2.2/CML） | **32/32 形状**（并行 3 负载红串行复跑全绿；probe vp9 直调 trial ok；三腿真跑全绿） |
| cpack 0.2.0 三包 | SONAME .so.0 不变、包名 libucodec0 不变 |

## 5.13 契约放开记录（2026-11-23，hevc 多层 PTL + PPS 扩展位级镜像，0.2.0）

**评估数据（会话开场实证，勿重扫）**：188 向量 SPS 位级扫描（FFmpeg
decode_profile_tier_level 精确镜像的 python 走读）= Main 138 / "0"
（profile_idc=0 经 compat 位解析）14 / Main10 12 / RExt 7 / Main-Still
1 / 5×SCC-类 1；**max_sub_layers>1 = 15 个**（BUMPING/NUT×2/RPS_C×2/
RPS_D×2/SLPPLP×2/TSCL×2/VPSID×2/Main_422_10_RExt×2——13 个 Main 档
全部已在 host 门禁通过，只被会话级 `max_sub_layers==1` 闸挡在
wrapper）；wrapper 参考行为实测：**PS_A_VIDYO_3 FFmpeg 干净解码 25
帧**、MVHEVCS_A 48 帧（带 "missing picture" 警告的多视 AU 形状）、
EXT_A/TSUNEQBD FFmpeg 同拒。

**落地内容**：
- `src/parse/hevc_ps.cpp` 三件镜像（FFmpeg n6.1 hevc_ps.c）：
  **pps_multilayer_extension**（poc_reset/infer_scaling_list/
  num_ref_loc_offsets（对 `vps_max_layers-1` 校验——VPS 现记录
  vps_max_layers，原"validity only"扩展一字段）/缩放偏移循环/
  colour_mapping_table + octants 递归）、**pps_3d_extension**
  （dlts 表 + delta_dlt 位形，av_log2 形状 = 32-clz）、
  **pps_scc_extension**（curr_pic_ref/ACT qp 偏移 [-12,12) 校验/
  palette initializers（≤128、bit depth 对表）/mv_resolution u2 +
  intra_boundary u1 尾）；**SPS SCC 位形修复**——原解析漏读
  `sps_curr_pic_ref_enabled_flag` 首位（palette_mode 顶位错读，与
  E5b "range ext 多写 1 flag" 同族的位形残留），补读 + 记录。
- **PPS 尾 overread = FFmpeg 形状（warn + keep）**。实证链：PS_A 的
  PPS 四扩展位全置 1 且 profile=Main——FFmpeg 在 Main 上不解析
  range 扩展（`profile_idc >= 4 &&` 短路），multilayer 从错位读起
  吃到缓冲尾 **"Overread PPS by 8 bits" 仅警告不拒**（hevc_ps.c
  尾部 `get_bits_left<0 → warn`，SPS 同位置是
  `AVERROR_INVALIDDATA` 拒绝——两类参数集不对称）；trace_headers
  （CBS）对同一 PPS 自身也解析失败（"Failed to read unit 2"）——
  畸形扩展块的鲁棒性向量，wrapper 能解，直调必须同形。截断处置 =
  扩展解析器逐段 `overread → abandon + keep`（值校验仍拒：ACT
  偏移越界/palette 深度不符/nref 超界/list 长度 >5/sao scale 超
  位深），PPS 尾 `bits_left<0 → ULOG_WARN + keep`。前缀字段
  （切片头相关）不受扩展段截断影响，切片解析不失步。
- `src/hw/va/va_dec_hevc.cpp` 契约面两处：**子层放开**
  （`max_sub_layers==1` 条款删除，PTL 子层续载/池尺寸
  `[max_sub_layers-1]` 本就位）；**PPS 载荷闸** `pps_in_contract`
  （curr_pic_ref/infer_scaling_list/num_ref_loc_offsets>0/
  colour_mapping/3d dlts 任一实载荷 → UNSUPPORTED 落 wrapper）——
  闸**载荷不是标志位**（no-op 载荷的 PS_A 直调，真缩放/SCC 语义
  的 wrapper 接管）；SPS 级扩展标记闸维持（MVHEVCS 的 SPS 带
  range 扩展标记 → wrapper，与 wrapper 的多视警告形状同宿）。
- 测试：`test_va_hevc_host` +3（PPS 扩展载荷解析四形状含
  all-flags、截断载荷保留 + 尾位落 curr_pic_ref 的 FFmpeg 形状、
  SPS SCC curr_pic_ref 位形回归）；`test_va_direct` 增
  **ConformanceFlipVectors**（14 翻转向量直调 vs ff-hevc 逐像素
  +pts；会话闸路由 wrapper 的如实报告不计败——UNSUPPORTED 与
  HW 失败分账）。

**当日抓获（勿重做）**：① SPS SCC 少读 curr_pic_ref 位（本会话
第二处位形残留，conformance 无向量能抓——SCC 向量全在排除面，靠
位级走读对照 FFmpeg 发现）；② pps_scc 尾部漏读 mv_resolution u2 +
intra u1（同一次走读抓获）；③ PPS overread 语义差（0 位越界我们
也警/拒，FFmpeg `get_bits_left<0` 才警且不拒）——PS_A 翻转的根因
不是扩展解析器本身而是尾部闸；④ 手写 PPS 测试两次位错（漏
header_ext/漏 4 个 flag 位）——合成 writer 测试的位数对账靠解析器
自证（flags 记录值断言）兜住。

**真机抓获（Intel crossval 首轮，全部实修）**：⑤ **参数集重发鲁
棒性形状**——直调解码器把 PS 拒绝判整包失败（HW_FAILED），而
FFmpeg 是逐 NAL 错误（warn+继续，后续重发的参数集恢复）；
RPS_C_ericsson_5（PPS 先于 SPS 到达）当场抓获。修 = PS 拒绝改
warn+跳过 NAL（引用缺失集的切片仍走自己的 "missing PS" 失败路）；
⑥ **max_ra 重锚形状**——FFmpeg 在每个 IDR/BLA 首切片重置
max_ra=INT_MAX（hls_slice_header 内）+ SPS 切换重置（set_sps），
我们只有 EOS 复位；NUT_A_ericsson×2（多 CRA/BLA join + 时间子层
+ 参数集重发）当场抓获（36 vs 34 帧：应被 RASL 窗跳过的 2 帧
被启动）。修 = IDR/BLA 首切片 + SPS 切换两处重锚。修后 34/34。
⑦ 测试自伤：翻转向量测试的 DecConfig 忘设 codec 名 → va_dec_create
兜底 create_vaapi_decoder 对未知 codec 名空 desc 行解引用段错误
（引擎级 API 误用的护栏缺口）——测试补 codec 名 + vaapi_decoder
init 加 unknown-codec 守卫。

**开口项（E5d 前的 DPB 精修）**：NUT_A_ericsson×2 交付内容等价
（34/34 帧、按 pts 排序逐像素一致）但**尾部交付顺序差**（重排窗
在子层 RASL join + 缺失参考尾段的微语义，direct 第 30 帧交付
AU-35 vs wrapper AU-32）。测试按 content-equality 断言（排序后
逐像素）+ 本项记录，不静默。E5d 立项时与 10-bit 同批精修。

**验证矩阵（2026-11-23 终版）**：
| 门禁 | 结果 |
|---|---|
| hevc conformance 188 向量 | **passed=186 / excluded=2 / failed=0**（EXT_A×2 + TSUNEQBD = FFmpeg 同拒；PS_A_VIDYO_3 + MVHEVCS×4 翻转） |
| 本机默认 / NVENC+Werror / ASan | 见会话记录 |
| 翻转向量 Intel 真机 crossval | **compared=5 逐像素+pts 全绿**（BUMPING 49 帧 / RPS_C×2 40 帧 / RPS_D×2 68 帧）+ order_pending=2 内容等价（NUT×2）+ wrapper_routed=7（PS_A 载荷闸 + SLPPLP/TSCL/VPSID×6 SPS 扩展标记闸，如实报告） |

**10-bit 决策（Main10 / VP9 Profile2，独立评估后立项 E5d）**：
**做**。① fleet 硬位：Intel CML UHD630 iHD 的 VAProfileHEVCMain10
与 VAProfileVP9Profile2 VLD 都报（§5.12 实证记录在案）；② 内容价
值：HEVC 10-bit 是主流消费形态，当前直调面把它整体留在 wrapper
（de-FFmpeg 终态在 10-bit 内容上不成立）；③ 成本可控：会话/池/
staging/DMABUF 基建全就位，新增面 = profile 闸第二腿 +
VAProfileHEVCMain10/VP9Profile2 config + P010 surface/staging +
`UCODEC_FMT_P010` 公共面（加性 ABI，0.x 窗口）+ P010↔yuv420p10le
跨格式比较器；④ 免费门禁：conformance 自带 12 个 Main10 向量
（DBLK_A_MAIN10/WPP_*_MAIN10/WP_MAIN10 等）当前 host 通过、会话
落 wrapper——E5d 落地即翻真机门禁。规模 ~1.5-2k（双 codec）。
r600/P600 诚实 SKIP 形状。**下会话立项实施**。

**E6 决策（跨平台缝，Park）**：**不立项，条件明确的 park**。fleet
全 Linux、无 d3d11/mft/vt 硬件可跑任何实证门禁（诚实证据纪律下
无法验收）；`parse/` 中立层与 per-OS 扩展头模式（ucodec_egl.h 形
状）作为前提已就位。**立项条件**：出现目标 OS 硬件/CI 或消费方产
品需求，届时按 §5 表 E6 行（+4-7k）与 E5c 同形状立项。

## 5.14 10-bit 解码面落地（2026-11-23，hevc Main10 + vp9 Profile2，0.2.0）

**范围与公共面**：两个 10-bit 面以加性 ABI 进入 0.x 窗口—
`UCODEC_FMT_P010`（2 平面 Y+交织 UV、10 bit 在高位；VAAPI 直调交付
面）与 `UCODEC_FMT_YUV420P10`（3 平面、10 bit 在低位；软解输出面，
也是 conformance 参考 yuv 的形态）。`ucodec_format_plane_count`
同步（2/3）；FFmpeg 映射补 `AV_PIX_FMT_P010`/`YUV420P10` 双向。软解
10-bit 此前恒报 `UCODEC_FMT_NONE`（无面可报），本批一并补上。

**落地内容**：
- `src/hw/va/va_stage.h`（新）：按位深选 `(VA_RT_FORMAT_YUV420_10,
  VA_FOURCC_P010)` vs `(YUV420, NV12)`、`vaQueryImageFormats` 匹配
  四cc 后 `vaCreateImage/vaGetImage` 下载、P010 双平面拷贝
  （luma row = 2w bytes、chroma row = 2w bytes 交织）。hevc/vp9 共享。
- **hevc Main10**：契约第二腿 `profile_idc==2 && bit_depth∈{8,10}`
  （Main 10 profile 规范允许 8-bit 内容——fleet conformance 自带 4 个
  这种向量，ffprobe 报 "Main 10"+yuv420p）：VA config 按声明 profile
  选 `VAProfileHEVCMain10`（FFmpeg avctx->profile 形状），surface 格式
  按实际位深选；session 重建条件加 SPS 位深/profile 变化；驱动
  profile 缺失（`vaQueryConfigProfiles`）→ UNSUPPORTED 诚实下传。
- **vp9 Profile2**：契约 `(profile 0 && bpp 8) || (profile 2 && bpp
  10)`，12-bit 面外；`VAProfileVP9Profile2` config + P010 surface；
  pic param `profile/bit_depth` 改用解析值（原硬编码 0/8，
  FFmpeg vaapi_vp9 是 `.profile = h->h.profile, .bit_depth =
  h->h.bpp`）；**10-bit 量化表**：qmul 推导此前只有 8-bit 行，
  Profile2 加 `vp9_qlookup10.h`（FFmpeg `ff_vp9_{dc,ac}_qlookup`
  行 1/2 逐字，脚本转录防手误），derive 按 bpp 选行（bpp_index
  形状）。
- **比较器**（tests/unit/crossval_util.h）：同格式按布局算行字节
  （P010 双平面 2w、YUV420P10 planar 2w/w）；新跨格式分支
  **P010↔YUV420P10**（16-bit 采样右移 6 + UV 解交织）；顺带修正
  NV12/NV16 同行字节数（原 generic 分支 plane1 取 w/2，NV12↔NV12
  未走过）。
- **DMABUF**：iHD 对 P010 的 `vaExportSurfaceHandle(SEPARATE_LAYERS)`
  形状 = **两 layer R16 + GR1616**（非单层 P010，与 NV12 的
  R8+GR88 同族）；format.cpp 展平加该组合 → `DRM_FORMAT_P010`。
  Mesa 的单层 P010 走既有单 layer 直通。
- **DPB 开口项关闭（§5.13）**：NUT_A_ericsson×2 尾部交付顺序差的
  根因 = `HevcDpb::drain()` 末尾的 `stable_sort(ready_, by poc)`——
  FFmpeg EOF drain 是 **sequence 优先、序内 min-POC**（seq_output
  追 seq_decode），不是全局 POC 序。删排序后 NUT×2 严格逐像素+
  次序一致（34/34），changeover 测试里 order_pending 机制随之删除。

**当日抓获（全部实源/真机定位）**：
① **progressive_source_flag=0 误闸**：整个 Main10 conformance 集
   PTL 的 general_progressive_source_flag 全 0（unspecified；
  interlaced=0）。旧契约 `progressive_source_flag &&` 一票否决 →
  **SLPPLP/TSCL/VPSID×6 的 wrapper 路由被误记为 "SPS 扩展标记闸"**
  （§5.13 记录修正）：实际它们无扩展标记，是渐进标志闸。修 = 仅
  `!interlaced_source_flag` 拒（HEVC 画面是 frame、VA context 本就
  VA_PROGRESSIVE，FFmpeg 对 hwaccel 两标志皆不看）。修后这 6 个
  向量直调逐像素（33/33、73/73），翻转向量集 13 compared + 1
  routed。
② **drain 全局按 POC 排序**（见上）——seq 优先才是 FFmpeg 形状。
③ **iHD P010 导出是 R16+GR1616 两 layer**——原展平逻辑按
  "unsupported drm layer combination: ' 2'" 拒绝（E5d 首轮抓）。
④ **vaGetImage(P010)**：iHD `DdiMedia_GetImage` 同格式直拷、
  CreateImage 按 fourcc→GMM 走 P010 双平面（pitch 单位字节）；
  镜像格式用 `vaQueryImageFormats` 匹配（bits_per_pixel 驱动自报）。
⑤ **Main 10 profile 的 8-bit 流**（AMP/AMVP/STRUCT_B_Samsung_6 等
  4 个）：SPS profile_idc=2、深度 8——契约必须按位深选 surface，
  按 profile 选 config，两者解耦。
⑥ **远程 SWDIRECT 环境缺口**（会话 17 重建遗留）：Intel 节点的
  ~/ucodec-s7/build 未找到 x264/x265/vpx/dav1d dev 文件 →
  `UCODEC_WITH_SWDIRECT` 未定义 → **ff-vp9 对比引擎缺席**，E5c vp9
  crossval 腿在该节点一直诚实 SKIP（矩阵未暴露）。修 =
  `apt-get download lib{vpx,x264,x265,dav1d}-dev` + `dpkg-deb -x`
  到 `~/sw-deps`，cmake `-DUCODEC_SW_DEPS_PREFIX=$HOME/sw-deps`
  （CMakeLists 既有逃生口）。修后 ff-vp9 回位，vp9 P2 三形态逐像素。

**验证矩阵（2026-11-23 终版）**：
| 门禁 | 结果 |
|---|---|
| hevc conformance Main 10-profile | **15/15 直调逐像素**（11×10-bit：DBLK×2/INITQP/WP×2/WPP×6；4×8-bit 声明；TSUNEQBD 仍 SPS 拒=FFmpeg 同拒） |
| hevc 翻转向量集 | **compared=13 wrapper_routed=1**（PS_A 的实载荷 PPS 闸；NUT×2 严格次序+POC 逐像素，开口项关闭） |
| 10-bit crossval 语料（Intel iHD） | hevc Main10 四形态（default/b4_ref4/wpp_off/crop_h）逐像素（P010↔yuv420p10le）+ DMABUF 腿 `DRM_FORMAT_P010`；vp9 P2 三形态（default/altref/tiles2）+ DMABUF 腿；vp92-2-20-10bit-yuv420 conformance 向量 |
| vp9 host | SegDerivationTenBitQmulRow（dc[1][100]=369 / ac[1][100]=441，8-bit 行 93/112 不变） |
| 本机三树 | 默认 32/32、NVENC+Werror 32/32（e2e_ra -j4 并行偶红、串行绿=既有桌面负载类）、ASan 32/32 |
| 远程 r600（CAICOS） | **32/32**（10-bit 腿全部诚实 SKIP：无 HEVC/VP9 解码单元） |
| 远程 Intel（iHD 24.2.2/CML） | **29/32**（3 红 = S8 已知跨设备 EGL 拓扑三件套，串行同红——DISPLAY 在 r600 侧，与 E5b/会话 17 同形） |

**开口项/边界**：① **已关闭（§5.15）**：EGL P010 导入经
`EglImport.DecodedDmabufP010AndNv12OnDecodeGpu` 真机验证并固化；
② wrapper（VAAPI hwaccel）RAM 面的 10-bit 交付依赖 FFmpeg 的
sw_format 选择（iHD 上 P010，确认路径已映射）；若某驱动只暴露
I010，wrapper 面会报 `UCODEC_FMT_YUV420P10` 之外的 NONE——胃口留待
有该硬件的节点；③ vp9 Profile2 12-bit 与 hevc Main 4:2:2/4:4:4
10-bit 维持面外（无 fleet 内容，UNSUPPORTED 诚实下传；边界测试
见 §5.15）。

## 5.15 10-bit 面补齐与边界收口（2026-11-23，会话 19，0.2.0）

**背景**：§5.14 只落了 VAAPI 直调面。本次对着 HANDOFF 开口项逐条
复核，关闭两个可验证缺口，并给越界形状补齐可执行的边界门禁。

**EGL P010（§5.14 开口①关闭）**：
- `ucodec_egl` 本是 fourcc 透传（不做格式白名单），P010 的两平面
  描述符与 NV12 同形；此前未验证的表层原因是 fleet 的 GBM 不能分配
  NV12/P010（两节点 `gbm_bo_create` 均 EINVAL，旧 `GbmNv12Roundtrip`
  实际长期 SKIP），深层原因是 X 主 GPU 与 decode GPU 跨设备。
- 新门禁 `EglImport.DecodedDmabufP010AndNv12OnDecodeGpu`：公共 API
  `output=DMABUF` 直调解码灰度流（vp9 8-bit 与 P2 10-bit）→ 回调内
  `ucodec_egl_create_texture_from_dmabuf` → EGL 设备平台
  （`EGL_PLATFORM_DEVICE_EXT` + `EGL_DRM_RENDER_NODE_FILE_EXT` 匹配
  `UCODEC_RENDER_NODE`，绕开 X 的 GPU 选择）→ samplerExternalOES 渲染
  到 FBO → 采样中心像素。
- 证据（Intel iHD 24.2.2 / Mesa 24.3）：P010
  `fourcc=P010 planes=2 mod=0x100000000000002`（i915 Y-tile）
  **12/12 导入成功**，采样 RGBA(127,128,127)；NV12 对照 12/12、
  RGBA(128,128,128)。无 Profile2 会话的驱动诚实 SKIP（合规门禁仍在
  `va_direct_crossval`）。

**NVDEC 10-bit（E1 的 "until a P010 output format lands" 收口）**：
- `cuvid_direct` 原 `on_sequence` 对 `bit_depth_luma_minus8 != 0`
  直接拒。现契约 = 4:2:0 8/10-bit（12-bit 与非 420 继续诚实拒）；
  10-bit 选 `cudaVideoSurfaceFormat_P016`——头文件注释即 "16-bit
  semi-planar, 10-bit 时 6 LSB 为 0"（高位对齐，与 P010 公共面同
  布局），下载后交付 `UCODEC_FMT_P010`。
- 证据（P600 / 580.173.02）：`CuvidCrossval.Hevc10DecodePixelExact`
  （x265 Main10 10 帧）与 `Vp9Profile2DecodePixelExact`（libvpx P2
  10 帧）均对 `ff-hevc`/`ff-vp9` 软解**逐像素一致**（P010↔YUV420P10
  跨格式分支）。
- **当日抓获**：cuvid 的显示回调是显示序（像素按序号与参考一致），
  但 `disp->timestamp` 按喂入包（解码序）标注——FFmpeg 自家
  `ff-cuvid` wrapper 同形（合成语料 pts 均 0..9）。故门禁语料取
  `bframes=0`，避免把“显示序帧 + 解码序时间戳”与原生解码器的
  “显示序帧 + 显示序 pts”混为一谈；8-bit 既有行为不动
  （`ulMaxDisplayDelay` 维持 0）。

**边界测试（越界形状诚实拒绝）**：
- `VaDirectCrossvalVp9.OutOfContractTwelveBitIsUnsupported`
  （libvpx `yuv420p12le`）与
  `VaDirectCrossvalHevc.OutOfContractChromaIsUnsupported`
  （x265 `yuv422p10le` / `yuv444p`）：公共 API hw-first + 禁 SW
  → 期望 `UNSUPPORTED` 且 0 帧；Intel 实测两条契约拒
  （profile 4 depth 10/8）。
- `ApiBoundary.EncoderEncodeBadArgs` 增补：P010 / YUV420P10 输入到
  8-bit 编码器必须 `INVALID_ARG`（不静默截断）。
- VP9 奇数宽高：libvpx 把 321x199 归整成 320x198，conformance 集
  全偶——无可达内容，`va_stage::download` 的 `h/2` chroma 行数保持
  现状（记录性边界，不改无证据路径）。

**显式 SW 路径的形状**：`prefer_hw=0` 时 12-bit/4:2:2-4:4:4 仍会被
软解交付，但公共面只有 `P010`/`YUV420P10`，帧格式为
`UCODEC_FMT_NONE`（不可渲染）——与 §5.14 的“面外”一致；hw-first
路径的 UNSUPPORTED 是本批钉死的诚实下传。

**验证矩阵（2026-11-23 会话 19 终版）**：
| 门禁 | 结果 |
|---|---|
| 本机默认 / NVENC+Werror / ASan | **33/33 ×3**（NVENC 树 Werror 零警告） |
| 远程 Intel（iHD 24.2.2） | **30/33**（3 红 = S8 已知跨设备 EGL 拓扑；egl_import 真跑通过） |
| 远程 r600（CAICOS） | **33/33**（10-bit/Profile2/新 EGL 腿诚实 SKIP） |
| P600 NVDEC | hevc Main10 + vp9 P2 合成语料逐像素；4:2:2-10 → UNSUPPORTED/0 帧 |
| Intel EGL/P010 | 12/12 导入 + 采样 RGBA(127,128,127)；NV12 对照 12/12、RGBA(128,128,128) |
| Intel va_direct | 16/16（Main10 conformance 15/15 逐像素） |

**未关闭**：① I010-only 驱动的 wrapper 10-bit 交付（fleet 无硬件）；
② 混合机引擎内切换（VAAPI 无 Main10 + NVDEC 有）——契约在首 AU
才可知，状态机不中途换引擎；③ NVDEC dmabuf 导出（E1 follow-up）；
④ 12-bit/4:2:2-4:4:4 公开面（无内容）；⑤ AV1 10-bit NVDEC 未实证
（fleet 无 AV1 NVDEC 硬件；代码路径与 HEVC/VP9 同构，走 P016）；
⑥ NVDEC 侧未跑 conformance 全量向量（P600 本地无向量；本批以
HEVC Main10 / VP9 P2 合成语料逐像素 + 契约拒为证）。

## 5.16 0.3.0 收尾：libav* 物理移除（2026-11-24）

**范围**：不做"可选对照引擎"过渡，直接把 libavcodec/libavutil/
libavformat 从构建、NEEDED、公共头、测试、示例、脚本中删除：

- 删除 `cmake/FindFFmpeg.cmake`、`src/common/ffmpeg_util.h`、
  `src/{encode,decode}/{sw,vaapi,nvenc}_*.cpp` 等全部 libav 适配文件；
  引擎注册表只保留直调行（`va`/`nvenc`/`cuvid`/`x264`/`x265`/
  `vpx-vp9`/`dav1d`/`openh264`/`de265`/`svt-av1`）。
- CMake 硬依赖：LibVA/LibDRM/EGL/GLES2 + x264/x265/libvpx/dav1d +
  OpenH264/libde265/SVT-AV1；NVENC 保持可选（ffnvcodec 头，
  `UCODEC_ENABLE_NVENC=ON`）。debian/control 与 CPack 依赖同步。
- **VAAPI HEVC 编码直调落地**（E4 最后一块）：VPS/SPS/PPS 写入器 +
  packed sequence/slice header + `VAEncSequenceParameterBufferHEVC`/
  `VAEncPictureParameterBufferHEVC`/`VAEncSliceParameterBufferHEVC`；
  iHD 要求 surface 16 对齐、SPS CTU 32（`log2_diff_max_min=2`）、
  变换层级 3/3、SAO/符号隐藏关闭、`cu_qp_delta` 深度 2，显示尺寸
  经 conformance window 裁回（640x360 / 1080p / 256x256 真机回环）。
  10-bit HEVC 编码不提供（Main 8-bit 面）。
- **H.264 编码直调修正**：IDR 的 `frame_num=0`（spec 7.4.3）、
  参考表在 16 槽失效后重建、packed slice header 以 CABAC 对齐位
  收尾（禁止 rbsp_trailing_bits 移位切片数据）——1800 帧 soak
  1797/1797 交付与 950/950 逐帧回环关账。
- **测试/示例/脚本直调化**：语料由 `tests/unit/corpus_gen.h` 直调
  x264/x265/libvpx API 生成；E2E 只把系统 `ffmpeg` CLI 当**可播性
  校验器**（非库依赖）；交叉验证参考从 ff-* 换成 de265/openh264/
  vpx-vp9。
- **能力诚实收缩**：VAAPI VP9/AV1 编码与 VAAPI AV1 解码无直调引擎，
  probe 位如实 0，链落 NVENC / 软件——不用 libav 兜底伪装能力。
  三条形状按硬件门槛技术债管理（`TECH-DEBT.md` TD-01/02/03）。
- **libde265 1.0.16 已知限制**：B 帧时域 MVP 路径读取未初始化堆；
  进程内已初始化 libva 时，回收堆的脏字节可让个别非参考 B 帧重建
  漂移（独立进程正确，直调 VAAPI 不受影响）。交叉验证的软件参考
  用 `mallopt(M_PERTURB, 255)` 把新分配清零，恢复"新进程"确定性
  （TESTING §软件参考确定性）；库运行时不改全局 allocator。
- **门禁**：Intel iHD 机 ctest 31/31（va_direct_crossval 含 HEVC/
  HEVC10/VP9/VP9P2 逐像素与 10-bit DMABUF 腿、egl_import P010、
  e2e 编码/解码/dmabuf/record、soak_encode/soak_ra；nvenc_crossval
  无 NVENC 时诚实 SKIP）；P600 NVENC+Werror 机 31/31（NVDEC 10-bit
  HEVC/VP9 逐像素；4:2:2 拒绝形状在无 4:2:2 的 x265 构建上诚实
  SKIP）；CPack 三包与 `ldd` 无 `libav*` 检查见 TESTING §6（0.3.1
  起运行时包并为两包，见 §5.17）。

## 5.17 0.3.1：运行时包合并（2026-11-24）

- **动机**：0.3.0 的 `libucodec0` / `libucodec-egl0` 两个运行时包在
  消费侧没有独立价值——两库同项目、同版本、同升级节奏，拆包只增加
  安装与版本对齐成本。改为一个 `libucodec0` 承载全部随包 `.so`
  （`libucodec.so` + `libucodec-egl.so` + `ucodec-probe`）。
- **不合并 `.so`**：`libucodec-egl.so` 保持独立，核心库仍不链
  EGL/GLESv2；合并的只是 deb 边界。代价 = 安装 `libucodec0` 会带入
  `libegl1`/`libgles2` 的 Depends（不渲染进程不加载该 `.so`）。
- **配方**：CMake 里 `ucodec-egl` 的 install 组件由 `egl` 改为
  `runtime`，删除独立 copyright/文档目录；CPack 组件只剩
  `runtime;dev`；debhelper 删除 `libucodec-egl0.install`，
  `libucodec0.install` 收编 EGL 的 `.so.0*`；`libucodec-dev` 只依赖
  `libucodec0`。升级路径：`libucodec0` 声明
  `Replaces/Breaks: libucodec-egl0 (<< 0.3.1)`，从 0.3.0 升级时接管
  文件并淘汰旧包。
- **不变**：SONAME、ABI、公共头、`find_package` 导入目标
  （`ucodec::ucodec` / `ucodec::ucodec-egl`）与库间链接关系。
- **门禁**：CPack 默认/`+nvenc` 各出两包；runtime 包内容含两个
  `.so` 与 probe；`dpkg-deb -I` 的 Depends 同时含编解码库与
  EGL/GLESv2；`ldd libucodec.so` 仍无 EGL/`libav*`；`e2e_dev_config`
  走 staged install 全闭环。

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

本文管引擎时代（0.1.5-0.3.0）；DESIGN.md §1-§5 仍是库定位与既有决策
权威。冲突时以本文为准（仅限引擎话题），并在 DESIGN.md §3.14 留指针。
0.3.0 起"FFmpeg 适配层"已成为历史：本文 §0-§2 的过渡描述由 §5.16
的收尾记录取代。
