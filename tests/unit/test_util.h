// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Shared helpers for unit tests (link test_vectors.cpp from the lib). */
#ifndef UCODEC_TESTS_UNIT_TEST_UTIL_H
#define UCODEC_TESTS_UNIT_TEST_UTIL_H

#include "../../src/common/test_vectors.h"
#include "ucodec/ucodec.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <dirent.h>
#include <functional>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace ucodec_test {

/* -------- deterministic heap for libde265 references -------- */

/* libde265 1.0.16 reads uninitialized heap in a few B-picture paths
 * (temporal MV prediction when the collocated picture is intra). A
 * fresh process hands it zero pages; once other code has allocated and
 * freed memory in the same process - or libde265 runs a worker pool,
 * whose timing decides which recycled bytes a picture sees - the
 * recycled bytes change that reconstruction (measured: three non-
 * reference B frames per GOP in the E5b corpus; with 4 workers two runs
 * of one 720p stream differed in 4 frames). Zero-filling new
 * allocations makes the decode deterministic and bit-identical to
 * FFmpeg's native decoder, without touching the engine under test.
 * glibc-only; other libcs keep native behavior. */
struct HeapFillScope {
    int saved = 0;
#ifdef __GLIBC__
    explicit HeapFillScope(int fill) {
        const char* env = ::getenv("MALLOC_PERTURB_");
        saved = env ? std::atoi(env) : 0;
        ::mallopt(M_PERTURB, fill); /* 255 => allocated bytes are 0x00 */
    }
    ~HeapFillScope() { ::mallopt(M_PERTURB, saved); }
#else
    explicit HeapFillScope(int) {}
#endif
};

/* -------- threads of this process -------- */

/* /proc/self/task entry count on Linux (-1 where /proc is not
 * available): the observable effect of a thread budget on engines that
 * open their pool eagerly (libde265, dav1d, x265, SVT-AV1). */
inline int task_count() {
    int n = -1;
    if (DIR* d = ::opendir("/proc/self/task")) {
        n = 0;
        while (::readdir(d)) ++n;
        ::closedir(d);
        n -= 2; /* "." and ".." */
    }
    return n;
}

/* Thread counts settle asynchronously: for a scheduler tick after a
 * context is destroyed (or created) /proc/self/task may still list a
 * thread on its way out (measured once in 40 runs), so the thread-budget
 * tests poll briefly instead of sampling once. */
