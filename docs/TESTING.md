# ucodec 测试矩阵与边界清单 (TESTING.md)

## 1. 运行方式

```bash
cmake -B build && cmake --build build -j
cd build && ctest                     # 全部
ctest -L unit                         # 单元
ctest -L e2e                          # E2E（E2E-1/2/3/4/5/6/7 + 回退变体 + soak）
ctest -L perf                         # 1080p 编码性能门禁
ctest -R fallback                     # 回退状态机三态 + dmabuf-nohw
ctest -L nvenc                        # NVENC/NVDEC 路径（无硬件自动 SKIP）
ctest -L dmabuf                       # DMABUF/EGL 路径（VAAPI 机真跑）
ctest -L soak                         # 长稳门禁（编码侧 soak_encode 2×60s
                                      #   UCODEC_SOAK_SECS；RA 闭环 soak_ra
                                      #   2×60s UCODEC_RA_SECS；取证跑均用
                                      #   600 直接调脚本，≥10min/相）
```

调试构建加 ASan：`cmake -B build -DUCODEC_ENABLE_ASAN=ON`（S3 起对
DMA-BUF/E2E 强制；第三方 teardown 泄漏由 `tests/lsan-suppressions.txt`
压制，库自身分配必须干净）。
NVENC 验证构建：`cmake -B build-nvenc -DUCODEC_ENABLE_NVENC=ON`。

## 2. 单元与机真门禁（项数随构建形状）

