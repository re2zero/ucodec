// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* ra_harness - remote-assistance closed loop (S6): controlled end encodes
 * synthetic frames -> simulated link (loss / delay / jitter, bounded
 * queue) -> control end decodes (RAM, or DMABUF + offscreen EGL render)
 * and verifies the stream survived. ACK backpressure lives here on
 * purpose: a full wire means the control end is too slow, so packets are
 * dropped and counted (RA fidelity: congestion skips frames instead of
 * queueing forever). None of this enters the library (DESIGN §1).
 *
 *   --dmabuf     control end decodes to dmabufs (VAAPI machines; every
 *                machine reports an honest shape: ok / not-run)
 *   --egl        render every dmabuf through ucodec_egl (needs a display;
 *                headless reports "no-display" and still passes)
 *   --dmabuf-in  controlled end is fed by a capture simulation: a local
 *                dmabuf-output decoder re-decodes a RAM-encoded clip and
 *                every exported frame goes to encode_dmabuf (E2E-2's
 *                two-pass structure; ok / unsupported / not-run shapes)
 *
 * Long-run modes serve E2E-7, with an in-process /proc/self sampling
 * thread (fd count + VmRSS every 2s, S5 window semantics: middle-half
 * baseline vs last-quarter verdict, fd +4 / RSS +48MiB). run_soak_ra.sh
 * samples the same process externally - the two gates corroborate:
 *   --secs N        realtime-paced closed loop (N*fps frames, one
 *                   encoder + one decoder session kept wall-clock alive)
 *   --churn-secs N  full RA round churn: create -> 12 frames through the
 *                   link -> flush -> destroy (both ends), until N seconds
 *                   elapse - per-session leaks (hwframes pools, driver
 *                   handles, VA contexts, EGLImages) show up here
 *
 * usage: ra_harness [-w W] [-h H] [-n FRAMES] [-f FPS] [-c h264|hevc]
 *                    [--bitrate BITS] [--sw] [--loss P] [--delay-ms N]
 *                    [--jitter-ms N] [--seed N] [--dmabuf] [--egl]
 *                    [--dmabuf-in] [--secs N] [--churn-secs N]
 * Prints a JSON summary on stdout (last line). */
#include "ucodec/ucodec.h"
#include "ucodec/ucodec_egl.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

/* ------------------------------------------------------------------ */
/* args + shared knobs                                                 */
/* ------------------------------------------------------------------ */

struct Args {
    int w = 1920, h = 1080, n = 300, fps = 30;
    std::string codec = "h264";
    int64_t bitrate = 8000000;
    int prefer_hw = 1;
    double loss = 0.0;        /* per-packet drop probability            */
    int delay_ms = 0;         /* fixed link delay                        */
    int jitter_ms = 0;        /* extra 0..N ms jitter                    */
    unsigned seed = 42;       /* fixed default: reproducible evidence    */
    int dmabuf = 0;           /* control end output                      */
    int egl = 0;              /* dmabuf -> EGL render                    */
    int dmabuf_in = 0;        /* controlled end fed by capture sim       */
    int secs = 0;             /* >0: paced loop of secs*fps frames       */
    int churn_secs = 0;       /* >0: RA round churn until the deadline  */
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (s == "-w") a.w = std::atoi(next("-w"));
        else if (s == "-h") a.h = std::atoi(next("-h"));
        else if (s == "-n") a.n = std::atoi(next("-n"));
        else if (s == "-f") a.fps = std::atoi(next("-f"));
        else if (s == "-c") a.codec = next("-c");
        else if (s == "--bitrate") a.bitrate = std::atoll(next("--bitrate"));
        else if (s == "--sw") a.prefer_hw = 0;
        else if (s == "--loss") a.loss = std::atof(next("--loss"));
        else if (s == "--delay-ms") a.delay_ms = std::atoi(next("--delay-ms"));
        else if (s == "--jitter-ms") a.jitter_ms = std::atoi(next("--jitter-ms"));
        else if (s == "--seed") a.seed = static_cast<unsigned>(std::atoi(next("--seed")));
        else if (s == "--dmabuf") a.dmabuf = 1;
        else if (s == "--egl") a.egl = 1;
        else if (s == "--dmabuf-in") a.dmabuf_in = 1;
        else if (s == "--secs") a.secs = std::atoi(next("--secs"));
        else if (s == "--churn-secs") a.churn_secs = std::atoi(next("--churn-secs"));
        else { std::fprintf(stderr, "unknown arg %s\n", s.c_str()); std::exit(2); }
    }
    if (a.egl && !a.dmabuf) {
        std::fprintf(stderr, "--egl requires --dmabuf (it renders dmabufs)\n");
        std::exit(2);
    }
    if (a.dmabuf_in && (a.secs > 0 || a.churn_secs > 0)) {
        /* no VCE machine exists in the fleet yet; the long-run loop is
         * RAM-input until the Intel box makes zero-copy worth pacing */
        std::fprintf(stderr, "--dmabuf-in is a functional mode, not a long-run mode\n");
        std::exit(2);
    }
    if (a.secs > 0 && a.churn_secs > 0) {
        std::fprintf(stderr, "--secs and --churn-secs are exclusive\n");
        std::exit(2);
    }
    return a;
}

const char* path_name(ucodec_path p) {
    switch (p) {
    case UCODEC_PATH_VAAPI: return "vaapi";
    case UCODEC_PATH_NVENC: return "nvenc";
    case UCODEC_PATH_NVDEC: return "nvdec";
    default: return "sw";
    }
}

/* fourcc -> printable "nv12"-style tag (same spelling as E2E-4) */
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

/* Moving gradient (same family as encode_harness): static enough for
 * perf, textured enough that a black/flat decode failure is visible. */
