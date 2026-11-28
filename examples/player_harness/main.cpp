// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* player_harness - decode reference for players/control ends (S5) and
 * the E2E-3/E2E-4 driver: demux (harness-side, demux stays out of the lib)
 * -> ucodec RAM or DMABUF decode -> count/verify frames. No clock, no
 * seek. --dmabuf selects output=DMABUF (VAAPI machines only); --egl
 * additionally imports the first dmabuf frame via ucodec_egl into an
 * offscreen GLES2 context and samples one pixel (zero-copy sanity).
 *
 * usage: player_harness -i in.ivf [--expect-frames N] [--expect-w W]
 *                        [--expect-h H] [--expect-fmt yuv420p|nv12]
 *                        [--sw] [--codec h264|hevc] [--dmabuf] [--egl]
 * Prints JSON summary; exit 1 on expectation mismatch. */
#include "ucodec/ucodec.h"
#include "ucodec/ucodec_egl.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <vector>

namespace {

struct Args {
    std::string in;
    int expect_frames = -1, expect_w = -1, expect_h = -1;
    std::string expect_fmt, codec;
    int prefer_hw = 1;
    bool dmabuf = false, egl = false;
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", name); std::exit(2); }
            return argv[++i];
        };
        if (s == "-i") a.in = next("-i");
        else if (s == "--expect-frames") a.expect_frames = std::atoi(next("--expect-frames"));
        else if (s == "--expect-w") a.expect_w = std::atoi(next("--expect-w"));
        else if (s == "--expect-h") a.expect_h = std::atoi(next("--expect-h"));
        else if (s == "--expect-fmt") a.expect_fmt = next("--expect-fmt");
        else if (s == "--codec") a.codec = next("--codec");
        else if (s == "--sw") a.prefer_hw = 0;
        else if (s == "--dmabuf") a.dmabuf = true;
        else if (s == "--egl") a.egl = true;
        else { std::fprintf(stderr, "unknown arg %s\n", s.c_str()); std::exit(2); }
    }
    if (a.in.empty()) { std::fprintf(stderr, "usage: player_harness -i in.ivf\n"); std::exit(2); }
    if (a.egl && !a.dmabuf) { std::fprintf(stderr, "--egl requires --dmabuf\n"); std::exit(2); }
    return a;
}

const char* fmt_name(int f) {
    switch (f) {
        case UCODEC_FMT_YUV420P: return "yuv420p";
        case UCODEC_FMT_NV12: return "nv12";
        case UCODEC_FMT_YUV422P: return "yuv422p";
        case UCODEC_FMT_NV16: return "nv16";
        case UCODEC_FMT_BGRA: return "bgra";
        default: return "?";
    }
}

