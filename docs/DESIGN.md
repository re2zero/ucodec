# ucodec 设计文档 (DESIGN.md)

> 状态：S0-S7 已实现；0.3.0 完成 libav* 移除（全部链位直调）。
> 本文 S1-S7 章节保留当时的决策与真机证据；其中涉及
> libavcodec/libavutil 的**实现描述均为历史记录**，当前引擎契约与
> 批次记录见 [DESIGN-ENGINES](DESIGN-ENGINES.md)。

## 1. 定位

ucodec 是 Linux 上的硬件优先、软件自动回退的 H.264/HEVC/VP9/AV1
编解码公共库，纯 C++、无 Rust 依赖、CMake 构建、
CPackDeb 出包（libucodec0 / libucodec-dev），面向 deepin/UOS（X11 与
Wayland 采集/会话环境）。

### 能力边界（谁复用什么）

| 调用方 | 复用 | 不进库 |
|---|---|---|
| 远程协助被控端 | 编码（RAM/DMA-BUF 输入） | ACK 背压、QoS、网络 |
| 远程协助控制端 | 解码 + EGL 渲染 | 同上 |
| deepin 录屏 | 编码（MP4 H.264/HEVC） | GIF 编码、分辨率协商、封装、UI、托盘 |
| 播放器 | 解码 + EGL 渲染子集 | 解复用、时钟、seek、逐帧、音视频同步 |

## 2. 架构

```
include/ucodec/ucodec.h        纯 C 公共 API（POD，无第三方编解码头依赖）
include/ucodec/ucodec_egl.h    EGL 辅助 API（S3 起安装）
src/common/    probe（发现层）、probe_cuda（NVENC/NVDEC 试探）、
               handle_registry（句柄安全）、log、格式映射、codec_table
src/engine/    E0 引擎注册表（链成行数据，每槽一个直调引擎）
src/encode/    encoder.cpp（回退状态机）
src/decode/    decoder.cpp（回退状态机 + 连续错误/密度回退）
src/hw/va/     直调 VAAPI 编解码（va_enc_h264/hevc、va_dec_h264/hevc/vp9）
src/hw/nv/     直调 NVENC/NVDEC（驱动 SDK dlopen）
src/sw/        直调上游软件引擎（x264/x265/vpx/dav1d/OpenH264/libde265/SVT-AV1）
src/dmabuf/    egl_util.cpp（S3：EGLImage 导入；独立 libucodec-egl）
```

NVENC/NVDEC 构建形态（S2）：`UCODEC_ENABLE_NVENC` CMake 选项
（默认 OFF）定义 `UCODEC_WITH_NVENC`。三个相关源文件**总是编译**：
未启用时 probe_cuda 置 0 并记 "nvenc-not-built"、两个工厂返回
nullptr——调用方（encoder.cpp/decoder.cpp）无 #ifdef，回退链在所有
构建配置下同构。直调引擎经 `nv_dl` dlopen 驱动库
（libnvidia-encode/libnvcuvid），故 deb 无额外硬依赖，无驱动机器上
试探自然失败回退。

关键不变式：

1. **回退决策在发现层 + 会话创建层**。`ucodec_probe` 每进程一次（缓存）：
   枚举 `/dev/dri/renderD*` → 逐节点 `vaInitialize` → 对可用节点做一次
   64x64 试编码与内嵌码流试解码（直调 VA 引擎）；CUDA 试探
   （256x256 试编 + 试解）独立于 VAAPI 节点链
   运行。会话创建按 **VAAPI → NVENC → SW** 逐跳尝试，每跳失败记入
   path_reason 继续下一跳；`allow_sw_fallback=0` 只封 SW 末跳，链尽仍
   无会话时按"probe 是否见过硬件"返回 HW_FAILED / NO_DEVICE。所有
   跳变写入 `get_path_reason()`，绝不静默降级。
2. **RAM 路径为统一底座**。软/硬路径输出同一 `ucodec_frame` 描述
   （format/linesize/plane 指针）；VAAPI 解码 RAM 模式显式下载
   （vaDeriveImage/vaGetImage）到同一描述。
3. **DMA-BUF 路径显式声明**（S3 起）。`output=DMABUF` 禁止隐式
   下载/转换，调试构建检测到即断言（S3 门禁）。0.3.0 起下载/导入
   全部由直调 VA 代码完成。
4. **错误码语义**：无设备 `NO_DEVICE`；设备在但能力缺失/会话失败且
   禁止回退 `HW_FAILED`；真实不支持（如非 VAAPI 会话的 encode_dmabuf）
   `UNSUPPORTED`，不伪造支持。
5. **句柄安全**：全局 live-handle registry，destroy 后再调用一律
   `INVALID_ARG`，不段错误（单元测试覆盖）。局限：指针内存被新会话
   复用时与新会话不可区分——与任何 opaque-handle C API 相同。

## 3. S1 关键取舍（已定，后续会话勿翻案）

- **无 B 帧**：公共回调 `on_packet(data,size,pts)` 只带 pts（dts==pts），
  因此两条编码路径 `max_b_frames=0`，包按解码顺序输出。录屏场景损失
  少量压缩率，换取 mux 正确性与低延迟一致性。~~S7 若需要可扩回调签名~~
  → **S7 已扩**：`ucodec_packet_cb(data,size,pts,dts,key,user)`，录屏
  bf=3、低延迟恒 dts==pts，见 §3.10。
- **软件引擎直链上游库**（0.3.0 起）：x264 / x265 编码、libvpx 编解、
  dav1d 解码、OpenH264 / libde265 解码、SVT-AV1 编码，各自的链槽即
  该引擎；不再经 libavcodec 包装。
