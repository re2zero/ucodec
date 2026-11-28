// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* DMA-BUF output tests (S3). Machine-adaptive like test_nvenc:
 * - every machine: config semantics, chain-exhaustion error codes, ram cb
 *   never fires on dmabuf sessions;
 * - VAAPI machines: real export round - frame count/pts from the embedded
 *   vector, fd alive inside the callback and dead right after, plane
 *   layout sane (NV12: 2 planes, stride >= width), fd count stable (no
 *   leak across frames);
 * - NVENC builds without VAAPI: NVDEC serves DMABUF output through the
 *   GBM/EGL-CUDA exporter when the machine provides it (P1-9), otherwise
 *   the create fails loudly with HW_FAILED - never a RAM downgrade. */
#include "test_util.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>
#include <string>
#include <vector>

#include <dirent.h>

using namespace ucodec_test;

namespace {

int open_fd_count() {
    int n = 0;
    if (DIR* d = ::opendir("/proc/self/fd")) {
        while (readdir(d) != nullptr) ++n;
        closedir(d);
    }
    return n;
}

struct DmaInfo {
    int frames = 0;
    int64_t first_pts = 0, last_pts = -1;
    bool pts_monotonic = true;
    bool fd_alive_in_cb = true;
    bool layout_ok = true;
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    int planes = 0;
    uint32_t stride0 = 0;
    int width = 0, height = 0;
    /* filled by the sink to probe fd lifetime after callback returns */
    int last_fd = -1;

    static void cb(const ucodec_dmabuf_frame* f, void* user) {
        auto* c = static_cast<DmaInfo*>(user);
        ++c->frames;
        if (c->frames == 1) {
            c->first_pts = f->pts;
            c->fourcc = f->drm_format;
            c->modifier = f->modifier;
            c->planes = f->plane_count;
            c->stride0 = f->stride[0];
            c->width = f->width;
            c->height = f->height;
        }
        for (int i = 0; i < f->plane_count; ++i)
            if (::fcntl(f->fd[i], F_GETFD) == -1) c->fd_alive_in_cb = false;
        /* strictly-decreasing is the violation; equality is legal when
         * one packet carries several pictures (single-pt delivery) */
        if (f->pts < c->last_pts) c->pts_monotonic = false;
        c->last_pts = f->pts;
        c->last_fd = f->fd[0];
    }
};

struct RamProbe {
    int frames = 0;
    static void cb(const ucodec_frame*, void* user) {
        ++static_cast<RamProbe*>(user)->frames;
    }
};

bool vaapi_available() {
    ucodec_probe_result r;
    if (ucodec_probe(&r) != UCODEC_OK) return false;
    return r.has_vaapi != 0;
}

bool nvdec_available() {
    ucodec_probe_result r;
    if (ucodec_probe(&r) != UCODEC_OK) return false;
    return r.has_nvdec != 0;
}

ucodec_dec_config dmabuf_cfg(const char* codec) {
    ucodec_dec_config c{};
    c.codec = codec;
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 8;
    c.output = UCODEC_OUTPUT_DMABUF;
    return c;
}

} // namespace

TEST(DmabufOutput, NoHwChainFailsWithHonestCode) {
    /* Machine-independent outcome shape: DMABUF output must either create
     * a session (VAAPI) or fail with NO_DEVICE / HW_FAILED - never
     * silently downgrade to a RAM-serving software session. */
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));

    ucodec_dec_config c = dmabuf_cfg("h264");
    ucodec_decoder* d = nullptr;
    const ucodec_status st = ucodec_decoder_create(&c, &d);
    if (st == UCODEC_OK) {
        /* VAAPI or the P1-9 NVDEC exporter: both are hardware faces */
        const ucodec_path p = ucodec_decoder_get_path(d);
        EXPECT_TRUE(p == UCODEC_PATH_VAAPI || p == UCODEC_PATH_NVDEC)
            << "path=" << static_cast<int>(p);
        ucodec_decoder_destroy(d);
        return;
    }
    ASSERT_TRUE(st == UCODEC_ERR_NO_DEVICE || st == UCODEC_ERR_HW_FAILED)
        << "st=" << st;
    EXPECT_EQ(nullptr, d);
    if (r.has_vaapi || r.has_nvdec) {
        EXPECT_EQ(UCODEC_ERR_HW_FAILED, st)
            << "hardware present: the hw chain must fail loudly";
    } else {
        EXPECT_EQ(UCODEC_ERR_NO_DEVICE, st)
            << "no hardware at all";
    }
}

