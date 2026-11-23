# 技术债台账（硬件门槛）

本文件登记实现路径明确、但当前验证 fleet 缺少对应硬件的引擎能力。
0.3.0 起这些形状的能力位如实报 0，回退链自动落到 NVENC / 软件；
**硬件进入 fleet 并通过本表验收前，不实现、不声明、不用未验证代码
填充能力位**。

规则：

- 本表只收"缺硬件"导致的债；纯实现工作量债（如 NVDEC dmabuf 导出）
  不在此列，见 `DESIGN-ENGINES.md` §5.15 末的未关闭项。
- 认领前先跑 `vainfo` 确认目标 entrypoint 真实存在；不存在则继续
  留在台账，不写占位引擎。
- 完成定义：直调引擎落地 + 链首接入 + probe 真机翻 1 + 本表验收门禁
  全绿 + 文档更新 + 从本表删除。禁止重新引入 libav* 兜底。

## 1. 硬件门槛债（VAAPI 三形状）

| ID | 债务 | 0.3.0 行为 | 解锁硬件条件（`vainfo` 实测为准） | 实现落点 | 验收门禁 |
|---|---|---|---|---|---|
| TD-01 | VAAPI VP9 编码 | `vp9` 编码链 `{"nvenc","vpx-vp9"}`；VAAPI enc 位 0 | Intel Gen9+ iHD 或 AMD VCN，出现 `VAProfileVP9Profile0` / `VAEntrypointEncSlice` | 新增 `src/hw/va/va_enc_vp9.cpp`（复用 `bitwriter.h`/`va_stage.h`，packed VP9 sequence header）；`codec_table` vp9 编码链首插 `"va"`；probe 直调试编 | 640x360 / 1080p / 256x256 回环帧数+pts 精确；libvpx 解码回环帧数一致、PSNR 达阈值；关键帧/RC 形态；dmabuf 输入腿；e2e_encode + e2e_record；Werror/ASan |
| TD-02 | VAAPI AV1 编码 | `av1` 编码链 `{"nvenc","svt-av1"}`；VAAPI enc 位 0 | Intel DG2/Arc 或 AMD RDNA3+（VCN4），出现 `VAProfileAV1Profile0` / `VAEntrypointEncSlice` | 新增 `src/hw/va/va_enc_av1.cpp`（OBU sequence/frame header 写入器 + tile 参数）；链首插 `"va"`；probe 直调试编 | 同 TD-01，解码回环用 dav1d；8-bit 先行，10-bit 单独立项；e2e_encode/dmabuf |
| TD-03 | VAAPI AV1 解码 | `av1` 解码链 `{"cuvid","dav1d"}`；VAAPI dec 位 0 | Intel DG2/Arc 或 AMD RDNA2+（VCN3），出现 `VAProfileAV1Profile0` / `VAEntrypointVLD` | 新增 `src/hw/va/va_dec_av1.cpp`（OBU/帧头解析、参考帧与 tile 上下文；复用 `va_stage.h`/dmabuf 导出）；链首插 `"va"`；probe 直调试解 | AV1 conformance 向量对 dav1d **逐像素**（8/10-bit）；P010 dmabuf/EGL 导入腿；e2e_decode；Werror/ASan |

三形状当前均无直调引擎，probe 按"能力位只声明真机验证过的直调
形状"报 0（`src/common/codec_table.cpp` 链定义与
`docs/API.md` probe 节）。

## 2. 关联验证债（代码在，缺硬件实证）

| ID | 债务 | 现状 | 解锁硬件条件 | 验收动作 |
|---|---|---|---|---|
| TD-04 | AV1 10-bit NVDEC | 直调 cuvid 已按 P016→`UCODEC_FMT_P010` 实现（与 HEVC/VP9 同构），fleet 无 AV1 NVDEC 硬件，未实证 | RTX 30/40 或同代 NVDEC（`nvidia-smi` 支持 AV1 decode） | `uc-test-crossval-nv` 增 AV1 Main10 语料，cuvid vs dav1d 逐像素；失败则修 P016/stride 路径 |
| TD-05 | 12-bit / 4:2:2 / 4:4:4 公开面 | 公共格式枚举与直调引擎契约只覆盖 4:2:0 8/10-bit；越界形状诚实 `UNSUPPORTED`（`OutOfContractChromaIsUnsupported`） | 具备 12-bit 或 4:2:2/4:4:4 编解码单元的硬件 + 可分发测试内容 | 先定公共格式面（`UCODEC_FMT_*`），再逐引擎扩契约与测试；无内容前不动 |
| TD-06 | I010-only VAAPI 驱动交付 | 直调 VA 解码按 P010 surface 交付；仅暴露 I010 的驱动形态未在 fleet 出现 | 仅支持 I010 的 VAAPI 驱动/硬件 | 按驱动实际 surface fourcc 增加交付分支与 EGL 导入腿；先取证再改 |

## 3. 非硬件门槛（不在本表）

- **NVDEC dmabuf 导出**：实现约 400-600 行（cuvid 输出 → GPU 拷贝 →
  `cuMemCreate` 可导出分配 → EGL 导入），P600 可验证，属实现工作量
  而非硬件缺失；见 `DESIGN-ENGINES.md` §1 决策 3 / §5.15。
- **混合机引擎内切换**：策略问题（同进程 VAAPI 无 Main10、NVDEC 有），
  不依赖新硬件；见 §5.15 末。
- **E6 跨平台缝（d3d11/mft/vt）**：park，立项条件 = 出现目标 OS
  硬件或消费方（`DESIGN-ENGINES.md` §5 E6 行）。