- **试解码码流内嵌库中**（64x64x5 帧 h264/hevc Annex-B，~6KB），
  由 x264/x265 编码后作为静态资产提交（不依赖外部生成工具）。
- **VAAPI RAM 编码输入 YUV420P/NV12**，YUV420P 在库内交织为 NV12
  （自实现颜色面搬运，无 libswscale 依赖）；编码上传是显式
  `vaCreateImage` + `vaPutImage`。

## 3.5 S2 关键取舍（已定，后续会话勿翻案）

- **硬件优先级 VAAPI > NVENC > SW**：deepin/UOS 的主目标是 VAAPI，
  NVENC 是 NVIDIA-only 部署的可选构建；混合机器（Intel 核显 + N 卡）
  上 VAAPI 先答，行为与 S1 完全一致。
- **NVENC 走系统内存直入**（直调 NVENC 注册 sysmem 输入
  资源，拷贝在驱动侧），无 hwframes 池、无显式上传——与 VAAPI 的
  "显式上传"不变式不冲突：那条约束针对的是 RAM 模式下的隐式
  transfer 调用（S3 DMABUF 场景），NVENC 直调路径根本不出现 hwframe。
- **NVDEC 走 cuvid 无 hw_device_ctx 模式**：直调 cuvid 内部持有 CUDA
  上下文并输出系统内存 NV12（cuvid 的经典用法），即"RAM 统一底座"的
  天然实现；不引入显式下载代码路径。
- **has_nvenc 单 bit 语义**：h264 试编定 bit，HEVC 能力在会话层验证
  （open 失败→回退带原因）。公共结构体一位字段的最宽利用；P600
  实测两者皆可用。CUDA 试探用 256x256（HEVC NVENC 拒绝 64x64 以下
  尺寸，h264 试编尺寸保持与 VAAPI 一致的余量）。
  **0.1.2 修订（§3.11）**：单 bit 语义已被 per-codec 试探位取代
  （hevc_nvenc/hevc_cuvid 试探加入，HEVC 不再靠会话层验证）。
- **测试钩子语义**：FORCE_NO_HW / FORCE_HW_FAIL / RENDER_NODE=none
  同样压制 CUDA 试探（"无 GPU / 全硬件坏"语义覆盖所有硬件族）。
- **包后缀未区分**：NVENC 与默认构建的 deb 同为 1.0.0 同名——分发
  时需分目录存放；若上架再加 `+nvenc` 版本后缀（技术债，S7 评估）
  → **S7 已落**：NVENC 构建 cpack 版本 `<version>+nvenc`，dpkg 升级序
  正确、dev Depends 自动钉同版本。

## 3.6 S3 关键取舍（已定，后续会话勿翻案）

- **DMABUF 输出仅 VAAPI 路径**：NVDEC 侧有实验证据地推迟——
  cuvid 输出的是系统内存 NV12，没有 CUDA→DRM_PRIME 映射路径；
  自做 interop 需硬依赖 CUDA driver API（cuMem* fd 导出 +
  EGL-CUDA），违背 S2 "无 CUDA SDK 依赖"立场。会话层拒绝并留 reason，
  链尽报 HW_FAILED。未来驱动提供导出路径再评估。
- **`ucodec_dmabuf_frame.fd[4]` 按 plane 数组**：真机证据（r600）表明
  驱动导出形态不统一——Intel 风格单 layer NV12（1 object 2 planes），
  Mesa r600 是 **2 layers（R8+GR88）单 object**；库内统一展平为
  plane 布局 + 组合 fourcc（R8+GR88→NV12、R8×3→YUV420），per-plane
  fd 数组顺带覆盖潜在的多 object 形态。多 plane 共享 fd 是常态。
- **DMABUF 模式无 SW 跳**：RAM 帧变不了 dmabuf，伪造（拷贝进 dumb
  buffer）违背"不伪造支持"；链尽按 §2.4 规则报 HW_FAILED/NO_DEVICE，
  `prefer_hw=0 + DMABUF` 直接 INVALID_ARG。错误触发的在线切换在
  DMABUF 模式下禁用（切了没人能接）。
- **下载门禁是代码级**：RAM 模式统一走直调 VA 下载路径
  （vaDeriveImage/vaGetImage），DMABUF 回调作用域置 forbidden 标志——
  调试构建内断言、release 构建 EPERM 拒绝。任何"DMABUF 路径隐式下载"
  回归立即暴露。
- **EGL 导入 = 整帧单 EGLImage + EXTERNAL_OES**：NV12 各 plane 以
  per-plane fd/offset/pitch 一次 `eglCreateImageKHR` 导入（EGL_EXT_
  image_dma_buf_import），绑定 GL_TEXTURE_EXTERNAL_OES，采样用
  samplerExternalOES（驱动做 YUV→RGB）。**不做 GPU detile**：tiled
  布局走 modifier 通道（EGL_EXT_image_dma_buf_import_modifiers），
  显示端无 modifier 扩展且帧非线性时返回 0（诚实失败，不假装线性）。
  §5 预告的"shader detile"按此裁剪（vendor tiling 私有性太强）。
- **EGL 独立成库**：libucodec-egl.so 只链 EGL+GLESv2，核心库不链
  EGL，编码侧用户不在链接期引入 EGL 依赖。0.3.1 修订：运行时 deb
  并入 libucodec0（不再单出 libucodec-egl0），安装期会随包带入
  EGL/GLESv2 运行库；独立 `.so` 与零链接耦合保持不变。核心库新硬
  依赖仅 libdrm 头文件（fourcc 常量）。
