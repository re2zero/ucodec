# 技术债与已知缺口台账

> 状态：**当前有效（2026-11-28，0.3.2）**。
> 本文件只登记**当前仍未完成**的能力缺口与约束；已完成的历史批次记录
> 已归档到 [docs/archive/](archive/)，不作为当前依据。
> 规则：没有真机证据不实现、不声明能力位、不用占位代码填充。

## 1. 硬件门槛债（未解锁不实现）

这些形状实现路径明确，但当前验证 fleet 缺少对应硬件。能力位如实报 0，
回退链自动落到 NVENC / 软件；**硬件进入 fleet 并通过本表验收前，不实现、
不声明、不用未验证代码填充能力位**。

| ID | 债务 | 当前行为 | 解锁硬件条件（`vainfo`/`nvidia-smi` 实测为准） | 验收门禁 |
|---|---|---|---|---|
| TD-01 | VAAPI VP9 编码 | `vp9` 编码链 `{"nvenc","vpx-vp9"}`；VAAPI enc 位 0 | Intel Gen9+ iHD 或 AMD VCN，出现 `VAProfileVP9Profile0` / `VAEntrypointEncSlice` | 640x360 / 1080p / 256x256 回环帧数+pts；libvpx 解码回环 PSNR；关键帧/RC；dmabuf 输入；e2e_encode/record；Werror/ASan |
| TD-02 | VAAPI AV1 编码 | `av1` 编码链 `{"nvenc","svt-av1"}`；VAAPI enc 位 0 | Intel DG2/Arc 或 AMD RDNA3+（VCN4），出现 `VAProfileAV1Profile0` / `VAEntrypointEncSlice` | 同 TD-01，解码回环用 dav1d；8-bit 先行，10-bit 单独立项 |
| TD-03 | VAAPI AV1 解码 | `av1` 解码链 `{"cuvid","dav1d"}`；VAAPI dec 位 0 | Intel DG2/Arc 或 AMD RDNA2+（VCN3），出现 `VAProfileAV1Profile0` / `VAEntrypointVLD` | AV1 conformance 向量对 dav1d 逐像素（8/10-bit）；P010 dmabuf/EGL；e2e_decode；Werror/ASan |
| TD-05 | 12-bit / 4:2:2 / 4:4:4 公开面 | 公共格式枚举与直调引擎契约只覆盖 4:2:0 8/10-bit；越界形状诚实 `UNSUPPORTED` | 具备 12-bit 或 4:2:2/4:4:4 编解码单元的硬件 + 可分发测试内容 | 先定公共格式面，再逐引擎扩契约与测试 |
| TD-06 | I010-only VAAPI 驱动交付 | 直调 VA 解码按 P010 surface 交付；仅暴露 I010 的驱动形态未在 fleet 出现 | 仅支持 I010 的 VAAPI 驱动/硬件 | 按驱动实际 surface fourcc 增加交付分支与 EGL 导入腿；先取证再改 |

## 2. 非硬件门槛缺口（当前已知）

这些不是“缺硬件”，而是功能/正确性/工程债。验收边界见
[TESTING.md](TESTING.md)；本表只保证**不遗忘、不误宣称已支持**。