| 项 | 覆盖 | 关键边界 |
|---|---|---|
| probe | NULL 参数；结果自洽（有 vaapi 则节点串合法；矩阵恒枚举全部 codec 行且串 NUL 终止，has_vaapi=0 ⇒ vaapi 位全 0；has_nvenc/has_nvdec = 各行位 OR）；last_reason 非空；重复调用稳定（矩阵逐行逐位比对） | 无 /dev/dri、权限不足、驱动损坏（本机即 NVIDIA 无 VAAPI 场景） |
| api_boundary | create NULL/坏配置（codec/尺寸/fps/bitrate/超限）；NULL/垃圾/已 destroy 句柄的全部入口；帧 NULL data、尺寸不匹配、非法格式；DMABUF+prefer_hw=0 拒绝；encode_dmabuf 的 UNSUPPORTED；**10-bit 面**：P010/YUV420P10 输入到 8-bit 编码器 → `INVALID_ARG`（不截断），两格式的 plane_count 与 FMT_NONE=0 | 全部返回 INVALID_ARG / UNSUPPORTED，不段错误；double destroy 幂等 |
| fallback_hw_ok | 真实机器状态：路径与 probe 一致；prefer_hw=0 → SW | — |
| fallback_no_hw | FORCE_NO_HW：probe 全 0；编码/解码回退 SW 且 reason 可查；禁止回退 → NO_DEVICE | 不静默降级 |
| fallback_hw_fail | FORCE_HW_FAIL（节点在、试编解码失败）：回退 SW 带原因；禁止回退 → HW_FAILED | 硬件可用但试编码失败 |
| fallback_dmabuf_no_hw | DMABUF 输出 + 无硬件：恒 NO_DEVICE（allow_sw_fallback 两态）；prefer_hw=0 → INVALID_ARG | DMABUF 无 SW 跳语义 |
| encoder_ram | h264/hevc 往返（30/10 帧解码计数相等、尺寸、格式）；首包关键帧；Annex-B 起始码；低延迟逐帧出包；码率影响输出体积；NV12 输入；超大分辨率拒绝；**S7：录屏 bf=3 语义（dts 严格递增、pts 集合无损、key 位与 NAL 级一致、40 帧解码回环）+ 低延迟 dts==pts 恒等式**；**0.1.3：vp9（libvpx）/av1（SVT-AV1）SW 往返——引擎未编入构建时诚实 SW_FAILED + SKIP** | 空帧、bitrate=0 等（api_boundary） |
| decoder_ram | 内嵌 5 帧码流精确计数；PTS 透传；截断包不崩溃且会话可用；垃圾包 10 轮不崩溃；size=0/负数；连续错误注入后回退或持续报错（不卡死）；**S7：flapping 会话密度切换（24 错/32 窗触发器；SW-only 机不卡死不切换的诚实形状；VAAPI/NVDEC 机 reason 留痕 "error-density"）**；**0.1.3：四行试探流整包一喂 ≥1 帧（h264 64x64 + hevc/vp9/av1 256x256——钉死 probe trial 的包形状与尺寸规则）**；**0.3.2：x265 直成语料——30 帧 B-pyramid 与 16 帧 Main10 重排尾巴 N/N 帧 + 显示序 PTS 严格递增、1 帧 HEVC EOF；4:2:2-10/4:4:4-10/4:2:0-12 在 Annex-B 首 VCL 与 LP+hvcC create 两形均诚实拒绝（无 "OK+0 帧"），4:2:0-10 hvcC 仍可创建** | 坏包风暴；重排尾巴丢帧；越界形状静默 |
| dmabuf_output | 链尽语义（NO_DEVICE/HW_FAILED，绝不静默 SW）；NVDEC 拒绝留痕（NVENC 构建真跑）；VAAPI 机真导出：fd 回调内活/回调后死、NV12 描述符（planes/fourcc/stride）、fd 计数不漂移、ram 回调不触发、错误注入不切 SW | 驱动导出形态差异（r600 双 layer 展平） |
| enc_dmabuf_input | 全机会话形状：SW/NVENC 会话 encode_dmabuf → UNSUPPORTED 且会话仍可用于 RAM；VAAPI 机会话内坏输入三态（INVALID_ARG/UNSUPPORTED）；VAAPI 机内部导入函数输入校验（负 fd/零 stride/尺寸不符 INVALID_ARG，多 object/非 NV12 UNSUPPORTED）+ **decode-export → 导入 → 下载逐字节回路**（导入发生在导出回调内；导出方 fd 关闭后 VA surface 仍有效；fd 计数不漂移） | 导入需 VAAPI 但无需 VCE（r600 可跑）；喂入粒度：直调解码器以 AU 为包单位（Annex-B 契约，DESIGN §3.7） |
| packet_formats | **0.1.4**：LP 模式回环（SW 编码产物合成 avcC/hvcC + 逐帧 MP4 样本 → 帧数与 Annex-B 等价）；vp9/av1 双模式恒等直通；非法 packet_format/LP 缺 extradata → INVALID_ARG；畸形 extradata → bsf init 只警告（创建通过）、转换期拒绝 → INVALID_ARG + 0 帧 | 机器无关纯 SW 合成 |
| egl_import | 全非法参数不崩溃；GBM NV12 真导入（fd/texture/image 无泄漏、可重复）；**会话 19：解码 dmabuf → 同 GPU EGL 真门禁**（公共 API DMABUF 直调解码 vp9 8-bit 与 Profile2 10-bit 灰度 → EGL 设备平台 `EGL_PLATFORM_DEVICE_EXT`+`EGL_DRM_RENDER_NODE_FILE_EXT` 匹配 `UCODEC_RENDER_NODE` → `ucodec_egl` 导入 → samplerExternalOES 渲染采样：NV12 对照 RGBA≈128、P010 12/12 导入且 RGBA≈127/128/127、modifier 非零）；无 EGL/GBM/VAAPI/Profile2 全链自动 SKIP | 无头机器；`UCODEC_RENDER_NODE` 指向 decode 节点（设备平台绕开 X 主 GPU 的跨设备导入） |
| va_h264_host（E5a） | **机器无关 VLD host 门禁**：位读/SPS/PPS 回环（E4 writer 形状 + 裁剪尺寸）；POC type 2 推导 + 滑动窗口；frame_num gap → filler 进 short-ref 且不出队；**x264 语料矩阵**（default/no_b/cavlc/ref4_b3/slices4/crop_h 等九形态：全切片头解析、参考列表构建、48 帧计数、POC 分段单调、pts 排列性）；**JCT-VC/FATE conformance 139 向量**（UCODEC_H264_CONFORMANCE_DIR 暂存，缺席诚实 SKIP）：passed/contract-excluded（场型 PAFF/MBAFF）/pool-limited（32 项 DPB 上限→回退链）三分账，host 层失败恒 0 | 全部无 GPU 可跑；语料由 corpus_gen.h 直调 x264 API 生成 |
| va_direct_crossval（E5a） | **VAAPI 机真门禁**：直调 va 槽 vs openh264 软解**逐像素+pts 序列一致**（x264 九形态 + 内嵌试探流）；公共 API 回环（编码→直调解码，40 帧计数/pts/NV12）；DMABUF 输出腿（32 帧 fd/plane/尺寸）；h264/hevc dec probe 位来自直调 trial（production 即直调路径）；**E5b hevc 三腿**：直调 va 槽 vs de265 软解逐像素（x265 六形态）、公共 API 回环（x265/x265-via-va 编码→直调解码）、DMABUF 输出腿 | 无 VAAPI 机诚实 SKIP（同其他 crossval 形状） |
| va_hevc_host（E5b + 0.2.0 放开） | **机器无关 hevc VLD host 门禁**：合成 VPS/SPS/PPS/切片 writer 回环（Main 8-bit 4:2:0）；IP 流/POC 重排窗/缺帧 RPS 别名/IDR 重置/CRA join RASL 跳帧/EOS sequence 语义/SPS 换链/PPS 扩展载荷解析（multilayer/3d/scc 位级镜像 + 截断保留形状 + SPS SCC curr_pic_ref 位形回归）；**x265 语料六形态**（default/no_b/b4_ref4/sao_off/wpp_off/crop_h：全零切片失败、帧数精确、pts 排列性）；**FATE hevc conformance**（UCODEC_HEVC_CONFORMANCE_DIR 暂存，缺席诚实 SKIP）：passed/excluded/failed 三分账（**186 通过 / 排除 2**（EXT_A×2 + TSUNEQBD = 参考实现同拒）——PS_A_VIDYO_3 与 MVHEVCS×4 自排除面翻转，DESIGN-ENGINES §5.13） | 全部无 GPU 可跑；语料由 corpus_gen.h 直调 x265 API 生成 |
| va_direct_crossval（0.2.0 翻转向量） | **VAAPI 机真门禁（ConformanceFlipVectors）**：14 个翻转向量三分账——直调 vs de265 软解 **逐像素+pts 全绿 13 个**（BUMPING 49 / NUT×2 34 / RPS_C×2 40 / RPS_D×2 68 / SLPPLP×2 33 / TSCL×2 73 / VPSID×2 33 帧；NUT×2 严格次序已在 0.2.0 关闭 §5.13 开口项）；**契约闸 UNSUPPORTED 1 个**（PS_A 的实载荷 PPS 闸）如实报告不计败。0.2.0 记录修正：SLPPLP/TSCL/VPSID 此前路由根因是 PTL 渐进标志（Main10 集 unspecified），非 SPS 扩展标记 | 无 VAAPI/向量缺席诚实 SKIP；UCODEC_HEVC_CONFORMANCE_DIR 挂接 |
| va_direct_crossval（0.2.0 10-bit） | **VAAPI 机真 10-bit 门禁**：hevc **ConformanceMain10Vectors**（按 SPS 位级发现 profile_idc=2 全集，15 个：11×10-bit + 4×8-bit 声明）直调 vs 软解**逐像素**（P010↔yuv420p10le 跨格式分支 / 8-bit 走 NV12↔YUV420P）；hevc Main10 语料四形态 + DMABUF 腿（`DRM_FORMAT_P010`、2 plane）；vp9 **Profile2** 三形态逐像素 + DMABUF 腿 + `vp92-2-20-10bit-yuv420` conformance 向量 | 无 VAAPI 或驱动无 Main10/P2 profile 诚实 SKIP/UNSUPPORTED 下传；r600（无 10-bit 单元）全腿 SKIP |
| va_vp9_host（E5c + 0.2.0） | **机器无关 vp9 host 门禁（无参数集家族）**：合成头 writer 回环（Profile0 8-bit 4:2:0）；inter found_ref/lf_delta 携带/show_existing/缺 ref 拒绝/seg 推导（qlookup 值对表）/超帧切分（marker+回显+尺寸场）/坏索引拒绝/整包一帧契约；**10-bit qmul 行**（SegDerivationTenBitQmulRow：dc[1][100]=369 / ac[1][100]=441，8-bit 行不变）；**libvpx 语料六形态**（default/altref/tiles2/lossless/er/odd_size：altref 实证 invisible 帧经 show_existing 交付，交付数=编码帧数）；**FATE vp9-test-vectors conformance**（UCODEC_VP9_CONFORMANCE_DIR 暂存 .ivf，缺席诚实 SKIP）：passed=226/failed=0 形状 | 全部无 GPU 可跑；语料由 corpus_gen.h 直调 libvpx API 生成 |
| perf_encode_1080p | 1080p 静态 200 帧，x264 单线程（ctest 注入 UCODEC_ENC_THREADS=1） | ≥60 FPS（UCODEC_PERF_MIN_FPS 可调） |
| nvenc_roundtrip | probe 位与 reason（per-codec 矩阵行）；NVENC h264 编码→NVDEC 解码往返（帧数/尺寸/NV12）；HEVC NVENC 编码→软解验证（试探未过则跳且 reason 留痕 trial/create-fail 两形；0.1.2 起 hevc_cuvid 试探位把过，P600 四试探全 ok 实证）；denied-SW 仍走 NVENC；pts 严格递增 | 无 NVENC 机器/构建自动 SKIP；混合机（VAAPI+NVIDIA）VAAPI 优先断言 |
| nvenc_crossval（会话 19：NVDEC 10-bit） | **P600 真机 10-bit 门禁**：直调 cuvid vs 直调软解逐像素——`Hevc10DecodePixelExact`（x265 Main10 10 帧 vs de265）与 `Vp9Profile2DecodePixelExact`（libvpx P2 10 帧 vs vpx-vp9），期望 `UCODEC_FMT_P010`（驱动 P016 高位对齐面）+ pts 一致；语料 `bframes=0`（cuvid 显示回调按显示序、时间戳按解码序标注，软解参考同形，见 §5.15）；`OutOfContractChromaIsUnsupported`（x265 4:2:2-10 直调语料 → 公共 API 硬件会话首包 `UNSUPPORTED` 且 0 帧；构建无 4:2:2 时诚实 SKIP） | 无 NVENC/NVDEC 构建或驱动无 10-bit 会话诚实 SKIP；DMABUF 输出仍不支持（E1 follow-up） |