- **probe 失败路径必须 vaTerminate**（S3 ASan 门禁抓的真 bug）：
  vaInitialize 失败后 libva 已分配 display/driver context，不
  vaTerminate 每节点漏 880B（libva 2.22 实测；失败路径调用安全）。

## 3.7 S4 关键取舍（已定，后续会话勿翻案）

- **逐帧 DRM_PRIME 导入取代 derive 池**：直调 VA 引擎把每次
  `encode_dmabuf` 调用的描述符经 `vaCreateSurfaces` 直接变成 VA
  surface——prime2 形态（带 modifier）优先，失败落 legacy 线性形态
  （SETTABLE 属性是成败细节）；提交编码后即 `vaDestroySurfaces`。
  derive 池路线弃用：池无法承载调用方逐帧的任意 fd。
- **描述符生命周期归调用方**：导入在驱动侧取内核引用，调用方在
  导入后关闭 fd 不影响编码；VA surface 的生命周期与单次编码调用
  对齐，无跨调用缓存。
- **输入契约 = S3 定形的 ucodec_dmabuf_frame 的子集**：
  `DRM_FORMAT_NV12` + 2 plane + **所有 plane 共享同一 fd**（prime
  单 object 硬约束）。多 object / 非 NV12（YUV420、BGRA 等）返回
  `UNSUPPORTED` 诚实拒绝——转换即拷贝，那是调用方走 RAM 编码的
  决策，库不隐式下载（§2 不变式 3 同源）。modifier 原样透传，
  `DRM_FORMAT_MOD_INVALID` 走 legacy 线性导入——与 EGL 无 modifier
  扩展时同一假设，不假装能解 tile。fd 归调用方：VA 导入取内核引用，
  导入后关 fd 不影响编码。
- **会话语义**：encode_dmabuf 是逐调用能力，非会话创建参数——
  SW/NVENC（sysmem 直入，§3.5 立场）返回 UNSUPPORTED，会话对
  encode_ram 保持完全可用；结构坏输入（负 fd/零 stride/尺寸不符）
  INVALID_ARG；导入失败 UCODEC_ERR_DMABUF。
- **测试形态由真机能力决定**：r600 GBM 不能分配 NV12（LINEAR 与
  RENDERING 两组合均失败——r600 GBM 无多平面分配支持），故 AMD 侧
  导入测试的输入源是 decode-export 回环（正是 E2E-2 harness 的
  两遍结构）；GBM 造帧腿留给未来 GBM+VAAPI 共存机（Intel）。
- **整流一包恒 1 帧的根因记录**（修正 S3 遗留归因）：**历史
  libavcodec 会话无 parser 时按"一包一 AU"处理**，5 帧整流一包 →
  sw 与 hw 均只出 1 帧，**与码流参数无关**（keyint=1 全 IDR、+AUD
  三变体实测全 1）——"UVD slice quirk/改 profile 再生成"作废，向量
  不重生成；per-AU 喂入即正常（E2E-4 24/24 同机已证）。0.3.0 直调
  解码器同样以 AU 为包单位（Annex-B 契约）。
- **VCE 正向遗留**：现有双机均无 VCE（CAICOS 无编码引擎、本机无
  VAAPI），公共 API 的 VAAPI 编码路径（RAM 上传型自 S1 起、dmabuf
  导入型自 S4 起）正向未在真机运行过；导入机制本身已在 r600
  逐字节闭环（下载与软解参考完全一致）。Intel（iHD+VCE）机就绪
  后跑 E2E-2 "ok" 形状补齐（会话 3 遗留 1 一并覆盖）。

## 3.8 S5 关键取舍（已定，后续会话勿翻案）

- **录屏场景零新库面**：E2E-6 复用 encode_harness 既有 RAM 编码 + MP4
  mux（封装本就不进库，§1 立场），门禁 = 非零、可播（ffmpeg 解码到
  null）、codec/尺寸、帧数精确、时长 = 帧数/fps ±0.25s。h264 300 帧 +
  hevc 150 帧（录屏能力表双 codec 各一腿，DESIGN §1）。
- **长稳监控在脚本不在库内**：fd/RSS 由 run_soak_encode.sh 从
  /proc/<pid> 每 2s 外部采样——自监控代码进库违背 §4"测试钩子非公共
  API"立场；S6 的 ra_harness 长稳模式做进程内 /proc/self 采样断言，
  与本脚本互为印证（E2E-7 定形时归并）。
- **窗口语义（暖机免疫）**：基线 = 中段半窗最大值，判决 = 末段 1/4 窗
  最大值。SW x264 暖机（16 线程池 + DPB）数秒内 RSS +800MB，"首段
  基线"对短跑必假阳性（S5 实测抓获后修正）；churn 相每轮全量分配/
  释放使窗内 RSS 自由振荡（实测 ±250MB），只有窗间漂移才 FAIL。
- **两相 soak 形状**：continuous（`--secs` 实时配速单会话保活，录屏
  保真——快于实时则睡到下一帧 deadline，慢则落后不丢帧）+ churn
  （`--churn-secs` 进程内 create→encode→flush→destroy 循环，抓每会话
  泄漏：hwframes 池/驱动句柄/registry 槽）。churn sink 只计数不存包
  ——存包即按设计单调增长的 RSS，掩盖真实漂移（首版实测 +13MB/轮
  假信号即此因，改 CountingSink 后 91 轮零漂移）。
