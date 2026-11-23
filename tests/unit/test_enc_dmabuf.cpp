// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Encoder dmabuf-input tests (S4). Machine-adaptive:
 * - every machine: refusal shapes - SW/NVENC sessions never fake dmabuf
 *   support (DESIGN section 5), and the session stays usable for RAM;
 *   null/destroyed-handle safety;
 * - VAAPI machines (with or without VCE): input-validation shapes against
 *   the internal importer, plus the decode-export -> import -> download
 *   roundtrip with byte-exact content (the r600-validated recipe: import
 *   happens inside the exporter callback, the VA surface outlives the
 *   exporter's fd by design);
 * - VCE machines run the full public-API loop at E2E level (E2E-2), not
 *   here - no VCE machine exists in the current pool, so the unit-level
 *   loop would be dead code. */
#include "test_util.h"

#include <gtest/gtest.h>

#include "../../src/common/ffmpeg_util.h"

#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <vector>

using namespace ucodec_test;

namespace {

/* fourcc_code('N','V','1','2') = 0x3231564e (DRM_FORMAT_NV12);
 * DRM_FORMAT_MOD_INVALID = ~(uint64_t)0. Literals keep this test free of
 * libdrm header dependencies (same style as test_dmabuf.cpp). */
constexpr uint32_t kFourccNv12 = 0x3231564eu;
constexpr uint64_t kModInvalid = ~(uint64_t)0u;

int open_fd_count() {
    int n = 0;
    if (DIR* d = ::opendir("/proc/self/fd")) {
        while (::readdir(d) != nullptr) ++n;
        ::closedir(d);
    }
    return n;
}

bool vaapi_available(ucodec_probe_result* out = nullptr) {
    ucodec_probe_result r;
    if (ucodec_probe(&r) != UCODEC_OK) return false;
    if (out) *out = r;
    return r.has_vaapi != 0;
}

/* VAAPI device + NV12 frames pool at the embedded vector's 64x64. The
 * pool only anchors the import (its surfaces are never used); imported
 * frames come from the decoder's own surfaces. */
struct VaPool {
    ucodec::ff::BufferRefPtr dev;
    ucodec::ff::BufferRefPtr frames;
    bool init(const char* node) {
        AVBufferRef* d = nullptr;
        if (av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VAAPI, node,
                                   nullptr, 0) < 0)
            return false;
        dev.reset(d);
        AVBufferRef* f = av_hwframe_ctx_alloc(dev.get());
        if (!f) return false;
        frames.reset(f);
        auto* fi = reinterpret_cast<AVHWFramesContext*>(frames->data);
        fi->format = AV_PIX_FMT_VAAPI;
        fi->sw_format = AV_PIX_FMT_NV12;
        fi->width = 64;
        fi->height = 64;
        fi->initial_pool_size = 2;
        return av_hwframe_ctx_init(frames.get()) >= 0;
    }
};

ucodec_dmabuf_frame nv12_frame_64() {
    ucodec_dmabuf_frame f{};
    f.plane_count = 2;
    f.drm_format = kFourccNv12;
    f.width = 64;
    f.height = 64;
    f.stride[0] = 64;
    f.stride[1] = 64;
    f.modifier = kModInvalid;
    f.fd[0] = 1; /* placeholder: refused before any driver call */
    f.fd[1] = 1;
    return f;
}

struct PacketCount {
    int packets = 0;
    static void cb(const uint8_t*, int, int64_t, int64_t, int, void* user) {
        ++static_cast<PacketCount*>(user)->packets;
    }
};

} // namespace

