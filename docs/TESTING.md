# ucodec 测试与边界验证（当前门禁）

> 状态：**当前有效（2026-11-30）**。
> 本文件只记录当前测试矩阵、边界清单与通过标准；历史测试计数/旧硬件
> 矩阵不再保留在文档中，需要追溯时查 git 历史。
> 目标：每次会话用同一套可复现命令判断“是否真的通过”，避免多轮会话后
> 把 SKIP、旧结果或环境噪声当成通过。

## 1. 通过标准（先定义再跑）

- **通过** = 指定构建形态下，目标测试实际执行并满足断言；SKIP 只允许在
  当前 fleet 确实缺少该硬件/显示时发生，且必须记录原因。
- **不通过** = 断言失败、超时、崩溃、泄漏门禁失败、或“预期有硬件但测试
  SKIP”。
- **假绿禁止**：不得用 `-jN` 并发失败后改口“环境问题”；必须串行复跑并
  记录两次结果。不得把“0 帧但返回 OK”当通过：硬件会话连续 64 个
  非 flush 包零输出会被无输出看门狗回退/报错（§4.1）。
- **能力诚实**：没有直调引擎的形状，测试应断言 `UNSUPPORTED`/0 帧/0 能力
  位，而不是接受“静默软解”或“OK + 0 帧”。

## 2. 构建矩阵

| 形态 | 配置 | 用途 |
|---|---|---|
| `build-all` | `UCODEC_WERROR=ON`，NVENC=OFF | 默认门禁；软件全路径 + VAAPI 已有硬件时 |
| `build-nv` | `UCODEC_WERROR=ON`，`UCODEC_ENABLE_NVENC=ON` | NVENC/NVDEC 门禁（P600 / RTX 5090） |
| `build-asan` | `UCODEC_ENABLE_ASAN=ON`，Debug | 内存/句柄/fd 生命周期 |
| `build-asan-nv`（RTX） | `UCODEC_ENABLE_ASAN=ON`，`UCODEC_ENABLE_NVENC=ON`，Debug | NV 真机 ASan；运行时需 `ASAN_OPTIONS=protect_shadow_gap=0`（否则 `cuInit` 报 `CUDA_ERROR_OUT_OF_MEMORY`） |
| `build-lgpl` | `UCODEC_BUILD_26X_PLUGIN=OFF`，`UCODEC_BUILD_TESTS=OFF` | 无 x264/x265 的 LGPL 核心构建 + `readelf` 检查（P0-4） |

```bash
cmake -B build-all -DUCODEC_WERROR=ON
cmake --build build-all -j
ctest --test-dir build-all --output-on-failure

cmake -B build-nv -DUCODEC_WERROR=ON -DUCODEC_ENABLE_NVENC=ON
cmake --build build-nv -j
ctest --test-dir build-nv --output-on-failure   # GPU/soak 串行

cmake -B build-asan -DUCODEC_ENABLE_ASAN=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure
```

## 3. 测试分层

| 层 | 目的 | 示例 |
|---|---|---|
| 单元 | 公共 API 语义、配置校验、句柄安全 | `probe`、`api_boundary`、`format_map` |
| 主机层 | 解析/DPB/参数缓冲，无 GPU | `va_h264_host`、`va_hevc_host`、`va_vp9_host` |
| 交叉验证 | 直调引擎 vs 软件参考，逐像素/PTS | `va_direct_crossval`、`nvenc_crossval` |
| E2E | 公共 API 闭环、dmabuf/EGL、录屏/RA | `e2e_*` |
| 长稳 | fd/RSS 漂移、会话 churn | `soak_encode`、`soak_ra` |
| 性能 | 1080p 编码吞吐 | `perf_encode_1080p` |
| 打包/ABI | debhelper 出包、find_package、NEEDED、安装后冒烟 | `e2e_dev_config` + `tests/packaging/check_debs.sh` + `debian/tests`（autopkgtest） |
| 插件边界 | GPL 插件 ABI、用户目录、缺失回退 | `plugin_loaded`、`plugin_missing`、`plugin_user_dir` |
| 安全 | 解析器模糊测试、恶意流 | `fuzz_*`（libFuzzer 5 目标 + 种子语料，`-L fuzz`） |

## 4. 当前 ctest 清单（38 项）

> 以 `ctest -N` 为准；`egl_import` 在无 GBM 的构建中不生成（则 36 项）。
> 注意两种不同的“跳过”形状：
>
> - **CTest SKIP**：仅 `e2e_decode_dmabuf_egl`（`SKIP_RETURN_CODE=77`），
>   ctest 汇总显示 Skipped；
> - **gtest 自跳过**：unit 测试用 `GTEST_SKIP()` 退出 0，ctest 仍报
>   Passed，只能从 `--output-on-failure` 日志看到原因。
>
> 所以“ctest 全绿”不等于硬件腿都跑过；预期有硬件的取证跑必须核对日志里
> 的 SKIP 行，或直接设 `UCODEC_REQUIRE_HW`（见 §4.1）让缺失硬件变红。

### 4.1 GPU 串行与硬件门禁

**GPU/soak 串行（ctest 资源锁）**：所有可能打开设备会话的测试——`probe`、
`node_select`、`decoder_ram`、`nvenc_roundtrip`、`dmabuf_output`、`fallback_*`、
`va_direct_crossval`、`nvenc_crossval`、`perf_encode_1080p`、`egl_import`，
以及全部编码/解码类 `e2e_*` 与 `soak_encode`/`soak_ra`——都带
`RESOURCE_LOCK "gpu"`。`ctest -jN` 因此不会同时驱动两个硬件会话（NVDEC
并发 latch 是已定性的测试环境伪影；现在它会被无输出看门狗转成
回退或 `HW_FAILED`，不再假绿）。**串行仍红即真实失败**，
不得记成“环境问题”。

**`UCODEC_REQUIRE_HW`（硬件必须在位）**：默认不设 = 无硬件时诚实 SKIP。
CI/取证跑用值声明该 runner 应有的硬件：

| 值 | 语义 |
|---|---|
| `1` / `all` | 所有硬件族必须在位 |
| `va` | VAAPI 必须在位（dmabuf 输出腿同样要求） |
| `nv` | NVENC/NVDEC 必须在位 |
| `egl`（别名 `dmabuf`） | EGL/GBM 显示与 dma-buf import 必须在位 |
| 逗号列表（如 `va,egl`） | 列出的族必须在位 |

命中的缺失硬件从 SKIP 变为 **FAIL**（gtest 腿经 `UC_SKIP_NO_HW` 宏；
`e2e_decode_dmabuf_egl` 在脚本内检查）。示例：

```bash
# Intel 节点：VAAPI 与 EGL 必须真跑，NV 腿允许诚实 SKIP
UCODEC_REQUIRE_HW=va,egl ctest --test-dir build --output-on-failure
# P600：NVENC/NVDEC 必须真跑
UCODEC_REQUIRE_HW=nv ctest --test-dir build-nv --output-on-failure
# 研发机：不设变量，无硬件形态保持诚实 SKIP
```

"引擎/语料不可用（构建或外部语料缺失）"类 SKIP 不归硬件门禁管；它们是
构建矩阵问题，应在 CI 构建阶段解决。