- **阈值与时长分层**：fd +4 / RSS +48MiB / 两相各 UCODEC_SOAK_SECS
  （ctest 默认 60s/相）。60s ctest 门禁抓粗漏（MB/s 级），≥10min 取证
  跑抓慢漏；两者都要跑（S5：本机 NVENC 树 + AMD SW 树各 10min）。
  ≥10min 连续编解码闭环仍是 E2E-7（S6）。

## 3.9 S6 关键取舍（已定，后续会话勿翻案）

- **RA 闭环零新库面**：ra_harness 把 encode/player 两侧能力拼成闭环，
  链路（丢包/延迟/抖动 + 有界队列背压）是 harness 内单线程时间轴——
  投递时刻平移，无 ACK 协议栈、无线程（§1 立场：网络不进库）。控制端
  复用 S3 的 DMABUF 输出与 EGL 模块；`--dmabuf-in` 捕源模拟（本地
  dmabuf 解码器重放预编码片段，导出帧喂 encode_dmabuf）= E2E-2 两遍
  结构的延伸，机器自适应 ok / unsupported / not-run 三形。
- **尾部净窗门禁的数学**：低延迟 GOP=fps×2 三路径一致（sw/vaapi/
  nvenc 同设 gop_size），IDR 至少每 GOP 一发 → 末 2×GOP 防丢保护区使
  末 GOP 可证完好：净窗断言帧数精确、pts 严格递增、末帧命中。丢包区
  允许任意损伤（实测 SW h264 缺包不合成帧，decoded==delivered）。
  pts 0（参数集包）永不注入丢包。损失密度定 5%×~480 可丢包：零丢包
  PASS 是 ~1e-10 事件（注入器故障不可隐藏），90% 解码门禁余量 ~25×。
- **E2E-7 双门禁归并**：ra_harness `--secs`/`--churn-secs` 长稳模式内置
  进程内 /proc/self 采样线程（fd+VmRSS，2s 周期，S5 窗口语义同阈值：
  中段半窗基线 vs 末 1/4 判决、fd +4 / RSS +48MiB）断言退出码即
  门禁 #1；run_soak_ra.sh 对同一进程外部 /proc 采样、同窗同阈即
  门禁 #2——两视角互为印证，任一 FAIL 即 FAIL。两相形状镜像 S5
  soak 并扩展到解码侧：churn 轮 = 完整 RA 会话（编码+解码+[dmabuf
  导出+EGL 导入]）create→12 帧过链路→flush→destroy，VA 上下文/
  EGLImage 生命周期长跑是 S6 的新证据面。
- **机器自适应形状**（E2E-2 哲学延伸）：控制端 `--dmabuf` 无 VAAPI 或
  probe 解码位不清 → not-run、RAM 闭环照跑（每台机都有诚实 PASS
  形状）；VAAPI 承诺却建不出会话 → loud FAIL；EGL 无显示报
  no-display 不算失败（E2E-4 先例）。
- **NVDEC(cuvid) 会话 init 竞争定性**（churn 抓获）：cuvid 新会话可
  在 init 竞争下锁死——会话"打开成功"、首包被 cuvid 解析队列"接受"，
  其后每包 send_packet 返回 AVERROR_EXTERNAL。锁死率随桌面 CPU 抖动
  大幅波动：并发 1080p 负载下数十 %，无显式负载的 600s churn（~3
  会话/秒）实测两轮 0.1%（1961 轮 2 锁死）与一轮 13.4%（1850 轮 247
  锁死）——**有界门禁不成立，churn 将锁死轮（零解码 + 全包失败）
  分类为 `latch_flakes` 报告项**。锁死轮 fd/RSS 与正常轮同样平——
  churn 的泄漏猎捕不受污染；连续相单会话（部署形态）零锁死证据
  （18000 帧零错）；cuvid 驱动行为不做库级 workaround。真错误（部分
  失败）恒零容忍。**两条衍生库语义证据**：
  ① 创建期失败（cuvid session open 报错）回退链正确落 SW
  且 reason 留痕；② 打开后锁死的会话产生 **OK/错误交错**（120 包
  16 OK + 104 错）——连续错误回退机器（需 64 连错）被间隔回 OK 清零
  永不触发，死会话不被自动降级：部署端若命中则客户端滞留死会话，
  S7 可评估错误密度（窗口内错误占比）型回退；另实测 **cuvid 失败
  打开路径每次遗留 ~260KB 驱动映射内存**（驱动侧路径，
  本库 RAII 无辜——成功路径长跑零漂移已证；劣化驱动态下 churn 累
  积 +50MB/197 轮被进程内 monitor 当场抓获）。机器锁死率随当日
  cuvid 会话累计单调恶化（晨 0% → 万次会话后功能腿/soak 红），
  重启预期复位（下会话验证）。
