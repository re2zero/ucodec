// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVDEC dma-buf export. See nv_dmabuf.h for the driver constraint that
 * shapes this implementation. Everything here runs under the session's
 * CUDA context (the caller brackets with CtxGuard). */
#include "nv_dmabuf.h"

#include "../../common/uc_log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm/drm_fourcc.h>
#include <gbm.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifndef EGL_CUDA_DEVICE_NV
#define EGL_CUDA_DEVICE_NV 0x323A
#endif

namespace ucodec {
namespace nv {

namespace {

/* ---- CUDA-EGL entry points ----------------------------------------
 * ffnvcodec's dynlink table stops at the graphics-GL subset; the two
 * EGL-interop calls are dlsym'd from the already-loaded driver. The
 * CUeglFrame layout mirrors cudaEGL.h's CUeglFrame_v1 (verified on the
 * P600/RTX 5090 fleet: frameType 1 = PITCH, two planes, sane pitch). */
using CUgraphicsResource = struct CUgraphicsResource_st*;

struct CUeglFrame {
    union {
        void* pPitch[3];
    } frame;
    unsigned int width;
    unsigned int height;
    unsigned int depth;
    unsigned int pitch;
    unsigned int planeCount;
    unsigned int numChannels;
    int frameType;      /* CUeglFrameType (1 = PITCH) */
    int eglColorFormat; /* CUeglColorFormat; not used (driver-private
                           values were observed for NV12/P010) */
    int cuFormat;       /* CUarray_format */
};

constexpr int kEglFrameTypePitch = 1;
constexpr int kCudaDevice = 0; /* nv::make_context opens device 0 */

using RegisterImageFn = CUresult (*)(CUgraphicsResource*, EGLImageKHR,
                                     unsigned int);
using GetMappedEglFrameFn = CUresult (*)(CUeglFrame*, CUgraphicsResource,
                                         unsigned int, unsigned int);
using UnregisterResourceFn = CUresult (*)(CUgraphicsResource);
using CtxSynchronizeFn = CUresult (*)();

struct CudaEglApi {
    RegisterImageFn register_image = nullptr;
    GetMappedEglFrameFn get_mapped = nullptr;
    UnregisterResourceFn unregister_resource = nullptr;
    /* cuMemcpy2D is host-synchronous, but the consumer samples the
     * buffer through EGL on another API: a context sync closes the
     * cross-API visibility window (measured: without it the first
     * frame's chroma could still read as zero on P600). */
    CtxSynchronizeFn ctx_synchronize = nullptr;
};

CudaEglApi& cuda_egl_api() {
    static CudaEglApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        void* lib = ::dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        api.register_image = reinterpret_cast<RegisterImageFn>(
            ::dlsym(lib, "cuGraphicsEGLRegisterImage"));
        if (!api.register_image)
            api.register_image = reinterpret_cast<RegisterImageFn>(
                ::dlsym(lib, "cuGraphicsEGLRegisterImage_v7000"));
        api.get_mapped = reinterpret_cast<GetMappedEglFrameFn>(
            ::dlsym(lib, "cuGraphicsResourceGetMappedEglFrame"));
        api.unregister_resource = reinterpret_cast<UnregisterResourceFn>(
            ::dlsym(lib, "cuGraphicsUnregisterResource"));
        api.ctx_synchronize = reinterpret_cast<CtxSynchronizeFn>(
            ::dlsym(lib, "cuCtxSynchronize"));
    });
    return api;
}

/* ---- EGL device / GBM backend (process lifetime) ------------------ */

struct EglEnv {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    gbm_device* gbm = nullptr;
    bool have_modifiers = false;
    bool ok = false;
    std::string why;
};

bool ext_supported(EGLDisplay dpy, const char* name) {
    const char* exts = eglQueryString(dpy, EGL_EXTENSIONS);
    if (!exts) return false;
    const size_t len = std::strlen(name);
    const char* p = exts;
    while ((p = std::strstr(p, name)) != nullptr) {
        const bool left = p == exts || p[-1] == ' ';
        const bool right = p[len] == '\0' || p[len] == ' ';
        if (left && right) return true;
        p += len;
    }
    return false;
}

void init_env(EglEnv* e) {
    auto query_devices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(
        eglGetProcAddress("eglQueryDevicesEXT"));
    auto query_string = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
        eglGetProcAddress("eglQueryDeviceStringEXT"));
    auto query_attrib = reinterpret_cast<PFNEGLQUERYDEVICEATTRIBEXTPROC>(
        eglGetProcAddress("eglQueryDeviceAttribEXT"));
    auto get_platform = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!query_devices || !query_string || !query_attrib || !get_platform) {
        e->why = "EGL device platform (EGL_EXT_platform_device) unavailable";
        return;
    }

    EGLDeviceEXT devices[16];
    EGLint count = 0;
    if (!query_devices(16, devices, &count) || count < 1) {
        e->why = "no EGL devices enumerated";
        return;
    }
    for (EGLint i = 0; i < count; ++i) {
        EGLAttrib cuda_dev = -1;
        if (!query_attrib(devices[i], EGL_CUDA_DEVICE_NV, &cuda_dev) ||
            cuda_dev != kCudaDevice)
            continue;
        const char* node = query_string(devices[i],
                                        EGL_DRM_RENDER_NODE_FILE_EXT);
        if (!node || !*node) {
            e->why = "EGL CUDA device has no DRM render node";
            continue;
        }
        EGLDisplay dpy = get_platform(EGL_PLATFORM_DEVICE_EXT, devices[i],
                                      nullptr);
        if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) {
            e->why = std::string("eglInitialize failed for ") + node;
            continue;
        }
        if (!ext_supported(dpy, "EGL_EXT_image_dma_buf_import")) {
            e->why = std::string(node) +
                     " lacks EGL_EXT_image_dma_buf_import";
            continue;
        }
        const int fd = ::open(node, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            e->why = std::string("open ") + node + ": " +
                     std::strerror(errno);
            continue;
        }
        gbm_device* gbm = gbm_create_device(fd);
        if (!gbm) {
            /* GBM takes the fd on success; close our copy on failure */
            ::close(fd);
            e->why = std::string("gbm_create_device(") + node + ") failed";
            continue;
        }
        e->dpy = dpy;
        e->gbm = gbm;
        e->have_modifiers = ext_supported(
            dpy, "EGL_EXT_image_dma_buf_import_modifiers");
        e->ok = true;
        ULOG_INFO("nv-dmabuf: EGL device %s ready (modifiers=%d)", node,
                  e->have_modifiers ? 1 : 0);
        return;
    }
    if (e->why.empty())
        e->why = "no EGL device maps to CUDA device 0";
}