## 3. E2E（tests/e2e/*.sh，ctest 注册）

| 项 | 步骤 | 验收 | 状态 |
|---|---|---|---|
| E2E-1 编码闭环 RAM | encode_harness 60 帧 640x360 → MP4（双 ctest 变体：`e2e_encode_ram` 跑默认低延迟形状、`e2e_encode_ram_no_low_latency` 传 `--no-low-latency`——S9 修复前脚本硬编码该参使两变体同形） | ffprobe: h264/640/360；`-count_frames` 帧数=60；文件非零 | ✅ |
| E2E-2 编码 DMA-BUF | encode_harness --dmabuf 两遍回环：RAM 编码 → dmabuf 解码导出 → encode_dmabuf 二遍编码 | 机器自适应三形皆 PASS：VAAPI+VCE "ok"（二遍流 ffprobe h264/640/360）；VAAPI 无 VCE "unsupported"（24 帧全拒、零包，r600 实测）；无 VAAPI "not-run"（与 probe 一致）；partial/混装恒 FAIL | ✅ S4（r600 全拒 + 本机 not-run）→ **VCE "ok" 形状 2026-11-20 在 iHD 上真机闭环**（uzero 机核显启用，24 帧全吃零拒绝 + `--dmabuf-in` "ok" 90 帧同证） |
| E2E-3 解码闭环 RAM | player_harness 解复用 → 解码 → 计数/格式/PTS | 帧数=48、640x360、yuv420p、pts 单调 | ✅ |
| E2E-4 解码 DMABUF+EGL | player_harness --dmabuf --egl：24 帧 640x360 | path=vaapi、frames=24、fourcc=nv12、fd_valid、pts 单调、EGL 导入采样非黑（无 GL 上下文的机器 EGL leg 跳过不算失败） | ✅ S3（r600 真机 24/24 + egl:ok） |
| E2E-5 回退安全 | E2E_FORCE_NO_HW=1 跑 1/3 | 自动 SW、path=="sw"、输出可解码 | ✅ |
| E2E-6 录屏场景 | 连续 1080p 编码 MP4：h264 300 帧 + hevc 150 帧（--no-low-latency 录制向参数） | 非零、可播（ffmpeg 解码 null）、codec/尺寸、帧数精确、时长 = 帧数/fps ±0.25s | ✅ S5（双机 SW 路径通过；VAAPI/NVENC 机自动走硬路径）；S7 起 --no-low-latency 带 B 帧（SW 录屏 `has_b_frames=2` 实证、dts mux 门禁原样通过） |
| soak_encode（E2E-7 编码侧前置） | 两相：continuous（--secs 实时配速 1080p 单会话）+ churn（--churn-secs 进程内 create→encode→flush→destroy 循环）；/proc 采样 fd/VmRSS | fd +4 / RSS +48MiB 窗间漂移（中段基线）；相退出码 0；连续相输出可播且帧数 = 秒×fps 精确 | ✅ S5（ctest 60s/相 + 双机 ≥10min 取证；首版曾以"首段基线"误报 SW x264 暖机 +800MB，窗口语义修正见 DESIGN §3.8） |
| E2E-7 功能（e2e_ra） | ra_harness 闭环四腿：h264 1080p 5% 丢包+延迟抖动 600 帧；hevc 240 帧干净+延迟；控制端 --dmabuf --egl（机器自适应）；被控端 --dmabuf-in（E2E-2 结构延伸，三形） | 每腿 harness 自断言 + 脚本交叉：丢包注入器必须咬到（≥3 丢）、解码 ≥90%、净尾窗帧数精确/单调/末帧命中、luma 非零、dmabuf fd 活、EGL 非黑 | ✅ S6（本机 not-run 形状真跑） |
| E2E-7 长稳 ≥10min（soak_ra） | 两相：continuous（--secs 实时配速 RA 闭环，单编码+单解码会话保活，0.1% 丢包+50ms 延迟）+ churn（--churn-secs 完整 RA 轮 create→12 帧→flush→destroy，两端+dmabuf/EGL 生命周期）；双门禁：ra_harness 进程内 /proc/self 采样断言（S5 窗口语义同阈值）+ 脚本外部 /proc 采样同窗同阈 | 两门禁任一 FAIL 即 FAIL；取证跑 UCODEC_RA_SECS=600（≥10min/相，双机已证）；取证必须独占 CPU（NVDEC init 竞争见 DESIGN §3.9） | ✅ S6（本机 24/24 + 10min×2 取证；AMD 机 dmabuf+EGL 全链路取证） |
| dev 包闭环（e2e_dev_config，S7） | staged `cmake --install` → 消费者项目 `find_package(ucodec REQUIRED)` → 链 `ucodec::ucodec` + `ucodec::ucodec-egl` → 运行（仅装好的头文件 + .so，无源码树）；ASan 树消费者同步带 sanitizer（否则 .so 装载序报错） | config 三件套在位、双导入目标存在、头文件/符号链接/运行全通；config 无 find_dependency（依赖由 .so NEEDED 承载，DESIGN §3.10） | ✅ S7（本机默认/NVENC 树通过；ASan 树随三构建回归） |