| # | 名称 | 层 | 硬件要求 | 期望 |
|---|---|---|---|---|
| 1 | `probe` | unit | 无 | 矩阵自洽；无设备不崩 |
| 2 | `api_boundary` | unit | 无 | 非法参数/句柄返回明确状态；零帧 flush 不阻塞且会话可继续用；内部引擎槽默认 `request_keyframe`/`set_bitrate`/`set_sw_tuning` = `UNSUPPORTED`、解码槽默认无线程旋钮；`set_bitrate` 越界（0/负/2^31/INT64_MAX）与销毁后句柄 → `INVALID_ARG`；`ucodec_decoder_set_threads` 的 NULL/越界（-1/257/INT32_MAX）与销毁后句柄 → `INVALID_ARG` |
| 3 | `encoder_ram` | unit | 无 | h264/hevc/vp8/vp9/av1 SW 回环；B 帧/dts/key；LL 逐帧交付（h264/hevc/vp8/vp9）；VP8 录屏 flush 排空整段；**关键帧请求**（目标帧 `key=1`、排队两次=两帧、LL `dts==pts`、录屏 dts 单调（B 帧或 VP8 lag 形状）、请求跨零帧 flush 不丢；含 VP8）；**动态码率**（四路窗口随目标、双向、重启不丢帧、key 只落在 0/重启点、录屏 dts 单调、同值 no-op；VP8 单独钉 retarget 会话语义，不参与严格窗口）；**软件编码调参（P1-7）**（`fields` 位掩码：零初始化 = 无请求且会话照常编码，填值不置位/置位无值/未知位 → `INVALID_ARG`；首帧前 preset/threads/lookahead/bframes 生效且回环帧数一致、未知 preset 不改形状、首帧后拒绝、LL 拒绝前视/B 帧、越界值与空 preset 拒绝、x265 重开参数对象、录屏档位 720p 帧池上限）；**线程预算（P1-7）**（x265 低延迟 `threads>1` → `INVALID_ARG` 且逐帧出包/dts==pts 保持；x265 `threads=200` 钳到 16 且会话不坏，SEI `frame-threads=` 断言；录屏默认 = x265 自动值且 ≤ 8；SVT-AV1 preset/threads 生效、`lookahead`/`bframes` → `UNSUPPORTED`、非法 preset → `INVALID_ARG`、录屏默认线程数严格少于显式 16；libvpx VP8/VP9 preset/threads/lookahead 生效、`lookahead=0` 逐帧出包、`bframes>0` → `UNSUPPORTED`）；**码率控制（P1-8）**（LL 四路 60 s 窗口平均 ±15%/峰值 ≤1.6x/最低窗 ≥0.6x、包数=帧数、`dts==pts`、整段可解、x264/x265/libvpx 逐调用出包；录屏 h264/hevc/vp9 `vbv_ms=500` 生效、dts 单调、平均 ±30%、整段可解；SVT-AV1 `vbv_ms` → `UNSUPPORTED` 且会话可用；`vbv_ms` 位掩码/越界（0/10001/-1）拒绝）；**运行期回退注入**（SW 会话只报错不重建、注入窗口后会话继续、reason 无 fallback 标记） |
| 4 | `decoder_ram` | unit | 无 | 内嵌流帧数/PTS；坏包不崩；形状拒绝；VP8 内嵌关键帧（`vp8`/`vp08` 别名、I420/尺寸/PTS）与坏包后关键帧恢复；h264 B 帧显示序 PTS；可恢复状态不杀会话；无输出看门狗（SW 机验证不误触发/不卡死）；VP9 超帧逐帧交付 + `pts+k`、`show_existing` 用显示包 PTS；dav1d 多 TU 包 `pts+k`；**运行期 `UNSUPPORTED` 续链**（注入：hw→下一引擎重试同包并逐像素对纯软件参考、参数集前缀重放、LP 会话重试转换后字节；SW 尾/禁止 SW/首帧后拒绝三条不续链边界）；**线程预算（P1-7）**（契约：越界/销毁后/首包后/仅 flush 后 → `INVALID_ARG`、同值幂等；OpenH264 与硬件会话 → `UNSUPPORTED` 且会话可用；libde265 预算 1/2/40(→32)/0 的 worker 数、默认 `min(cpu,4)`、会话预算优先于 `UCODEC_DEC_THREADS`、销毁后线程归零；任意预算下画面逐像素一致（libde265 在 `HeapFillScope` 下、dav1d、libvpx）；dav1d `threads=1` 当次调用内出帧；**libvpx 解码失败无 detail 不崩**） |
| 5 | `nvenc_roundtrip` | unit | NVENC | NVENC→NVDEC/SW 回环；关键帧请求（LL 下一包 key、录屏 B 帧目标帧 key + dts 单调）；动态码率（原地 reconfigure、窗口跟随、无额外 IDR、LL `dts==pts`、录屏 dts 单调）；**运行期回退**（LL 重提不丢帧/录屏前缀+续航/禁止回退/交付后失败不重提；拆除仍编码中的会话前按 NVENC API 契约 EOS flush，ASan+RTX 5090 抓到的 `nvEncDestroyEncoder` 内驱动 SEGV）；**AV1 8/10-bit 回环**（创建位深 + 序列头 `high_bitdepth`/Main profile 断言 + dav1d 解码逐帧 PSNR；P010 与 YUV420P10 输入交替；RTX 5090）；无硬件 SKIP |
| 6 | `dmabuf_output` | unit | VAAPI / NVDEC | VA dmabuf 导出描述符/fd 生命周期；**NVDEC 导出（P1-9）**：EGL/GBM 可用时会话跑在 NVDEC，否则 create 诚实 `HW_FAILED`（不降级 RAM）；**DMABUF 输入硬件失败不回退**（HW_FAILED + 路径/描述符校验不变）；**运行期形状拒绝不跳软件**（注入：路径不变、reason 含 `dmabuf output has no software hop`、触发包未被消费） |
| 7 | `packet_formats` | unit | 无 | Annex-B/LP 等价；畸形 extradata |
| 8 | `format_map` | unit | 无 | plane_count/格式映射 |
| 9-12 | `fallback_hw_ok/no_hw/hw_fail/dmabuf_no_hw` | unit | 视形态 | 三态回退/禁止回退/DMABUF 无 SW |
| 13 | `va_h264_host` | host | 无 | SPS/PPS/DPB/切片解析 + 语料；**跨 SPS 拼接逐图交付**（IDR 重锚；前 11/20 → 20/20）、同形良性变化无损、周期 IDR 控制 + **每个 IDR 后参考表无 gap filler**（IDR 状态重置，TD-30） |
| 14 | `va_hevc_host` | host | 无 | VPS/SPS/PPS/DPB/RPS + 语料 |
| 15 | `va_vp9_host` | host | 无 | 未压缩头/ref 环/超帧 + 语料（altref 用 2-pass 才真出隐藏 ARF 子帧） |
| 16 | `va_direct_crossval` | crossval | VAAPI | VA vs SW 逐像素/PTS；10-bit/dmabuf；show_existing 向量显示序 0..N-1；VA 编码关键帧请求（h264/hevc 目标帧 key + VA VLD 回环）；动态码率（h264/hevc 窗口跟随、无额外 IDR、VA VLD 回环）；**运行期回退**（h264/hevc LL 混合流 VA VLD 回环；h264 录屏 dts 偏移 +2，混合流逐像素对 OpenH264）；**跨 SPS 拼接**（h264 20 帧逐像素、hevc 同族）；**GOP 中 SPS 变化延迟重建**（无 IDR 锚点不丢帧、与无变化基线逐像素一致）；**周期 IDR+B 帧流**（keyint=5/bframes=3，SW 腿 20 帧唯一/显示序，VA 腿逐像素对 SW；TD-30，ffmpeg 6.1 仲裁） |
| 17 | `nvenc_crossval` | crossval | NVENC/NVDEC | cuvid vs SW 逐像素/PTS；h264/hevc bframes=3 显示序 PTS（0..N-1）；**AV1 8/10-bit**（SVT 语料、逐 temporal unit 喂入；cuvid 交付 NV12/P010 对 dav1d 逐像素；序列头位深断言；RTX 5090；TD-04）；**越界色度**（4:2:2 10-bit 语料先按 SPS 断言 Main422-10，再要求硬件会话 `UNSUPPORTED`、0 帧） |
| 18 | `perf_encode_1080p` | perf | 无 | x264 单线程 ≥60 FPS |
| 19 | `egl_import` | unit | EGL/GBM/VAAPI/NVDEC | dmabuf→EGL 纹理；**NVDEC NV12/P010 导出导入采样（P1-9）**：H.264/HEVC 8-bit/VP9 NV12、HEVC Main10 P010，逐帧导入 + 首帧非黑、fd 回调内有效/回调后关闭、RAM 回调不触发、50 帧 soak fd 不增长；无显示 SKIP |
| 20 | `e2e_encode_ram` | e2e | 无 | 编码→容器→可播；帧数精确 |
| 21 | `e2e_encode_ram_no_low_latency` | e2e | 无 | 录屏 B 帧形态 |
| 22 | `e2e_decode_ram` | e2e | 无 | 解复用→解码→帧数/PTS |
| 23 | `e2e_fallback_no_hw_encode` | e2e | 无（强制） | 无硬件回退 SW |
| 24 | `e2e_fallback_no_hw_decode` | e2e | 无（强制） | 无硬件回退 SW |
| 25 | `e2e_decode_dmabuf_egl` | e2e | VAAPI+EGL | 24 帧 dmabuf+EGL；无硬件 SKIP |
| 26 | `e2e_encode_dmabuf` | e2e | 视机器 | ok/unsupported/not-run 三诚形状 |
| 27 | `e2e_record_1080p` | e2e | 无 | 1080p h264/hevc 录制；帧数/时长 |
| 28 | `soak_encode` | soak | 无 | 2×60s 连续/churn；fd/RSS 门禁 |
| 29 | `soak_encode_av1` | soak | 无 | AV1 640x360 连续相 30s；fd/RSS 门禁（churn 相略，见下） |
| 30 | `e2e_ra` | e2e | 无 | RA 闭环丢包/延迟/EGL 四腿 |
| 31 | `soak_ra` | soak | 无（GPU 机更强） | 2×60s RA 闭环；双门禁 |
| 32 | `e2e_dev_config` | e2e | 无 | staged install + find_package 消费者 |
| 33 | `color_info` | unit | 无 | P1-6：SDR 三要素/HDR10 的公共 API 契约与四 codec 编码→解码查询回环（详见 §4.2） |
| 34 | `node_select` | unit | VAAPI（集成腿） | P1-10：节点枚举/选择契约（`ucodec_probe_nodes` 行序、cap 截断、参数校验）；纯选择规则（自动优先 codec 试用位→首个 VAAPI 节点；显式钉节点；未知路径/vaInitialize 失败/codec 不支持 → 具名拒绝；编码/解码位分离）；硬件集成（显式节点创建会话 reason 含 `hw-ok(<node>)`、显式不可用节点不静默换 GPU、缺 codec 节点带节点名回退 SW）；无 VAAPI 的集成腿 SKIP |
| 35 | `abi_exports` | unit | 无 | P2-1：`nm -D --defined-only` 逐符号比对，两个 `.so` 只导出 29 个 `ucodec_*` + 2 个 `ucodec_egl_*`；任何内部 C++ 符号/新增未登记入口即失败 |
| 36 | `plugin_loaded` | unit | 无 | P0-4：`UCODEC_PLUGIN_PATH` 指向构建树插件时，注册表 `x264` 工厂真实创建、`engine_id()=="x264"`；`dlopen` 校验 `ucodec_plugin_entries_v1` 的 ABI v1、两个条目（x264/h264、x265/hevc）与工厂指针；`ucodec_plugin_query` 上报 `ucodec-26x`/`libucodec-26x.so`/加载路径；公共 API `prefer_hw=0` 的 h264/hevc 创建返回 `OK` + `UCODEC_PATH_SW` |
| 37 | `plugin_missing` | unit | 无 | P0-4：同一二进制、`UCODEC_PLUGIN_PATH` 指向空目录；注册表创建与公共 API `prefer_hw=0` 的 h264/hevc 创建均返回 `UNSUPPORTED`（无句柄），原因含 `ucodec-26x`；`ucodec_plugin_query` 返回 `loaded=0` + 包名/模块名，`ucodec_plugin_set_missing_cb` 收到一次 x264/h264 通知；进程不崩 |
| 38 | `plugin_user_dir` | unit | 无 | P0-4：只设 `XDG_DATA_HOME` 时从 `$XDG_DATA_HOME/ucodec/plugins` 发现插件；`loaded_path` 指向用户目录；`ucodec_plugin_rescan` 可重复调用 |