struct SynthYuv {
    std::vector<uint8_t> y, u, v;
    int w = 0, h = 0;
    void alloc(int w_, int h_) {
        w = w_; h = h_;
        y.resize(static_cast<size_t>(w) * h);
        u.resize(static_cast<size_t>(w / 2) * h / 2);
        v.resize(static_cast<size_t>(w / 2) * h / 2);
    }
    void fill(int frame) {
        for (int r = 0; r < h; ++r) {
            uint8_t* row = y.data() + static_cast<size_t>(r) * w;
            for (int c = 0; c < w; ++c)
                row[c] = static_cast<uint8_t>((c / 8 + r / 8 + frame) & 0xff);
        }
        for (size_t i = 0; i < u.size(); ++i) u[i] = static_cast<uint8_t>((i * 5 + frame * 3) & 0xff);
        for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<uint8_t>((i * 7 + frame) & 0xff);
    }
    ucodec_frame frame(int64_t pts) {
        ucodec_frame f{};
        f.data[0] = y.data();
        f.data[1] = u.data();
        f.data[2] = v.data();
        f.linesize[0] = w;
        f.linesize[1] = f.linesize[2] = w / 2;
        f.format = UCODEC_FMT_YUV420P;
        f.width = w;
        f.height = h;
        f.pts = pts;
        return f;
    }
};

/* ------------------------------------------------------------------ */
/* in-process /proc/self sampler (E2E-7, mirrors run_soak_encode.sh)   */
/* ------------------------------------------------------------------ */

constexpr int kSamplePeriodSecs = 2;
constexpr int kFdTol = 4;           /* mirrors the external soak gate   */
constexpr int64_t kRssTolKb = 49152; /* 48 MiB                          */

int count_fds() {
    DIR* d = ::opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (::readdir(d)) ++n;
    ::closedir(d);
    return n; /* the opendir handle itself is counted; consistent across
                 samples, so the +1 cancels in the drift arithmetic */
}

int64_t read_rss_kb() {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    int64_t rss = -1;
    while (std::fgets(line, sizeof line, f)) {
        long long v = 0;
        if (std::sscanf(line, "VmRSS: %lld kB", &v) == 1) {
            rss = v;
            break;
        }
    }
    std::fclose(f);
    return rss;
}

struct SelfMonitor {
    std::atomic<bool> on{false};
    std::thread th;
    std::vector<int> fds;
    std::vector<int64_t> rss;

    /* One /proc/self sample. The periodic thread uses it for the
     * continuous phase; churn calls it at a fixed lifecycle point after
     * each round's teardown (see run_churn) so the fd count does not
     * alias the round phase - on a fast host a round can finish in
     * ~0.36 s while the timer samples every 2 s, and the driver opens
     * per-session fds in between. */
    void sample() {
        const int f = count_fds();
        const int64_t r = read_rss_kb();
        if (f >= 0 && r >= 0) {
            fds.push_back(f);
            rss.push_back(r);
        }
    }

    void start() {
        on = true;
        th = std::thread([this] {
            while (on) {
                sample();
                std::this_thread::sleep_for(
                    std::chrono::seconds(kSamplePeriodSecs));
            }
        });
    }
    void stop() {
        on = false;
        if (th.joinable()) th.join();
    }

    /* Window semantics inherited from S5 (DESIGN §3.8): baseline = max of
     * the middle half (skips x264 warmup), verdict = max of the last
     * quarter; drift between the two windows fails, wiggle inside one
     * window does not. */
    struct Verdict {
        bool ok = false, insufficient = false;
        int n = 0, fd_base = 0, fd_last = 0;
        int64_t rss_base = 0, rss_last = 0;
    };
    Verdict verdict() const {
        Verdict v;
        v.n = static_cast<int>(fds.size());
        if (v.n < 8) {
            v.insufficient = true;
            return v;
        }
        const int b0 = v.n / 4, b1 = 3 * v.n / 4, v0 = 3 * v.n / 4;
        auto mx = [&](int lo, int hi, const std::vector<int>& s) {
            int m = -1;
            for (int i = lo; i < hi; ++i) m = s[i] > m ? s[i] : m;
            return m;
        };
        auto mx64 = [&](int lo, int hi) {
            int64_t m = -1;
            for (int i = lo; i < hi; ++i) m = rss[i] > m ? rss[i] : m;
            return m;
        };
        v.fd_base = mx(b0, b1, fds);
        v.fd_last = mx(v0, v.n, fds);
        v.rss_base = mx64(b0, b1);
        v.rss_last = mx64(v0, v.n);
        v.ok = v.fd_last <= v.fd_base + kFdTol && v.rss_last <= v.rss_base + kRssTolKb;
        return v;
    }
};

/* ------------------------------------------------------------------ */
/* simulated link: bounded, time-shifted packet queue                  */
/* ------------------------------------------------------------------ */

struct WirePacket {
    std::vector<uint8_t> bytes;
    int64_t pts = 0;
    std::chrono::steady_clock::time_point due;
};

struct Link {
    std::deque<WirePacket> q;
    size_t cap = 512; /* ACK backpressure: full wire => drop + count   */
    int64_t loss_drops = 0, overflow_drops = 0, delivered = 0;
    std::vector<int64_t> loss_pts; /* which frames were dropped (<=32)  */
    std::mt19937 rng;
    Args* args = nullptr;
    int64_t guard_from = -1; /* loss never applies to pts >= this      */

    explicit Link(const Args& a) : rng(a.seed), args(const_cast<Args*>(&a)) {}

    /* Encoder packet callback: emulate the controlled-end transmitter.
         * pts 0 carries the parameter sets - never loss-dropped (the RA
         * link may lose anything except session establishment). RA legs
         * are low_latency, so dts == pts and the S7 key/dts callback
         * fields carry no extra information here. */
    static void tx(const uint8_t* data, int size, int64_t pts, int64_t dts,
                   int key, void* user) {
        (void)dts;
        (void)key;
        auto* l = static_cast<Link*>(user);
        const Args& a = *l->args;
        if (a.loss > 0 && pts > 0 && pts < l->guard_from &&
            std::uniform_real_distribution<>(0.0, 1.0)(l->rng) < a.loss) {
            ++l->loss_drops;
            if (l->loss_pts.size() < 32) l->loss_pts.push_back(pts);
            return;
        }
        if (l->q.size() >= l->cap) { /* control end too slow: skip, count */
            ++l->overflow_drops;
            return;
        }
        WirePacket p;
        p.bytes.assign(data, data + size);
        p.pts = pts;
        auto due = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(a.delay_ms);
        if (a.jitter_ms > 0)
            due += std::chrono::milliseconds(
                std::uniform_int_distribution<>(0, a.jitter_ms)(l->rng));
        p.due = due;
        l->q.push_back(std::move(p));
    }

