# ra_harness (S6, delivered)

远程协助闭环示例：被控端编码（RAM / DMA-BUF 输入）→ 模拟链路 → 控制端
解码 + EGL 渲染。ACK 背压与 QoS 在 harness 内实现，**不进库**。

```
usage: ra_harness [-w W] [-h H] [-n FRAMES] [-f FPS] [-c h264|hevc]
                  [--bitrate B] [--sw] [--loss P] [--delay-ms N]
                  [--jitter-ms N] [--seed N] [--dmabuf] [--egl]
                  [--dmabuf-in] [--secs N] [--churn-secs N]
```

## 结构

- **被控端**：合成帧（X11/Wayland 采集留给调用方）→ `ucodec_encoder_
  encode_ram`；`--dmabuf-in` 时帧源是"采集卡模拟"——本地 dmabuf 解码器
  重放 RAM 预编码片段，每个导出帧喂 `encode_dmabuf`（E2E-2 两遍结构的
  延伸）。机器自适应三形：VCE 机 `ok`、VAAPI 无 VCE `unsupported`
  （逐帧诚实拒绝）、无 VAAPI `not-run`。
- **链路**：单线程时间轴的有界队列——丢包（`--loss`，pts 0 的参数集
  包永不丢）、延迟（`--delay-ms`）、抖动（`--jitter-ms`）。ACK 背压 =
  有界队列：控制端跟不上时丢包并计数（RA 真实行为：拥塞跳帧而非无限
  排队）。
- **控制端**：`ucodec_decoder_decode`（RAM 输出默认；`--dmabuf` 走
  dmabuf 导出，`--egl` 每帧 ucodec_egl 导入+绘制，每 30 帧采样一次
  像素验证非黑）。无显示的机器 EGL 报 `no-display` 不算失败（E2E-4
  先例）；无 VAAPI 机器 `--dmabuf` 报 `not-run`、RAM 闭环照跑——每台
  机都有诚实 PASS 形状。
- **门禁**（harness 自断言，退出码）：解码 ≥90%、净尾窗（末 GOP 帧数
  精确 / pts 严格递增 / 末帧命中）、无丢包时全流 pts 单调、末帧 luma
  非零（RAM）/ EGL 全程至少一次采样非黑 + 导入失败有界（dmabuf，
  `import ≤ max(link_drops, frames/500)`，r600 实测全零——采样黑帧
  为独立报告项，见 DESIGN §3.9 分类定案）、fd 回调内有效。净尾窗的数学：
  低延迟 GOP = fps×2，IDR 至少每 GOP 一发，故末 2×GOP 防丢保护区使末
  GOP 可证完好。

## 长稳模式（E2E-7）

- `--secs N`：实时配速闭环（N×fps 帧，单编码 + 单解码会话墙钟保活）；
- `--churn-secs N`：完整 RA 轮 churn（create→12 帧过链路→flush→
  destroy，两端），抓每会话泄漏（hwframes 池 / VA 上下文 / EGLImage /
  registry 槽）。

两模式内置进程内 `/proc/self` 采样线程（fd + VmRSS，2s 周期），按 S5
窗口语义断言（中段半窗基线 vs 末 1/4 判决，fd +4 / RSS +48MiB）。`tests/
e2e/run_soak_ra.sh` 对同一进程做外部 /proc 采样、同阈值门禁——双门禁互
为印证，即 E2E-7 的归并门禁形态（DESIGN §3.9）。取证跑
`UCODEC_RA_SECS=600`（每相 ≥10min）。

E2E 功能腿见 `tests/e2e/run_e2e_ra.sh`（丢包/延迟注入 + 机器自适应
dmabuf/EGL/dmabuf-in 形状）。
