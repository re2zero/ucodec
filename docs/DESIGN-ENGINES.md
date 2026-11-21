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
| **E1** | NVENC/NVDEC 直调 + `nv_dl` dlopen 桩；NVDEC dmabuf 支线（决策 3） | ~2k | 直调 vs FFmpeg 引擎同输入**逐位对比**（同驱动） |
| **E2** | SW 直链：x264/x265/vpx/dav1d | ~1k | 同上逐位；deb Depends 换链入批 |
| **E3** | `parse/`（annexb+extradata）+ `va_drmio`：bsf 中继与 dmabuf 出入脱离 libavutil | ~1.5k | B2 错误语义单测逐条继承（DESIGN §3.13） |
| **E4** | VAAPI 编码直调：SPS/PPS 头写入器 + 参数缓冲 + RC；iHD bf=0（§3.10）平移为引擎参数 | ~3k | 逐位对比 + r600/iHD 双机矩阵 |
| **E5** | VAAPI 解码直调（VLD host 层：解析/DPB/slice 参） | ~6-8k | conformance 向量集先行独立门禁 |
| **E6** | 跨平台缝：per-OS 帧形态扩展头（仿 `ucodec_egl.h` 模式）+ d3d11/mft/vt 引擎行 | +4-7k | 各 OS 硬件矩阵；`parse/` 复用是 Windows 腿便宜的前提 |

E0-E5 合计 ~14.5-17.5k 行。每批：三构建门禁（默认 / NVENC+Werror /
ASan）+ 双节点 probe 矩阵 + 直调/FFmpeg 双路径并存交叉验证——
**码流级可逐位对比是双路径并存的红利**，验证强度高于单路径。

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