`encoder_ram` 内含 `Av1InputRetentionBounded`（SVT-AV1 输入保留回归门禁）：600 帧
warmup 后 1800 帧窗口 RSS 增长必须 ≤16 MiB；ASan 构建跳过断言（quarantine
保留已释放缓冲），只保留编码/生命周期检查。10-bit 腿由同文件的
`HevcTenBit*` / `Av1TenBit*` / `Vp9TenBit*` / `TenBit*` 覆盖（编码→软解
回环 + PSNR、P010 输入、位深不匹配拒绝、不支持位深的创建状态）；
`uc-test-va-direct` 的 `Main10EncodeRoundtrip`（Intel VA 真机）、
`uc-test-nvenc` 的 `HevcTenBitRoundtrip`（P600）与 `Av1TenBitRoundtrip`
（RTX 5090）覆盖硬件 10-bit 腿，均从码流解析断言（HEVC SPS
`profile_idc=2` / `bit_depth=10`；AV1 序列头 `seq_profile=0` /
`bit_depth=10`）并软解回环；`uc-test-crossval-nv` 的
`Av1TenBitDecodePixelExact`（RTX 5090）把 AV1 Main10 的 NVDEC P010
交付面对 dav1d 逐像素钉住（TD-04）。`soak_encode_av1` 只跑连续相：
libSVT 每个 handle 预分配上百 MB 图像池，C 分配器会保留已释放的池，churn
相 RSS 窗门禁测到的是分配器缓存而非引擎泄漏（`UCODEC_SOAK_SKIP_CHURN=1`）；
逐帧/逐提交保留由上面的单会话门禁精确覆盖。

`RateControl*`（P1-8）按 60 s 窗口钉住软件编码的码率控制：LL 四路
（h264/hevc/vp9/av1）在 320x240@30、800 kbps、块状纹理下平均必须落在
±15%、峰值 1 s 窗 ≤1.6x、最低 1 s 窗 ≥0.6x，包数 == 帧数、`dts==pts` 且
整段可解；x264/x265/libvpx 还必须逐调用出包（SVT 保留 PPCS 流水线）。
无 VBV 的纯 VBR 对照实测 libvpx 1221 kbps（1.53x）/ SVT 1153（1.44x），
这就是该门禁要抓的回归。`RateControlSwingAverage` 换成噪声秒/梯度秒
交替的 20 s 摆幅（码率形状的试金石）：四路（h264/hevc/vp9/av1）
平均 ±20%，libvpx 的 VBR 形状实测 1116 kbps 被拒、CBR 845 通过。
VP8 不在这两个严格码率门禁里：libvpx VP8 的跟踪范围窄（800 kbps 目标
实测约 1.66 Mbps，独立直调 harness 同样），`Vp8BitrateRetargetKeepsSession`
只钉 `set_bitrate` 的会话语义（原地改参、不丢帧、路径不变、整段可解）。
`RateControlVbvHoldsDecoderBuffer` 用 1 s/90% 漏桶对 x264/hevc 的逐帧
字节模拟解码器缓冲，要求 0 次下溢：
丢掉 VBV 的 ABR 形状实测最低占用 -21.8 / -181.2 kbit。录屏腿
（h264/hevc/vp9，`vbv_ms=500`）要求调参被
接受、dts 单调、平均 ±30%、整段可解；SVT-AV1 的 `vbv_ms` 必须
`UNSUPPORTED` 且会话仍可用（1.7 无该旋钮）。10-bit 腿的 PSNR 下限是
30 dB 而不是 32 dB：LL 自 P1-8 起是 CBR，10-bit VP9 realtime CBR 在该
合成色度上约 31 dB（旧 32 dB 是 VBR 口径），而 10-bit 路径错误（错位移/
平面混用/8-bit 截断）会落在 20 dB 以下。

**当前基线（本地 2026-11-29 会话 49；硬件腿最近全量 2026-11-28 会话 42）**

> 会话 42 之后测试清单由 34 项增至 38 项：新增 `abi_exports` 与
> `plugin_loaded`/`plugin_missing`/`plugin_user_dir`，均为纯软件用例。
> 本地 `build-all`/`build-asan` 已在会话 49 按 38 项树复跑；下列硬件
> 基线仍是会话 42 的 34 项树实测，硬件机升级到当前树后应按 38 项复跑
> （新增 4 项不依赖硬件）。

- `build-all`（Werror）：**38/38** 通过（2026-11-29 会话 49；会话 42
  为 34/34）；CTest SKIP 仅 `e2e_decode_dmabuf_egl`
  （本机无 VAAPI/显示）。同一原因下，`dmabuf_output`、`va_direct_crossval`
  等 VA 硬件用例在 gtest 层自跳过（单元测试仍报 Passed，原因见上）；NVENC
  未编入时 `nvenc_*` 同样自跳过。`uc-test-color-info` 14/14；
  `uc-test-encoder-ram` 67/67；`uc-test-decoder-ram` 36/39（3 个
  `Inject*` 故障注入用例需要一个真实硬件会话；本机无 VAAPI 且 build-all
  未编 NVENC，因此自跳过）；`uc-test-api` 19/19。
- `build-nv` 串行（P600，Werror）：34/34（会话 42，34 项树；同一 SKIP）；
  `uc-test-encoder-ram` 67/67、`uc-test-decoder-ram` 39/39、
  `uc-test-api` 19/19；`uc-test-nvenc` **18/20**（AV1 两例因无 AV1
  NVENC 诚实 SKIP：`Av1EightBitRoundtrip`/`Av1TenBitRoundtrip`），
  含 `HevcTenBitRoundtrip`（HEVC Main10 NVENC→de265 软解，SPS
  `profile_idc=2`/`bit_depth=10` 断言，P010 与 YUV420P10 输入交替）、
  P1-6 的三个色彩用例（SDR h264/hevc 回环、HDR10 拒绝、注入运行期回退
  后续传段描述仍在）与 P1-7 的录屏/低延迟线程契约（见 §4.3）。
  `uc-test-crossval-nv` **5/7**（AV1 两例 SKIP，与 `nvenc` 同因）。
- `build-nv` RTX 5090（`UCODEC_REQUIRE_HW=nv`，Werror）：34/34（会话 42，
  34 项树；同一 SKIP）；`uc-test-nvenc` **20/20**；`uc-test-crossval-nv` **7/7**；
  `uc-test-encoder-ram` 67/67、`uc-test-decoder-ram` 39/39、
  `uc-test-api` 19/19、`uc-test-color-info` 14/14。**越界色度用例的语料
  口径**：4:2:2 10-bit 语料过去用文本 profile 名 `main422-10`，发行版
  x265 3.5 的 `param_parse` 拒绝该名字（返回 -1），语料生成失败 →
  `OutOfContractChromaIsUnsupported` 在 P600/RTX 上**一直自跳过**；
  此前按“测试数”记成的 crossval 7/7 是计数口径高报。现在语料只给
  I422+10-bit（x265 自行推导 profile），并在请求硬件会话前从码流 SPS
  断言 `profile_idc=4`、`chroma_format_idc=2`、位深 10 后才要求
  `UNSUPPORTED` 且 0 帧。修复后真跑：RTX 7/7、P600 5/7（AV1 两例仍
  SKIP）、RTX ASan 7/7。`RESOURCE_LOCK "gpu"` 保证 `-jN` 不并发压设备；
  P600 桌面同时占 GPU 时 `soak_ra` 的 churn 相会因
  `cuvidCreateDecoder` 会话创建失败而门禁失败（设备负载，非产品路径
  缺陷；会话 37 当时首跑一次、复跑 33/33）。RTX 5090 的轮次更快
  （~0.36 s/轮），churn 改为每轮销毁后的固定点采样、外部监视器 0.2 s
  采样；2 s 采样会与轮次相位混叠，把轮内 fd 17..64 的摆动误判为
  `fd drift 11 > 4`（90 s 手动长跑：内部 fd 64→64、RSS 平坦）。同一
  暖机/设备负载口径适用于 `soak_encode`：冷机首次全量时 NVENC 1080p
  会话池的爬坡可能落在 60 s churn 的基线窗内（134→241 MB）；同机暖机
  复跑为 266→137 MB，按设备负载规则以复跑定案。