- **r600 EGL 渲染验证分类定案**（S6 首跑误读，拆分后修正）：harness
  将**导入失败**与**采样黑帧**分开计数后真相落定——**eglCreateImageKHR
  导入失败在 r600 全部场景为零**（连续相 2/17984 与 churn 0/12432）；
  早期"偶发导入失败 [331,841]"实为**harness 自身合成内容的亚黑像素**：
  渐变 luma=(192+i)&0xff（采样点 c=990、v 翻转 r=557，c/8+r/8=192，
  LINEAR 混合四邻域同值——S6 记 187 为算术小误、机制无误）在采样
  命中 (192+i)&0xff<16（i≡64..79 mod 256）时 RGB 钳位为纯黑被判负
  ——确定性、良性、与驱动无关；连续相 0.1% 定种子丢包平移采样序后
  预测黑对恰为 [331,841]（11/9 亚黑；1352 因 (192+1352)&0xff=16 恰在
  黑电平、色度非零不计），2026-11-20 复现 2/1797 逐点吻合。churn 相
  128/414 黑采样经同机同 GPU 复现定性**非内容**（S9 关账）：churn
  fill 为轮内 0..11、采样落点（renders_ 全局 mod 30）恒为轮内
  i∈{5,11}，采样 luma 恒 197/203——数学上不可能内容亚黑；重启后新
  驱动态复现率 1.5%（600s 7/458、60s 0/45），较 S6 当日（机器连跑
  数小时后）31% 消散一个量级以上，且导入失败恒零、fd/RSS/decoded
  全健康——定性为 r600 当驱动态渲染读回伪影（同 cuvid latch 劣化
  族：随当日会话累计恶化、重启复位、报告项非门禁、库面无涉）；
  绊线：churn 黑率复现 >10% 量级则升级疑案。门禁因此收干净：
  导入失败连续相
  `≤ max(link_drops, frames/500)`、churn `≤ frames/100`、干净短腿
  恒零容忍；黑帧只报告，内容健康由全程非黑门禁覆盖。
- **soak 脚本 monitor 竞态（S5 潜伏债，S6 抓获）**：`set -euo pipefail`
  下 `fds=$(ls /proc/<pid>/fd | wc -l)` 无 `||` 守护——子进程恰在 State
  读取与 fd 列表之间退出时 ls 失败、pipefail 传播 status 2、set -e
  **无声击杀脚本**（无 FAIL 行、churn JSON 随 trap 丢失）。AMD 10min
  取证首跑 RC=2 现场抓获；本机 ASan 首跑 soak_encode 偶发（复跑必过）
  并案同根因。修法：monitor 内每条 /proc 读 `|| break`（S5 的
  run_soak_encode.sh 同款修复）。取证脚本无声死亡比 FAIL 更危险——
  它让"证据丢失"伪装成"测试失败"。

## 3.10 S7 关键取舍（收尾，已定）

- **B 帧与回调签名（§3 预留兑现）**：`ucodec_packet_cb` 扩为
  `(data, size, pts, dts, key, user)`——包按解码顺序输出、dts 单调
  递增、key 为编码器真实标志位。`low_latency=1` 恒 `dts==pts`（RA
  腿不变式，测试钉死）；录屏（=0）bf 策略按路径诚实分化：SW=3
  （x264/x265）、NVENC h264=3（**HEVC 保持 0**：Pascal 无 HEVC B 帧，
  请求即 create 失败白丢硬路径；P600 实证 bf=3 录屏通过）且 delay
  恢复驱动默认（bf>0 时 delay=0 会被 nvenc 拒绝）；**VAAPI 双 codec
  bf=0（iHD 实证修订）**——iHD VCE（Comet Lake UHD 630，media-driver
  24.2.2）对 bf=3 的 open 照单全收、**运行期首个 B 帧编码失败**
  （~第 4 帧，h264/hevc 同形）——创建期回退链覆盖不到的第三种
  失败形态（open 拒绝/静默软解之外的运行期死），编码器设计上无
  在线切换，故不请求；待驱动证名 bf 能力后再评估放开。
  `dts==AV_NOPTS_VALUE` 时回填 pts（防御位，正常
  路径不命中）。实测证据：SW 录屏 MP4 `has_b_frames=2`、E2E-6
  全门禁过、40 帧解码回环无损；合成噪底内容上不做字节收益声明
  （CBR 名义码率下录屏形态码控略超，属编码器率控层）。
- **错误密度型回退（§3.9 衍生证据的兑现）**：解码会话在连错计数
  之外加 32 位滑窗（每次解码结果 1 位），**窗满且 ≥24 错（75%）**
  触发与连错同一台在线切换机器（reason 留痕区分两触发器）。24/32
  选点：高于健康流最坏突发、低于实测 cuvid 锁死密度（120 包 104 错
  = 87%）。防误伤双闸：窗必须满（短突发留在 hw）+ 切换条件不变
  （RAM 输出、allow_sw_fallback、非 SW 路径）。
- **find_package(ucodec)（S1 技术债 4 兑现）**：dev 包带 config 三
  件套，导入目标 `ucodec::ucodec` / `ucodec::ucodec-egl`（目标名跟随
  库名，非缩写）。**零 find_dependency**：公共头自包含 C + 真实依赖
  由 .so NEEDED 承载——与 deb shlibdeps 同立场，消费者不复找传递
  依赖。`e2e_dev_config` E2E 闭环：staged install → 消费者项目
  `find_package` → 双目标链接 → 运行，ASan 树消费者同步带 sanitizer
  （否则 ASan .so 装载序报错——装载序证据本身留档）。
- **`+nvenc` 版本后缀（§3.5 债兑现）**：NVENC 构建 cpack 版本
  `<version>+nvenc`，SONAME 不变、分发物不可混淆、dpkg 升级序
  `<version> < <version>+nvenc`（升级即换形态）。
- **r600 probe 噪声：评估后维持现状**（S5 遗留 3 关闭）：harness 层
  压 libav 日志（如 AV_LOG_FATAL）会把真硬件错误一并压掉，取证跑
  的可见性损失大于噪声代价；probe 的 reason 串已干净承载逐跳决策，
  噪声只在怪驱动机器 probe 期（每进程一次、有缓存）。**拒绝实现，
  理由留档**。