EglEnv& env() {
    static EglEnv e;
    static std::once_flag once;
    std::call_once(once, [] { init_env(&e); });
    return e;
}

/* EGL displays and GBM devices are process-wide; serialise the image and
 * BO lifecycle (EGL handles are not thread-safe, GBM makes no promise). */
std::mutex& env_mutex() {
    static std::mutex m;
    return m;
}

} // namespace

bool dmabuf_export_available(std::string* reason) {
    const EglEnv& e = env();
    if (!e.ok) {
        if (reason) *reason = e.why;
        return false;
    }
    const CudaEglApi& api = cuda_egl_api();
    if (!api.register_image || !api.get_mapped ||
        !api.unregister_resource || !api.ctx_synchronize) {
        if (reason) *reason = "libcuda lacks CUDA-EGL interop";
        return false;
    }
    return true;
}

struct DmabufExporter::Impl {
    CudaFunctions* cu = nullptr;
    gbm_bo* bo = nullptr;
    int bo_fd = -1;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    CUgraphicsResource res = nullptr;
    CUeglFrame frame{};
    int coded_w = 0;
    int coded_h = 0;
    int bpp = 8;
    uint32_t stride0 = 0;
    uint32_t stride1 = 0;
    uint32_t offset1 = 0;
    uint32_t fourcc = 0;
    int handed_fd = -1;
    bool ready = false;

