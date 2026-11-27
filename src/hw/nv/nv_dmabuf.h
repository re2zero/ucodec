// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVDEC dma-buf export (P1-9, closes TD-20). Desktop NVIDIA cannot
 * export CUDA allocations as dma-bufs (CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED
 * is 0 on the Pascal/Blackwell fleet; cuMemGetHandleForAddressRange
 * answers CUDA_ERROR_NOT_SUPPORTED and cuMemExportToShareableHandle
 * yields a /dev/nvidiactl IPC fd, not a dma-buf). The only driver-
 * supported shape is:
 *
 *   linear GBM dma-buf -> EGLImage -> cuGraphicsEGLRegisterImage
 *     -> CUeglFrame pitch planes -> cuMemcpy2D from the cuvid surface
 *
 * i.e. memory that EGL allocates/imports (a real dma-buf) is mapped into
 * CUDA and the decoded surface is copied GPU-to-GPU - no host download.
 * 8-bit output uses a GBM NV12 allocation. NVIDIA's GBM backend exposes
 * no 10-bit format, so P010 is the same linear memory viewed with
 * 16-bit samples: a 2x-wide NV12 allocation has exactly the plane
 * extents/stride a P010 image needs (a dma-buf carries no format, only
 * stride/offset). Only the NV builds that found EGL + gbm compile this
 * unit (UCODEC_NV_DMABUF); otherwise the engine answers an honest
 * UNSUPPORTED. */
#ifndef UCODEC_SRC_HW_NV_NV_DMABUF_H
#define UCODEC_SRC_HW_NV_NV_DMABUF_H

#include "nv_dl.h"

#include "ucodec/ucodec.h"

#include <memory>
#include <string>

namespace ucodec {
namespace nv {

/* Process-wide EGL device / GBM backend availability for the CUDA
 * device the NV engines use (device 0). Returns false with the recorded
 * reason when the build or the machine cannot serve the export. The
 * environment stays initialized for the process lifetime (NVIDIA's EGL
 * and GBM teardown paths allocate internally; keeping them reachable is
 * the same rationale as the unit-test helpers). */
bool dmabuf_export_available(std::string* reason);

class DmabufExporter {
public:
    DmabufExporter();
    ~DmabufExporter();
    DmabufExporter(const DmabufExporter&) = delete;
    DmabufExporter& operator=(const DmabufExporter&) = delete;

    /* Allocate the session's dma-buf for the coded size and register it
     * with CUDA. Must run with the session's CUDA context current
     * (cuvid's sequence callback is). bpp is 8 (NV12) or 10 (P010). */
    bool init(CudaFunctions* cu, int coded_w, int coded_h, int bpp,
              std::string* err);

    /* Copy one mapped cuvid surface into the dma-buf and fill the public
     * descriptor. The descriptor's fds are duplicated for the callback
     * scope; call release_frame() after the consumer callback returns.
     * `disp_w`/`disp_h` are the display dimensions; the surface's chroma
     * plane starts at src_pitch * coded_h (the coded height). */
    bool copy_frame(CUdeviceptr src, unsigned src_pitch, int disp_w, int disp_h,
                    int64_t pts, ucodec_dmabuf_frame* out, std::string* err);

    /* Close the fds handed out by the last copy_frame(). Idempotent. */
    void release_frame();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nv
} // namespace ucodec

#endif /* UCODEC_SRC_HW_NV_NV_DMABUF_H */