    /* Deliver everything due at `now` through fn(bytes, size, pts). */
    template <typename Fn>
    int pump(std::chrono::steady_clock::time_point now, Fn fn) {
        int n = 0;
        while (!q.empty() && q.front().due <= now) {
            fn(q.front().bytes.data(), static_cast<int>(q.front().bytes.size()),
               q.front().pts);
            q.pop_front();
            ++delivered;
            ++n;
        }
        return n;
    }
};

/* ------------------------------------------------------------------ */
/* offscreen GLES2 context + dmabuf import (as in player_harness)      */
/* ------------------------------------------------------------------ */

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

    /* The RA client's per-frame cost: import the dmabuf, draw it, tear
     * the texture down. Sampling (glReadPixels) is the harness's own
     * verification, done only every `sample_every` calls. Returns are
     * classified - the r600 evidence needed the split: an import
     * refusal and a rendered-but-black sample are different failures. */
    enum RenderResult { kEglOk = 0, kEglImportFail = 1, kEglBlackSample = 2 };
    RenderResult render(const ucodec_dmabuf_frame* f, int sample_every,
                         int* rgb_out) {
        GLuint tex = 0;
        EGLImageKHR img = EGL_NO_IMAGE_KHR;
        if (!ucodec_egl_create_texture_from_dmabuf(dpy_, f, &tex, &img))
            return kEglImportFail;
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
        RenderResult ok = kEglOk;
        if (sample_every > 0 && ++renders_ % sample_every == 0) {
            GLubyte px[4] = {0, 0, 0, 0};
            glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            if (rgb_out) *rgb_out = (px[0] << 16) | (px[1] << 8) | px[2];
            ok = (px[0] | px[1] | px[2]) != 0 ? kEglOk : kEglBlackSample;
            sampled_ = true;
        }
        ucodec_egl_destroy(dpy_, tex, img);
        return ok;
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
    int renders_ = 0;

public:
    bool sampled_ = false;
};

/* ------------------------------------------------------------------ */
/* control-end sink                                                    */
/* ------------------------------------------------------------------ */

/* Tail gates: the encoder emits an IDR at least every gop = fps*2 frames
 * (all three paths set gop_size = fps*2 for low latency), so guarding the
 * last 2*gop frames from loss makes the final whole GOP provably clean:
 * exactly gop frames decode there, pts strictly increasing, last pts = n-1.
 * Everything before the guard zone may be damaged and concealed freely. */
int tail_guard_from(const Args& a, int64_t frames) {
    const int64_t gop = a.fps * 2;
    return frames > 2 * gop ? frames - 2 * gop : 0; /* short runs: no loss */
}

struct RaSink {
    int64_t frames = 0;
    int w = 0, h = 0;
    int fmt = UCODEC_FMT_NONE;
    int64_t last_pts = -1;
    bool pts_monotonic = true;   /* whole stream: gate only without loss */
    int64_t tail_from = 0;       /* clean-window bookkeeping             */
    int64_t tail_frames = 0;
    bool tail_monotonic = true;
    int64_t tail_last_pts = -1;
    int64_t expect_last_pts = -1;
    bool luma_nonzero = false;

    /* dmabuf output mode */
    bool is_dmabuf = false;
    bool fd_valid = true;
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    int planes = 0;
    /* egl render */
    EglOffscreen* egl = nullptr;
    int egl_sample_every = 30;
    int64_t egl_renders = 0, egl_import_failures = 0, egl_black_samples = 0;
    std::vector<int64_t> egl_fail_pts; /* failed imports (<=32)          */
    bool egl_sampled_nonblack = false;
    int egl_rgb = -1;

    void note_pts(int64_t pts) {
        if (pts <= last_pts) pts_monotonic = false;
        last_pts = pts;
        if (pts >= tail_from) {
            ++tail_frames;
            if (pts <= tail_last_pts) tail_monotonic = false;
            tail_last_pts = pts;
        }
    }

    /* Luma sanity on the very last frame (guaranteed clean by the guard):
     * a handful of spread-out pixels must not be an all-black failure. */
    void sample_luma(const uint8_t* plane, int linesize, int width, int height) {
        long long sum = 0;
        for (int k = 0; k < 8; ++k) {
            const int r = (height * (2 * k + 1)) / 16;
            const int c = (width * (2 * k + 1)) / 16;
            sum += plane[static_cast<size_t>(r) * linesize + c];
        }
        luma_nonzero = sum > 0;
    }

    static void ram(const ucodec_frame* f, void* user) {
        auto* s = static_cast<RaSink*>(user);
        ++s->frames;
        s->w = f->width;
        s->h = f->height;
        s->fmt = f->format;
        s->note_pts(f->pts);
        if (f->pts == s->expect_last_pts)
            s->sample_luma(f->data[0], f->linesize[0], f->width, f->height);
    }

    static void dmabuf(const ucodec_dmabuf_frame* f, void* user) {
        auto* s = static_cast<RaSink*>(user);
        ++s->frames;
        s->w = f->width;
        s->h = f->height;
        s->fmt = UCODEC_FMT_DRM_PRIME;
        s->note_pts(f->pts);
        if (s->frames == 1) {
            s->fourcc = f->drm_format;
            s->modifier = f->modifier;
            s->planes = f->plane_count;
        }
        /* every plane fd must be live inside the callback scope */
        for (int i = 0; i < f->plane_count; ++i)
            if (::fcntl(f->fd[i], F_GETFD) == -1) s->fd_valid = false;
        if (s->egl) {
            ++s->egl_renders;
            int rgb = -1;
            const int r = s->egl->render(f, s->egl_sample_every, &rgb);
            if (r == EglOffscreen::kEglImportFail) {
                ++s->egl_import_failures;
                if (s->egl_fail_pts.size() < 32) s->egl_fail_pts.push_back(f->pts);
            } else if (r == EglOffscreen::kEglBlackSample) {
                ++s->egl_black_samples;
            } else if (rgb >= 0) {
                s->egl_rgb = rgb;
                if (rgb != 0) s->egl_sampled_nonblack = true;
            }
        }
    }
};

/* ------------------------------------------------------------------ */
/* session helpers                                                     */
/* ------------------------------------------------------------------ */

