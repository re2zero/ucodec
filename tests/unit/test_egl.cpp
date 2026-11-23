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

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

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

/* ---- E5d boundary (session 19): decoded 10-bit dma-buf -> EGL ----
 * The GBM test above cannot allocate NV12/P010 on the fleet's drivers
 * (GBM only accepts renderable formats there), so it skips. The real
 * producer is the decoder: drive the public API with output=DMABUF on
 * the VAAPI node, import every exported frame on an EGL display bound
 * to the *same* GPU (EGL_EXT_platform_device + EGL_DRM_RENDER_NODE_FILE_
 * EXT - bypasses the X server's GPU choice), and sample a gray frame
 * through samplerExternalOES. This closes the section 5.14 EGL/P010
 * open item with a real gate instead of a driver-acceptance stub. */

namespace {

bool egl_ext(EGLDisplay dpy, const char* name) {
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

std::vector<uint8_t> read_all(const std::string& path) {
    std::vector<uint8_t> data;
    FILE* f = ::fopen(path.c_str(), "rb");
    if (!f) return data;
    uint8_t buf[65536];
    size_t n;
    while ((n = ::fread(buf, 1, sizeof(buf), f)) > 0)
        data.insert(data.end(), buf, buf + n);
    ::fclose(f);
    return data;
}

/* Gray frame in VP9 (8- or 10-bit) - a decoded gray survives the driver's
 * YUV->RGB as a neutral pixel, which is exactly what the sample asserts. */
std::string vp9_gray_ivf(bool ten_bit) {
    std::string ffmpeg = "ffmpeg";
    if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
    if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0)
        return std::string();
    char tmp[] = "/tmp/uc-e5d-egl-XXXXXX";
    if (!::mkdtemp(tmp)) return std::string();
    const std::string out =
        std::string(tmp) + (ten_bit ? "/gray10.ivf" : "/gray8.ivf");
    const std::string cmd =
        ffmpeg + " -y -hide_banner -loglevel error -f lavfi -i "
        "color=c=gray:s=320x240:r=30 -frames:v 6 -c:v libvpx-vp9 " +
        (ten_bit ? std::string("-pix_fmt yuv420p10le ") : std::string()) +
        "-deadline good -cpu-used 4 -g 8 -f ivf " + out + " >/dev/null 2>&1";
    if (::system(cmd.c_str()) != 0) return std::string();
    return out;
}

/* EGL display bound to the node's GPU. Returns EGL_NO_DISPLAY when the
 * EGL device enumeration is unavailable (the caller may fall back to the
 * X display when the node was not forced). */
EGLDisplay display_for_render_node(const std::string& node) {
    auto query_devices =
        reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(
            eglGetProcAddress("eglQueryDevicesEXT"));
    auto query_string =
        reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
            eglGetProcAddress("eglQueryDeviceStringEXT"));
    auto get_platform =
        reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
            eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!query_devices || !query_string || !get_platform)
        return EGL_NO_DISPLAY;
    EGLDeviceEXT devs[16];
    EGLint n = 0;
    if (!query_devices(16, devs, &n) || n < 1) return EGL_NO_DISPLAY;
    for (EGLint i = 0; i < n; ++i) {
        const char* r =
            query_string(devs[i], EGL_DRM_RENDER_NODE_FILE_EXT);
        if (!r || node != r) continue;
        EGLDisplay dpy = get_platform(EGL_PLATFORM_DEVICE_EXT, devs[i],
                                      nullptr);
        if (dpy != EGL_NO_DISPLAY && eglInitialize(dpy, nullptr, nullptr))
            return dpy;
    }
    return EGL_NO_DISPLAY;
}

GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(s);
        return 0;
    }
    return s;
}

/* Surfaceless GLES2 context + FBO + external-texture blit. */
struct SampleGl {
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLDisplay dpy_for_import = EGL_NO_DISPLAY;
    GLuint fbo = 0, color = 0, prog = 0;
    GLint pos_loc = -1, uv_loc = -1, tex_loc = -1;

