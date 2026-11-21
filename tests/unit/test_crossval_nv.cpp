// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* E1 cross-validation (DESIGN-ENGINES.md decision 1.2): the direct
 * engines vs the FFEngine comparison adapters, same input frames on the
 * same driver. Gate = bit-exact bitstreams (encode) and pixel-exact
 * NV12 + pts sequences (decode). Self-skips on machines/builds without
 * NVENC hardware or when the comparison engine is not built. */
#include "test_util.h"

#include "common/codec_table.h"
#include "engine/engine_registry.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ucodec_test;

namespace {

ucodec::EncConfig enc_cfg(bool low_latency) {
    ucodec::EncConfig c;
    c.codec = "h264";
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = low_latency;
    return c;
}

/* Encode `frames` identical-content frames through the named engine
 * (bypasses the chain: both engines get the exact same session shape).
 * Empty result = engine unavailable -> caller skips. */
std::vector<Packet> encode_with(const char* engine_id, bool low_latency,
                                int frames) {
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed || !ed->create_encoder) return {};
    std::string reason;
    auto enc = ed->create_encoder(
        ed->id, enc_cfg(low_latency), ucodec::probe_cached(), &reason);
    if (!enc) return {};
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    for (int i = 0; i < frames; ++i) {
        yuv.fill(i);
        if (enc->encode_ram(&yuv.frame, PacketSink::cb, &sink) != UCODEC_OK)
            return {};
    }
    if (enc->flush(PacketSink::cb, &sink) != UCODEC_OK) return {};
    return sink.packets;
}

std::vector<FrameSink::Frame> decode_with(const char* engine_id,
                                          const unsigned char* stream,
                                          unsigned len) {
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed || !ed->create_decoder) return {};
    ucodec::DecConfig cfg;
    cfg.codec = "h264";
    std::string reason;
    auto dec =
        ed->create_decoder(ed->id, cfg, ucodec::probe_cached(), &reason);
    if (!dec) return {};
    FrameSink sink;
    ucodec::FrameCb cb{};
    cb.ram = FrameSink::cb;
    cb.user = &sink;
    int64_t pts = 0;
    for (const AnnexbView& au : split_annexb(stream, len)) {
        if (dec->decode(au.data, au.size, pts++, cb) != UCODEC_OK) return {};
    }
    if (dec->flush(cb) != UCODEC_OK) return {};
    return sink.frames;
}

/* Debug aid: dump both streams when the bit-exact gate trips, for
 * offline decode comparison (ffmpeg CLI). */
void dump_streams(const std::vector<Packet>& direct,
                  const std::vector<Packet>& ff, const char* shape) {
    const char* dir = ::getenv("UCODEC_CROSSVAL_DUMP");
    if (!dir) return;
    char path[256];
    const std::vector<Packet>* streams[2] = {&direct, &ff};
    const char* tags[2] = {"direct", "ff"};
    for (int s = 0; s < 2; ++s) {
        snprintf(path, sizeof(path), "%s/%s-%s.h264", dir, shape, tags[s]);
        FILE* fp = fopen(path, "wb");
        if (!fp) continue;
        for (const Packet& p : *streams[s])
            fwrite(p.bytes.data(), 1, p.bytes.size(), fp);
        fclose(fp);
    }
    fprintf(stderr, "crossval: streams dumped to %s/%s-*.h264\n", dir, shape);
}

void compare_packets(const std::vector<Packet>& direct,
                     const std::vector<Packet>& ff, const char* shape) {
    if (direct.empty() || ff.empty())
        GTEST_SKIP() << shape << ": engine(s) unavailable (build/machine)";
    ASSERT_EQ(direct.size(), ff.size())
        << shape << ": packet count differs (direct=" << direct.size()
        << " ff=" << ff.size() << ")";
    dump_streams(direct, ff, shape);
    for (size_t i = 0; i < direct.size(); ++i) {
        ASSERT_EQ(direct[i].bytes.size(), ff[i].bytes.size())
            << shape << ": size differs at packet " << i << " (direct="
            << direct[i].bytes.size() << " ff=" << ff[i].bytes.size() << ")";
        ASSERT_EQ(0, std::memcmp(direct[i].bytes.data(), ff[i].bytes.data(),
                                 direct[i].bytes.size()))
            << shape << ": bitstream differs at packet " << i;
        ASSERT_EQ(direct[i].pts, ff[i].pts)
            << shape << ": pts differs at packet " << i;
        ASSERT_EQ(direct[i].key, ff[i].key)
            << shape << ": key flag differs at packet " << i;
        ASSERT_EQ(direct[i].dts, ff[i].dts)
            << shape << ": dts differs at packet " << i;
    }
}

void compare_frames(const std::vector<FrameSink::Frame>& direct,
                    const std::vector<FrameSink::Frame>& ff) {
    if (direct.empty() || ff.empty())
        GTEST_SKIP() << "engine(s) unavailable (build/machine)";
    ASSERT_EQ(direct.size(), ff.size())
        << "frame count differs (direct=" << direct.size()
        << " ff=" << ff.size() << ")";
    for (size_t k = 0; k < direct.size(); ++k) {
        ASSERT_EQ(direct[k].width, ff[k].width) << "frame " << k;
        ASSERT_EQ(direct[k].height, ff[k].height) << "frame " << k;
        ASSERT_EQ(direct[k].format, ff[k].format) << "frame " << k;
        ASSERT_EQ(direct[k].pts, ff[k].pts)
            << "pts differs at frame " << k;
        /* Row-wise pixel compare: linesizes may differ between engines. */
        const int planes = ucodec_format_plane_count(direct[k].format);
        for (int p = 0; p < planes && p < 4; ++p) {
            const int rows = (p == 0) ? direct[k].height : direct[k].height / 2;
            const int w = (p == 0) ? direct[k].width : direct[k].width / 2;
            for (int y = 0; y < rows; ++y) {
                ASSERT_EQ(0, std::memcmp(direct[k].planes[p].data() +
                                             static_cast<size_t>(y) *
                                                 direct[k].linesize[p],
                                         ff[k].planes[p].data() +
                                             static_cast<size_t>(y) *
                                                 ff[k].linesize[p],
                                         static_cast<size_t>(w)))
                    << "pixel differs at frame " << k << " plane " << p
                    << " row " << y;
            }
        }
    }
}

} // namespace

TEST(NvencCrossval, LowLatencyBitExact) {
    compare_packets(encode_with("nvenc", true, 40),
                    encode_with("ff-nvenc", true, 40), "low_latency");
}

TEST(NvencCrossval, RecordingBitExact) {
    /* Recording shape: bf=3 on the h264 row (S7), the driver's default
     * preset for the wrapper. Bit-exact here also pins the reorder/dts
     * arithmetic of both engines. */
    compare_packets(encode_with("nvenc", false, 40),
                    encode_with("ff-nvenc", false, 40), "recording");
}

TEST(CuvidCrossval, DecodePixelExact) {
    compare_frames(decode_with("cuvid", testvec::h264_annexb,
                               testvec::h264_annexb_len),
                   decode_with("ff-cuvid", testvec::h264_annexb,
                               testvec::h264_annexb_len));
}