- ASan：本地 `build-asan` 全量 **38/38** 通过（2026-11-29 会话 49；会话 42
  为 34/34；LSan suppressions 见
  `tests/lsan-suppressions.txt`；x265 10-bit 的关闭期线程池泄漏属上游、已在
  抑制表；`color_info` 也纳入 suppression 环境）；`soak_encode_av1`
  本次全量通过（34.2 s），另两次单跑也过。该门的连续相 RSS 窗在历史
  会话中偶发临界抖动，2026-11-27 的 RSS 追踪把成因钉在构建形态上：
  发布构建在 44 s 后平台于 416–418 MB（60 s 漂移 2.8 MB）——引擎没有
  增长；ASan 构建的水平约 0.95 GB（P1-7 的 LP4 默认；旧 LP16 默认
  ~1.7 GB）且峰值包络随消毒器 quarantine 缓慢爬升（120 s 约 +80 MB，
  旧默认 24 s +236 MB），30 s 窗口的“末 1/4 最大值 − 中半最大值 ≤
  48 MiB”在 ASan 下天然临界。历史上一轮全量曾一次 53.5 MB 判红
  （base 954 MB → last 1008 MB）、串行复跑通过。现在 ASan 的 AV1 soak
  变体显式设置 `UCODEC_SOAK_RSS_GATE=0`：只跳过 RSS 窗口（日志打印
  `rss window skipped`），fd/生命周期门禁与 LSan 退出检查保留；发布构建
  仍按 48 MiB 严格判。`uc-test-decoder-ram` 36/39（同上，3 个 `Inject*`
  无硬件自跳过），`encoder_ram` 67/67、`api` 19/19、`color_info` 14/14。RTX 5090 的 `build-asan-nv` 在
  `ASAN_OPTIONS=protect_shadow_gap=0` 下 `nvenc_roundtrip` 20/20、
  `nvenc_crossval` 7/7、`encoder_ram` 67/67、`decoder_ram` 39/39、
  `api` 19/19、`color_info` 14/14 通过（无该选项时 CUDA `cuInit` 在
  ASan 影子内存布局下返回 `CUDA_ERROR_OUT_OF_MEMORY`）。
- 2026-12-01（VP8 编解码合入后复跑）：本地 `build-all` 与 `build-asan`
  全量均 **38/38**（1 SKIP `e2e_decode_dmabuf_egl`）；`uc-test-encoder-ram`
  **74/74**、`uc-test-decoder-ram` **38/41**（3 个 `Inject*` 无硬件自跳过）、
  `uc-test-color-info` **15/15**；新增 VP8 回环/录屏 flush 排空/关键帧/
  retarget/调参、内嵌关键帧解码与坏包恢复、颜色描述拒绝。
- Intel iHD（10.8.15.62，`LIBVA_DRIVER_NAME=iHD UCODEC_REQUIRE_HW=va`，
  `UCODEC_HEVC_CONFORMANCE_DIR`/`UCODEC_VP9_CONFORMANCE_DIR` 指向 staged
  向量）：全量 ctest **34/34 无 SKIP**（会话 42，34 项树）；`uc-test-encoder-ram` 67/67；
  `uc-test-decoder-ram` 39/39、`uc-test-api` 19/19；
  `uc-test-va-direct` 34/34，含 `Main10EncodeRoundtrip`（VA HEVC Main10
  编码→VA VLD 解码 P010 + de265 软解 YUV420P10 双路逐平面 PSNR、SPS
  Main10 断言）、`Main10DmabufInputRoundtrip`（VA 解码 dmabuf 导出
  P010 → 编码器零拷贝导入 → de265 回环 PSNR）与 `VaDirectColor.*` 4 例
  （h264/hevc × SDR/HDR10；HDR10 的 SPS VUI + SEI 137/144 输出另经
  ffprobe 6.1 逐值确认）。

### 4.2 P1-6 色彩元数据证据（2026-11-27）

`uc-test-color-info`（15 例，机器无关）覆盖：h264/hevc/vp9/av1 的 SDR
三要素 + range 编码→解码回环；hevc/av1 的 HDR10 MDCV/CLL 回环；h264
（x264 无字段）、vp9（枚举不可表达）与 vp8（无 in-band 语法，任何描述
都拒绝）拒绝无法承载的描述且不残留半套描述；
VP9 拒绝表外三元组；未调用 setter 时四 codec 都报 `(2,2,2)/limited/无
HDR`；首包前查询 `UNSUPPORTED`；非法参数；描述跨关键帧请求存活；
手搓 AV1 sRGB identity 序列头断言 range 隐含为 full（不消耗后续语法位）。

真机腿：`uc-test-va-direct` 新增 `VaDirectColor.*` 4 例（h264/hevc ×
SDR/HDR10，Intel iHD 24.2.2 真跑）；`uc-test-nvenc` 新增
`ColorInfoSdrRoundtrip`（h264+hevc）、`ColorInfoHdr10Refused`、
`ColorInfoSurvivesRuntimeFallback`（P600；注入 P1-3 回退后解码续传段，
描述仍在）。

独立仲裁（不是自家解析器自证）：把编码包写成 Annex-B / IVF，用
FFmpeg 6.1 `ffprobe` 读流级色彩与帧级 side data，逐值比对：

| 编码器 | ffprobe 结果 |
|---|---|
| x264 h264 BT709 full | `bt709/bt709/bt709`、`pc` |
| x265 hevc BT601 limited | `smpte170m/smpte170m/smpte170m`、`tv` |
| libvpx vp9 BT2020 full | `bt2020nc`、`pc`（VP9 只有 matrix 枚举；primaries/trc 见文档说明） |
| SVT-AV1 av1 BT2020 full | `bt2020nc/bt2020-10/bt2020`、`pc` |
| SVT-AV1 av1 HDR10 | `smpte2084/bt2020`；MDCV（AV1 0.16/24.8/18.14 定点，ffprobe 显示分母为 65536/256/16384）`red_x=44564/65536`（=0.68）、`green_y=45220/65536`（=0.69）、`max_luminance=256000/256`（=1000 cd/m²）、`min_luminance=82/16384`（=0.005 cd/m²）；CLL `1000/400` |
| x265 hevc HDR10 | `smpte2084/bt2020`；SEI 137/144 side data 原值：`red_x=34000/50000`、`green_y=34500/50000`、`max_luminance=10000000/10000`、`min_luminance=50/10000`、CLL `1000/400` |
| VA iHD h264 HDR10 | SPS VUI + SEI 均被 FFmpeg 识别：`smpte2084/bt2020`、MDCV/CLL 逐值一致 |
| VA iHD hevc HDR10 | 同上 |
| x264 h264 HDR10 | setter `UNSUPPORTED`，输出流无色彩字段（不写半套） |

AV1 的数值同时验证了两处易错点：OBU 内 R,G,B 顺序（API 的 G,B,R 已
重排）与 SVT `mastering_display` 的大端字节镜像/CLL 主机序差异（见
`DESIGN-ENGINES.md` §5.4）。

### 4.3 P1-7 线程预算证据（2026-11-27）

门禁定义：PLAN 的 P1-7 性能表 = 1080p h264/hevc/av1 低延迟与录屏，
**低延迟语义不回归**。量测环境：本机 16 核（4.6 GHz，governor
`ondemand`）桌面在用（4K 显示、后台应用占 1 核），所以默认值改动一律用
**交错 A/B**（旧形状与新形状交替各 4 轮，取中位数）；合成画面为移动窗口
纹理（`fill_textured` 同类），码率 8 Mbps。绝对值随桌面负载浮动，只以
同批次 A/B 为证。

编码（`ucodec_encoder_set_sw_tuning`，1080p）：

| 形状 | A（改动前默认） | B（当前默认） | B/A |
|---|---|---|---|
| hevc 录屏 preset medium | `threads=1`：41.6 fps / 415 MB | x265 自动值（4）被帧池预算封顶：62.3 fps / 490 MB | **1.50×** |
| hevc 4K 录屏 | `threads=1`：11.5 fps / 1356 MB | 自动值：16.1 fps / 1640 MB | **1.40×** |
| av1 录屏 preset 6（旧默认） | `threads=16`（16 核上的 SVT 自动值）：12.9 fps / 2543 MB | 逻辑处理器封顶 4：12.3 fps / 1443 MB | 0.95×（噪声内），**内存 −43%** |
| av1 4K 录屏 | `threads=16`：1.5 fps / 6380 MB | 封顶 4：2.0 fps / 3564 MB | **内存 −44%** |