## 4. 硬件矩阵

| 机器 | VAAPI | 覆盖 | 状态 |
|---|---|---|---|
| 本开发机 (NVIDIA Quadro P600) | 无（va_openDriver -1） | SW 全路径、E2E-5、三态回退；NVENC 构建下 NVENC/NVDEC 全路径（试编解、往返、HEVC、denied-SW、pts 序、E2E 正向 1080p@94.7FPS）；S3：EGL GBM NV12 真导入、DMABUF 链尽语义、NVDEC dmabuf 拒绝留痕；S4：encode_dmabuf 拒绝形状 + E2E-2 not-run 形状；S5：E2E-6 双 codec 1080p SW、soak 60s×2 + NVENC 树 10min×2（连续 18000 帧配速保持 fd 46→46；churn 1953 轮零错误）；**S6：ra_harness RA 闭环全模式 + e2e_ra 四腿（5% 丢包 540+/600 解码、净尾窗精确、dmabuf/dmabuf-in not-run 形状）+ soak_ra 60s×2 双门禁；10min×2 取证双树全过：默认树连续 18000 帧 wall=600.0s 配速精确、17984 解码、fd 14→14、RSS +1.3MB 窗间、churn 5104 轮完整 RA 零错误；NVENC 树连续 NVENC→NVDEC 18000 帧 600.0s、fd 67→67、RSS 平、churn 1595 轮 latch 65%（报告项，桌面抖动敏感、方差 0.1~65%）真错误 0、fd 67→64、RSS 反降——锁死轮零泄漏坐实；NVDEC init 竞争与 monitor 竞态两案定性见 §3.9**；默认/ASan 终版 24/24；NVENC+Werror 健康窗 24/24×2 + 终版 e2e_ra/soak_ra 10min×2 PASS，**当日 ~万次 cuvid 会话后机器驱动态劣化：e2e_ra 稳定红（leg3 锁死零解码）+ soak churn 红（cuvid 失败打开路径 +260KB/轮上游泄漏被进程内 monitor 抓获）——重启预期复位，下会话验证** → **S7 重启复位坐实**（e2e_ra 11.1s / soak_ra 124.4s 双绿 + churn 探针 98 轮 1176 帧全解 latch=0/errors=0、fd 67→64、RSS 反降——与 S6 健康窗签名逐位一致，劣化窗 latch 65% → 0% 复位）；perf 156.1FPS；cpack 3 deb 不变；**S7：B 帧 dts/key 回调 + 密度回退 + find_package 闭环（NVDEC 路径密度切换随 NVENC 树全绿、e2e_dev_config 三树通过、`+nvenc` deb 出包）** | ✅ S1-S7 本机验证 |
| AMD 机 uzero-PC（Radeon HD 6450/CAICOS，Mesa r600 24.3） | 有（va 1.22） | VAAPI 正向：vaInitialize、h264 UVD 硬解；编码缺失回退（无 VCE → SW 带原因）；HEVC 试解正确报不支持；连续错误在线切换 PASSED；S3：**DMABUF 导出真跑**（E2E-4 24/24）+ **EGL 导入闭环**；S4：**DMABUF 导入真跑**（逐字节回路）+ E2E-2 全拒形状；S5：E2E-6 双 codec SW、soak 60s×2 + 10min×2（fd 4→4；churn 1701 轮零错误）；**S6：ra_harness 控制端 dmabuf+EGL 全链路真跑 + e2e_ra 四腿（leg3 dmabuf ok + EGL 采样非黑、leg4 dmabuf-in unsupported 90/90 全拒）+ soak_ra 60s×2 与 10min×2 双门禁全 PASS（终版）：连续相 17984 解码 wall=600.0、fd 13→12、RSS 133372→133380kB 平、egl_import_failures=0（[331,841] 定案为合成内容亚黑像素非驱动问题）；churn 1036 轮 **12432 帧全解零错误**（VAAPI init 同步无 cuvid 式竞争）、VA 上下文+EGLImage 生命周期 fd/RSS 全平、egl_black_samples 128/414 → **S9 同机同 GPU 复现关账**（churn 黑非内容：轮内 fill 0..11 采样 luma 恒 197/203 数学排除；重启后复现率 1.5%（600s 7/458）vs 当日 31%，当驱动态渲染伪影、库面无涉；连续相 [331,841] 内容亚黑逐点复现，基值实为 192）**；默认（终版）/ASan 构建 ctest 24/24 双绿；**S7：B 帧/EGL 全链路下 e2e_ra 四腿 + soak_ra 60s×2 复绿；**密度回退真机切换 PASSED**（r600 对内嵌码流 UVD 静默丢帧的形状 24 错+8 好恰踩中"OK 时刻越线"评估缺口——统一每结果评估后 VAAPI→SW 切换、reason "error-density>=24/32" 留痕）；终版 25/25 | ✅ S2-S7 远程验证（2026-11-19，S7 树 ~/ucodec-s7/） |
| Intel 核显（iHD，uzero 机核显 BIOS 启用，Comet Lake UHD 630 + i7-10700） | 有（va 1.22 / iHD 24.2.2；**i965 2.4.1 在此代 vaInitialize 直接失败**——单驱动形态） | **VCE 正向全链路首次真机（2026-11-20，S1 累积债闭环）**：probe 双 codec 编解码位全 1（va_driver="Intel iHD driver for Intel(R) Gen Graphics - 24.2.2 ()"——截断形态确认）；**E2E-2 "ok"**（24 帧手造映射帧 VCE 全吃零拒绝）+ **ra_harness --dmabuf-in "ok"**（90 帧导出→喂入→VCE 零拷贝 RA 闭环首次真机）；E2E-6 VCE 1080p 录屏（h264+hevc，bf=0 修订后）+ soak_encode 60s×2（连续+churn fd/RSS 门禁）全绿；dmabuf 双单测真跑（NV12/2 平面公共形态）；**iHD VCE B 帧实证修订**：bf=3 open 照收、运行期首个 B 帧编码失败（h264/hevc 同形、~第 4 帧）——创建期回退链覆盖不到的第三种失败形态 → VAAPI 双 codec bf=0（DESIGN §3.10 修订）；**解码 dmabuf 导出长跑**：1797 帧导出 fd 13→13、RSS 平、monitor ok（soak_ra 相 1）；**拓扑边界**：显示 GPU（r600 Caicos）≠ VAAPI GPU（iHD）时 r600 老驱动 EGL 跨设备导入 1797/1797 全拒——双卡机结构性，单卡 Intel 部署（核显即显示）不适用；**多节点语义确认**：probe first-wins 默认仍选 renderD128（r600），Intel 节点经 UCODEC_RENDER_NODE 选入——能力感知节点选择记为评估债 | ⚠️ 默认 r600 节点 25/25 不受影响；**Intel 节点 22/25**（3 项红均为跨设备 EGL 拓扑：E2E-4/e2e_ra leg3/soak_ra 的 EGL 采样门禁）——VCE 编码侧与 dmabuf 导出侧全绿 ✅（2026-11-20） |
| NVIDIA + NVENC/NVDEC | 可选 | S2 路径；S3 dmabuf 拒绝路径（NVENC 构建） | ✅ 同本开发机（P600） |