TEST(DmabufOutput, NvdecDmabufExportHonest) {
    if (!nvdec_available()) UC_SKIP_NO_HW("nv", "no NVDEC on this machine/build");
    if (vaapi_available()) GTEST_SKIP() << "VAAPI answers first; NVDEC is not reached";
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    ASSERT_EQ(0, r.has_vaapi);
    ASSERT_EQ(1, r.has_nvdec);

    ucodec_dec_config c = dmabuf_cfg("h264");
    ucodec_decoder* d = nullptr;
    const ucodec_status st = ucodec_decoder_create(&c, &d);
    if (st == UCODEC_OK) {
        /* P1-9: the desktop-NVIDIA export path (linear GBM buffer mapped
         * into CUDA through EGL) is available on this machine. The
         * pixel/fd contract gate lives in egl_import. */
        ASSERT_NE(nullptr, d);
        EXPECT_EQ(UCODEC_PATH_NVDEC, ucodec_decoder_get_path(d));
        ucodec_decoder_destroy(d);
        return;
    }
    /* No EGL device/GBM backend: the engine must fail loudly instead of
     * serving a RAM session under a DMABUF request. */
    EXPECT_EQ(UCODEC_ERR_HW_FAILED, st)
        << "reason trail: nvdec dmabuf refusal must surface as HW_FAILED";
    EXPECT_EQ(nullptr, d);
}

TEST(DmabufOutput, ExportRoundtripOnVaapi) {
    if (!vaapi_available()) UC_SKIP_NO_HW("va", "no VAAPI on this machine");

    const int fds_session_start = open_fd_count();
    ucodec_dec_config c = dmabuf_cfg("h264");
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ASSERT_EQ(UCODEC_PATH_VAAPI, ucodec_decoder_get_path(d));

    /* ram cb must never fire on a dmabuf session */
    RamProbe rp;
    ucodec_decoder_set_ram_cb(d, RamProbe::cb, &rp);

    DmaInfo info;
    ucodec_decoder_set_dmabuf_cb(d, DmaInfo::cb, &info);
    /* whole stream as one packet: NAL-by-NAL feeding is tolerated by the
     * software decoder but r600's hw path errors on fragmented access
     * units (verified on the AMD machine) */
    ASSERT_EQ(UCODEC_OK,
              ucodec_decoder_decode(d, testvec::h264_annexb,
                                    testvec::h264_annexb_len, 42));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));

    EXPECT_EQ(rp.frames, 0);
    /* Feeding the whole stream as one packet exercises the single-packet
     * shape: the long-standing measurement is one frame on sw and r600 hw,
     * independent of stream params (the old "UVD slice quirk" story was a
     * misattribution, see HANDOFF session 4). Frame completeness with
     * per-AU feeding of a real stream is E2E-4's contract (24/24 on the
     * same r600 machine), so here >= 1 exported frame with a sane
     * descriptor is the contract. */
    EXPECT_GE(info.frames, 1);
    EXPECT_TRUE(info.pts_monotonic);
    EXPECT_TRUE(info.fd_alive_in_cb);
    EXPECT_EQ(42, info.first_pts);
    EXPECT_EQ(2, info.planes) << "NV12: luma + interleaved chroma";
    EXPECT_GE(info.stride0, static_cast<uint32_t>(info.width));
    EXPECT_EQ(64, info.width);
    EXPECT_EQ(64, info.height);
    /* fourcc: NV12 == fourcc_code('N','V','1','2') = 0x3231564e
     * (single-layer export; r600's R8+GR88 two-layer export is flattened
     * by the library into the same NV12 descriptor) */
    EXPECT_EQ(0x3231564eu, info.fourcc);
    /* fd recorded in the last callback must be closed once it returned */
    EXPECT_EQ(-1, ::fcntl(info.last_fd, F_GETFD))
        << "fd must die with the callback scope";
    /* no fd leak across the whole session: compare create->destroy,
     * not the decode window (a lazy driver/AVBuffer teardown inside a
     * long-lived process may close fds this session never opened) */
    ucodec_decoder_destroy(d);
    EXPECT_EQ(fds_session_start, open_fd_count());
}