TEST(EncDmabuf, RefusalShapesEveryMachine) {
    ucodec_enc_config c{};
    c.codec = "h264";
    c.width = 64;
    c.height = 64;
    c.fps = 30;
    c.bitrate = 400000;
    c.low_latency = 1;
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &enc));

    ucodec_dmabuf_frame f = nv12_frame_64();
    PacketCount pc;

    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        /* SW / NVENC sessions take system memory only: honest refusal,
         * no packet must ever fire. */
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
                  ucodec_encoder_encode_dmabuf(enc, &f, PacketCount::cb, &pc));
        EXPECT_EQ(0, pc.packets);
        /* the session remains fully usable for RAM encoding */
        YuvFrame yuv;
        yuv.alloc(64, 64);
        yuv.fill(3);
        yuv.sync(0);
        EXPECT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(enc, &yuv.frame,
                                                       PacketCount::cb, &pc));
    } else {
        /* VCE machine: the importer validates the descriptor itself.
         * structurally wrong input is refused before any driver call. */
        ucodec_dmabuf_frame bad = nv12_frame_64();
        bad.fd[0] = -1;
        EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
                  ucodec_encoder_encode_dmabuf(enc, &bad, PacketCount::cb, &pc));
        bad = nv12_frame_64();
        bad.fd[1] = 2; /* fd[0] != fd[1]: multi-object */
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
                  ucodec_encoder_encode_dmabuf(enc, &bad, PacketCount::cb, &pc));
        bad = nv12_frame_64();
        bad.plane_count = 3;
        bad.drm_format = 0x36314859u; /* fourcc YUV420 */
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
                  ucodec_encoder_encode_dmabuf(enc, &bad, PacketCount::cb, &pc));
    }

    /* argument safety on every machine / path */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_dmabuf(enc, nullptr, PacketCount::cb, &pc));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_dmabuf(enc, &f, nullptr, &pc));

    ucodec_encoder_destroy(enc);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_dmabuf(enc, &f, PacketCount::cb, &pc));
}

TEST(EncDmabuf, ImportInputValidation) {
    ucodec_probe_result probe;
    if (!vaapi_available(&probe)) GTEST_SKIP() << "no VAAPI on this machine";
    VaPool pool;
    ASSERT_TRUE(pool.init(probe.render_node));

    /* all refused before any driver call, so fd values never matter */
    ucodec_dmabuf_frame f = nv12_frame_64();
    std::string err;
    ucodec::ff::FramePtr out;

    f.plane_count = 1;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec::import_dmabuf_frame(pool.frames, &f, &out, &err))
        << err;
    f.plane_count = 3;
    f.drm_format = 0x36314859u; /* YUV420: RAM callers re-encode, not us */
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec::import_dmabuf_frame(pool.frames, &f, &out, &err));
    f = nv12_frame_64();
    f.fd[1] = 2; /* multi-object: libavutil 6.1 imports single objects */
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec::import_dmabuf_frame(pool.frames, &f, &out, &err));
    f = nv12_frame_64();
    f.fd[0] = f.fd[1] = -1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec::import_dmabuf_frame(pool.frames, &f, &out, &err));
    f = nv12_frame_64();
    f.stride[1] = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec::import_dmabuf_frame(pool.frames, &f, &out, &err));
    f = nv12_frame_64();
    f.width = 32; /* pool is 64x64 */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec::import_dmabuf_frame(pool.frames, &f, &out, &err));
}

/* The heart of S4 unit coverage on any VAAPI machine: decode -> dmabuf
 * export -> import (inside the exporter's callback, where the fds are
 * alive) -> download -> byte-exact compare against the software decode
 * of the same stream. Proves the zero-copy input path end-to-end without
 * needing an encode engine (r600 has none). */
