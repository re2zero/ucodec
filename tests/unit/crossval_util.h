// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Shared helpers for the cross-validation tests (E1 nvenc_crossval +
 * E2 sw_crossval): engine creation through the registry, identical
 * input, bit-exact (encode) / pixel-exact (decode) gates. Requires the
 * src/ include path (engine registry). */
#ifndef UCODEC_TESTS_UNIT_CROSSVAL_UTIL_H
#define UCODEC_TESTS_UNIT_CROSSVAL_UTIL_H

#include "test_util.h"

#include "common/codec_table.h"
#include "engine/engine_registry.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace ucodec_crossval {

using ucodec_test::AnnexbView;
using ucodec_test::FrameSink;
using ucodec_test::Packet;
using ucodec_test::PacketSink;
using ucodec_test::split_annexb;
using ucodec_test::YuvFrame;
namespace testvec = ::ucodec::testvec;

/* Encode `frames` frames through the named engine (bypasses the chain:
 * both engines get the exact same session shape). Empty result =
 * engine unavailable -> caller skips. */
inline std::vector<Packet> encode_with(const char* engine_id,
                                       const ucodec::EncConfig& cfg,
                                       int frames) {
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed || !ed->create_encoder) return {};
    std::string reason;
    auto enc = ed->create_encoder(ed->id, cfg, ucodec::probe_cached(), &reason);
    if (!enc) return {};
    YuvFrame yuv;
    yuv.alloc(cfg.width, cfg.height);
    PacketSink sink;
    for (int i = 0; i < frames; ++i) {
        yuv.fill(i);
        if (enc->encode_ram(&yuv.frame, PacketSink::cb, &sink) != UCODEC_OK)
            return {};
    }
    if (enc->flush(PacketSink::cb, &sink) != UCODEC_OK) return {};
    return sink.packets;
}

inline std::vector<FrameSink::Frame> decode_with(const char* engine_id,
                                                 const char* codec,
                                                 const unsigned char* stream,
                                                 unsigned len) {
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed || !ed->create_decoder) return {};
    ucodec::DecConfig cfg;
    cfg.codec = codec;
    std::string reason;
    auto dec =
        ed->create_decoder(ed->id, cfg, ucodec::probe_cached(), &reason);
    if (!dec) return {};
    FrameSink sink;
    ucodec::FrameCb cb{};
    cb.ram = FrameSink::cb;
    cb.user = &sink;
    /* Feed per-AU for the Annex-B codecs; vp9/av1 streams are raw
     * frames / OBUs without start codes - one packet, both engines get
     * identical input. */
    const bool annexb = std::strcmp(codec, "h264") == 0 ||
                        std::strcmp(codec, "hevc") == 0;
    int64_t pts = 0;
    if (annexb) {
        for (const AnnexbView& au : split_annexb(stream, len)) {
            if (dec->decode(au.data, au.size, pts++, cb) != UCODEC_OK)
                return {};
        }
    } else {
        if (dec->decode(stream, static_cast<int>(len), pts, cb) != UCODEC_OK)
            return {};
    }
    if (dec->flush(cb) != UCODEC_OK) return {};
    return sink.frames;
}

/* Debug aid: dump both streams when the bit-exact gate trips, for
 * offline decode comparison (ffmpeg CLI). */
inline void dump_streams(const std::vector<Packet>& direct,
                         const std::vector<Packet>& ff,
                         const char* shape) {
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

inline void compare_packets(const std::vector<Packet>& direct,
                            const std::vector<Packet>& ff,
                            const char* shape) {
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

inline void compare_frames(const std::vector<FrameSink::Frame>& direct,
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
        ASSERT_EQ(direct[k].pts, ff[k].pts) << "pts differs at frame " << k;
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

} // namespace ucodec_crossval

#endif