/* fourcc -> printable "nv12"-style tag (matches --expect-fmt spelling) */
std::string fourcc_tag(uint32_t fourcc) {
    char s[5] = {0, 0, 0, 0, 0};
    s[0] = static_cast<char>(fourcc & 0xff);
    s[1] = static_cast<char>((fourcc >> 8) & 0xff);
    s[2] = static_cast<char>((fourcc >> 16) & 0xff);
    s[3] = static_cast<char>((fourcc >> 24) & 0xff);
    for (int i = 0; i < 4; ++i)
        if (s[i] != 0) s[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    return s;
}

/* -------- offscreen GLES2 context for the --egl import check -------- */
class EglOffscreen {
public:
    bool init() {
        dpy_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy_ == EGL_NO_DISPLAY) return false;
        if (!eglInitialize(dpy_, nullptr, nullptr)) return false;
        eglBindAPI(EGL_OPENGL_ES_API);
        const EGLint cfg_attrs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_NONE};
        EGLConfig cfg = nullptr;
        EGLint n = 0;
        if (!eglChooseConfig(dpy_, cfg_attrs, &cfg, 1, &n) || n < 1) return false;
        const EGLint pb_attrs[] = {EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE};
        surf_ = eglCreatePbufferSurface(dpy_, cfg, pb_attrs);
        if (surf_ == EGL_NO_SURFACE) return false;
        const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        ctx_ = eglCreateContext(dpy_, cfg, EGL_NO_CONTEXT, ctx_attrs);
        if (ctx_ == EGL_NO_CONTEXT) return false;
        if (!eglMakeCurrent(dpy_, surf_, surf_, ctx_)) return false;
        return setup_program();
    }

    /* import + sample: returns true when the dmabuf became a texture that
     * renders non-degenerate pixels (center pixel of a colorful frame) */
    bool import_and_sample(const ucodec_dmabuf_frame* f, int* rgb_out) {
        GLuint tex = 0;
        EGLImageKHR img = EGL_NO_IMAGE_KHR;
        if (!ucodec_egl_create_texture_from_dmabuf(dpy_, f, &tex, &img))
            return false;
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(prog_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        glUniform1i(tex_loc_, 0);
        const GLfloat verts[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
        glEnableVertexAttribArray(0);
        glViewport(0, 0, 32, 32);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();
        GLubyte px[4] = {0, 0, 0, 0};
        glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        ucodec_egl_destroy(dpy_, tex, img);
        *rgb_out = (px[0] << 16) | (px[1] << 8) | px[2];
        return (px[0] | px[1] | px[2]) != 0; /* non-black => sampled content */
    }

    ~EglOffscreen() {
        if (dpy_ == EGL_NO_DISPLAY) return;
        eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf_ != EGL_NO_SURFACE) eglDestroySurface(dpy_, surf_);
        if (ctx_ != EGL_NO_CONTEXT) eglDestroyContext(dpy_, ctx_);
        eglTerminate(dpy_);
    }

private:
    bool setup_program() {
        const char* vs =
            "attribute vec2 pos;\n"
            "varying vec2 uv;\n"
            "void main() { uv = vec2(pos.x * .5 + .5, .5 - pos.y * .5);\n"
            "  gl_Position = vec4(pos, 0., 1.); }";
        const char* fs =
            "#extension GL_OES_EGL_image_external : require\n"
            "precision mediump float;\n"
            "uniform samplerExternalOES tex;\n"
            "varying vec2 uv;\n"
            "void main() { gl_FragColor = texture2D(tex, uv); }";
        auto compile = [&](GLenum type, const char* src) -> GLuint {
            GLuint sh = glCreateShader(type);
            glShaderSource(sh, 1, &src, nullptr);
            glCompileShader(sh);
            GLint ok = 0;
            glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            return ok ? sh : 0;
        };
        GLuint v = compile(GL_VERTEX_SHADER, vs);
        GLuint f = compile(GL_FRAGMENT_SHADER, fs);
        if (!v || !f) return false;
        prog_ = glCreateProgram();
        glAttachShader(prog_, v);
        glAttachShader(prog_, f);
        glBindAttribLocation(prog_, 0, "pos");
        glLinkProgram(prog_);
        glDeleteShader(v);
        glDeleteShader(f);
        GLint ok = 0;
        glGetProgramiv(prog_, GL_LINK_STATUS, &ok);
        if (!ok) return false;
        tex_loc_ = glGetUniformLocation(prog_, "tex");
        return true;
    }

    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLSurface surf_ = EGL_NO_SURFACE;
    EGLContext ctx_ = EGL_NO_CONTEXT;
    GLuint prog_ = 0;
    GLint tex_loc_ = -1;
};

/* -------- decode bookkeeping + callbacks (plain functions) -------- */
struct Sink {
    int frames = 0;
    int w = 0, h = 0;
    int fmt = UCODEC_FMT_NONE;
    int64_t first_pts = 0, last_pts = -1;
    bool pts_monotonic = true;
    /* dmabuf mode */
    bool fd_valid = true;
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    int planes = 0;
    /* egl mode */
    EglOffscreen* egl = nullptr;
    bool egl_tried = false, egl_ok = false;
    int egl_rgb = -1;