TEST(EncDmabuf, DecodeExportImportRoundtrip) {
    ucodec_probe_result probe;
    if (!vaapi_available(&probe)) GTEST_SKIP() << "no VAAPI on this machine";
    VaPool pool;
    ASSERT_TRUE(pool.init(probe.render_node));

    struct Imported {
        ucodec::ff::FramePtr frame;
        int64_t pts = -1;
        int exported_fd = -1;
        bool ok = false;
    };
    struct Sink {
        VaPool* pool = nullptr;
        std::vector<Imported> imported;
        int exported = 0;
        int failures = 0;
        std::string last_err;
        bool pts_monotonic = true;
        int64_t last_pts = -1;
        static void cb(const ucodec_dmabuf_frame* f, void* user) {
            auto* s = static_cast<Sink*>(user);
            ++s->exported;
            /* strictly-decreasing is the violation; equality is legal
             * when one packet carries several pictures */
            if (s->last_pts != -1 && f->pts < s->last_pts)
                s->pts_monotonic = false;
            s->last_pts = f->pts;
            Imported im;
            im.pts = f->pts;
            im.exported_fd = f->fd[0];
            ucodec::ff::FramePtr out;
            std::string err;
            im.ok = ucodec::import_dmabuf_frame(s->pool->frames, f, &out,
                                                &err) == UCODEC_OK;
            if (!im.ok) {
                ++s->failures;
                s->last_err = err;
            }
            im.frame = std::move(out);
            s->imported.push_back(std::move(im));
        }
    };

    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 1;
    dc.max_consecutive_errors = 8;
    dc.output = UCODEC_OUTPUT_DMABUF;
    const int fds_before = open_fd_count(); /* session window: both
                                               decoders create..destroy */
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &dec));
    ASSERT_EQ(UCODEC_PATH_VAAPI, ucodec_decoder_get_path(dec));
    Sink sink;
    sink.pool = &pool;
    ucodec_decoder_set_dmabuf_cb(dec, Sink::cb, &sink);

    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(dec, testvec::h264_annexb,
                                               testvec::h264_annexb_len, 42));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(dec));

    /* batched whole-stream feeding yields >= 1 frame on every machine
     * (libavcodec treats one packet as one AU; see HANDOFF session 4);
     * frame completeness with a real stream is E2E-4's contract. */
    ASSERT_GE(sink.exported, 1);
    EXPECT_EQ(0, sink.failures) << "import failed: " << sink.last_err;
    EXPECT_TRUE(sink.pts_monotonic);

    /* software reference decode of the same stream */
    ucodec_dec_config rc{};
    rc.codec = "h264";
    rc.prefer_hw = 0;
    rc.allow_sw_fallback = 1;
    rc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* ref = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&rc, &ref));
    FrameSink ref_sink;
    ucodec_decoder_set_ram_cb(ref, FrameSink::cb, &ref_sink);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(ref, testvec::h264_annexb,
                                               testvec::h264_annexb_len, 42));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(ref));
    ASSERT_GE(ref_sink.frames.size(), 1u);

    /* byte-exact compare of the first frame against the reference */
    const Imported& first = sink.imported.front();
    ASSERT_TRUE(first.ok);
    ucodec::ff::FramePtr sw(ucodec::ff::make_frame());
    ASSERT_EQ(0, av_hwframe_transfer_data(sw.get(), first.frame.get(), 0));
    ASSERT_EQ(AV_PIX_FMT_NV12, sw->format);
    const FrameSink::Frame& r = ref_sink.frames.front();
    ASSERT_EQ(64, sw->width);
    ASSERT_EQ(64, sw->height);
    for (int y = 0; y < 64; ++y)
        EXPECT_EQ(0, ::memcmp(sw->data[0] + y * sw->linesize[0],
                              r.planes[0].data() + y * r.linesize[0], 64))
            << "luma row " << y;
    for (int row = 0; row < 32; ++row)
        for (int x = 0; x < 32; ++x) {
            const uint8_t* uv =
                sw->data[1] + row * sw->linesize[1] + 2 * x;
            const uint8_t u = r.planes[1].data()[row * r.linesize[1] + x];
            const uint8_t v = r.planes[2].data()[row * r.linesize[2] + x];
            if (uv[0] != u || uv[1] != v) {
                ADD_FAILURE() << "chroma mismatch at " << row << "," << x;
                return;
            }
        }

    /* the exporter's fd is closed with the callback scope; the imported
     * VA surface must have survived it (kernel reference taken at
     * import) - proven by the successful download above. */
    EXPECT_EQ(-1, ::fcntl(first.exported_fd, F_GETFD))
        << "exporter fd must die with the callback";
    ucodec_decoder_destroy(dec);
    ucodec_decoder_destroy(ref);
    /* no fd leak across the whole roundtrip: create->destroy window
     * (lazy driver teardowns inside the process may close fds this
     * session never opened) */
    EXPECT_EQ(fds_before, open_fd_count());
}