    ~Impl() { teardown(); }

    void teardown() {
        ready = false;
        release_fd();
        const CudaEglApi& api = cuda_egl_api();
        if (res && api.unregister_resource) {
            api.unregister_resource(res); /* context may be gone: best effort */
            res = nullptr;
        }
        if (image != EGL_NO_IMAGE_KHR) {
            auto destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));
            if (destroy_image && env().dpy != EGL_NO_DISPLAY)
                destroy_image(env().dpy, image);
            image = EGL_NO_IMAGE_KHR;
        }
        if (bo) {
            std::lock_guard<std::mutex> lock(env_mutex());
            gbm_bo_destroy(bo);
            bo = nullptr;
        }
        if (bo_fd >= 0) {
            ::close(bo_fd);
            bo_fd = -1;
        }
    }

    void release_fd() {
        if (handed_fd >= 0) {
            ::close(handed_fd);
            handed_fd = -1;
        }
    }
};

DmabufExporter::DmabufExporter() : impl_(std::make_unique<Impl>()) {}
DmabufExporter::~DmabufExporter() = default;

bool DmabufExporter::init(CudaFunctions* cu, int coded_w, int coded_h,
                          int bpp, std::string* err) {
    Impl& d = *impl_;
    if (!cu || coded_w <= 0 || coded_h <= 0 ||
        (bpp != 8 && bpp != 10)) {
        if (err) *err = "nv-dmabuf: invalid export shape";
        return false;
    }
    d.cu = cu;
    d.coded_w = coded_w;
    d.coded_h = coded_h;
    d.bpp = bpp;
    d.fourcc = bpp == 10 ? DRM_FORMAT_P010 : DRM_FORMAT_NV12;

    EglEnv& e = env();
    if (!e.ok) {
        if (err) *err = "nv-dmabuf: " + e.why;
        return false;
    }

    /* P010 over a linear NV12 allocation: 2 bytes per sample means the
     * luma row of a W-wide P010 image is 2W bytes, exactly one NV12 row
     * of a 2W-wide image; the chroma plane start (stride * H) and its
     * H/2 rows also match. GBM only needs to hand out linear memory of
     * that extent - a dma-buf carries no format, the consumer sees the
     * P010 fourcc/stride/offset we publish. */
    if (bpp == 10 && coded_w > INT_MAX / 2) {
        if (err) *err = "nv-dmabuf: P010 width overflow";
        return false;
    }
    const int alloc_w = bpp == 10 ? coded_w * 2 : coded_w;

    bool ok = true;
    {
        /* teardown() takes env_mutex() itself (GBM destroy), so failures
         * inside this scope record the reason and leave after it. */
        std::lock_guard<std::mutex> lock(env_mutex());
        uint64_t linear = DRM_FORMAT_MOD_LINEAR;
        d.bo = gbm_bo_create_with_modifiers(e.gbm, alloc_w, coded_h,
                                            GBM_FORMAT_NV12, &linear, 1);
        if (!d.bo) {
            if (err)
                *err = "nv-dmabuf: GBM cannot allocate linear NV12 " +
                       std::to_string(alloc_w) + "x" +
                       std::to_string(coded_h) +
                       " (NVIDIA GBM has no 10-bit format; P010 rides the "
                       "2x-wide NV12 extent)";
            ok = false;
        } else if (gbm_bo_get_modifier(d.bo) != DRM_FORMAT_MOD_LINEAR) {
            if (err)
                *err = "nv-dmabuf: GBM ignored DRM_FORMAT_MOD_LINEAR";
            ok = false;
        } else if ((d.bo_fd = gbm_bo_get_fd(d.bo)) < 0) {
            if (err) *err = "nv-dmabuf: gbm_bo_get_fd failed";
            ok = false;
        } else {
            d.stride0 = gbm_bo_get_stride_for_plane(d.bo, 0);
            d.stride1 = gbm_bo_get_stride_for_plane(d.bo, 1);
            if (d.stride1 == 0) d.stride1 = d.stride0;
            d.offset1 = bpp == 10
                            ? d.stride0 * static_cast<uint32_t>(coded_h)
                            : gbm_bo_get_offset(d.bo, 1);
            if (d.stride1 != d.stride0) {
                /* CUeglFrame exposes one pitch; the public descriptor
                 * publishes both. A driver that pads the chroma plane
                 * differently would make the copy ambiguous - refuse. */
                if (err)
                    *err = "nv-dmabuf: chroma stride differs from luma "
                           "stride";
                ok = false;
            } else if (bpp == 10 &&
                       gbm_bo_get_offset(d.bo, 1) < d.offset1) {
                if (err)
                    *err = "nv-dmabuf: GBM allocation is smaller than the "
                           "P010 plane extent";
                ok = false;
            }
        }

        auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
        if (ok && !create_image) {
            if (err) *err = "nv-dmabuf: eglCreateImageKHR unavailable";
            ok = false;
        }
        if (ok) {
            EGLint attrs[40];
            int n = 0;
            attrs[n++] = EGL_WIDTH;
            attrs[n++] = coded_w;
            attrs[n++] = EGL_HEIGHT;
            attrs[n++] = coded_h;
            attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
            attrs[n++] = static_cast<EGLint>(d.fourcc);
            attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
            attrs[n++] = d.bo_fd;
            attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
            attrs[n++] = 0;
            attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
            attrs[n++] = static_cast<EGLint>(d.stride0);
            attrs[n++] = EGL_DMA_BUF_PLANE1_FD_EXT;
            attrs[n++] = d.bo_fd;
            attrs[n++] = EGL_DMA_BUF_PLANE1_OFFSET_EXT;
            attrs[n++] = static_cast<EGLint>(d.offset1);
            attrs[n++] = EGL_DMA_BUF_PLANE1_PITCH_EXT;
            attrs[n++] = static_cast<EGLint>(d.stride1);
            if (e.have_modifiers) {
                attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
                attrs[n++] = 0;
                attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
                attrs[n++] = 0;
                attrs[n++] = EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT;
                attrs[n++] = 0;
                attrs[n++] = EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT;
                attrs[n++] = 0;
            }
            attrs[n++] = EGL_NONE;
            d.image = create_image(e.dpy, EGL_NO_CONTEXT,
                                   EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
            if (d.image == EGL_NO_IMAGE_KHR) {
                if (err) {
                    char why[96];
                    std::snprintf(why, sizeof(why),
                                  "nv-dmabuf: eglCreateImageKHR failed "
                                  "(0x%04x)", eglGetError());
                    *err = why;
                }
                ok = false;
            }
        }
    }
    if (!ok) {
        d.teardown();
        return false;
    }

    const CudaEglApi& api = cuda_egl_api();
    if (!api.register_image || !api.get_mapped ||
        !api.unregister_resource || !api.ctx_synchronize) {
        if (err) *err = "nv-dmabuf: libcuda lacks CUDA-EGL interop";
        d.teardown();
        return false;
    }
    if (api.register_image(&d.res, d.image, 0) != CUDA_SUCCESS) {
        if (err) *err = "nv-dmabuf: cuGraphicsEGLRegisterImage failed";
        d.teardown();
        return false;
    }
    if (api.get_mapped(&d.frame, d.res, 0, 0) != CUDA_SUCCESS ||
        d.frame.frameType != kEglFrameTypePitch || d.frame.planeCount < 2 ||
        !d.frame.frame.pPitch[0] || !d.frame.frame.pPitch[1] ||
        d.frame.pitch != d.stride0) {
        if (err) *err = "nv-dmabuf: cuGraphicsResourceGetMappedEglFrame "
                        "returned an unusable frame";
        d.teardown();
        return false;
    }
    d.ready = true;
    ULOG_INFO("nv-dmabuf: %dx%d %s export stride=%u offset1=%u pitch=%u",
              coded_w, coded_h, bpp == 10 ? "P010" : "NV12", d.stride0,
              d.offset1, d.frame.pitch);
    return true;
}

bool DmabufExporter::copy_frame(CUdeviceptr src, unsigned src_pitch,
                                int disp_w, int disp_h, int64_t pts,
                                ucodec_dmabuf_frame* out, std::string* err) {
    Impl& d = *impl_;
    if (!d.ready || !src || !out || disp_w <= 0 || disp_h <= 0) {
        if (err) *err = "nv-dmabuf: copy called before init";
        return false;
    }
    if (disp_w > d.coded_w || disp_h > d.coded_h) {
        if (err) *err = "nv-dmabuf: display area exceeds the coded surface";
        return false;
    }
    const size_t sample_bytes = d.bpp == 10 ? 2 : 1;
    const size_t width_bytes = static_cast<size_t>(disp_w) * sample_bytes;
    if (width_bytes > src_pitch || width_bytes > d.frame.pitch) {
        if (err) *err = "nv-dmabuf: plane width exceeds a pitch";
        return false;
    }

    CUDA_MEMCPY2D c{};
    c.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    c.srcDevice = src;
    c.srcPitch = src_pitch;
    c.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    c.dstDevice = reinterpret_cast<CUdeviceptr>(d.frame.frame.pPitch[0]);
    c.dstPitch = d.frame.pitch;
    c.WidthInBytes = width_bytes;
    c.Height = static_cast<size_t>(disp_h);
    if (d.cu->cuMemcpy2D(&c) != CUDA_SUCCESS) {
        if (err) *err = "nv-dmabuf: cuMemcpy2D (luma) failed";
        return false;
    }
    c.srcDevice = src + static_cast<size_t>(src_pitch) * d.coded_h;
    c.dstDevice = reinterpret_cast<CUdeviceptr>(d.frame.frame.pPitch[1]);
    c.Height = static_cast<size_t>(disp_h / 2);
    if (d.cu->cuMemcpy2D(&c) != CUDA_SUCCESS) {
        if (err) *err = "nv-dmabuf: cuMemcpy2D (chroma) failed";
        return false;
    }
    /* Cross-API handoff: the consumer's EGL sample must observe both
     * plane writes. cuMemcpy2D already blocks the host; the context
     * sync flushes the device-side work so EGL/GL never samples a
     * half-written frame (P600: the first frame's chroma otherwise read
     * as zero under some stream timings). */
    const CudaEglApi& api = cuda_egl_api();
    if (!api.ctx_synchronize || api.ctx_synchronize() != CUDA_SUCCESS) {
        if (err) *err = "nv-dmabuf: cuCtxSynchronize failed";
        return false;
    }

    d.release_fd();
    d.handed_fd = ::dup(d.bo_fd);
    if (d.handed_fd < 0) {
        if (err) *err = "nv-dmabuf: dup of the dma-buf fd failed";
        return false;
    }
    std::memset(out, 0, sizeof(*out));
    out->fd[0] = d.handed_fd;
    out->fd[1] = d.handed_fd;
    out->fd[2] = -1;
    out->fd[3] = -1;
    out->plane_count = 2;
    out->offset[0] = 0;
    out->offset[1] = d.offset1;
    out->stride[0] = d.stride0;
    out->stride[1] = d.stride1;
    out->width = disp_w;
    out->height = disp_h;
    out->drm_format = d.fourcc;
    out->modifier = DRM_FORMAT_MOD_LINEAR;
    out->pts = pts;
    return true;
}

void DmabufExporter::release_frame() { impl_->release_fd(); }

} // namespace nv
} // namespace ucodec