低延迟档位（默认不变，单轮参考值）：h264 220–245 fps、hevc 100–103 fps、
av1 77–79 fps、vp9 125–135 fps；h264/hevc/vp9 全部 240/240 帧在提交它的
那次调用内出包（`imm=240/240`）。低延迟语义门禁：x265 `threads=2` 时
`imm=0/240`（1080p 零延迟会话）→ 已改为 `INVALID_ARG`
（`HevcLowLatencyRefusesFrameThreadsAboveOne`）。其余引擎默认与 `914c112`
相同：h264 录屏 221–224 fps / 340–347 MB（`threads=1` 59–61 fps、
`threads=16` 219–223 fps，即预算上限 8 处已饱和）；vp9 录屏 27 fps /
307 MB。

解码（`ucodec_decoder_set_threads`，交错 A/B 各 4 轮）：

| 流 | A：`threads=1` | B：默认 |
|---|---|---|
| hevc 1080p WPP + B 帧（libde265） | 58.2 fps，1 线程 | 118.2 fps，`min(cpu,4)`=4 个 worker（**2.0×**） |
| hevc 4K WPP + B 帧（libde265） | 19.4 fps | 35.5 fps（**1.8×**） |
| av1 1080p 4 tile（dav1d） | 140.5 fps，首帧在第 2 包 | 253.8 fps，17 线程，首帧在第 7 包（默认不变） |
| vp9 1080p 4 tile（libvpx） | 125.5 fps，首帧在第 0 包 | 174.1 fps，16 线程，首帧在第 0 包（默认不变） |

正确性：堆确定（`MALLOC_PERTURB_`）时 libde265 在 `threads=1/0/2/8` 下
输出哈希一致，并与 FFmpeg 6.1 原生解码器逐像素相同；dav1d 与 libvpx 在
任意预算下哈希一致。不加 perturb 时 libde265 的 worker 输出逐次运行不同
（上游未初始化读，TD-35；上游 1.1.3 已修复，当前发行版仍为 1.0.16，
升级后移除测试侧 `HeapFillScope`）。

变异体验证（每个行为至少一个用例能抓回归）：x265 低延迟拒绝帧线程、
x265 钳 16、x265 录屏默认、libde265 预算、首包后拒绝、SVT 录屏封顶、
VP9 lookahead、libvpx NULL detail——8 个变异体全部被对应用例杀死；
`fields` 掩码的 3 个变异体（值无位、未知位、threads 位不参与门控）也全部
被 `SwTuningFieldsMaskIsExplicit` 杀死。

顺带修复：`vpx_vp9.cpp` 把 `vpx_codec_error_detail()` 的 NULL 拼进
`std::string`（libvpx 对无 detail 的失败返回 NULL）→ 一条解码失败且不带
detail 的包就能让进程 SIGSEGV（ASan 栈：
`feed_and_drain` → `std::string::append` → `strlen(NULL)`）。
`Vp9UndecodablePacketFailsWithoutCrash` 钉住：现在回 `SW_FAILED` 且会话
继续可用。

调参请求的“哪些字段生效”由 `ucodec_sw_tuning.fields` 位掩码决定：零初始化
= 无请求（OK），填值不置位、置位无值、未知位都是 `INVALID_ARG`。这消掉了
旧哨兵语义下 `{0}` 被误读成“关闭前视与 B 帧”的陷阱；`0` 作为合法请求值
（关闭）也必须显式置位。

ASan 下 `soak_encode_av1` 跳过连续相 RSS 窗口（`UCODEC_SOAK_RSS_GATE=0`，
ctest 只在该 ASan 变体设置）：消毒器 quarantine 保全已释放的 SVT 画面池，
包络上漂与引擎无关；fd/生命周期门禁与 LSan 退出检查保留，发布构建仍按
48 MiB 严格判。`soak_encode`（h264）在 ASan 下保持 RSS 门禁（水平稳定）。

### 4.4 P1-10 多节点选择证据（2026-11-28）

真机环境：Intel 节点（10.8.15.62）恰好是**混合双 VAAPI 节点**，默认
驱动下 `ucodec_probe_nodes()` 返回两行（节点/驱动能力均为试用实测）：

| 节点 | 驱动 | h264 enc/dec | hevc enc/dec | vp9 dec |
|---|---|---|---|---|
| `/dev/dri/renderD128` | Mesa Gallium 24.3.0（AMD CAICOS） | 0 / 1 | 0 / 0 | 0 |
| `/dev/dri/renderD129` | Intel iHD 24.2.2 | 1 / 1 | 1 / 1 | 1 |

进程级 `render_node` 仍是历史 first-wins（`renderD128`），但 h264 编码
会话自动选到 `renderD129`；显式钉节点与拒绝路径的日志证据：

```text
encoder: VAAPI h264 256x256 on /dev/dri/renderD129          # 显式/自动命中
encoder: render-node(/dev/dri/renderD199) not enumerated    # 显式未知节点
encoder: hw chain failed (fallback denied): render-node(/dev/dri/renderD199) not enumerated;
encoder: render-node(/dev/dri/renderD128) no VAAPI h264 encode (trial)  # 缺 codec → SW
```

`node_select` 12 例：8 个纯规则（自动优先 codec 试用位、回退首个 VAAPI
节点、显式钉节点、未知/vaInitialize 失败/codec 不支持三种具名拒绝、
解码位与编码位分离）+ 4 个硬件集成（编码器/解码器显式节点创建
`hw-ok(<node>)`、未知节点在 VAAPI 机不静默换 GPU、缺 codec 节点带节点名
回退 SW、NVENC 机忽略 `render_node`）。Intel 默认驱动 12/12；Intel iHD
11/12（AMD 节点在强制 iHD 下 vaInitialize 失败，缺 codec 回退腿诚实
SKIP）；P600/RTX（无 VAAPI）9/12，两条显式 VAAPI 腿与缺 codec 腿 SKIP，
其余契约与 NVENC 忽略行为通过。`probe` 新增 2 例（节点表行序/能力位/
容量截断/参数校验）。

变异体 4/4 KILLED：① 自动选择不再优先 codec 试用位（选到 renderD128，
`AutoPrefersCodecCapableNode` 红）；② 忽略显式钉节点（5 例红）；③ 解码
误用编码位（`DecodeUsesTheDecodeBit` 红）；④ VA gate 丢掉
`session_node_rejected` 分支（reason 变成无节点的通用串，Intel
`NodeWithoutCodecFallsBack...` 红）。

### 4.5 P1-9 NVDEC dma-buf 证据（2026-11-28）

**驱动能力先取证**：P600（Pascal，驱动 580）与 RTX 5090（Blackwell，驱动
595）：`CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED`（124）=0；
`cuMemGetHandleForAddressRange`=`CUDA_ERROR_NOT_SUPPORTED`（801）；
`cuMemExportToShareableHandle` 的 POSIX fd 解析为 `/dev/nvidiactl`
（CUDA IPC，不是 dma-buf）。因此计划中的 CUDA 分配导出不可行，改用线性
GBM dma-buf + EGL-CUDA interop（`DESIGN-ENGINES` §cuvid）。

- 实现路径：GBM 线性 NV12（`DRM_FORMAT_MOD_LINEAR`）→
  EGLImage（`EGL_LINUX_DMA_BUF_EXT`）→ `cuGraphicsEGLRegisterImage` →
  `cuGraphicsResourceGetMappedEglFrame`（PITCH）→ `cuMemcpy2D`（Y 全高、
  UV 半高，源为 cuvid mapped surface，GPU 侧无 DtoH）→
  `cuCtxSynchronize` → dup fd 交付。10-bit 用 `2W × H` NV12 分配表达
  P010（offset1 = stride×H）；GBM 无 10-bit 格式。gtest/ctest：P600 与
  RTX 5090 上 `EglImport.NvdecDmabufNv12AndP010` 真跑：H.264/HEVC 8-bit/
  VP9 NV12 与 HEVC Main10 P010 逐帧 EGL 导入、首帧中性灰、fd 回调后
  EBADF、无 RAM 回调、50 帧 soak fd 不增长；RTX 单跑日志
  `nv-dmabuf: 320x240 P010 export stride=768 offset1=184320`。
- 首帧色度读到 0 的真 bug（绿屏）由缺 `cuCtxSynchronize` 引起；补上后
  130/129/129 灰测通过。变异 3/3 KILLED：丢色度拷贝、不 dup 直接交付
  BO fd、P010 丢双倍宽布局。
- 构建期无 gbm 时：`dmabuf_output` 的 NVDEC 腿要求 create 返回
  `HW_FAILED` 且不降级 RAM；`egl_import` 不生成。

### 4.6 fuzz 与 CI（P2-2）