> 注：连续错误在线切换（VAAPI→SW）的状态机由
> `UCODEC_INJECT_DECODE_ERRORS` 驱动验证；S2 已在 AMD VAAPI 机上
> 实测真切换通过；S7 密度触发器（24/32 窗）在同一机器族实测
> （VAAPI/NVDEC 双路径，DESIGN §3.10）。AMD CAICOS 机的 va_driver 字段被 64 字节截断
> （Mesa vendor string 很长，如 "Mesa Gallium driver 24.3.0-1deepin10
> for AMD CAICOS (DRM 2.50.0"）——显示性问题，不改变能力位。

## 5. 边界安全专项（S3 起加强）

- ASan 门禁（`-DUCODEC_ENABLE_ASAN=ON` Debug 构建，ctest 全绿为准）：
  DMA-BUF fd 生命周期、EGLImage/texture 释放、probe 的 libva 上下文
  （S3 抓到并修复失败路径 880B/节点泄漏）。第三方 teardown 泄漏
  （x265/libdbus/Mesa VA 驱动）由 `tests/lsan-suppressions.txt` 精确
  压制，ucodec 自身分配零容忍。
- 下载门禁：RAM 模式统一走直调 VA 下载路径（vaDeriveImage/
  vaGetImage），DMABUF 回调作用域内置 forbidden 标志——Debug 断言、
  Release 拒绝（EPERM），杜绝"DMABUF 模式静默下载"。
- 连续坏包风暴（decoder_ram 已含）达阈值切路径，不崩溃不无限重试。

### 软件参考确定性（libde265 1.0.16）

libde265 在部分 B 帧的时域 MVP 路径读取未初始化堆。新进程里这些
字节是零页，输出正确；同一进程若已创建过 VAAPI 会话，libva/iHD
释放的堆块被 libde265 复用后，个别**非参考 B 帧**的重建会漂移
（实测 E5b 320x240 语料 40 帧中 3 帧，逐像素差值 19-27；直调 VAAPI
解码与 FFmpeg 原生解码一致，不受影响）。这是库外缺陷，公开 API
无法定位或修补其内部 MV 元数据。

测试对策（`tests/unit/crossval_util.h` 的 `HeapFillScope`）：软件参考
解码期间调用 `mallopt(M_PERTURB, 255)`，让 libde265 的新分配清零，
复现"新进程"的确定输出；解码结束恢复原值。仅测试进程、仅参考腿，
不改变被测直调引擎，也不在库运行时改全局 allocator。生产侧的
已知限制记录于 API.md 解码器章节。

## 6. 打包验证

```bash
cd build && cpack
dpkg-deb -c libucodec0_*.deb     # libucodec.so.0.3.2 + so.0
                                  # + libucodec-egl.so.0.3.2 + so.0
                                  # + ucodec-probe
dpkg-deb -c libucodec-dev_*.deb  # ucodec.h + ucodec_egl.h + 两个 so 链接
                                  # + lib/cmake/ucodec/ 三件套（S7）
dpkg -i libucodec0_*.deb libucodec-dev_*.deb  # 需 root
```

无 root 环境等价验证（S1 会话采用）：`dpkg-deb -x` 抽取两包 → 编译
纯 C 程序链接 `-lucodec` → 运行 probe + encoder create 回退 → 运行
抽取出的 `ucodec-probe`。S7 起改用更强的 `e2e_dev_config` ctest：
staged install + `find_package(ucodec)` 消费者全闭环（含 ASan 树）。

NVENC 构建出包：`cd build-nvenc && cpack`——依赖同默认构建
（nvenc/cuvid 直调引擎运行时 dlopen 驱动库，无额外 NEEDED）。S7 起版本
带 `+nvenc` 后缀（如 `0.3.2+nvenc`）：默认与 NVENC 两套 deb 可同目录
共存不混淆，dpkg 升级序 `0.3.1 < 0.3.2+nvenc`（DESIGN §3.10）。

`ldd libucodec.so` 必须只出现 libva/libdrm 与直调编解码库
（libx264/libx265/libvpx/libdav1d/libde265/libopenh264/libSvtAv1Enc），
不得出现 EGL/GLESv2 或任何 `libavcodec/libavformat/libavutil`；
`ldd libucodec-egl.so` 才出现 EGL/GLESv2。