- 版本 1.0.0 → **1.1.0**（API 面：回调签名扩展 + 密度回退语义 +
  package config；SOVERSION 随主版本）。**S9 开源收口定版 0.1.0**
  （debhelper 标准打包路径新增；SONAME/包名随主版本变为
  libucodec.so.0 / libucodec0——0.x 段 API 未稳，包名跟 SONAME 走）。
- **版本增长节拍（会话 13 起，用户拍板）**：批次推进一律走**修订号
  （patch）增长**（0.1.1 → 0.1.2 → …），次版本（minor）只在里程碑
  收口时递增；**1.0.0 是刻意决策保留位**（SONAME libucodec.so.1 /
  包名 libucodec1 随主版本翻转——0.x 期间 API 未稳声明不变，见
  §3.10 定版记录），不得被批次惯性带上去。

## 3.11 描述符表与 probe 矩阵化（多格式兼容第一步，已定）

- **一行即一个 codec 的全部知识**：`src/common/codec_table` 描述符行
  载 name/别名/试探码流/路径 quirk（软编低延迟 preset、软编输入格式集、
  NVENC 录屏 bf、VAAPI 低延迟 rc_mode）与**引擎链**
  （`enc_engines`/`dec_engines`，有序槽 id，SW 居尾）。dispatch 全部
  查表；加 codec = 加一行 + 试探码流，不再改多处三元式。
- **probe 面矩阵化（0.x 窗口期兑现）**：`ucodec_probe_result` 四个
  命名 `has_vaapi_*` 字段退役为 `codec_caps[] + n_codec_caps` 矩阵
  ——恒枚举全部 codec 行、位零即"未验证/不支持"，语义与旧字段
  逐位对齐（has_vaapi=0 ⇒ vaapi 位全 0；无 GPU 机器行在位零）。
  **公共面零耦合增长**：后续加 codec 不再加公共字段，调用方迭代
  矩阵即可。头版本宏（0.1.0 改名批漏改、停在 1.1.0）同批修正。
- **NVENC/NVDEC 试探 per-codec 化**：hevc_nvenc 试编 + hevc_cuvid
  试解加入；`has_nvenc/has_nvdec` 升级为各行位的 OR。回退链按本
  codec 位进/跳，试探未过的 codec 跳过时留
  `nvenc <codec> encode not supported (trial)` 类 reason——"每跳
  必记"不变式保持（链上无一跳静默消失）。
- **试探码流必须清过全部解码器的硬件最小分辨率**：内嵌 HEVC
  64x64 向量被 NVDEC 拒（HEVC 硬件最小 144x144，P600 现场抓获
  `nvdec-dec-hevc=fail`——旧设计 hevc 从不做 cuvid 试探故从未暴
  露）；新增 256x256 专用试探向量 `hevc_hw_trial_annexb`（与
  nvenc 试探尺寸同"一尺寸通吃"原则），64x64 向量保留给 SW 解码
  单测。h264 64x64 清过 NVDEC h264 最小（48x32）不动。
- **库语义不变式零变更**：本批是结构改造——回退链优先级、bf/rc
  策略、SW/VAAPI 试探会话形态全部原样；三构建 25/25 + P600 四试探
  全 ok（HEVC NVDEC 能力首次试探实证）。
- **多格式兼容 B 批：B1 已落地（§3.12，0.1.3）**——VP9/AV1 行、
  标准别名 tag、VAAPI 假阳性修复。**B2 已落地（§3.13，0.1.4）**：
  播放器胶水小面 `packet_format` + `extradata`（库内 bsf 转换，
  零新增依赖）。

## 3.13 播放器胶水小面（B2，0.1.4，已定）

- **形态 2 兑现（A 批讨论定案）**：`ucodec_dec_config` 尾部追加
  `packet_format`（`UCODEC_PKTS_ANNEXB=0` 默认兼容现状 /
  `LENGTH_PREFIXED=1`）+ `extradata/extradata_size`（create 期拷
  贝）。LP 会话在**公共层**（decoder.cpp，先于任何 impl）经表行
  bsf 转换——三 impl 对封装形态无感，"每 impl 只认本形态"不变式
  保持。库不吞并 demux 的立场不变（形态 3 否决维持）。
- **表行 `mp4_bsf` 字段**：h264/hevc 挂 `*_mp4toannexb`；vp9/av1
  nullptr——样本本就是裸流形态，两模式恒等直通（不建 bsf）。
- **错误语义定案（实证驱动）**：非法 packet_format / LP+h264/
  hevc 缺 extradata → create 期 `INVALID_ARG`；畸形 extradata 的
  bsf **init 只警告不拒**（探针实证 "SPS NALU missing or invalid"
  + accepted）→ 会话建立，**转换期拒绝**返回 `INVALID_ARG`——
  延迟配置错：不喂连错/密度窗、不触发回退升级（坏输入不是解码
  健康信号）。一次 `decode()` 调用记一次密度窗结果位（无论转换
  出多少 AU）。
- **flush 双段**：LP 会话 flush 先 drain bsf（EOF + receive 循环
  喂 impl）再 impl flush——转换出的尾 AU 不丢。
- **测试合成哲学**：test_pkts 不内嵌 MP4 样本，而是**运行时 SW
  编码产物合成**——首包抽参数集构造 avcC/hvcC、逐 AU 包转 4 字节
  长度前缀样本（muxer 存储形状的精确复刻），机器无关、与编码器
  代际解耦。ctest 26 项（+packet_formats）。