TEST(DmabufOutput, InjectedErrorsNeverSwitchToSw) {
    if (!vaapi_available()) UC_SKIP_NO_HW("va", "no VAAPI on this machine");
    ::setenv("UCODEC_INJECT_DECODE_ERRORS", "3", 1);

    ucodec_dec_config c = dmabuf_cfg("h264");
    c.max_consecutive_errors = 2;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    DmaInfo info;
    ucodec_decoder_set_dmabuf_cb(d, DmaInfo::cb, &info);

    int errors = 0;
    if (ucodec_decoder_decode(d, testvec::h264_annexb,
                              testvec::h264_annexb_len, 0) != UCODEC_OK)
        ++errors;
    EXPECT_GE(errors, 1) << "injected errors surface";
    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_decoder_get_path(d))
        << "dmabuf sessions never rebuild on software";

    ::unsetenv("UCODEC_INJECT_DECODE_ERRORS");
    /* session still answers once injection window is over */
    EXPECT_EQ(UCODEC_OK,
              ucodec_decoder_decode(d, testvec::h264_annexb,
                                    testvec::h264_annexb_len, 1));
    ucodec_decoder_destroy(d);
}

/* P1-4 (TD-21): a dmabuf session has no software hop, so a runtime
 * shape refusal must not continue into one - the verdict surfaces with
 * the trail and the hw session stays in place (a hardware successor, if
 * one exists in the build, is still allowed). */
TEST(DmabufOutput, RuntimeUnsupportedNeverHopsToSoftware) {
    if (!vaapi_available()) UC_SKIP_NO_HW("va", "no VAAPI on this machine");
    ::setenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED", "1", 1);

    ucodec_dec_config c = dmabuf_cfg("h264");
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    DmaInfo info;
    ucodec_decoder_set_dmabuf_cb(d, DmaInfo::cb, &info);
    const ucodec_path initial = ucodec_decoder_get_path(d);
    ASSERT_EQ(UCODEC_PATH_VAAPI, initial);

    const ucodec_status first =
        ucodec_decoder_decode(d, testvec::h264_annexb,
                              testvec::h264_annexb_len, 0);
    ::unsetenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    const ucodec_path after = ucodec_decoder_get_path(d);
    const std::string why = ucodec_decoder_get_path_reason(d);
    EXPECT_NE(UCODEC_PATH_SW, after) << "dmabuf sessions never rebuild on sw";
    if (after == initial) {
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, first);
        EXPECT_NE(std::string::npos, why.find("run-unsupported(")) << why;
        EXPECT_NE(std::string::npos,
                  why.find("dmabuf output has no software hop"))
            << why;
    } else {
        /* a second hardware engine exists in this build: hw->hw is legal */
        EXPECT_EQ(UCODEC_PATH_NVDEC, after);
        EXPECT_EQ(UCODEC_OK, first);
    }
    /* The refusal was not consumed: the untouched VA session decodes the
     * stream once the injection is over. */
    EXPECT_EQ(UCODEC_OK,
              ucodec_decoder_decode(d, testvec::h264_annexb,
                                    testvec::h264_annexb_len, 1));
    EXPECT_GE(info.frames, 1);
    ucodec_decoder_destroy(d);
}

/* Encoder-side dmabuf input (S4) contract, public surface: the VA engine
 * validates the descriptor before any driver call; non-VA sessions refuse
 * with UNSUPPORTED; neither path poisons the session for frame-upload
 * encoding afterwards. */