inline bool wait_for_task_count(int expected, int timeout_ms = 2000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (task_count() == expected) return true;
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

/* -------- packet collector -------- */
struct Packet {
    std::vector<uint8_t> bytes;
    int64_t pts = 0;
    int64_t dts = 0;
    int key = 0;
};

struct PacketSink {
    std::vector<Packet> packets;
    int64_t total_bytes = 0;
    void clear() { packets.clear(); total_bytes = 0; }
    static void cb(const uint8_t* data, int size, int64_t pts, int64_t dts,
                   int key, void* user) {
        auto* self = static_cast<PacketSink*>(user);
        Packet p;
        p.bytes.assign(data, data + size);
        p.pts = pts;
        p.dts = dts;
        p.key = key;
        self->total_bytes += size;
        self->packets.push_back(std::move(p));
    }
};

/* -------- frame collector -------- */
struct FrameSink {
    struct Frame {
        std::vector<uint8_t> planes[4];
        int linesize[4] = {0, 0, 0, 0};
        int format = 0, width = 0, height = 0;
        int64_t pts = 0;
    };
    std::vector<Frame> frames;
    static void cb(const ucodec_frame* f, void* user) {
        auto* self = static_cast<FrameSink*>(user);
        Frame out;
        out.format = f->format;
        out.width = f->width;
        out.height = f->height;
        out.pts = f->pts;
        const int planes = ucodec_format_plane_count(f->format);
        for (int i = 0; i < planes && i < 4; ++i) {
            out.linesize[i] = f->linesize[i];
            const int h = (i == 0) ? f->height : f->height / 2;
            out.planes[i].assign(f->data[i], f->data[i] + f->linesize[i] * h);
        }
        self->frames.push_back(std::move(out));
    }
};

/* -------- synthetic YUV420P frame -------- */
struct YuvFrame {
    std::vector<uint8_t> y, u, v;
    int width = 0, height = 0;
    ucodec_frame frame{};

    void alloc(int w, int h) {
        width = w;
        height = h;
        y.resize(static_cast<size_t>(w) * h);
        u.resize(static_cast<size_t>(w / 2) * h / 2);
        v.resize(static_cast<size_t>(w / 2) * h / 2);
        fill(0);
    }
    void fill(int index) {
        std::fill(y.begin(), y.end(), static_cast<uint8_t>(0x40 + index * 7));
        std::fill(u.begin(), u.end(), static_cast<uint8_t>(0x80 + index * 3));
        std::fill(v.begin(), v.end(), static_cast<uint8_t>(0x90 + index * 5));
        sync(index);
    }
    void sync(int64_t pts) {
        std::memset(&frame, 0, sizeof(frame));
        frame.data[0] = y.data();
        frame.data[1] = u.data();
        frame.data[2] = v.data();
        frame.linesize[0] = width;
        frame.linesize[1] = width / 2;
        frame.linesize[2] = width / 2;
        frame.format = UCODEC_FMT_YUV420P;
        frame.width = width;
        frame.height = height;
        frame.pts = pts;
    }
};

/* Per-frame textured content (every pixel changes with the frame index):
 * rate-control targets are only observable when the encoder has to
 * spend bits on residuals; flat fills compress to nothing at any
 * target. Deterministic, so window comparisons are reproducible. */
inline void fill_textured(YuvFrame* f, int index) {
    for (size_t k = 0; k < f->y.size(); ++k)
        f->y[k] = static_cast<uint8_t>((k * 7 + static_cast<size_t>(index) * 13) & 0xff);
    for (size_t k = 0; k < f->u.size(); ++k) {
        f->u[k] = static_cast<uint8_t>((k * 11 + static_cast<size_t>(index) * 17) & 0xff);
        f->v[k] = static_cast<uint8_t>((k * 5 + static_cast<size_t>(index) * 23) & 0xff);
    }
    f->sync(index);
}

/* Per-frame blocky texture for rate-control gates: 16x16 blocks move
 * with the frame index and the pixel value mixes both axes, so the
 * content is incompressible enough that every software encoder can
 * reach an 800 kbps CBR target at 320x240 (measured 2026-11-27:
 * x264 805 / x265 802 / vp9 800 / av1 801 kbps over 60 s). A smooth
 * gradient undershoots at QP 0 (x264: ~500 kbps at an 800 kbps
 * target), which would hide a rate-control regression instead of
 * exposing it. Deterministic, so the rate windows are reproducible. */
inline void fill_blocks(YuvFrame* f, int index) {
    for (int row = 0; row < f->height; ++row) {
        for (int col = 0; col < f->width; ++col) {
            const int bx = (col + index * 4) / 16;
            const int by = (row + index * 2) / 16;
            f->y[static_cast<size_t>(row) * f->width + col] =
                static_cast<uint8_t>(((bx * 37 + by * 53) ^
                                      (col * 7 + row * 11)) & 0xff);
        }
    }
    for (size_t k = 0; k < f->u.size(); ++k) {
        f->u[k] = static_cast<uint8_t>(
            128 + (k * 3 + static_cast<size_t>(index)) % 32);
        f->v[k] = static_cast<uint8_t>(
            128 - (k * 5 + static_cast<size_t>(index)) % 32);
    }
    f->sync(index);
}

/* Second-alternating complexity texture (rate control under a scene
 * swing): even seconds are full-range per-frame noise, odd seconds a
 * smooth moving gradient. Steady content cannot show what a VBV is for
 * - with low-latency CBR the leaky decoder bucket never underflows on
 * this content, while plain ABR underflows on every hard second
 * (measured 2026-11-27, 60 s at 800 kbps: x264 1019 / x265 131
 * underflows without VBV, 0 with it; VP9's realtime CBR is only
 * observable through the average rate, 845 vs 1090 kbps). */
inline void fill_swing(YuvFrame* f, int index) {
    if ((index / 30) % 2 == 0) {
        /* Hard second: spatially incompressible, different every frame
         * (a repeated noise frame would become a cheap P picture). */
        uint32_t s = 4242u + static_cast<uint32_t>(index) * 2654435761u;
        if (s == 0) s = 1;
        for (size_t k = 0; k < f->y.size(); ++k) {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            f->y[k] = static_cast<uint8_t>(s & 0xff);
        }
    } else {
        for (int row = 0; row < f->height; ++row) {
            for (int col = 0; col < f->width; ++col) {
                f->y[static_cast<size_t>(row) * f->width + col] =
                    static_cast<uint8_t>(
                        (col * 7 + row * 13 + index * 3) & 0xff);
            }
        }
    }
    for (size_t k = 0; k < f->u.size(); ++k) {
        f->u[k] = static_cast<uint8_t>(
            128 + (k * 3 + static_cast<size_t>(index)) % 32);
        f->v[k] = static_cast<uint8_t>(
            128 - (k * 5 + static_cast<size_t>(index)) % 32);
    }
    f->sync(index);
}

/* -------- synthetic YUV420P10 frame (10 bits in the low bits) -------- */
/* Planar, one 16-bit little-endian sample per value - the software
 * decoder output face (ucodec.h). P1-5 encoder input. */
struct Yuv10Frame {
    std::vector<uint8_t> y, u, v; /* 16-bit LE samples as bytes */
    int width = 0, height = 0;
    ucodec_frame frame{};

    static void put(uint8_t* p, size_t i, uint16_t s) {
        p[2 * i] = static_cast<uint8_t>(s & 0xff);
        p[2 * i + 1] = static_cast<uint8_t>(s >> 8);
    }
    static uint16_t get(const uint8_t* p, size_t i) {
        return static_cast<uint16_t>(p[2 * i] |
                                     (static_cast<uint16_t>(p[2 * i + 1])
                                      << 8));
    }
    void alloc(int w, int h) {
        width = w;
        height = h;
        y.resize(static_cast<size_t>(w) * h * 2);
        u.resize(static_cast<size_t>(w / 2) * (h / 2) * 2);
        v.resize(u.size());
        fill(0);
    }
    /* Deterministic mid-range texture (64..959, inside the 10-bit
     * range) so lossy encodes have residuals and PSNR stays meaningful. */
    void fill(int index) {
        for (int row = 0; row < height; ++row)
            for (int x = 0; x < width; ++x)
                put(y.data(), static_cast<size_t>(row) * width + x,
                    static_cast<uint16_t>(
                        64 + (x * 13 + row * 7 + index * 3) % 896));
        const int cw = width / 2;
        for (int row = 0; row < height / 2; ++row)
            for (int x = 0; x < cw; ++x) {
                put(u.data(), static_cast<size_t>(row) * cw + x,
                    static_cast<uint16_t>(
                        64 + (x * 5 + row * 11 + index * 7) % 896));
                put(v.data(), static_cast<size_t>(row) * cw + x,
                    static_cast<uint16_t>(
                        64 + (x * 9 + row * 3 + index * 5) % 896));
            }
        sync(index);
    }
    void sync(int64_t pts) {
        std::memset(&frame, 0, sizeof(frame));
        frame.data[0] = y.data();
        frame.data[1] = u.data();
        frame.data[2] = v.data();
        frame.linesize[0] = width * 2;
        frame.linesize[1] = (width / 2) * 2;
        frame.linesize[2] = (width / 2) * 2;
        frame.format = UCODEC_FMT_YUV420P10;
        frame.width = width;
        frame.height = height;
        frame.pts = pts;
    }
};

/* -------- P010 face of a Yuv10Frame (10 bits in the high bits) -------- */
/* 2 planes, interleaved UV - the VAAPI decoder delivery layout. The
 * encoder input face mirrors it; engines convert to planar low bits. */
struct P010Frame {
    std::vector<uint8_t> y, uv;
    int width = 0, height = 0;
    ucodec_frame frame{};

    void from(const Yuv10Frame& src) {
        width = src.width;
        height = src.height;
        y.resize(static_cast<size_t>(width) * height * 2);
        uv.resize(static_cast<size_t>(width) * (height / 2) * 2);
        const int cw = width / 2;
        for (int row = 0; row < height; ++row)
            for (int x = 0; x < width; ++x) {
                const uint16_t s = static_cast<uint16_t>(
                    Yuv10Frame::get(src.y.data(),
                                    static_cast<size_t>(row) * width + x)
                    << 6);
                std::memcpy(y.data() +
                                (static_cast<size_t>(row) * width + x) * 2,
                            &s, 2);
            }
        for (int row = 0; row < height / 2; ++row)
            for (int x = 0; x < cw; ++x) {
                const uint16_t su = static_cast<uint16_t>(
                    Yuv10Frame::get(src.u.data(),
                                    static_cast<size_t>(row) * cw + x)
                    << 6);
                const uint16_t sv = static_cast<uint16_t>(
                    Yuv10Frame::get(src.v.data(),
                                    static_cast<size_t>(row) * cw + x)
                    << 6);
                uint8_t* dst =
                    uv.data() + (static_cast<size_t>(row) * cw + x) * 4;
                std::memcpy(dst, &su, 2);
                std::memcpy(dst + 2, &sv, 2);
            }
        sync(src.frame.pts);
    }
    void sync(int64_t pts) {
        std::memset(&frame, 0, sizeof(frame));
        frame.data[0] = y.data();
        frame.data[1] = uv.data();
        frame.data[2] = nullptr;
        frame.linesize[0] = width * 2;
        frame.linesize[1] = width * 2; /* interleaved UV row */
        frame.linesize[2] = 0;
        frame.format = UCODEC_FMT_P010;
        frame.width = width;
        frame.height = height;
        frame.pts = pts;
    }
};

/* -------- Annex-B access-unit splitter -------- */
struct AnnexbView {
    const uint8_t* data = nullptr;
    int size = 0;
};

inline std::vector<AnnexbView> split_annexb(const uint8_t* data, size_t len) {
    std::vector<AnnexbView> units;
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < len; ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            starts.push_back(i);
            i += 2;
        } else if (i + 4 < len && data[i] == 0 && data[i + 1] == 0 &&
                   data[i + 2] == 0 && data[i + 3] == 1) {
            starts.push_back(i);
            i += 3;
        }
    }
    for (size_t k = 0; k < starts.size(); ++k) {
        size_t end = (k + 1 < starts.size()) ? starts[k + 1] : len;
        units.push_back({data + starts[k], static_cast<int>(end - starts[k])});
    }
    return units;
}