struct EncCfgBuilder {
    ucodec_enc_config operator()(const Args& a) const {
        ucodec_enc_config c{};
        c.codec = a.codec.c_str();
        c.width = a.w;
        c.height = a.h;
        c.fps = a.fps;
        c.bitrate = a.bitrate;
        c.low_latency = 1; /* remote assist is the low-latency leg */
        c.prefer_hw = a.prefer_hw;
        c.allow_sw_fallback = 1;
        return c;
    }
};

/* Control-end output mode, resolved once against the probe: every machine
 * gets an honest shape (E2E-2 philosophy: probe agreement, no faking).
 *   "ram"      - RAM output in use
 *   "not-run"  - dmabuf requested but the machine cannot produce it
 *                (no VAAPI / codec decode bit clear) -> RAM used instead
 *   "failed"   - VAAPI promised dmabuf but the session refused: loud */
struct OutputMode {
    ucodec_output mode = UCODEC_OUTPUT_RAM;
    const char* shape = "ram";
    std::string reason;
};

/* Probe matrix row lookup by canonical name (rows always exist). */
static const ucodec_codec_caps* caps_for(const ucodec_probe_result& r,
                                         const std::string& codec) {
    for (int i = 0; i < r.n_codec_caps; ++i)
        if (codec == r.codec_caps[i].codec) return &r.codec_caps[i];
    return nullptr;
}

OutputMode resolve_output(const Args& a) {
    OutputMode out;
    if (!a.dmabuf) return out;
    ucodec_probe_result pr;
    ucodec_probe(&pr);
    if (!pr.has_vaapi) {
        out.shape = "not-run";
        out.reason = "no-vaapi";
        return out;
    }
    const ucodec_codec_caps* caps = caps_for(pr, a.codec);
    const int bit = caps ? caps->vaapi_dec : 0;
    if (!bit) {
        out.shape = "not-run";
        out.reason = "vaapi-" + a.codec + "-dec-bit-clear";
        return out;
    }
    out.mode = UCODEC_OUTPUT_DMABUF;
    out.shape = "ok";
    return out;
}

ucodec_decoder* create_decoder(const Args& a, const OutputMode& out,
                               ucodec_status* st_out) {
    ucodec_dec_config dc{};
    dc.codec = a.codec.c_str();
    dc.prefer_hw = a.prefer_hw;
    dc.allow_sw_fallback = 1;
    /* RA control end: corrupt packets arrive by design (loss); the
     * session must ride them out on one session, not flap. */
    dc.max_consecutive_errors = 64;
    dc.output = out.mode;
    ucodec_decoder* dec = nullptr;
    *st_out = ucodec_decoder_create(&dc, &dec);
    return dec;
}

/* Print + gate. Gates return false on failure; the caller folds them
 * into the exit code after the JSON line. */
struct Gates {
    std::vector<std::string> failed;
    void add(bool ok, const char* name) {
        if (!ok) failed.push_back(name);
    }
    bool ok() const { return failed.empty(); }
};

/* "[1,2,3]" for the JSON evidence fields (ints or empty "[]"). */
std::string pts_list(const std::vector<int64_t>& v) {
    std::string s = "[";
    char buf[24];
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ",";
        std::snprintf(buf, sizeof buf, "%lld", (long long)v[i]);
        s += buf;
    }
    s += "]";
    return s;
}

void print_common(const Args& a, int frames, const Link& link,
                  const RaSink& sink, const OutputMode& out,
                  const char* enc_path, const char* enc_reason,
                  const char* dec_path, const char* dec_reason) {
    std::printf(
        "{\"harness\":\"ra\",\"codec\":\"%s\",\"width\":%d,\"height\":%d,"
        "\"fps\":%d,\"frames\":%d,\"loss\":%.4f,\"delay_ms\":%d,"
        "\"jitter_ms\":%d,\"link_drops\":%lld,\"wire_drops\":%lld,"
        "\"delivered\":%lld,\"decoded\":%lld,\"tail_frames\":%lld,"
        "\"tail_monotonic\":%s,\"last_pts\":%lld,\"expect_last_pts\":%lld,"
        "\"pts_monotonic\":%s,\"luma_nonzero\":%s,\"output\":\"%s\","
        "\"dmabuf\":\"%s\",\"enc_path\":\"%s\",\"enc_reason\":\"%s\","
        "\"dec_path\":\"%s\",\"dec_reason\":\"%s\"",
        a.codec.c_str(), a.w, a.h, a.fps, frames, a.loss, a.delay_ms,
        a.jitter_ms, (long long)link.loss_drops, (long long)link.overflow_drops,
        (long long)link.delivered, (long long)sink.frames,
        (long long)sink.tail_frames, sink.tail_monotonic ? "true" : "false",
        (long long)sink.last_pts, (long long)sink.expect_last_pts,
        sink.pts_monotonic ? "true" : "false",
        sink.luma_nonzero ? "true" : "false",
        out.mode == UCODEC_OUTPUT_DMABUF ? "dmabuf" : "ram", out.shape,
        enc_path, enc_reason, dec_path, dec_reason);
    if (a.dmabuf && out.mode == UCODEC_OUTPUT_RAM)
        std::printf(",\"dmabuf_reason\":\"%s\"", out.reason.c_str());
}

/* ------------------------------------------------------------------ */
/* main RA loop (functional + --secs long run)                         */
/* ------------------------------------------------------------------ */