- 验证：三树 26/26（并行 -j4 下 soak/e2e_ra 负载偶红、单独复跑
  绿——本会话既有抖动类别）+ uzero r600 26/26。

## 3.12 VP9/AV1 行落地（多格式兼容 B1，已定）

- **行数据零新代码**：A 批表结构的兑现——vp9/av1 各一行即完成 6 处
  dispatch、回退链、probe 试探的接入；试探尺寸从共享常量升为**表行
  字段**（`vaapi_trial_size`/`nvenc_trial_size`：h264/hevc 保持已验
  64x64 形态不动，vp9/av1 取 256 清 VCU/AV1 编码器最小尺寸）。
- **AV1 软解码槽 = dav1d（0.3.0 直调）**：历史 libavcodec 原生 `av1`
  解码器是 hwaccel-only 桩（无硬件时直接失败），当时行名改投
  libdav1d 才闭环；直调化后该槽直接绑 dav1d，无中间层。
- **VAAPI 假阳性修复（S2 隐藏 bug 兑现；0.3.0 后成为历史）**：iHD 上
  试探曾报 `trial-dec-av1=ok` 而实际 hwaccel init 失败——
  复刻取证定案：**libavcodec 对 get_format 回调返回 NONE 会静默取
  格式列表第一项（软解格式）**。当时的修法是解码首包后
  `pix_fmt==VAAPI` 真闸。0.3.0 直调引擎后该中间层整体消失，试探
  直接看 VA 引擎交付的真实帧。
- **证据驱动的两处能力修订**：① P600（Pascal）`nvdec-dec-vp9=ok`
  ——NVDEC VP9 解码自 Pascal 起就有（预判"Turing+"错误，试探修正
  认知）；② UHD 630（Comet Lake）`vaapi_dec vp9=1`（真 VP9 8-bit
  硬解）、vp9/av1 vaapi_enc=0（无 VP9 VCE/无 AV1 硬件）——全部为
  试探实证位，无人工预设。
- **SW 引擎行名（0.3.0 直调）**：vp9=libvpx（BSD）、av1=SVT-AV1
  （BSD + AOMedia 专利许可）；不在构建内 → 诚实 SW_FAILED +
  单测 SKIP。选项列表泛化：x264/x265 preset+tune、libvpx
  deadline+cpu-used、SVT preset（`sw_ll_opts`/`sw_rec_opts` 表行
  数据，替代单 preset 字符串）。
- **别名域吃标准 tag**：`avc1/hvc1/hev1/vp09/av01` 与规范名同受
  （播放器把 demuxer 报的 tag 直传即可）。
- **试探流规则成文**：试探码流必须清过**全部目标解码器硬件最小
  分辨率**（NVDEC：h264 48x32 / hevc 144x144 / vp9、av1 128x128）；
  vp9 裸帧序列（IVF 剥壳）、av1 low-overhead OBU——"Annex-B" 契约
  本就不覆盖它们，码流封装形态为表行级事实。
- 验证矩阵（2026-11-20）：本机三树 25/25×3；uzero r600 默认 25/25
  （-j4 下 soak 偶红、单独/-j2 全绿——桌面并行负载类别）+ ASan
  25/25；Intel 节点四位复现 + vp9 硬解 1 + av1 假阳性归 0。

## 3.14 引擎抽象层 E0（0.1.5，已定）

**解除 FFmpeg 依赖的引擎时代开启**（规范全文：docs/DESIGN-ENGINES.md，
含四项已拍板决策，勿翻案）：

- **缝合线沿用**：S1 的 `IEncoderImpl`/`IDecoderImpl` 即引擎契约
  （纯 C POD 签名本就零 libav 泄漏），唯一新增 = `engine_id()`
  （注册表槽位身份，创建期与链 id 交叉核对作漂移守卫）。
- **链成行数据**：codec_table 每行新增 `enc_engines`/`dec_engines`
  有序列表（`{"va","nvenc","x264"}` 形态，SW 居尾），经
  `src/engine/` 注册表解析；状态机迭代链代替硬编码跳序，
  `allow_sw_fallback` 从"封末跳"升级为"禁入 kind==Software"。
- **语义逐字面保真**：probe 门控位平移为引擎 gate（含
  FORCE_HW_FAIL 只作用于 va 的既有形状）、reason 字符串不动
  （单测/harness 解析依赖）、hw→hw failover 在 prefer_hw 内不变
  （S2）、DMABUF 无 SW 跳平移为 kind 判定（S3）。**E0 = 纯重构，
  行为零变化（26/26 ×3 门禁）**。
- 后续批次 E1-E6（NVENC/NVDEC 直调 → SW 直链 → parse/va_drmio →
  VAAPI 编码直调 → VAAPI 解码直调 → 直调收尾）按 DESIGN-ENGINES §5
  推进；**0.3.0 已全部完成**：`ff-h264`/`ff-hevc` 连同全部 libav*
  适配代码、构建依赖、测试/示例/脚本引用一并删除。

## 4. 测试钩子（env，非公共 API）

| 变量 | 作用 |
|---|---|
| `UCODEC_FORCE_NO_HW=1` | 视为无 GPU（同时压制 VAAPI 与 CUDA 试探） |
| `UCODEC_FORCE_HW_FAIL=1` | 模拟节点在、vaInitialize 成功、试编解码全失败（与真机无关；同样压制 CUDA 试探） |
| `UCODEC_RENDER_NODE` | 指定节点路径或 `none`（none 视为无 GPU） |
| `UCODEC_INJECT_DECODE_ERRORS=N` | 前 N 个包注入解码失败，驱动连续错误回退 |
| `UCODEC_ENC_THREADS=N` | 软编线程数（性能基线用 1） |
| `UCODEC_DEC_THREADS=N` | 软解线程数（libde265/OpenH264 等直调引擎） |
| `UCODEC_PERF_MIN_FPS` | 性能门禁阈值（默认 60） |
| `UCODEC_LOG` | debug/info/warn/error，默认 info |