/* -------- Annex-B NAL inspection -------- */
inline bool has_startcode(const uint8_t* p, size_t n) {
    if (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) return true;
    if (n >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) return true;
    return false;
}

/* H.264 IDR (nal type 5) or HEVC IDR/W_RADL/CRA (types 19..21). */
inline bool packet_is_keyframe_h264(const uint8_t* p, size_t n) {
    for (size_t i = 0; i + 4 < n; ++i) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            uint8_t type = p[i + 3] & 0x1f;
            return type == 5 || type == 7; /* IDR or SPS marks key packet */
        }
        if (i + 5 < n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 &&
            p[i + 3] == 1) {
            uint8_t type = p[i + 4] & 0x1f;
            return type == 5 || type == 7;
        }
    }
    return false;
}

/* Re-export embedded bitstreams so `using namespace ucodec_test` picks
 * them up (they live in ucodec::testvec). */
namespace testvec = ::ucodec::testvec;

/* -------- hardware-presence gate -------- */
/* Hardware legs self-skip on machines that lack the device (the honest
 * shape documented in TESTING.md). A runner that is expected to provide
 * the hardware sets UCODEC_REQUIRE_HW to "1"/"all", or to a comma list
 * of families ("va", "nv", "egl"): a missing device then fails the leg
 * instead of silently shrinking the green count. "dmabuf" is an alias
 * for "egl" (the dma-buf import surface needs an EGL/GLES stack). */