TEST(DmabufInput, DescriptorValidationAndSessionShape) {
    ucodec_enc_config cfg{};
    cfg.codec = "h264";
    cfg.width = 320;
    cfg.height = 240;
    cfg.fps = 30;
    cfg.bitrate = 500000;
    cfg.low_latency = 1;
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&cfg, &enc));
    ASSERT_NE(nullptr, enc);
    const ucodec_path path = ucodec_encoder_get_path(enc);

    PacketSink sink;
    ucodec_dmabuf_frame f{};
    f.plane_count = 2;
    f.width = 320;
    f.height = 240;
    f.drm_format = 0x3231564e; /* DRM_FORMAT_NV12 */
    f.stride[0] = 320;
    f.stride[1] = 320;
    f.modifier = (1ULL << 56) - 1; /* DRM_FORMAT_MOD_INVALID */

    /* structurally bad: negative fd */
    f.fd[0] = f.fd[1] = -1;
    const ucodec_status bad_fd = ucodec_encoder_encode_dmabuf(
        enc, &f, PacketSink::cb, &sink);
    EXPECT_EQ(path == UCODEC_PATH_VAAPI ? UCODEC_ERR_INVALID_ARG
                                        : UCODEC_ERR_UNSUPPORTED,
              bad_fd);

    int p[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(p));
    /* multi-object shape: distinct fds for the two planes */
    f.fd[0] = p[0];
    f.fd[1] = p[1];
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_encode_dmabuf(enc, &f, PacketSink::cb, &sink));
    /* zero stride */
    f.fd[0] = f.fd[1] = p[0];
    f.stride[0] = 0;
    EXPECT_EQ(path == UCODEC_PATH_VAAPI ? UCODEC_ERR_INVALID_ARG
                                        : UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_encode_dmabuf(enc, &f, PacketSink::cb, &sink));
    /* non-NV12 fourcc */
    f.stride[0] = 320;
    f.drm_format = 0x34325241; /* DRM_FORMAT_ARGB8888 */
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_encode_dmabuf(enc, &f, PacketSink::cb, &sink));
    ::close(p[0]);
    ::close(p[1]);

    /* the rejected calls leave the session fit for RAM encoding */
    YuvFrame yuv;
    yuv.alloc(cfg.width, cfg.height);
    yuv.fill(0);
    EXPECT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(enc, &yuv.frame, PacketSink::cb,
                                        &sink));
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, PacketSink::cb, &sink));
    EXPECT_GT(sink.packets.size(), 0u);
    ucodec_encoder_destroy(enc);
}

/* ---- P1-3: DMA-BUF input has no software hop ------------------------
 *
 * A hardware encode failure on a DMABUF session must surface as
 * HW_FAILED and never rebuild on software (a software session cannot
 * import the descriptor). The injection hook fires before the impl, so
 * the bogus descriptor below is never inspected by the driver; after the
 * window the same descriptor gets the normal validation answer and the
 * session stays fit for RAM encoding. */
TEST(DmabufInput, HwFailureNeverFallsBackToSw) {
    if (!vaapi_available()) UC_SKIP_NO_HW("va", "no VAAPI on this machine");

    ucodec_enc_config cfg{};
    cfg.codec = "h264";
    cfg.width = 320;
    cfg.height = 240;
    cfg.fps = 30;
    cfg.bitrate = 500000;
    cfg.low_latency = 1;
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&cfg, &enc));
    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(enc);
        ucodec_encoder_destroy(enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }

    PacketSink sink;
    ucodec_dmabuf_frame f{};
    f.plane_count = 2;
    f.width = 320;
    f.height = 240;
    f.drm_format = 0x3231564e; /* DRM_FORMAT_NV12 */
    f.stride[0] = 320;
    f.stride[1] = 320;
    f.modifier = (1ULL << 56) - 1; /* DRM_FORMAT_MOD_INVALID */
    f.fd[0] = f.fd[1] = -1;

    ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
    EXPECT_EQ(UCODEC_ERR_HW_FAILED,
              ucodec_encoder_encode_dmabuf(enc, &f, PacketSink::cb, &sink));
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");

    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_encoder_get_path(enc))
        << "dmabuf input never rebuilds on software";
    const char* why = ucodec_encoder_get_path_reason(enc);
    ASSERT_NE(nullptr, why);
    EXPECT_NE(nullptr, std::strstr(why, "dmabuf input has no sw fallback"))
        << why;

    /* Window over: normal descriptor validation applies, nothing changed. */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_dmabuf(enc, &f, PacketSink::cb, &sink));
    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_encoder_get_path(enc));

    /* The session is still fully usable for RAM encoding. */
    YuvFrame yuv;
    yuv.alloc(cfg.width, cfg.height);
    yuv.fill(0);
    EXPECT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(enc, &yuv.frame, PacketSink::cb,
                                        &sink));
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, PacketSink::cb, &sink));
    EXPECT_GT(sink.packets.size(), 0u);
    ucodec_encoder_destroy(enc);
}