| ID | 缺口 | 当前状态 | 目标 |
|---|---|---|---|
| TD-17 | GPL-free / 许可 | 2026-11-28 已落地独立 GPL 插件：核心 `libucodec.so` 不链 x264/x265（`readelf -d` 无 NEEDED 项，无编译宏），x264/x265 只在可选 `libucodec-26x.so` 中，运行时由 `src/engine/plugin_loader.cpp` dlopen；无插件时链位诚实 `UNSUPPORTED`。parse 层 FFmpeg 派生见 TD-36。项目已改为 LGPL-3.0-or-later，派生文件加 NOTICE | 剩余：法务合规结论 + P0-5 clean-room；插件包安装冒烟（TD-24） |
| TD-24 | 打包冒烟（autopkgtest） | 只有 deb 内容与 `e2e_dev_config`，无安装后运行冒烟；`ucodec-26x` 包已产出，插件路径/依赖由 `plugin_loaded`/`plugin_missing` 单测覆盖，但未做装包后运行 | `debian/tests/` smoke：装 `libucodec0`→probe→短回环；再装 `ucodec-26x`→H.264/HEVC 软编回环；不装插件时断言 `UNSUPPORTED` |
| TD-28 | libde265 无视 `pic_output_flag` | `BUMPING_A_ericsson_1`：de265 1.0.16 输出全部 66 张解码图；直调 VA DPB 与 FFmpeg 原生解码器（`ffprobe -count_frames` 仲裁）均为 49（flag=1 的图片）。软件参考腿因此不能按“帧数一致”比较该向量 | 交叉验证测试已按 pts 逐图对比 + 钉 49（TESTING/本表在案）；上游修复前不把 de265 输出集合当权威；新 BUMPING 类向量需先仲裁 |
| TD-33 | OpenH264 解码线程不可用 | 引擎在调用线程内解码；`ucodec_decoder_set_threads` → `UNSUPPORTED`。2.3.1 的 `DECODER_OPTION_NUM_OF_THREADS` 只能在 `Initialize()` 之前设（之后 `SetOption` SIGSEGV），且线程输出不可复现：720p 8-slice x264 流 4 线程两次运行有 3 帧 Y 平面成块不同（最大差 120），与单线程输出每帧都不同；单线程逐次运行逐字节稳定（2026-11-27 探针，`src/sw/openh264_decoder.cpp` 注释在案） | 上游修复后（`Initialize` 后可设、线程输出可复现且与单线程逐像素一致）再暴露旋钮；验收 = 同一流 1/2/4 线程逐像素一致 + 两次运行一致 + worker 线程数断言。吞吐潜在收益约 2.5×（720p 586 → 233 ms） |
| TD-34 | AV1 录屏档位内存与实时性 | SVT-AV1 随机访问结构（preset 6）在 16 核上（移动画面，交错 A/B）：1080p 约 1.4 GB / 12 fps，4K 约 3.6 GB / 2 fps（P1-7 已把逻辑处理器封顶 4；封顶前 16 核为 2.5 GB 与 6.4 GB，fps 不变）。preset 6 撑不住 1080p30 实时录制；RA 的前视与参考缓冲是内存下限（4K 会话初始化即约 2.2 GB，preset 6..10 都如此） | 需要产品决策：AV1 录屏改更快的 preset（1080p、4 逻辑处理器，每帧 CPU：preset 6/7/8/10 = 682/355/228/98 ms，preset 10 约 60 fps、峰值 1.27 GB）或改用低延迟形状；目标（实时分辨率/帧率与 RSS 上限）定下后再调 `kSvtRec`，并以 1080p/4K 实时 + RSS 门禁验收 |
| TD-35 | libde265 1.0.16 读未初始化堆 | B 帧时域 MV 预测读回收内存：堆里有脏数据时 GOP 尾部的非参考 B 帧解错。720p x265 `bframes=3:b-pyramid=1` 流、FFmpeg 6.1 原生解码器仲裁：`MALLOC_PERTURB_` 下 de265 120 帧逐像素一致；不加时单线程 3 帧（29/59/89）块状偏差（最大 234，差异字节均值 59），开 4 个 worker 后每轮 2 帧且逐次运行位置不同（2026-11-27）。库内不改进程分配器（`mallopt(M_PERTURB)` 是进程全局副作用）；测试侧用 `HeapFillScope` | 上游修复或发行版升级 libde265 后复验；验收 = 不加 perturb 的全新进程对 x265 B-pyramid 语料与 FFmpeg 逐像素一致。软件 HEVC 路径（无硬件/回退）在此之前的画面正确性受此约束 |
| TD-36 | parse 层 FFmpeg 派生代码 | 2026-11-28 代码比对确认：`src/parse` 的 HEVC `scaling_list_data`/PTL/HRD、H.264 DPB/MMCO、VP9 量化表（6×256 值与 `vp9data.c` 全等）、MP4→AnnexB 与 FFmpeg n6.1 逐行/逐值对应。SPDX 已统一为 LGPL-3.0-or-later，上游版权见 `NOTICE`；LGPL 路线合规，零 FFmpeg 来源仍需重写 | P0-5：按规范重写 H.264/HEVC/VP9/BSF，清注释/表/函数名；验收 = 无 FFmpeg 派生 + 全部 conformance/fuzz 通过 + 法务确认 clean-room 过程 |

## 3. 门槛与证据规则

- 硬件门槛项：先跑 `vainfo` / `nvidia-smi` 确认目标 profile/entrypoint
  真实存在；不存在则继续留在本表，不写占位引擎。
- 完成定义：直调引擎落地 + 链首接入 + probe 真机翻 1 + 本表验收门禁
  全绿 + 文档更新 + 从本表删除。禁止重新引入 libav* 兜底。
- 非硬件项：完成定义 = 代码 + 测试（含边界）+ 文档 + 目标构建门禁；
  不得用“代码路径存在”替代验收。