    bool init(EGLDisplay dpy) {
        eglBindAPI(EGL_OPENGL_ES_API);
        const EGLint cfg_attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                    EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLConfig cfg = nullptr;
        EGLint n = 0;
        if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &n) || n < 1)
            return false;
        const EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ca);
        if (ctx == EGL_NO_CONTEXT) return false;
        if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
            /* pre-surfaceless drivers: keep a pbuffer for the context */
            const EGLint pb[] = {EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE};
            surf = eglCreatePbufferSurface(dpy, cfg, pb);
            if (surf == EGL_NO_SURFACE ||
                !eglMakeCurrent(dpy, surf, surf, ctx))
                return false;
        }

        static const char* kVs =
            "attribute vec4 pos; attribute vec2 uv; varying vec2 v;\n"
            "void main(){ v=uv; gl_Position=pos; }\n";
        static const char* kFs =
            "#extension GL_OES_EGL_image_external : require\n"
            "precision mediump float; varying vec2 v;\n"
            "uniform samplerExternalOES s;\n"
            "void main(){ gl_FragColor=texture2D(s,v); }\n";
        GLuint vs = compile_shader(GL_VERTEX_SHADER, kVs);
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFs);
        if (!vs || !fs) return false;
        prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glBindAttribLocation(prog, 0, "pos");
        glBindAttribLocation(prog, 1, "uv");
        glLinkProgram(prog);
        GLint linked = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &linked);
        if (!linked) return false;
        pos_loc = glGetAttribLocation(prog, "pos");
        uv_loc = glGetAttribLocation(prog, "uv");
        tex_loc = glGetUniformLocation(prog, "s");

        glGenTextures(1, &color);
        glBindTexture(GL_TEXTURE_2D, color);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, color, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
            GL_FRAMEBUFFER_COMPLETE)
            return false;
        glViewport(0, 0, 64, 64);
        return true;
    }

    void sample(GLuint tex, unsigned char rgba[4]) {
        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        glUniform1i(tex_loc, 0);
        static const GLfloat kPos[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        static const GLfloat kUv[] = {0, 0, 1, 0, 0, 1, 1, 1};
        glEnableVertexAttribArray(static_cast<GLuint>(pos_loc));
        glVertexAttribPointer(static_cast<GLuint>(pos_loc), 2, GL_FLOAT,
                              GL_FALSE, 0, kPos);
        if (uv_loc >= 0) {
            glEnableVertexAttribArray(static_cast<GLuint>(uv_loc));
            glVertexAttribPointer(static_cast<GLuint>(uv_loc), 2, GL_FLOAT,
                                  GL_FALSE, 0, kUv);
        }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glUseProgram(0);
    }
};

struct ImportStats {
    SampleGl* gl = nullptr;
    int frames = 0, ok = 0, fail = 0;
    int decode_st = UCODEC_OK;
    uint32_t fourcc = 0;
    int planes = 0;
    uint64_t modifier = 0;
    unsigned char rgba[4] = {0, 0, 0, 0};
};

void import_cb(const ucodec_dmabuf_frame* f, void* user) {
    ImportStats* s = static_cast<ImportStats*>(user);
    ++s->frames;
    s->fourcc = f->drm_format;
    s->planes = f->plane_count;
    s->modifier = f->modifier;
    GLuint tex = 0;
    EGLImageKHR img = EGL_NO_IMAGE_KHR;
    if (!ucodec_egl_create_texture_from_dmabuf(s->gl->dpy_for_import, f, &tex,
                                               &img)) {
        ++s->fail;
        return;
    }
    ++s->ok;
    if (s->frames == 1) s->gl->sample(tex, s->rgba);
    ucodec_egl_destroy(s->gl->dpy_for_import, tex, img);
}

/* Decode an IVF through the public API with DMABUF output, importing
 * every frame. Prefer_hw=1 + no SW fallback keeps the direct VA engine. */
ImportStats decode_and_import(EGLDisplay dpy, SampleGl* gl,
                              const std::vector<uint8_t>& ivf) {
    ImportStats s;
    s.gl = gl;
    gl->dpy_for_import = dpy;
    if (ivf.size() < 44) return s;
    ucodec_dec_config cfg{};
    cfg.codec = "vp9";
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 0;
    cfg.output = UCODEC_OUTPUT_DMABUF;
    ucodec_decoder* dec = nullptr;
    if (ucodec_decoder_create(&cfg, &dec) != UCODEC_OK) return s;
    ucodec_decoder_set_dmabuf_cb(dec, import_cb, &s);
    size_t off = 32;
    int64_t pts = 0;
    while (off + 12 <= ivf.size()) {
        const uint32_t sz = static_cast<uint32_t>(ivf[off]) |
                            (static_cast<uint32_t>(ivf[off + 1]) << 8) |
                            (static_cast<uint32_t>(ivf[off + 2]) << 16) |
                            (static_cast<uint32_t>(ivf[off + 3]) << 24);
        if (off + 12 + sz > ivf.size()) break;
        s.decode_st = ucodec_decoder_decode(dec, ivf.data() + off + 12,
                                            static_cast<int>(sz), pts++);
        if (s.decode_st != UCODEC_OK) break;
        off += 12 + sz;
    }
    if (s.decode_st == UCODEC_OK) ucodec_decoder_flush(dec);
    ucodec_decoder_destroy(dec);
    return s;
}