    static void ram(const ucodec_frame* f, void* user) {
        auto* c = static_cast<Sink*>(user);
        ++c->frames;
        c->w = f->width;
        c->h = f->height;
        c->fmt = f->format;
        if (c->frames == 1) c->first_pts = f->pts;
        if (f->pts <= c->last_pts && c->last_pts != -1) c->pts_monotonic = false;
        c->last_pts = f->pts;
    }

    static void dmabuf(const ucodec_dmabuf_frame* f, void* user) {
        auto* c = static_cast<Sink*>(user);
        ++c->frames;
        c->w = f->width;
        c->h = f->height;
        c->fmt = UCODEC_FMT_DRM_PRIME;
        if (c->frames == 1) {
            c->first_pts = f->pts;
            c->fourcc = f->drm_format;
            c->modifier = f->modifier;
            c->planes = f->plane_count;
        }
        /* every plane fd must be live inside the callback scope */
        for (int i = 0; i < f->plane_count; ++i)
            if (::fcntl(f->fd[i], F_GETFD) == -1) c->fd_valid = false;
        if (f->pts <= c->last_pts && c->last_pts != -1) c->pts_monotonic = false;
        c->last_pts = f->pts;
        if (c->egl && !c->egl_tried) {
            c->egl_tried = true;
            c->egl_ok = c->egl->import_and_sample(f, &c->egl_rgb);
        }
    }
};

/* Minimal IVF reader: frame boundaries are explicit for every codec, so
 * the harness needs no external demuxer or bitstream filter. */
struct IvfReader {
    FILE* f = nullptr;
    std::string codec;
    int width = 0;
    int height = 0;

    static uint16_t get16(const uint8_t* p) {
        return static_cast<uint16_t>(p[0] | (p[1] << 8));
    }
    static uint32_t get32(const uint8_t* p) {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }

    bool open(const std::string& path) {
        f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        uint8_t hdr[32];
        if (std::fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
            std::memcmp(hdr, "DKIF", 4) != 0) {
            close();
            return false;
        }
        char tag[5] = {0};
        std::memcpy(tag, hdr + 8, 4);
        if (std::strcmp(tag, "H264") == 0) codec = "h264";
        else if (std::strcmp(tag, "HEVC") == 0) codec = "hevc";
        else if (std::strcmp(tag, "VP90") == 0) codec = "vp9";
        else if (std::strcmp(tag, "AV01") == 0) codec = "av1";
        else {
            close();
            return false;
        }
        width = get16(hdr + 12);
        height = get16(hdr + 14);
        return true;
    }

    bool next(std::vector<uint8_t>* out, int64_t* pts) {
        uint8_t fh[12];
        const size_t n = std::fread(fh, 1, sizeof(fh), f);
        if (n != sizeof(fh)) return false;
        const uint32_t size = get32(fh);
        uint64_t p = 0;
        for (int i = 0; i < 8; ++i)
            p |= static_cast<uint64_t>(fh[4 + i]) << (8 * i);
        out->resize(size);
        if (size && std::fread(out->data(), 1, size, f) != size) return false;
        *pts = static_cast<int64_t>(p);
        return true;
    }

    void close() {
        if (f) std::fclose(f);
        f = nullptr;
    }
};

} // namespace

