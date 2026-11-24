# 技术债与已知缺口台账

> 状态：**当前有效（2026-11-24，0.3.2）**。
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
| TD-04 | AV1 10-bit NVDEC 实证 | 直调 cuvid 已按 P016→`UCODEC_FMT_P010` 实现，fleet 无 AV1 NVDEC 硬件，未实证 | RTX 30/40 或同代 NVDEC（`nvidia-smi` 支持 AV1 decode） | `uc-test-crossval-nv` 增 AV1 Main10 语料；cuvid vs dav1d 逐像素 |
| TD-05 | 12-bit / 4:2:2 / 4:4:4 公开面 | 公共格式枚举与直调引擎契约只覆盖 4:2:0 8/10-bit；越界形状诚实 `UNSUPPORTED` | 具备 12-bit 或 4:2:2/4:4:4 编解码单元的硬件 + 可分发测试内容 | 先定公共格式面，再逐引擎扩契约与测试 |
| TD-06 | I010-only VAAPI 驱动交付 | 直调 VA 解码按 P010 surface 交付；仅暴露 I010 的驱动形态未在 fleet 出现 | 仅支持 I010 的 VAAPI 驱动/硬件 | 按驱动实际 surface fourcc 增加交付分支与 EGL 导入腿；先取证再改 |

## 2. 非硬件门槛缺口（当前已知）

这些不是“缺硬件”，而是功能/正确性/工程债。验收边界见
[TESTING.md](TESTING.md)；本表只保证**不遗忘、不误宣称已支持**。

| ID | 缺口 | 当前状态 | 目标 |
|---|---|---|---|
| TD-10 | 10-bit 编码 | 所有编码器 8-bit；P010/YUV420P10 输入被 `INVALID_ARG`/拒绝 | x265/SVT/libvpx 先做，VA/NV 按硬件；编码→解码 PSNR/像素门禁 |
| TD-11 | 关键帧请求 / 动态码率 / RC 重配 | 无公共 API；bitrate 只在 create 时给一次 | 加性 API；全引擎（至少 x264/x265/VA/NV/vpx/SVT） |
| TD-12 | 编码器运行期回退 | 只有创建期回退；运行期 `HW_FAILED` 直接返回 | SW 重建 + 强制 IDR + 丢帧语义文档化 |
| TD-13 | HDR / 色彩元数据 | 无公共面；编码不写 VUI 色彩信息 | 旁路 setter/query；先 SDR 三要素，再 HDR10 |
| TD-14 | 解码 PTS 正确性 | NVDEC B 帧、VP9 show_existing/超帧、OpenH264 B 帧、dav1d 多帧包有偏差 | 显示序 PTS 映射；新增 B 帧/altref 测试 |
| TD-16 | NVDEC 静默零帧 | “OK + 连续 0 帧”不触发错误回退；并行 soak 可复现 | 无输出看门狗：回退 SW 或明确 `HW_FAILED` |
| TD-17 | GPL-free / 许可 | 默认硬链 x264/x265；无 `UCODEC_ENABLE_GPL=OFF`；parse 层 FFmpeg 派生 provenance 未审计 | 构建开关 + 依赖许可清单 + 法务结论 |
| TD-18 | ABI / 导出符号 | `libucodec.so` 动态导出约 175 个符号，公共 C 函数仅 20 个（核心 18 + EGL 2）；无 pkg-config | `-fvisibility=hidden` + version script + `ucodec.pc` |
| TD-19 | fuzz / CI | 无 libFuzzer 目标、无 CI 配置 | 解析器 fuzz + 默认/ASan/编译门禁 |
| TD-20 | NVDEC DMA-BUF 导出 | 仅 VAAPI 解码可导出；NVDEC 固定 DtoH 下载 | cuvid→cuMemCreate→EGL；P600 验证 |
| TD-21 | 硬件首包 `UNSUPPORTED` 不续链 | 只在创建期回退；首包/首帧才发现形状不支持时直接 `UNSUPPORTED`，不会落到下一引擎（如 VA 无 Main10、de265 可解） | 运行期 `UNSUPPORTED` 继续有序链；链尽按错误语义返回；VA Main10/VP9 P2 边界测试 |
| TD-22 | 多 VAAPI 节点 first-wins | `render_node` 取首个可用节点；多 GPU 机器可能选到不具目标 profile 的节点 | 能力感知选节点（或每会话指定）；多节点测试/取证 |
| TD-23 | 公共 API 参数校验缺口 | 非法 `output` 枚举未拒绝；解码无恶意超大 SPS 尺寸上限 | 枚举白名单校验；尺寸上限 + `UNSUPPORTED`；api_boundary 扩展 |
| TD-24 | 打包冒烟（autopkgtest） | 只有 CPack/deb 内容与 `e2e_dev_config`，无安装后运行冒烟 | `debian/tests/` smoke：装包→probe→短回环 |
| TD-26 | 编码器零帧 flush 卡死（SVT-AV1） | `ucodec_encoder_flush()` 在从未提交过帧的 SVT-AV1 会话上阻塞不返回（EOS 后阻塞等输出包）；有帧的会话正常 | 零帧 flush 快速返回 `UCODEC_OK`（或明确错误）；补 api_boundary 回归 |
| TD-27 | OpenH264 首 AU 被当致命错误 | `decode()` 对首个 AU 返回 `UNSUPPORTED`：OpenH264 在重排流（bframes>0）首 AU 返回 `dsNoParamSets`（0x10）且 `iBufferStatus=0`，下一 AU 才出帧；引擎把任何非 `dsErrorFree` + 无帧当 SW_FAILED。后果：SW h264 回退解 B 帧流第一包即失败（公开 API 实证 `decode au 0 st=5`，flush 出 1 帧）。此前被 `va_direct_crossval` 的参考腿静默 SKIP 掩盖 | 区分可恢复状态（`dsNoParamSets`/`dsBitstreamError` 等：记录并继续）与硬失败（OOM/invalid arg）；与 TD-14 OpenH264 显示序 PTS 同批修；回归 = x264 bframes=3 流经公开 API 帧数 N/N + 逐像素 |
| TD-28 | libde265 无视 `pic_output_flag` | `BUMPING_A_ericsson_1`：de265 1.0.16 输出全部 66 张解码图；直调 VA DPB 与 FFmpeg 原生解码器（`ffprobe -count_frames` 仲裁）均为 49（flag=1 的图片）。软件参考腿因此不能按“帧数一致”比较该向量 | 交叉验证测试已按 pts 逐图对比 + 钉 49（TESTING/本表在案）；上游修复前不把 de265 输出集合当权威；新 BUMPING 类向量需先仲裁 |

## 3. 门槛与证据规则

- 硬件门槛项：先跑 `vainfo` / `nvidia-smi` 确认目标 profile/entrypoint
  真实存在；不存在则继续留在本表，不写占位引擎。
- 完成定义：直调引擎落地 + 链首接入 + probe 真机翻 1 + 本表验收门禁
  全绿 + 文档更新 + 从本表删除。禁止重新引入 libav* 兜底。
- 非硬件项：完成定义 = 代码 + 测试（含边界）+ 文档 + 目标构建门禁；
  不得用“代码路径存在”替代验收。