libFuzzer 目标默认不构建（`UCODEC_BUILD_FUZZERS=OFF`，需要 clang）：

```bash
cmake -S . -B build-fuzz \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DUCODEC_BUILD_FUZZERS=ON -DUCODEC_BUILD_TESTS=OFF \
  -DUCODEC_BUILD_EXAMPLES=OFF -DUCODEC_WERROR=OFF
cmake --build build-fuzz -j
ctest --test-dir build-fuzz -L fuzz --output-on-failure
```

五个目标覆盖计划里的解析面：`fuzz_mp4_to_annexb`（avcC/hvcC→Annex-B，
含跨包状态机）、`fuzz_h264_ps`、`fuzz_hevc_ps`、`fuzz_vp9_header`（未压缩头 +
超帧拆分 + ref 几何）、`fuzz_hevc_extradata`（libde265 引擎的 create 期形状
闸，含 hvcC 数组遍历）。`fuzz_seed_corpus` 先用仓库内 x264/x265/libvpx
语料生成器产出 keyframe-only 小流（avcC + length-prefixed IDR、Annex-B、
VP9 关键帧），再补随机字节；`uc-fuzz-seedgen <corpus> <conformance-dir...>`
可把外部 conformance 目录的 `.264/.h264/.265/.hevc/.ivf` 并入。ctest 的
fixture 保证种子先于 5 个 `*_smoke`（各 `-runs=3000`）执行。

CI：`.github/workflows/ci.yml` 有四个 hosted runner 任务——默认 Werror
build + 全量 ctest、ASan build + ctest、NVENC 纯编译（ffnvcodec 头
`n12.1.14.0`，无驱动）、fuzz smoke；`.github/workflows/hardware.yml`
是自托管 `ucodec-hw` runner 的入口（`hw=va|nv`、`UCODEC_REQUIRE_HW`
开启时缺硬件即红）。hosted runner 没有 `/dev/dri`，硬件腿按诚实 SKIP
处理，真机门禁仍以 §6 的 fleet 为准。

**CI 现状（2026-11-30）**：`nvenc-compile`/`lgpl-core`/`fuzz-smoke` 绿；
hosted `build-test`/`asan` 的 noble 红灯已修：

- OpenH264 2.4.x 不再在 IDR 处强制排空重排窗口（`<2.4` 才排空）：2.4 的
  序号感知重排 + `pSetUnRef` 延迟解引用在强制排空下会让 B-pyramid 流耗尽
  `iNumRefFrames+2` 的 DPB（`PrefetchPic ERROR`）。`encoder_ram` 的 h264
  帧数/码率用例、`va_direct_crossval` 的 `openh264 leg lost pictures` 与
  `soak_encode` 的 decode/count gate 同源。
- `Av1RecordingLogicalProcessorsAreBounded` 在 ≤4 逻辑处理器的机器上跳过
  （SVT 把显式 16 钳到 4，默认与显式预算的线程数相同，上限不可观测）。

验证：本机注入 noble 的 OpenH264 2.4.1 后，`build-all`/`build-asan` 全量
ctest 均 **38/38**（1 SKIP `e2e_decode_dmabuf_egl`）；系统 2.3.1 同为
38/38；4 核模拟（`taskset -c 0-3`）全量 38/38（线程上限用例 SKIP）。
2026-11-30 `d85998c` 的 hosted 复跑（run 46353054600）五个 job 全绿：
`build-test`/`asan`/`nvenc-compile`/`lgpl-core`/`fuzz-smoke`。

### 4.7 打包冒烟与 autopkgtest（P2-4）

**目标**：证明实际出包并可安装的载荷——而不只是构建树——能发现插件、
跑通软件闭环，且在未装插件时诚实 `UNSUPPORTED`。包/许可边界与依赖规则
见 [PACKAGING.md](PACKAGING.md)。

**非目标**：不覆盖硬件路径（autopkgtest runner 可能无 GPU；两个测试都
`prefer_hw=0`）；不替代 `abi_exports` 的逐符号 diff（仍在构建树执行）。

**命令与期望**：

```bash
dpkg-buildpackage -us -uc -b
tests/packaging/check_debs.sh ..       # 13 项内容/NEEDED/导出检查全 PASS
autopkgtest ../libucodec0_*.deb ../libucodec-dev_*.deb \
    ../ucodec-26x_*.deb . -- null      # 需 root/隔离测试床
```

| 测试 | 安装 | 断言 |
|---|---|---|
| `core-smoke` | `libucodec0` + `libucodec-dev`（不装插件） | `ucodec-probe` 退出 0；pkg-config 编译纯 C 消费者；API 边界；VP9 软编→软解 5/5 帧；H.264/HEVC create = `UNSUPPORTED`、缺失回调收到 `ucodec-26x`、`plugin_query` `loaded=0` |
| `plugin-smoke` | 上述 + `ucodec-26x` | 经 `<libdir>/ucodec/plugins/libucodec-26x.so` 安装布局加载（用户目录置空）；query 元数据 + `loaded_path`；H.264/HEVC 软编→软解各 5/5 帧 |

无 root 的开发机可用 `dpkg-deb -x` 解到同一前缀，按
`PATH`/`LD_LIBRARY_PATH`/`PKG_CONFIG_SYSROOT_DIR` 跑同一脚本做预检；
该预检不作为发布证据。

### 4.8 AV1 录屏档位证据（2026-11-29）

**目标**：证明 SVT-AV1 录屏默认档位能 **1080p30 实时**编码，同时把
峰值 RSS 限定在录屏器可接受范围；4K 如实记录为非实时（软件路径不承诺）。

**非目标**：不覆盖硬件 AV1 编码（NVENC 走独立路径）、不覆盖画质主观
评价；不改 SVT 的 RA/GOP 结构（仍是 B 帧 + 10 s intra period）。

**量测**：本机 16 核桌面在用，录屏会话按 P1-7 封顶 **4 个逻辑处理器**；
两套合成语料——encode harness 的移动 8x8 棋盘（整帧运动，较难）与
FFmpeg `testsrc2` 1080p30（较接近桌面内容）；码率目标 8 Mbps。

| 档位 | 1080p 稳态 fps（棋盘 / testsrc2） | 1080p 峰值 RSS | PSNR@8 Mbps（testsrc2） | 4K 稳态 fps / 峰值 |
|---|---|---|---|---|
| preset 6（旧默认） | 17.3 / 14.1 | 1.76 / 1.54 GB | 54.6 dB | 2.95 / 4.52 GB |
| **preset 9（新默认）** | **53.1 / 61.7** | **1.49 / 1.37 GB** | **49.3 dB** | **11.5 / 3.95 GB** |
| preset 10 | 54.5 / 75.8 | 1.44 / 1.33 GB | 48.2 dB | 11.9 / 3.86 GB |

- 稳态 = 1080p 600 帧、4K 60 帧的端到端吞吐（含 flush 摊销）；PSNR 为
  120 帧 `testsrc2` 对源逐像素（4 Mbps 目标下 preset 6/8/10 分别为
  45.5/42.9/42.0 dB，趋势一致）。
- 选择 preset 9：两套语料都在 30 fps 以上且留约 2× 余量；preset 8 在
  testsrc2 只有 32.6 fps（余量 <10%），preset 10 同码率再低约 1.1 dB。
- 4K 各档都低于 30 fps：软件 AV1 4K 实时不在承诺内，4K 录制应走硬件；
  结论同步到 API 的「已知限制」。

**门禁命令**（发布前必跑；默认 ctest 不跑，避免每次构建付 1080p 峰值
1.4 GB / 7 s 的代价）：

```bash
UCODEC_AV1_RECORD_GATE=1 \
  build-all/tests/unit/uc-test-perf \
  --gtest_filter=PerfEncode.Av1Recording1080pRealtime
```

**期望**：`fps >= 25`（回归下限；产品目标 30，本机空载实测 43.7–44.8，
300 帧含 flush）且峰值 RSS `<= 1.6 GiB`（本机实测 1.35 GiB）；无
SVT-AV1 的构建 SKIP 并说明。
若峰值在读测试前已超界（同一进程跑过更重的用例），RSS 断言降级为
提示，门禁应以 `--gtest_filter` 单独运行。

## 5. 边界验证清单（必须覆盖）

> “现状”列：✅ 已有测试；⚠️ 部分覆盖；❌ 尚无覆盖（对应 TECH-DEBT 的 TD 行）。

### 5.1 API 参数与句柄

