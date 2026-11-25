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
#include <functional>
#include <gtest/gtest.h>
#include <vector>

namespace ucodec_test {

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
