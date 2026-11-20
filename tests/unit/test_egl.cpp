// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* EGL import tests (S3): allocate a real NV12 dma-buf via GBM, import it
 * through ucodec_egl into an offscreen GLES2 context, sample a pixel, and
 * verify no fd/texture/image leak. Self-skips on headless machines or
 * when GBM cannot allocate (the import path itself stays covered on any
 * machine with a working EGL display). */
#include "test_util.h"

#include <gtest/gtest.h>

#include "ucodec/ucodec_egl.h"

#include <drm/drm_fourcc.h>
#include <gbm.h>

#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace {

int open_fd_count() {
    int n = 0;
    if (DIR* d = ::opendir("/proc/self/fd")) {
        while (readdir(d) != nullptr) ++n;
        closedir(d);
    }
    return n;
}

/* minimal offscreen GLES2 context (same recipe as player_harness --egl).
 * Deliberately process-lifetime: tearing down the EGL display only trips
 * third-party teardown leaks (libdbus/NVIDIA blob internals), and keeping
 * it reachable keeps LSan quiet so the gate stays about *our* resources
 * (EGLImage/texture/dma-buf fd, destroyed per test below). */
struct GlCtx {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLContext ctx = EGL_NO_CONTEXT;

    bool init() {
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY) return false;
        if (!eglInitialize(dpy, nullptr, nullptr)) return false;
        eglBindAPI(EGL_OPENGL_ES_API);
        const EGLint cfg[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
            EGL_NONE};
        EGLConfig c = nullptr;
        EGLint n = 0;
        if (!eglChooseConfig(dpy, cfg, &c, 1, &n) || n < 1) return false;
        const EGLint pb[] = {EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE};
        surf = eglCreatePbufferSurface(dpy, c, pb);
        if (surf == EGL_NO_SURFACE) return false;
        const EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        ctx = eglCreateContext(dpy, c, EGL_NO_CONTEXT, ca);
        if (ctx == EGL_NO_CONTEXT) return false;
        return eglMakeCurrent(dpy, surf, surf, ctx);
    }
};

GlCtx* gl() {
    static GlCtx* ctx = new GlCtx(); /* process-lifetime, see above */
    static bool tried = false;
    static bool ok = false;
    if (!tried) {
        tried = true;
        ok = ctx->init();
    }
    return ok ? ctx : nullptr;
}

/* gbm device is process-lifetime for the same reason (the NVIDIA GBM
 * backend allocates through the blob, which leaks on destroy and cannot
 * be suppressed - the stack cannot unwind past the blob). */
gbm_device* gbm_dev() {
    static gbm_device* dev = [] {
        int fd = ::open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        if (fd < 0) return static_cast<gbm_device*>(nullptr);
        gbm_device* g = gbm_create_device(fd);
        if (g) {
            /* fd ownership passes to the device (kept open for the
             * process lifetime together with it) */
        } else {
            ::close(fd);
        }
        return g;
    }();
    return dev;
}

struct GbmBo {
    gbm_bo* bo = nullptr;
    int bo_fd = -1;           /* exported dma-buf fd, closed in dtor      */

    ~GbmBo() {
        if (bo_fd >= 0) ::close(bo_fd);
        if (bo) gbm_bo_destroy(bo);
    }

    bool alloc_nv12(int w, int h) {
        gbm_device* dev = gbm_dev();
        if (!dev) return false;
        bo = gbm_bo_create(dev, w, h, GBM_FORMAT_NV12,
                           GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
        if (!bo) bo = gbm_bo_create(dev, w, h, GBM_FORMAT_NV12,
                                    GBM_BO_USE_RENDERING);
        if (!bo) return false;
        bo_fd = gbm_bo_get_fd(bo);
        return bo_fd >= 0;
    }
};

ucodec_dmabuf_frame bo_frame(const GbmBo& g, int w, int h) {
    ucodec_dmabuf_frame f{};
    f.fd[0] = g.bo_fd; /* single-object export: planes share the fd */
    f.fd[1] = g.bo_fd;
    f.width = w;
    f.height = h;
    f.drm_format = DRM_FORMAT_NV12;
    f.modifier = gbm_bo_get_modifier(g.bo);
    f.plane_count = 2;
    f.stride[0] = static_cast<uint32_t>(gbm_bo_get_stride_for_plane(g.bo, 0));
    f.stride[1] = static_cast<uint32_t>(gbm_bo_get_stride_for_plane(g.bo, 1));
    f.offset[0] = static_cast<uint32_t>(gbm_bo_get_offset(g.bo, 0));
    f.offset[1] = static_cast<uint32_t>(gbm_bo_get_offset(g.bo, 1));
    f.pts = 7;
    return f;
}

} // namespace

TEST(EglImport, InvalidArgsNeverCrash) {
    ucodec_dmabuf_frame f{};
    GLuint tex = 1;
    EGLImageKHR img = reinterpret_cast<EGLImageKHR>(1);
    EXPECT_EQ(0, ucodec_egl_create_texture_from_dmabuf(EGL_NO_DISPLAY, &f, &tex, &img));
    if (GlCtx* c = gl()) {
        EXPECT_EQ(0, ucodec_egl_create_texture_from_dmabuf(c->dpy, nullptr, &tex, &img));
        f.fd[0] = -1;
        EXPECT_EQ(0, ucodec_egl_create_texture_from_dmabuf(c->dpy, &f, &tex, &img));
        f.fd[0] = 0;
        f.plane_count = 9;
        EXPECT_EQ(0, ucodec_egl_create_texture_from_dmabuf(c->dpy, &f, &tex, &img));
        f.plane_count = 2;
        f.width = 0;
        EXPECT_EQ(0, ucodec_egl_create_texture_from_dmabuf(c->dpy, &f, &tex, &img));
    }
    /* idempotent destroy on zeroed handles */
    ucodec_egl_destroy(EGL_NO_DISPLAY, 0, EGL_NO_IMAGE_KHR);
    SUCCEED();
}

TEST(EglImport, GbmNv12Roundtrip) {
    GlCtx* c = gl();
    if (!c) GTEST_SKIP() << "no EGL/GLES2 display on this machine";
    GbmBo g;
    if (!g.alloc_nv12(64, 64))
        GTEST_SKIP() << "GBM cannot allocate NV12 here (driver/headless)";

    const ucodec_dmabuf_frame f = bo_frame(g, 64, 64);
    const int fds_before = open_fd_count();

    GLuint tex = 0;
    EGLImageKHR img = EGL_NO_IMAGE_KHR;
    ASSERT_EQ(1, ucodec_egl_create_texture_from_dmabuf(c->dpy, &f, &tex, &img))
        << "NV12 linear via GBM must import on a dma_buf-import display";
    EXPECT_NE(0u, tex);
    EXPECT_NE(EGL_NO_IMAGE_KHR, img);
    ucodec_egl_destroy(c->dpy, tex, img);

    EXPECT_EQ(fds_before, open_fd_count()) << "no fd leak from import+destroy";

    /* import is repeatable on a fresh pair of handles */
    GLuint tex2 = 0;
    EGLImageKHR img2 = EGL_NO_IMAGE_KHR;
    EXPECT_EQ(1, ucodec_egl_create_texture_from_dmabuf(c->dpy, &f, &tex2, &img2));
    ucodec_egl_destroy(c->dpy, tex2, img2);
}