| 用例 | 现状 | 目标 |
|---|---|---|
| NULL 参数、NULL 回调、NULL 帧 | ✅ | 返回 `INVALID_ARG`，不崩 |
| 非法/已 destroy/垃圾 handle | ✅ | `INVALID_ARG`；double destroy 幂等 |
| 非法 codec/别名大小写 | ✅ | 规范名/标准 tag 接受，未知拒绝 |
| 非法 `packet_format` | ✅ | `INVALID_ARG` |
| 非法 `output` 枚举（非 RAM/DMABUF） | ✅ | `INVALID_ARG`（P2-3；含负数与 2） |
| width/height/fps/bitrate 边界 | ✅ | 0/负/超限拒绝 |
| P010/YUV420P10 到 8-bit 编码器 | ✅ | `INVALID_ARG`，不静默截断 |
| 线程预算参数/时机（P1-7） | ✅ | 编码：越界/空串/未知 preset/首帧后 → `INVALID_ARG`，缺失旋钮 → `UNSUPPORTED`，低延迟 x265 `threads>1` → `INVALID_ARG`，超引擎上限按上限钳制；解码：NULL/越界/销毁后/首包后/仅 flush 后 → `INVALID_ARG`，同值幂等，无旋钮引擎 → `UNSUPPORTED` |
| 色彩描述参数/时序（P1-6） | ✅ | 三要素越界、range 非 0/1、MDCV/CLL 越界 → `INVALID_ARG`；首帧后 setter → `INVALID_ARG`；首包前 getter → `UNSUPPORTED`；引擎承载不了 → `UNSUPPORTED` 且不部分写入 |
| 解码尺寸上限（恶意超大 SPS） | ✅ | `UCODEC_MAX_DIMENSION`=8192；decode/extradata create 均 `UNSUPPORTED`，reason 含 `limit 8192`（P2-3） |

### 5.2 帧、包与格式

| 用例 | 现状 | 目标 |
|---|---|---|
| NULL data / size≤0 | ✅ | `INVALID_ARG` |
| 截断包/垃圾包/坏 NAL | ✅ | 计数/报错/回退，不崩；libvpx 无 detail 的解码失败回 `SW_FAILED` 且会话可用（P1-7 前为 `strlen(NULL)` 进程崩溃） |
| 一个 AU 拆多包、多个 AU 一包 | ⚠️ | 明确契约并测试 |
| LP 会话缺 extradata / 畸形 avcC/hvcC | ✅ | create/转换期明确错误 |
| VP9 超帧/多帧包 PTS | ✅ | 显示位规则：第 k 个显示帧 `pts+k`；`show_existing` 用显示包 PTS（TD-14 关闭） |
| VP9 超帧多可见帧交付 | ✅ | 引擎先拆超帧再喂 libvpx（单输出槽会丢帧） |
| dav1d 一包多帧 PTS | ✅ | 首帧包 PTS，后续 +1 |
| h264/HEVC B 帧显示序 PTS | ✅ | NVDEC 与 OpenH264 均钉 0..N-1 + 逐像素 |
| 参数集缺失/损坏 AU 后可恢复 | ✅ | 返回 OK、后续 IDR 完整解码 |
| 平面数/stride/linesize 越界 | ⚠️ | 校验并拒绝 |
| NV12/NV16/P010/YUV420P10 布局 | ✅ | plane_count/字节布局正确 |
| 奇数尺寸/偶数要求 | ⚠️ | 各引擎明确接受/拒绝 |

### 5.3 码流与解析

| 用例 | 现状 | 目标 |
|---|---|---|
| H.264 SPS/PPS 截断/越界/场编码 | ✅ | 拒绝或明确 UNSUPPORTED |
| HEVC VPS/SPS/PPS 扩展/多层/截断 | ✅ | 契约分账；不静默错读 |
| VP9 未压缩头/坏 ref/坏超帧索引 | ✅ | 拒绝/回退 |
| 参数集重发/乱序/缺失 | ⚠️ | 逐 NAL 错误、可恢复 |
| 恶意超大 dimension/CTU/DPB | ✅ | 公共层 8192 上限 + `UNSUPPORTED`；解析器 CTU/DPB 上限沿用（P2-3） |
| fuzz 随机/变异输入 | ✅ | libFuzzer 5 目标 + 种子语料；CI smoke（P2-2） |

### 5.4 回退与错误

| 用例 | 现状 | 目标 |
|---|---|---|
| 无硬件/强制无硬件/硬件损坏 | ✅ | SW/NO_DEVICE/HW_FAILED 三态 |
| 禁止 SW 回退 | ✅ | 只封 SW，不封 hw→hw |
| DMABUF 输出无 SW 跳 | ✅ | HW_FAILED/NO_DEVICE |
| 连续错误/错误密度回退 | ✅ | 切换 reason/路径可见 |
| 硬件首包 `UNSUPPORTED` | ✅ | 首帧前续链：前缀重放 + 同包重试下一引擎，成功时 `decode` 返回 OK、逐像素对纯软件参考；SW 尾/禁止 SW/DMABUF/首帧后四条边界保持 `UNSUPPORTED` 且不改变路径（P1-4） |
| 交付面出形状（4:2:2/4:4:4） | ✅ | vpx/dav1d 的 I420 交付门（VP9 P1、AV1 High profile 4:4:4）、OpenH264 首个 SPS 门（High10/422/444、CAVLC444）、cuvid VP9 profile 门：运行期 `UNSUPPORTED` 且粘性、0 帧、reason 含形状；P1-4 续链落到这些引擎时终态 `chain-exhausted`（TD-31；SW 构建 + P600 + Intel 真机） |
| “OK + 连续 0 帧”静默会话 | ✅ | 看门狗（64 包）回退/报错；reason 含 `no-output-watchdog=64` |
| 编码器运行期硬件失败 | ✅ | 软件重建一次：未交付帧重提（新会话首帧 key）、已交付帧不重提（下一帧强制 IDR）、`dts` 跨会话严格递增（常量偏移）、DMABUF 输入不回退；禁止回退/重建失败原样报错。SW-only 机断言不误触发 |
| 错误注入不误伤坏输入 | ✅ | 转换期 `INVALID_ARG` 不进健康计数 |

### 5.5 资源与生命周期

| 用例 | 现状 | 目标 |
|---|---|---|
| 回调后帧/包指针失效 | ✅ | 契约明确，测试不越界 |
| DMABUF fd 回调后失效/不可 close | ✅ | fd 计数不漂移 |
| 多会话/重复 create-destroy | ✅ | fd/RSS 不漂移 |
| 长稳 10min+ 连续/churn | ✅ | fd/RSS 门限 |
| 并发多会话/多线程同 handle | ❌ | 明确“同 handle 不并发”并测试 |
| 线程泄漏/驱动映射泄漏 | ⚠️ | soak + ASan/LSan |

### 5.6 硬件与驱动差异

| 用例 | 现状 | 目标 |
|---|---|---|
| 无 /dev/dri、权限不足 | ✅ | probe 位 0，不崩 |
| 多 VAAPI 节点选择 | ✅ | `ucodec_probe_nodes` 每节点能力行；自动按 codec 试用位、显式 `render_node` 钉节点且具名拒绝（P1-10） |
| r600 双 layer / iHD 单 layer | ✅ | 展平正确 |
| P010 R16+GR1616 / 单层 P010 | ✅ | 两种导出都识别 |
| 驱动缺 profile（Main10/P2/AV1） | ✅ | 首帧前按链继续到下一引擎（P1-4；注入腿在 P600/Intel 真机覆盖） |
| NVDEC 并发 latch | ✅ | 串行门禁 + 无输出看门狗（回退或 `HW_FAILED`） |
| 跨设备 EGL（显示 GPU≠解码 GPU） | ⚠️ | 诚实 SKIP/明确失败 |

### 5.7 编码行为