构建选项：`UCODEC_ENABLE_NVENC=ON` 编入 NVENC/NVDEC 路径（默认 OFF，
stub 短路）；`UCODEC_WERROR`、`UCODEC_ENABLE_ASAN`（S3 门禁）、
`UCODEC_BUILD_TESTS/EXAMPLES`。

## 5. S7+ 形态预告（保持 §2 决策）

- **S10 已落地（§3.11）**：codec 描述符表 + probe 矩阵化（公共面
  重构于 0.x 窗口完成）+ NVENC/NVDEC per-codec 试探；**B1 已落地
  （§3.12）**：VP9/AV1 行 + 假阳性修复；**B2 已落地（§3.13）**：
  packet_format/extradata 播放器胶水小面。多格式兼容三批
  （0.1.2/0.1.3/0.1.4）全部闭环。
- S6 已落地不再预告：ra_harness RA 闭环（RAM/dmabuf-in 编码 → 丢包/
  延迟/抖动链路 → 解码 + EGL 渲染）与 E2E-7 长稳（run_soak_ra.sh
  双门禁：进程内 /proc/self 断言 + 外部采样同窗同阈互为印证，§3.9
  取舍）。
- S7 已落地不再预告（§3.10）：B 帧/回调签名 dts+key、错误密度型
  回退、find_package(ucodec) package config、`+nvenc` 版本后缀；
  r600 probe 噪声经评估**拒绝实现**（取证可见性优先）。
- NVDEC 侧 DMABUF 输出（cuvid 无系统内存→DRM_PRIME 路径，见 §3.6
  证据）——项目收尾后仅存的代码债。
- **Intel（iHD）已验（2026-11-20，uzero 机核显 BIOS 启用）**：
  E2E-2 "ok"（VCE 吃手造映射帧的最后一跳闭环）、hevc_enc 位=1、
  va_driver 形态（"Intel iHD driver for Intel(R) Gen Graphics -
  24.2.2 ()"）、`ra_harness --dmabuf-in` "ok"（VCE 零拷贝 RA 闭环
  首次真机）、E2E-6 VCE 录屏 + soak 编码侧长稳全绿；**iHD VCE B 帧
  接受度=否**（open 收、运行期首 B 帧死，双 codec 同形）→ VAAPI
  bf=0（§3.10 修订）；i965 2.4.1 在 Comet Lake vaInitialize 失败
  （单驱动形态）。**拓扑边界（双卡机）**：显示 GPU ≠ VAAPI GPU 时
  r600 老驱动 EGL 跨设备导入全拒（1797/1797）——单卡 Intel 部署
  不适用；r600 churn egl_black 遥测对照在 Intel 节点不可做（跨设备），
  r600 节点同 GPU（DISPLAY=:0）已于 2026-11-20 完成并关账（§3.9：
  churn 黑非内容、当驱动态伪影 1.5% vs S6 当日 31%）。
  **新评估债**：多 VAAPI 节点机的 first-wins 节点选择（现以 env
  覆盖）——能力感知选择待将来真需求出现再评估。
- S3/S5 已落地不再预告：解码 `output=DMABUF` 与 `ucodec_egl_*`
  （§3.6）；E2E-6 录屏与 encode 侧 soak（§3.8）。

## 6. 0.3.0 直调收尾（libav* 移除，已定）

- **范围**：CMake 依赖、运行时 NEEDED、公共头、测试、示例、E2E 脚本
  全部不再出现 libavcodec/libavutil/libavformat；`cmake/FindFFmpeg.cmake`
  与 `src/common/ffmpeg_util.h` 删除。软件链槽各绑上游库：
  x264/x265（编码）、SVT-AV1（编码）、OpenH264/libde265（解码）、
  libvpx（VP9 编解）、dav1d（AV1 解码）。
- **补齐的直调引擎**：VAAPI HEVC 编码（VPS/SPS/PPS + packed slice
  header，iHD 对齐 CTU 32 / 16 对齐 surface + conformance window）、
  H.264 编码修正（IDR frame_num=0、参考表重建、CABAC 对齐的 packed
  slice header）、VP9/AV1 软编、H.264/HEVC 软解。
- **能力诚实收缩**：VAAPI VP9/AV1 编码与 VAAPI AV1 解码无直调引擎，
  能力位如实 0，链落 NVENC/软件；不保留任何 libav 兜底。三条形状
  作为硬件门槛技术债登记在 `TECH-DEBT.md`（TD-01/02/03）。
- **已知第三方限制**：libde265 1.0.16 在部分 B 帧时域 MVP 路径读取
  未初始化堆；进程内初始化过 libva 后可能让个别非参考 B 帧重建漂移
  （独立进程正确；直调 VAAPI 不受影响）。交叉验证的软件参考路径用
  零填充分配恢复"新进程"确定性（TESTING §软件参考确定性），库本身
  不做全局 allocator 干预。
- **门禁**：Intel 直调机 ctest 31/31（含 VAAPI HEVC 编解码回环、
  HEVC 逐像素交叉验证、EGL P010 导入、soak 与 e2e）；CPack 两包
  （runtime + dev）出包与 ldd 无 libav* 检查见 TESTING §6。