int run_loop(const Args& a) {
    const bool paced = a.secs > 0;
    const int n = paced ? a.secs * a.fps : a.n;
    if (n <= 0) {
        std::fprintf(stderr, "nothing to do: 0 frames\n");
        return 1;
    }

    SelfMonitor mon;
    if (paced) mon.start();

    /* controlled end */
    ucodec_enc_config ec = EncCfgBuilder()(a);
    ucodec_encoder* enc = nullptr;
    ucodec_status st = ucodec_encoder_create(&ec, &enc);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "encoder create failed: %d\n", (int)st);
        return 1;
    }
    const std::string enc_path = path_name(ucodec_encoder_get_path(enc));
    const std::string enc_reason = ucodec_encoder_get_path_reason(enc);

    /* control end */
    OutputMode out = resolve_output(a);
    ucodec_decoder* dec = nullptr;
    st = UCODEC_OK;
    dec = create_decoder(a, out, &st);
    if (st != UCODEC_OK || !dec) {
        /* VAAPI machine that cannot honor its probe bit: loud failure */
        std::fprintf(stderr, "decoder create failed: %d (dmabuf shape %s)\n",
                     (int)st, out.shape);
        ucodec_encoder_destroy(enc);
        return 1;
    }
    const std::string dec_path = path_name(ucodec_decoder_get_path(dec));
    const std::string dec_reason = ucodec_decoder_get_path_reason(dec);

    EglOffscreen egl;
    bool egl_ready = false;
    const char* egl_shape = "off";
    if (a.egl && out.mode == UCODEC_OUTPUT_DMABUF) {
        egl_ready = egl.init();
        egl_shape = egl_ready ? "ok" : "no-display";
        if (!egl_ready)
            std::fprintf(stderr, "egl: offscreen context init failed\n");
    }

    RaSink sink;
    sink.is_dmabuf = out.mode == UCODEC_OUTPUT_DMABUF;
    sink.egl = egl_ready ? &egl : nullptr;
    /* clean window: the last gop frames when loss is active (guard zone
     * = 2*gop; see RaSink for why the final GOP is provably intact);
     * without loss the whole stream is the clean window */
    {
        const int64_t guard = tail_guard_from(a, n);
        sink.tail_from = guard > 0 ? guard + a.fps * 2 : 0;
    }
    sink.expect_last_pts = n - 1;
    if (sink.is_dmabuf) ucodec_decoder_set_dmabuf_cb(dec, RaSink::dmabuf, &sink);
    else ucodec_decoder_set_ram_cb(dec, RaSink::ram, &sink);

    Link link(a);
    link.guard_from = tail_guard_from(a, n);
    SynthYuv yuv;
    yuv.alloc(a.w, a.h);

    int64_t decode_errors = 0;
    auto pump = [&] {
        link.pump(std::chrono::steady_clock::now(),
                  [&](const uint8_t* data, int size, int64_t pts) {
                      const ucodec_status s =
                          ucodec_decoder_decode(dec, data, size, pts);
                      if (s != UCODEC_OK) ++decode_errors;
                  });
    };

    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) {
        yuv.fill(i);
        ucodec_frame f = yuv.frame(i);
        st = ucodec_encoder_encode_ram(enc, &f, Link::tx, &link);
        if (st != UCODEC_OK) {
            std::fprintf(stderr, "encode failed at frame %d: %d\n", i, (int)st);
            ucodec_encoder_destroy(enc);
            ucodec_decoder_destroy(dec);
            return 1;
        }
        pump();
        if (paced)
            std::this_thread::sleep_until(
                t0 + std::chrono::nanoseconds(
                         (int64_t)(i + 1) * 1000000000ll / a.fps));
    }
    ucodec_encoder_flush(enc, Link::tx, &link);
    /* drain the wire: every admitted packet must reach the control end */
    while (!link.q.empty()) {
        pump();
        if (!link.q.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ucodec_decoder_flush(dec);
    const auto t1 = std::chrono::steady_clock::now();
    const double wall = std::chrono::duration<double>(t1 - t0).count();

    /* ---------------- gates ---------------- */
    Gates g;
    const int64_t tail_k = n - sink.tail_from; /* clean window size */
    g.add(sink.frames >= (n * 9) / 10, "decoded<90%");
    g.add(sink.tail_frames == tail_k, "tail-count");
    g.add(sink.tail_monotonic, "tail-monotonic");
    g.add(sink.tail_last_pts == n - 1, "tail-last-pts");
    if (link.loss_drops == 0) g.add(sink.pts_monotonic, "pts-monotonic");
    if (sink.is_dmabuf) {
        g.add(sink.frames > 0 && sink.fd_valid, "dmabuf-fd-valid");
        if (a.egl && egl_ready) {
            /* Import-failure allowance, evidence-based (r600,
             * 2026-11-19): a single-session continuous export at 30fps
             * shows sporadic eglCreateImageKHR refusals unrelated to
             * loss damage (2/1797, same pts [331,841] at both 60s and
             * 600s - deterministic, not growing). A leak-type failure
             * grows with frames and breaks this bound; a clean short
             * stream (no loss, <500 frames) must be perfect. Sampled
             * black frames are reported, not gated: content sanity is
             * covered by the nonblack gate across the whole run. */
            const int64_t egl_bound =
                std::max(link.loss_drops, sink.frames / 500);
            g.add(sink.egl_import_failures <= egl_bound, "egl-import-failures");
            g.add(sink.egl_sampled_nonblack, "egl-nonblack");
        }
    } else {
        g.add(sink.luma_nonzero, "luma-nonzero");
    }
    g.add(decode_errors <= (n / 10 + 8), "decode-errors-excessive");

    SelfMonitor::Verdict v;
    if (paced) {
        mon.stop();
        v = mon.verdict();
        g.add(!v.insufficient, "monitor-insufficient-samples");
        g.add(v.ok, "monitor-drift");
    }

    print_common(a, n, link, sink, out, enc_path.c_str(), enc_reason.c_str(),
                 dec_path.c_str(), dec_reason.c_str());
    std::printf(",\"decode_errors\":%lld,\"paced\":%s,\"wall\":%.1f",
                (long long)decode_errors, paced ? "true" : "false", wall);
    if (a.egl)
        std::printf(",\"egl\":\"%s\",\"egl_renders\":%lld,"
                    "\"egl_import_failures\":%lld,\"egl_black_samples\":%lld,"
                    "\"egl_fail_pts\":%s,\"egl_rgb\":%d",
                    egl_shape, (long long)sink.egl_renders,
                    (long long)sink.egl_import_failures,
                    (long long)sink.egl_black_samples,
                    pts_list(sink.egl_fail_pts).c_str(), sink.egl_rgb);
    if (!link.loss_pts.empty())
        std::printf(",\"loss_pts\":%s", pts_list(link.loss_pts).c_str());
    if (sink.is_dmabuf)
        std::printf(",\"fourcc\":\"%s\",\"planes\":%d,\"fd_valid\":%s",
                    fourcc_tag(sink.fourcc).c_str(), sink.planes,
                    sink.fd_valid ? "true" : "false");
    if (paced)
        std::printf(",\"monitor\":\"%s\",\"mon_samples\":%d,\"fd_base\":%d,"
                    "\"fd_last\":%d,\"rss_base_kb\":%lld,\"rss_last_kb\":%lld",
                    v.insufficient ? "insufficient" : (v.ok ? "ok" : "fail"),
                    v.n, v.fd_base, v.fd_last, (long long)v.rss_base,
                    (long long)v.rss_last);
    std::printf("}\n");

    if (!g.ok())
        for (const std::string& f : g.failed)
            std::fprintf(stderr, "gate failed: %s\n", f.c_str());

    ucodec_encoder_destroy(enc);
    ucodec_decoder_destroy(dec);
    return g.ok() ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* RA round churn (--churn-secs): create -> 12 frames -> flush -> kill */
/* ------------------------------------------------------------------ */

int run_churn(const Args& a) {
    /* Deterministic sampling: one sample after every round's teardown
     * (see the loop tail), not the 2 s timer - the latter aliases the
     * round phase on fast hosts (RTX 5090: ~0.36 s/round, fd count
     * swinging 17..64 within a round). */
    SelfMonitor mon;

    OutputMode out = resolve_output(a);
    EglOffscreen egl;
    bool egl_ready = false;
    if (a.egl && out.mode == UCODEC_OUTPUT_DMABUF) egl_ready = egl.init();

    SynthYuv yuv;
    yuv.alloc(a.w, a.h);
    const int kFramesPerRound = 12;
    int rounds = 0, errors = 0;
    int64_t frames = 0, decoded = 0;
    int64_t egl_import_fail_total = 0, egl_black_total = 0;
    int64_t latch_flakes = 0; /* cuvid init-competition rounds (§3.9)  */
    bool fd_bad = false;
    std::string enc_path, enc_reason, dec_path, dec_reason;
    Args la = a;
    la.loss = 0; la.delay_ms = 0; la.jitter_ms = 0; /* churn is lifecycle */
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(a.churn_secs);
    do {
        ucodec_enc_config ec = EncCfgBuilder()(la);
        ucodec_encoder* enc = nullptr;
        ucodec_status st = ucodec_encoder_create(&ec, &enc);
        if (st != UCODEC_OK) {
            std::fprintf(stderr, "churn: encoder create failed: %d\n", (int)st);
            return 1;
        }
        ucodec_status dst = UCODEC_OK;
        ucodec_decoder* dec = create_decoder(la, out, &dst);
        if (dst != UCODEC_OK || !dec) {
            std::fprintf(stderr, "churn: decoder create failed: %d\n", (int)dst);
            ucodec_encoder_destroy(enc);
            return 1;
        }
        enc_path = path_name(ucodec_encoder_get_path(enc));
        enc_reason = ucodec_encoder_get_path_reason(enc);
        dec_path = path_name(ucodec_decoder_get_path(dec));
        dec_reason = ucodec_decoder_get_path_reason(dec);

        RaSink sink;
        sink.is_dmabuf = out.mode == UCODEC_OUTPUT_DMABUF;
        sink.egl = egl_ready ? &egl : nullptr;
        sink.expect_last_pts = -1; /* no tail gates in churn            */
        if (sink.is_dmabuf) ucodec_decoder_set_dmabuf_cb(dec, RaSink::dmabuf, &sink);
        else ucodec_decoder_set_ram_cb(dec, RaSink::ram, &sink);

        Link link(la);
        int round_errors = 0;
        for (int i = 0; i < kFramesPerRound; ++i) {
            yuv.fill(i);
            ucodec_frame f = yuv.frame(frames); /* global monotonic pts */
            st = ucodec_encoder_encode_ram(enc, &f, Link::tx, &link);
            if (st != UCODEC_OK) {
                std::fprintf(stderr, "churn: encode failed round %d: %d\n",
                             rounds, (int)st);
                ++errors;
                break;
            }
            ++frames;
            link.pump(std::chrono::steady_clock::now(),
                      [&](const uint8_t* data, int size, int64_t pts) {
                          const ucodec_status s =
                              ucodec_decoder_decode(dec, data, size, pts);
                          if (s != UCODEC_OK) {
                              ++round_errors;
                              if (round_errors <= 8)
                                  std::fprintf(stderr,
                                                "churn: decode failed round %d "
                                                "frame %d pts %lld: %d\n",
                                                rounds, i, (long long)pts, (int)s);
                          }
                      });
        }
        ucodec_encoder_flush(enc, Link::tx, &link);
        link.pump(std::chrono::steady_clock::now(),
                  [&](const uint8_t* data, int size, int64_t pts) {
                      const ucodec_status s =
                          ucodec_decoder_decode(dec, data, size, pts);
                      if (s != UCODEC_OK) {
                          ++round_errors;
                          if (round_errors <= 8)
                              std::fprintf(stderr,
                                            "churn: decode(flush pkt) failed "
                                            "round %d pts %lld: %d\n",
                                            rounds, (long long)pts, (int)s);
                      }
                  });
        ucodec_decoder_flush(dec);
        decoded += sink.frames;
        egl_import_fail_total += sink.egl_import_failures;
        egl_black_total += sink.egl_black_samples;
        if (!sink.fd_valid) fd_bad = true;
        /* cuvid init competition (DESIGN §3.9): a latched session opens
         * fine, cuvid "accepts" packet 0 into its parse queue, then
         * hard-fails every remaining packet for the session's lifetime -
         * a round with zero decoded frames and all-but-one decode calls
         * failed. Reported, not gated: observed rate swings 0.1%..13%
         * with ambient desktop CPU jitter (bound would be meaningless),
         * latched rounds leave fd/RSS exactly flat (no leak - which is
         * what this churn hunts), and the library's consecutive-error
         * fallback handles the deployment shape (continuous phase
         * stays strict: a latched single session degrades to SW). */
        if (sink.frames == 0 && round_errors >= kFramesPerRound - 1)
            ++latch_flakes;
        else
            errors += round_errors;
        ucodec_encoder_destroy(enc);
        ucodec_decoder_destroy(dec);
        ++rounds;
        mon.sample(); /* same lifecycle point every round */
    } while (rounds == 1 || std::chrono::steady_clock::now() < deadline);

    mon.stop();
    const SelfMonitor::Verdict v = mon.verdict();
    Gates g;
    g.add(errors == 0, "round-errors");
    g.add(!fd_bad, "dmabuf-fd-valid");
    /* EGL churn import allowance, coarse on purpose: r600 evidence shows
     * a 0.87% per-frame import-transient rate at churn cadence (fresh
     * VA context every round), with fd/RSS perfectly flat - the bound
     * exists to catch wholesale breakage, not to police transients. */
    if (egl_ready)
        g.add(egl_import_fail_total <= std::max<int64_t>(1, frames / 100),
              "egl-import-failures");
    g.add(!v.insufficient, "monitor-insufficient-samples");
    g.add(v.ok, "monitor-drift");

    std::printf(
        "{\"harness\":\"ra-churn\",\"churn_secs\":%d,\"rounds\":%d,"
        "\"frames_per_round\":%d,\"frames\":%lld,\"decoded\":%lld,"
        "\"errors\":%d,\"latch_flakes\":%lld,"
        "\"egl_import_failures\":%lld,\"egl_black_samples\":%lld,"
        "\"output\":\"%s\",\"dmabuf\":\"%s\",\"egl\":\"%s\","
        "\"enc_path\":\"%s\",\"enc_reason\":\"%s\",\"dec_path\":\"%s\","
        "\"dec_reason\":\"%s\",\"monitor\":\"%s\",\"mon_samples\":%d,"
        "\"fd_base\":%d,\"fd_last\":%d,\"rss_base_kb\":%lld,"
        "\"rss_last_kb\":%lld,\"width\":%d,\"height\":%d}\n",
        a.churn_secs, rounds, kFramesPerRound, (long long)frames,
        (long long)decoded, errors, (long long)latch_flakes,
        (long long)egl_import_fail_total, (long long)egl_black_total,
        out.mode == UCODEC_OUTPUT_DMABUF ? "dmabuf" : "ram", out.shape,
        a.egl ? (egl_ready ? "ok" : "no-display") : "off",
        enc_path.c_str(), enc_reason.c_str(), dec_path.c_str(),
        dec_reason.c_str(),
        v.insufficient ? "insufficient" : (v.ok ? "ok" : "fail"), v.n,
        v.fd_base, v.fd_last, (long long)v.rss_base, (long long)v.rss_last,
        a.w, a.h);
    if (!g.ok())
        for (const std::string& f : g.failed)
            std::fprintf(stderr, "gate failed: %s\n", f.c_str());
    return g.ok() ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* --dmabuf-in: controlled end fed by a capture simulation             */
/* ------------------------------------------------------------------ */

int run_dmabuf_in(const Args& a) {
    Args la = a;
    la.loss = 0; /* sparse fed frames would break the tail-gate math    */

    /* pass A: the "captured clip" - plain RAM encode (any path)       */
    ucodec_enc_config ec = EncCfgBuilder()(la);
    SynthYuv yuv;
    yuv.alloc(la.w, la.h);
    struct RawPacket { std::vector<uint8_t> bytes; int64_t pts; };
    std::vector<RawPacket> clip;
    int64_t clip_bytes = 0;
    {
        ucodec_encoder* cap = nullptr;
        ucodec_status st = ucodec_encoder_create(&ec, &cap);
        if (st != UCODEC_OK) {
            std::fprintf(stderr, "capture encoder create failed: %d\n", (int)st);
            return 1;
        }
        auto tx = [](const uint8_t* data, int size, int64_t pts, int64_t dts,
                     int key, void* user) {
            (void)dts;
            (void)key; /* capture-sim clip: replayed by pts, RA is decode-order */
            auto* c = static_cast<std::vector<RawPacket>*>(user);
            RawPacket p;
            p.bytes.assign(data, data + size);
            p.pts = pts;
            c->push_back(std::move(p));
        };
        for (int i = 0; i < la.n; ++i) {
            yuv.fill(i);
            ucodec_frame f = yuv.frame(i);
            st = ucodec_encoder_encode_ram(cap, &f, tx, &clip);
            if (st != UCODEC_OK) {
                std::fprintf(stderr, "capture encode failed at %d: %d\n", i, (int)st);
                ucodec_encoder_destroy(cap);
                return 1;
            }
        }
        ucodec_encoder_flush(cap, tx, &clip);
        for (const RawPacket& p : clip) clip_bytes += (int64_t)p.bytes.size();
        ucodec_encoder_destroy(cap);
    }

    /* the capture device: a dmabuf-output decoder re-decoding the clip */
    ucodec_probe_result pr;
    ucodec_probe(&pr);
    if (!pr.has_vaapi) {
        std::printf(
            "{\"harness\":\"ra-dmabuf-in\",\"dmabuf_in\":\"not-run\","
            "\"reason\":\"no-vaapi\",\"clip_frames\":%d,\"fed\":0,"
            "\"refused\":0,\"failed\":0,\"decoded\":0}\n",
            la.n);
        return 0; /* honest: no dmabuf source exists on this machine    */
    }
    const ucodec_codec_caps* caps = caps_for(pr, la.codec);
    const int dec_bit = caps ? caps->vaapi_dec : 0;
    if (!dec_bit) {
        std::printf(
            "{\"harness\":\"ra-dmabuf-in\",\"dmabuf_in\":\"not-run\","
            "\"reason\":\"vaapi-%s-dec-bit-clear\",\"clip_frames\":%d,"
            "\"fed\":0,\"refused\":0,\"failed\":0,\"decoded\":0}\n",
            la.codec.c_str(), la.n);
        return 0;
    }

    ucodec_dec_config cap_dc{};
    cap_dc.codec = la.codec.c_str();
    cap_dc.prefer_hw = 1;
    cap_dc.allow_sw_fallback = 1;
    cap_dc.output = UCODEC_OUTPUT_DMABUF;
    ucodec_decoder* cap_dec = nullptr;
    ucodec_status st = ucodec_decoder_create(&cap_dc, &cap_dec);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "capture decoder create failed: %d\n", (int)st);
        return 1;
    }

    /* RA transmit session + control end, as in run_loop */
    OutputMode out = resolve_output(la);
    ucodec_encoder* enc = nullptr;
    st = ucodec_encoder_create(&ec, &enc);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "RA encoder create failed: %d\n", (int)st);
        ucodec_decoder_destroy(cap_dec);
        return 1;
    }
    ucodec_status dst = UCODEC_OK;
    ucodec_decoder* dec = create_decoder(la, out, &dst);
    if (dst != UCODEC_OK || !dec) {
        std::fprintf(stderr, "control decoder create failed: %d\n", (int)dst);
        ucodec_encoder_destroy(enc);
        ucodec_decoder_destroy(cap_dec);
        return 1;
    }
    EglOffscreen egl;
    bool egl_ready = false;
    if (la.egl && out.mode == UCODEC_OUTPUT_DMABUF) egl_ready = egl.init();

    RaSink sink;
    sink.is_dmabuf = out.mode == UCODEC_OUTPUT_DMABUF;
    sink.egl = egl_ready ? &egl : nullptr;
    sink.tail_from = -1; /* whole stream is clean (no loss here)        */
    sink.expect_last_pts = la.n - 1; /* "ok" shape feeds every frame      */
    if (sink.is_dmabuf) ucodec_decoder_set_dmabuf_cb(dec, RaSink::dmabuf, &sink);
    else ucodec_decoder_set_ram_cb(dec, RaSink::ram, &sink);

    Link link(la);
    link.guard_from = 0; /* capture frames are never loss-dropped      */
    struct Feed {
        ucodec_encoder* enc;
        Link* link;
        int64_t fed = 0, refused = 0, failed = 0, exports = 0;
        int64_t last_fed_pts = -1;
        static void cb(const ucodec_dmabuf_frame* f, void* user) {
            auto* fd = static_cast<Feed*>(user);
            ++fd->exports;
            const ucodec_status s = ucodec_encoder_encode_dmabuf(
                fd->enc, f, Link::tx, fd->link);
            if (s == UCODEC_OK) {
                ++fd->fed;
                fd->last_fed_pts = f->pts;
            } else if (s == UCODEC_ERR_UNSUPPORTED) {
                ++fd->refused; /* honest: no VCE on this machine        */
            } else {
                ++fd->failed;
            }
        }
    } feed{enc, &link};
    ucodec_decoder_set_dmabuf_cb(cap_dec, Feed::cb, &feed);

    for (const RawPacket& p : clip) {
        ucodec_decoder_decode(cap_dec, p.bytes.data(), (int)p.bytes.size(), p.pts);
        link.pump(std::chrono::steady_clock::now(),
                  [&](const uint8_t* data, int size, int64_t pts) {
                      ucodec_decoder_decode(dec, data, size, pts);
                  });
    }
    ucodec_decoder_flush(cap_dec);
    /* drain the wire + transmit tail */
    while (!link.q.empty()) {
        link.pump(std::chrono::steady_clock::now(),
                  [&](const uint8_t* data, int size, int64_t pts) {
                      ucodec_decoder_decode(dec, data, size, pts);
                  });
        if (!link.q.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ucodec_encoder_flush(enc, Link::tx, &link);
    while (!link.q.empty()) {
        link.pump(std::chrono::steady_clock::now(),
                  [&](const uint8_t* data, int size, int64_t pts) {
                      ucodec_decoder_decode(dec, data, size, pts);
                  });
        if (!link.q.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ucodec_decoder_flush(dec);

    const std::string enc_path = path_name(ucodec_encoder_get_path(enc));
    const std::string enc_reason = ucodec_encoder_get_path_reason(enc);
    const std::string dec_path = path_name(ucodec_decoder_get_path(dec));
    const std::string dec_reason = ucodec_decoder_get_path_reason(dec);

    /* shape classification (E2E-2 family): ok / unsupported / not-run /
     * partial(loud) */
    std::string shape;
    int rc = 0;
    if (feed.exports == 0) {
        shape = "no-frames";
        rc = 1;
    } else if (feed.failed == 0 && feed.refused == 0) {
        shape = "ok";
    } else if (feed.failed == 0 && feed.refused == feed.exports) {
        shape = "unsupported"; /* no VCE: every frame refused honestly  */
    } else {
        shape = "partial"; /* mixed outcomes: something is lying       */
        rc = 1;
    }
    Gates g;
    if (shape == "ok") {
        g.add(feed.fed > 0, "fed-empty");
        g.add(sink.frames >= (feed.fed * 9) / 10, "decoded<90%-of-fed");
        g.add(sink.pts_monotonic, "pts-monotonic");
        g.add(sink.last_pts == feed.last_fed_pts, "last-pts");
        if (!sink.is_dmabuf) g.add(sink.luma_nonzero, "luma-nonzero");
        if (sink.is_dmabuf) g.add(sink.fd_valid, "dmabuf-fd-valid");
        if (la.egl && egl_ready) {
            /* short clean leg (<= a few hundred frames): zero tolerance,
             * the continuous-loop transient allowance does not apply */
            g.add(sink.egl_import_failures == 0, "egl-import-failures");
            g.add(sink.egl_sampled_nonblack, "egl-nonblack");
        }
        rc = g.ok() ? 0 : 1;
    }

    std::printf(
        "{\"harness\":\"ra-dmabuf-in\",\"dmabuf_in\":\"%s\","
        "\"clip_frames\":%d,\"clip_packets\":%zu,\"clip_bytes\":%lld,"
        "\"fed\":%lld,\"refused\":%lld,\"failed\":%lld,\"exports\":%lld,"
        "\"decoded\":%lld,\"output\":\"%s\",\"dmabuf\":\"%s\","
        "\"enc_path\":\"%s\",\"enc_reason\":\"%s\",\"dec_path\":\"%s\","
        "\"dec_reason\":\"%s\"}\n",
        shape.c_str(), la.n, clip.size(), (long long)clip_bytes,
        (long long)feed.fed, (long long)feed.refused, (long long)feed.failed,
        (long long)feed.exports, (long long)sink.frames,
        out.mode == UCODEC_OUTPUT_DMABUF ? "dmabuf" : "ram", out.shape,
        enc_path.c_str(), enc_reason.c_str(), dec_path.c_str(),
        dec_reason.c_str());
    if (!g.ok())
        for (const std::string& f : g.failed)
            std::fprintf(stderr, "gate failed: %s\n", f.c_str());

    ucodec_encoder_destroy(enc);
    ucodec_decoder_destroy(dec);
    ucodec_decoder_destroy(cap_dec);
    return rc;
}

} // namespace

int main(int argc, char** argv) {
    Args a = parse(argc, argv);
    if (a.dmabuf_in) return run_dmabuf_in(a);
    if (a.churn_secs > 0) return run_churn(a);
    return run_loop(a);
}