| 用例 | 现状 | 目标 |
|---|---|---|
| 首包关键帧、key 标志 | ✅ | 与 NAL 级一致 |
| 低延迟 dts==pts | ✅ | 恒等式 |
| 录屏 B 帧 dts/pts/key | ✅ | 解码回环无损 |
| 码率影响输出体积 | ✅ | 窗口级断言 |
| 零帧 flush（未提交帧） | ✅ | 快速返回 OK，后续编码可用（SVT EOS 短路） |
| 关键帧请求 | ✅ | 全引擎：目标帧 `key=1`、`dts` 单调、LL `dts==pts`、解码回环（SW 五路 + NVENC 真机 + Intel VA 真机；SVT-AV1 1.7 用会话重启） |
| LL 逐帧交付 | ✅ | h264/hevc/vp8/vp9 每个 encode 调用出包（libvpx VP8/VP9 显式 lag=0；SVT-AV1 保留 PPCS 流水线，按回环断言） |
| 动态码率/RC 重配 | ✅ | 7 引擎：libvpx VP8/VP9、NVENC、VA 原地改参；x264/x265/SVT-AV1 会话重启（库不支持运行期 ABR 改目标，实测见 API.md）。窗口跟随、不丢帧、`dts` 单调、LL `dts==pts`；framerate/RC-mode 重配仍未提供 |
| 运行期回退（注入） | ✅ | `UCODEC_INJECT_ENCODE_HW_FAIL` 在任意机器可复现：SW 会话只报错不重建；NVENC（P600，LL/录屏/禁止回退/交付后失败）与 Intel VA（h264/hevc LL、h264 录屏 dts 偏移 +2）重建软件腿。断言失败帧恰交付一次、续传 key、`dts` 严格递增、混合流可解码；DMABUF 输入 `HW_FAILED` 且路径不变 |
| 10-bit 编码（P1-5） | ✅ | `ucodec_enc_config.bit_depth=10`：x265（HEVC）、SVT-AV1（AV1）、libvpx（VP9 Profile2）软腿编码→软解回环，解码面 `UCODEC_FMT_YUV420P10`、帧数/pts 覆盖、逐平面 PSNR >32 dB（10-bit 峰值）；`YUV420P10` 直通与 `P010` 转换两路；8-bit 帧进 10-bit 会话 `INVALID_ARG` 且会话仍可用，反向亦然；h264 的 10-bit 创建 `UNSUPPORTED`；非法位深 `INVALID_ARG`；10-bit 关键帧请求 |
| 10-bit 硬件编码（P1-5d/e） | ✅ | Intel iHD：HEVC Main10 编码→VA VLD 解码（P010，逐平面 PSNR）与 de265 软解（YUV420P10）双路；P010 dmabuf 导出→编码器零拷贝导入回环；P600：HEVC Main10 NVENC 编码→de265 软解；两者均解析 SPS 断言 `profile_idc=2` / `bit_depth=10`；驱动无 10-bit 编码器（Pascal 的 AV1、无 Main10 的 VA）→ 创建期 `UNSUPPORTED`，`prefer_hw=1` 落到下一跳 |
| 色彩元数据（P1-6） | ✅ | SDR 三要素/range 四 codec 回环；HDR10 MDCV/CLL：x265、SVT-AV1、VA iHD h264/hevc 写入并由公共层与 ffprobe 双向确认；x264/libvpx VP9/NVENC 拒绝 HDR10，libvpx VP8 拒绝任何 in-band 描述（容器承载）；描述跨 P1-3 回退续传（NVENC 注入腿）；ffprobe 独立仲裁见 §4.2 |
| 软件编码调参（P1-7） | ✅ | `fields` 位掩码：`{0}` = 无请求（OK、会话照常编码），填值不置位/置位无值/未知位 = `INVALID_ARG`；x264/x265：首帧前 preset/threads/lookahead/bframes 生效（回环帧数一致）、首帧后 `INVALID_ARG`、未知 preset/空串/越界 `INVALID_ARG` 且形状不变、LL 拒绝前视/B 帧；x265 重开参数对象后仍回环；录屏默认档位 4K 实测常驻 0.79 GB（原 `medium`+auto 为 2.96 GB）、720p 帧池门禁 |
| 奇数尺寸/最小尺寸 | ⚠️ | 各引擎明确拒绝 |

### 5.8 打包与 ABI

| 用例 | 现状 | 目标 |
|---|---|---|
| debhelper 默认/NVENC 出包 | ✅ | 包名/内容/Depends 正确 |
| `find_package(ucodec)` 消费者 | ✅ | 双导入目标运行 |
| `readelf` 无 libav/EGL 边界 | ✅ | 核心库无 EGL、无 libav |
| pkg-config 消费者 | ✅ | `ucodec.pc` / `ucodec-egl.pc`；`e2e_dev_config` 用 `pkg-config --cflags --libs` 编译并运行（P2-1） |
| 导出符号只含公共 C API | ✅ | `abi_exports`：29 个 `ucodec_*` + 2 个 `ucodec_egl_*`，逐符号 diff（P2-1） |
| `tests/packaging/check_debs.sh` | ✅ | `dpkg-deb -f/-c` + `readelf`/`nm`：包内容、`Suggests`/`Depends`、无 GPL NEEDED、插件只导出入口（P2-4） |
| debian/autopkgtest | ✅ | `core-smoke`（无插件：probe/API/VP9 回环/`UNSUPPORTED`）+ `plugin-smoke`（安装布局发现 + H.264/HEVC 回环）（P2-4） |
| 安装后手工冒烟 | 按需 | 应用接入或法务取证时 `dpkg -i` + `ucodec-probe`（见 PACKAGING.md §5） |

## 6. 硬件矩阵（当前 fleet）

| 机器 | 能力 | 覆盖 | 注意 |
|---|---|---|---|
| 本机 P600 | NVENC/NVDEC，无 VAAPI | NVENC/NVDEC 回退/交叉验证/soak；SW 全路径 | 天然无 VAAPI；GPU/soak 串行 |
| 远程 RTX 5090（10.8.15.104） | NVENC/NVDEC H.264/HEVC/AV1（含 Main10），驱动 595.71.05，无 VAAPI | AV1 8/10-bit 编码回环、NVDEC 交叉验证、NVENC 10-bit、NVDEC dma-buf/EGL、ASan+NV（`protect_shadow_gap=0`） | 无 VAAPI 驱动；NVDEC dmabuf EGL 腿在无显示环境下经 EGL device 平台真跑（P1-9） |
| Intel iHD CML UHD630 | VAAPI 编解码，VP9/HEVC 10-bit 解码；与 AMD CAICOS 同机双 render 节点（D129/D128） | VA 直调、10-bit、dmabuf/EGL、VCE 编码、P1-10 多节点选择 | 跨设备 EGL 需 `EGL_PLATFORM_DEVICE_EXT`；每会话 `render_node` 可钉节点 |
| AMD r600 CAICOS | VAAPI h264 解码；无 VCE/HEVC | VA 解码、dmabuf 导出/导入、SW 回退 | 与 iHD 同机（renderD128）；无 10-bit/HEVC/VP9 硬解；P1-10 缺 codec 回退取证 |

远程节点使用前先确认 `vainfo`/`nvidia-smi` 与驱动版本，并记录到会话
HANDOFF。没有硬件的形状保持诚实 SKIP，不伪造通过。

## 7. 运行规则

1. **GPU/soak 可用 `-jN`（资源锁保证串行）**：设备类测试共享
   `RESOURCE_LOCK "gpu"`，并行只并行纯软件测试；串行复跑仍是失败定案
   的唯一依据。
2. **预期硬件必须严格**：CI/取证跑按 §4.1 设置 `UCODEC_REQUIRE_HW`
   （`va`/`nv`/`egl` 或其列表），硬件腿 SKIP 视为失败。
3. **环境覆盖**：`UCODEC_RENDER_NODE`、`LIBVA_DRIVER_NAME=iHD`、
   `UCODEC_FORCE_NO_HW`、`UCODEC_FORCE_HW_FAIL`、`UCODEC_INJECT_*`
   （解码：`UCODEC_INJECT_DECODE_ERRORS` / `UCODEC_INJECT_SILENT_DECODE` /
   `UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED`（arm 之后本会话首个解码调用按
   “引擎在首包发现流形状不支持”处理，包不被消费；用于钉住运行期续链与
   各条不续链边界）；
   编码：`UCODEC_INJECT_ENCODE_HW_FAIL=N`（arm 之后的前 N 次提交按“硬件会话坏了”
   返回 `HW_FAILED`，impl 不被调用）、
   `UCODEC_INJECT_ENCODE_FAIL_AFTER_OUTPUT=N`（arm 之后前 N 次**已交付本帧**的
   硬件提交改判为失败，用于钉住“不重提、下一帧强制 IDR”分支））、
   `UCODEC_LOG` 按测试需要设置；不要用环境变量掩盖真实失败。
4. **长稳**：ctest 默认 60s/相；取证跑用 `UCODEC_SOAK_SECS=600` /
   `UCODEC_RA_SECS=600`，≥10min/相，独占 CPU。
5. **结果记录**：每个会话记录构建形态、命令、测试数、SKIP 原因、硬件
   节点、commit。当前节不写历史计数。

## 8. 证据与会话记录

每个会话在 `HANDOFF-ucodec.md` 顶部新增一节，至少包含：

```text
构建形态: build-all / build-nv / build-asan / build-lgpl
命令:     <exact commands>
结果:     x/32 + SKIP 列表 + 真机节点
新增/修改测试: <names>
未覆盖边界: <list + 目标 TD>
下会话入口: <first command>
```

**禁止**：把“旧版本 31/31”或“上次机器通过”当本次证据；每会话重跑目标
门禁并记录。

## 9. 发布前门禁（当前）

- [ ] `build-all` Werror 全量 ctest 通过（硬件 SKIP 有原因）。
- [ ] `build-nv` 串行全量通过；GPU/soak 无假绿。
- [ ] `build-asan` 全量通过（或目标子集 + 说明）。
- [ ] `e2e_dev_config` 通过；`readelf -d` 核心库无 libav/EGL。
- [ ] debhelper 默认/NVENC 双包内容/Depends 正确。
- [ ] `tests/packaging/check_debs.sh ..` 全绿。
- [ ] `autopkgtest` 的 `core-smoke` + `plugin-smoke` PASS（记录发行版/测试床）。
- [ ] `UCODEC_AV1_RECORD_GATE=1 uc-test-perf --gtest_filter=PerfEncode.Av1Recording1080pRealtime` 通过（§4.8：fps ≥ 25、峰值 RSS ≤ 1.6 GiB）。
- [ ] 目标 TD 的边界测试通过；新增失败测试先红后绿。
- [ ] 文档（API/DESIGN/DESIGN-ENGINES/TECH-DEBT/README）与代码一致。
- [ ] 版本号/发布批次由用户拍板；不自动 bump。
