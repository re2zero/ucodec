# src/dmabuf

- `egl_util.cpp`：`ucodec_egl_*` —— 整帧单 EGLImage 导入
  （EGL_EXT_image_dma_buf_import，per-plane fd/offset/pitch），
  modifier 走 _modifiers 扩展；无 modifier 通道且非线性时返回 0
  （诚实失败，不做 shader detile）。独立成 `libucodec-egl.so`，只链
  EGL+GLESv2，核心库不链。
- 解码 `output=DMABUF` 的导出逻辑在 `src/common/format.cpp` 的
  `export_dmabuf_surface`（VAAPI surface → `vaExportSurfaceHandle`
  （DRM_PRIME_2、separate layers）→ 展平 → `ucodec_dmabuf_frame`；
  r600 双 layer R8+GR88 与 Intel 单 layer NV12 统一；fd 生命周期由
  直调 VA 解码器的 RAII 帧持有至回调返回）。
- 编码侧 `encode_dmabuf`（DRM_PRIME_2 优先、legacy PRIME 回退，直入
  VAAPI，见 `src/hw/va/va_enc_*.cpp`）。

不变式（DESIGN §4 第 4 条「DMA-BUF 显式」）：DMABUF 输出路径禁止隐式
hwdownload——RAM 路径统一走直调 VA 下载路径（`vaDeriveImage`/`vaGetImage`；
DMABUF 回调作用域内 Debug 断言 / Release EPERM）。