void expect_gray(const unsigned char rgba[4], const char* face) {
    const int r = rgba[0], g = rgba[1], b = rgba[2];
    EXPECT_EQ(255, rgba[3]) << face << " alpha";
    /* driver color conversion/range details may shift a gray value by a
     * few codes; neutrality and a mid-gray bracket are the contract */
    EXPECT_GE(g, 96) << face;
    EXPECT_LE(g, 168) << face;
    EXPECT_LE(std::abs(r - g), 24) << face << " (r=" << r << " g=" << g << ")";
    EXPECT_LE(std::abs(b - g), 24) << face << " (b=" << b << " g=" << g << ")";
}

} // namespace

TEST(EglImport, DecodedDmabufP010AndNv12OnDecodeGpu) {
    ucodec_probe_result probe{};
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&probe));
    bool vp9_dec = false;
    for (int i = 0; i < probe.n_codec_caps; ++i) {
        if (std::strcmp(probe.codec_caps[i].codec, "vp9") == 0)
            vp9_dec = probe.codec_caps[i].vaapi_dec == 1;
    }
    if (!vp9_dec) GTEST_SKIP() << "no VAAPI vp9 decode on this machine";
    const std::string node = probe.render_node;
    if (node.empty()) GTEST_SKIP() << "probe selected no render node";

    const bool forced = ::getenv("UCODEC_RENDER_NODE") != nullptr;
    /* Process-lifetime display/context (same rationale as GlCtx above):
     * keeping the handles reachable keeps LSan quiet about third-party
     * EGL teardown allocations, so the ASan gate stays about our
     * resources. */
    static EGLDisplay s_dpy = EGL_NO_DISPLAY;
    if (s_dpy == EGL_NO_DISPLAY) s_dpy = display_for_render_node(node);
    if (s_dpy == EGL_NO_DISPLAY) {
        if (forced)
            GTEST_SKIP() << "no EGL device for the forced node " << node;
        if (GlCtx* c = gl()) s_dpy = c->dpy; /* X display fallback */
    }
    const EGLDisplay dpy = s_dpy;
    if (dpy == EGL_NO_DISPLAY) GTEST_SKIP() << "no EGL display";
    if (!egl_ext(dpy, "EGL_EXT_image_dma_buf_import"))
        GTEST_SKIP() << "display lacks EGL_EXT_image_dma_buf_import";

    static SampleGl gl_ctx;
    if (!gl_ctx.init(dpy)) GTEST_SKIP() << "no GLES2 context/FBO for sampling";

    /* NV12 control: proves the harness (decode -> dmabuf -> EGL) itself. */
    const std::string nv12_path = vp9_gray_ivf(false);
    if (nv12_path.empty())
        GTEST_SKIP() << "ffmpeg CLI / libvpx 8-bit unavailable";
    const ImportStats nv12 =
        decode_and_import(dpy, &gl_ctx, read_all(nv12_path));
    ASSERT_GT(nv12.frames, 0)
        << "8-bit vp9 direct decode produced no dmabuf frame (control)";
    EXPECT_EQ(DRM_FORMAT_NV12, nv12.fourcc);
    EXPECT_EQ(2, nv12.planes);
    EXPECT_EQ(0, nv12.fail) << "NV12 dmabuf must import on the decode GPU";
    expect_gray(nv12.rgba, "NV12 gray");

    /* P010: the section 5.14 boundary. A driver without Profile2 decode
     * has no 10-bit session (VAAPI product fact) - honest skip, the
     * compliance leg lives in va_direct_crossval. */
    const std::string p010_path = vp9_gray_ivf(true);
    if (p010_path.empty())
        GTEST_SKIP() << "ffmpeg CLI / libvpx 10-bit unavailable";
    const ImportStats p010 =
        decode_and_import(dpy, &gl_ctx, read_all(p010_path));
    if (p010.frames == 0)
        GTEST_SKIP() << "no 10-bit decode session on this driver "
                        "(VP9 Profile2)";
    EXPECT_EQ(DRM_FORMAT_P010, p010.fourcc);
    EXPECT_EQ(2, p010.planes);
    EXPECT_EQ(0, p010.fail)
        << "P010 dmabuf must import on the same GPU that decoded it";
    expect_gray(p010.rgba, "P010 gray");
}

