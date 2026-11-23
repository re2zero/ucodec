# ucodec

English · [简体中文](README.zh-CN.md)

Linux 硬件优先、软件自动回退的 **H.264/HEVC/VP9/AV1 编解码公共库**。
纯 C++17 库体 + C11 公共 API，CMake 构建，deb 出包。

## 许可证

按接收方选择以 **MIT OR Apache-2.0** 双许可使用：

- [LICENSES/MIT.txt](LICENSES/MIT.txt)
- [LICENSES/Apache-2.0.txt](LICENSES/Apache-2.0.txt)

全部一方源文件带 SPDX 头；许可全文存放于 `LICENSES/` 目录
（REUSE 规范方式）。

## 架构

![architecture](docs/architecture.svg)

## 能力面

| 应用 | 复用 | 不进库 |
|---|---|---|
| 远程桌面 · 被控端 | 编码（RAM / DMA-BUF 输入，低延迟） | ACK 背压、QoS、网络 |
| 远程桌面 · 控制端 | 解码 + EGL 渲染 | 同上 |
| 屏幕录制应用 | 编码（连续码流，B 帧） | 封装、UI、分辨率协商 |
| 播放器 / 媒体应用 | 解码 + EGL 渲染子集 | 解复用、时钟、seek、音视频同步 |

回退链显式且全程留痕：`ucodec_probe` 每进程一次核验能力
（逐 DRM 节点 `vaInitialize` + 试编/试解），会话按
**VA-API → NVENC → SW** 逐跳创建，每跳写入
`get_path_reason()`——绝不静默降级。

## 技术栈与迁移性

- 语言：C++17（库内部）/ C11（公共头）
- 构建：CMake，组件化安装，双 deb 打包路径（见下）
- **不依赖 FFmpeg / libavcodec / libavformat / libavutil。**
  每个链位都是直调引擎：
  - VA-API VLD 解码 H.264 / HEVC / VP9，直调 VA 编码 H.264 / HEVC
    （`src/hw/va/`）；
  - NVENC / NVDEC 经驱动 SDK，运行时 dlopen（可选构建，
    `src/hw/nv/`）；
  - 上游软件引擎：x264 / x265 编码、SVT-AV1 编码、OpenH264 /
    libde265 解码、libvpx VP9 编解、dav1d AV1 解码（`src/sw/`）。
  库直接链接上述编解码库；仅 libva / libdrm / EGL / GLESv2 不进公共头。
- 能力位只声明有直调引擎的形状：VA-API VP9 / AV1 编码与 VA-API AV1
  解码不提供（无直调引擎），链自动落到 NVENC / 软件，probe 如实报 0。
  缺口与解锁硬件条件登记在 [docs/TECH-DEBT.md](docs/TECH-DEBT.md)。
- libva / libdrm / EGL / GLESv2：运行时动态链接，公共头零泄漏
- NVENC/NVDEC：可选构建（`-DUCODEC_ENABLE_NVENC=ON`），驱动
  运行时 dlopen——deb 无硬依赖，无驱动机器诚实拒绝回退

## 开源合规摘要（工程梳理，非法律意见）

| 面 | 状态 |
|---|---|
| 本库 | MIT OR Apache-2.0 双许可 |
| 依赖许可证 | libva / libdrm：MIT。libvpx / dav1d / OpenH264 / SVT-AV1：BSD 系。libde265：LGPL-3+。**x264 / x265 为 GPL-2+（有商业许可）；直链它们使组合二进制实质为 GPL-2+**——需要纯 MIT/Apache 产物的发行版须关闭 x264/x265 引擎构建 |
| 专利池 | H.264：中（单一池、约 $0.20/台、年首 10 万台免、核心专利到期中）；HEVC：**高**（三池叠加、无免费内容豁免，商用前需 FTO）；AV1：免版税池（AOMedia）；MP4 容器：低（MPEG-4 Systems 专利基本到期——且本库不含复用器） |
| deb | 每个 binary 包均带 `/usr/share/doc/<pkg>/copyright` |

## 构建与验证

```bash
cmake -B build && cmake --build build -j
cd build && ctest        # 单元 + E2E
```

门禁：默认 / NVENC+Werror / ASan 构建（测试数随构建形状变化）；
soak 长稳（fd/RSS 漂移双门禁）；性能门禁 1080p ≥ 60 FPS。

## 打包（deb）

双路径、同一载荷：

1. 快捷 — CPackDeb：

   ```bash
   cd build && cpack
   # -> libucodec0 / libucodec-dev 两个 deb
   ```

2. 标准 — debhelper / dpkg：

   ```bash
   dpkg-buildpackage -us -uc -b
   # -> 两个 deb 生成在源码树旁
   ```

包：`libucodec0`（运行时：`libucodec.so`、零拷贝 `libucodec-egl.so`
辅助、`ucodec-probe` CLI）· `libucodec-dev`（头文件 + CMake
`find_package(ucodec)` config 与导入目标）。EGL 辅助仍是独立 `.so`
（核心库不链 EGL/GLESv2），0.3.1 起随同一运行时包发布。

binary 包名跟 SONAME 主版本走——`libucodec0` 里的 `0` 就是库主版本
号（Debian 库的通行规则）。CPack 路径从项目版本**自动派生**包名
（升 1.0.0 即自动产出 `libucodec1`，打包侧零改动）；debhelper 的
静态配方 `debian/` 在 SONAME bump 时需按 Debian 例行仪式改包名
（`control`、`*.install`、changelog）。

## 文档

- [DESIGN](docs/DESIGN.md) — 已定设计决策
- [DESIGN-ENGINES](docs/DESIGN-ENGINES.md) — 直调引擎契约
- [TECH-DEBT](docs/TECH-DEBT.md) — 硬件门槛能力债
- [API](docs/API.md) — 公共 API 语义
- [TESTING](docs/TESTING.md) — 测试矩阵与门禁