inline bool hw_required(const char* family) {
    const char* env = ::getenv("UCODEC_REQUIRE_HW");
    if (!env || !*env || std::strcmp(env, "0") == 0) return false;
    if (std::strcmp(env, "1") == 0 || std::strcmp(env, "all") == 0)
        return true;
    const char* want =
        std::strcmp(family, "dmabuf") == 0 ? "egl" : family;
    const size_t wlen = std::strlen(want);
    for (const char* p = env; *p;) {
        const char* comma = std::strchr(p, ',');
        const size_t n =
            comma ? static_cast<size_t>(comma - p) : std::strlen(p);
        if (n == wlen && std::strncmp(p, want, n) == 0) return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

} // namespace ucodec_test

/* Use inside a test body only (GTEST_SKIP/GTEST_FAIL return from the
 * enclosing function): skips the honest way, or fails loud when the
 * runner is declared to have the hardware. */
#define UC_SKIP_NO_HW(family, msg)                                          \
    do {                                                                    \
        if (::ucodec_test::hw_required(family))                             \
            GTEST_FAIL() << "UCODEC_REQUIRE_HW requires '" << (family)      \
                         << "' but it is unavailable: " << msg;             \
        else                                                                \
            GTEST_SKIP() << msg;                                            \
    } while (0)

#endif