int main(int argc, char** argv) {
    Args a = parse(argc, argv);
    if (a.dmabuf && a.prefer_hw == 0) {
        std::fprintf(stderr, "dmabuf output requires the hw path (--sw refused)\n");
        return 2;
    }

    IvfReader reader;
    if (!reader.open(a.in)) {
        std::fprintf(stderr, "cannot open %s (IVF expected)\n", a.in.c_str());
        return 1;
    }
    const char* src_codec = reader.codec.c_str();

    EglOffscreen egl;
    bool egl_ready = false;
    if (a.egl) {
        egl_ready = egl.init();
        if (!egl_ready) std::fprintf(stderr, "egl: offscreen context init failed\n");
    }

    ucodec_dec_config dc{};
    dc.codec = a.codec.empty() ? src_codec : a.codec.c_str();
    dc.prefer_hw = a.prefer_hw;
    dc.allow_sw_fallback = 1;
    dc.max_consecutive_errors = 32;
    dc.output = a.dmabuf ? UCODEC_OUTPUT_DMABUF : UCODEC_OUTPUT_RAM;

    ucodec_decoder* dec = nullptr;
    ucodec_status st = ucodec_decoder_create(&dc, &dec);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "decoder create failed: %d\n", (int)st);
        reader.close();
        return 1;
    }

    Sink sink;
    sink.egl = (a.egl && egl_ready) ? &egl : nullptr;
    if (a.dmabuf) ucodec_decoder_set_dmabuf_cb(dec, Sink::dmabuf, &sink);
    else ucodec_decoder_set_ram_cb(dec, Sink::ram, &sink);

    std::vector<uint8_t> pkt;
    int64_t pts = 0;
    while (reader.next(&pkt, &pts)) {
        ucodec_status s = ucodec_decoder_decode(
            dec, pkt.data(), static_cast<int>(pkt.size()), pts);
        if (s != UCODEC_OK)
            std::fprintf(stderr, "decode packet error: %d\n", (int)s);
    }
    reader.close();
    ucodec_decoder_flush(dec);

    const char* path = "sw";
    switch (ucodec_decoder_get_path(dec)) {
    case UCODEC_PATH_VAAPI: path = "vaapi"; break;
    case UCODEC_PATH_NVDEC: path = "nvdec"; break;
    default: break;
    }
    std::printf("{\"harness\":\"player\",\"file\":\"%s\",\"codec\":\"%s\","
                "\"frames\":%d,\"width\":%d,\"height\":%d,\"fmt\":\"%s\","
                "\"first_pts\":%lld,\"last_pts\":%lld,\"pts_monotonic\":%s,"
                "\"path\":\"%s\",\"output\":\"%s\",\"reason\":\"%s\"",
                a.in.c_str(), dc.codec, sink.frames, sink.w, sink.h,
                a.dmabuf ? fourcc_tag(sink.fourcc).c_str() : fmt_name(sink.fmt),
                (long long)sink.first_pts, (long long)sink.last_pts,
                sink.pts_monotonic ? "true" : "false", path,
                a.dmabuf ? "dmabuf" : "ram",
                ucodec_decoder_get_path_reason(dec));
    if (a.dmabuf) {
        std::printf(",\"modifier\":\"0x%llx\",\"planes\":%d,\"fd_valid\":%s",
                    (unsigned long long)sink.modifier, sink.planes,
                    sink.fd_valid ? "true" : "false");
        if (a.egl && egl_ready)
            std::printf(",\"egl\":\"%s\",\"egl_rgb\":\"%06x\"",
                        sink.egl_ok ? "ok" : "fail", sink.egl_rgb);
    }
    std::printf("}\n");

    bool fail = false;
    if (a.expect_frames >= 0 && sink.frames != a.expect_frames) fail = true;
    if (a.expect_w >= 0 && sink.w != a.expect_w) fail = true;
    if (a.expect_h >= 0 && sink.h != a.expect_h) fail = true;
    if (!a.expect_fmt.empty()) {
        const std::string got = a.dmabuf ? fourcc_tag(sink.fourcc) : fmt_name(sink.fmt);
        if (got != a.expect_fmt) fail = true;
    }
    if (a.dmabuf && sink.frames > 0 && !sink.fd_valid) fail = true;
    if (a.egl && egl_ready && sink.frames > 0 && !sink.egl_ok) fail = true;

    ucodec_decoder_destroy(dec);
    return fail ? 1 : 0;
}
