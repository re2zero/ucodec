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
#include "parse/bitreader.h"
#include "parse/vp9_frame.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace ucodec_crossval {

/* libde265 1.0.16 reads uninitialized heap in a few B-picture paths
 * (temporal MV prediction when the collocated picture is intra). A
 * fresh process hands it zero pages; once libva/iHD has allocated and
 * freed memory in the same process, the recycled bytes change that
 * reconstruction (measured: three non-reference B frames per GOP in
 * the E5b corpus). Zero-filling new allocations for the reference
 * decode restores the pristine-process result without touching the
 * engine under test. glibc-only; other libcs keep native behavior. */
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

using ucodec_test::AnnexbView;
using ucodec_test::FrameSink;
using ucodec_test::Packet;
using ucodec_test::PacketSink;
using ucodec_test::split_annexb;
using ucodec_test::YuvFrame;
namespace testvec = ::ucodec::testvec;

/* Annex-B access-unit grouping (the direct decoders' delivery
 * contract): a new AU starts at a slice NAL with first_mb==0; NALs
 * between pictures attach to the current AU, parameter-set NALs ride
 * the following picture's AU (the container extradata shape). The
 * direct engines require whole AUs, so return copied buffers with their
 * start codes. */
inline std::vector<std::vector<uint8_t>> split_annexb_aus(
    const uint8_t* data, size_t len) {
    std::vector<AnnexbView> nals = split_annexb(data, len);
    std::vector<std::vector<uint8_t>> aus;
    std::vector<uint8_t> cur;   /* current picture AU (params + slices) */
    std::vector<uint8_t> pend;  /* parameter sets awaiting a picture */
    bool have_pic = false;
    for (size_t k = 0; k < nals.size(); ++k) {
        const AnnexbView& v = nals[k];
        if (v.size < 1) continue;
        /* test_util's split_annexb views INCLUDE the start code */
        const size_t sc_start = static_cast<size_t>(v.data - data);
        size_t hdr = sc_start;
        while (hdr < len && data[hdr] == 0) ++hdr;
        if (hdr < len) ++hdr; /* the 0x01 */
        const int nal_type = hdr < len ? data[hdr] & 0x1f : 0;
        const bool is_slice = nal_type == 1 || nal_type == 5;
        if (!is_slice) {
            /* The view already carries its start code: prefixing another
             * one produced an empty NAL (00 00 00 01 00) that OpenH264
             * answers with dsNoParamSets, losing the picture it wraps. */
            pend.insert(pend.end(), v.data, v.data + v.size);
            continue;
        }
        bool new_pic = false;
        if (hdr + 1 < len) {
            std::vector<uint8_t> s2;
            const uint8_t* r = ucodec::parse::unescape_rbsp(
                data + hdr + 1,
                static_cast<int>(v.size - (hdr + 1 - sc_start) - 1), &s2);
            const int rbsp_size =
                r == s2.data()
                    ? static_cast<int>(s2.size())
                    : static_cast<int>(v.size - (hdr + 1 - sc_start) - 1);
            ucodec::parse::BitReader rb(r, rbsp_size);
            new_pic = rb.ue() == 0 || !have_pic;
        }
        if (new_pic && !cur.empty()) {
            aus.push_back(std::move(cur));
            cur.clear();
            have_pic = false;
        }
        cur.insert(cur.end(), pend.begin(), pend.end());
        pend.clear();
        cur.insert(cur.end(), v.data, v.data + v.size);
        have_pic = true;
    }
    if (!cur.empty()) aus.push_back(std::move(cur));
    return aus;
}

/* HEVC AU grouping: the 6-bit NAL type field; a picture starts at a
 * VCL NAL (type < 32) whose first_slice_in_pic_flag (the first RBSP
 * bit after the 2-byte NAL header) is 1; parameter sets ride the
 * following picture's AU. */
inline std::vector<std::vector<uint8_t>> split_annexb_aus_hevc(
    const uint8_t* data, size_t len) {
    std::vector<AnnexbView> nals = split_annexb(data, len);
    std::vector<std::vector<uint8_t>> aus;
    std::vector<uint8_t> cur;
    std::vector<uint8_t> pend;
    bool have_pic = false;
    for (size_t k = 0; k < nals.size(); ++k) {
        const AnnexbView& v = nals[k];
        if (v.size < 2) continue;
        const size_t sc_start = static_cast<size_t>(v.data - data);
        size_t hdr = sc_start;
        while (hdr < len && data[hdr] == 0) ++hdr;
        if (hdr < len) ++hdr; /* the 0x01 */
        if (hdr + 2 > len) continue;
        const int nal_type = (data[hdr] >> 1) & 0x3f;
        if (nal_type >= 32) { /* non-VCL: params / AUD / SEI / EOS */
            /* view includes its start code - do not prefix a second one */
            pend.insert(pend.end(), v.data, v.data + v.size);
            continue;
        }
        const int first_slice =
            hdr + 2 < len ? (data[hdr + 2] >> 7) & 1 : 1;
        const bool new_pic = first_slice || !have_pic;
        if (new_pic && !cur.empty()) {
            aus.push_back(std::move(cur));
            cur.clear();
            have_pic = false;
        }
        cur.insert(cur.end(), pend.begin(), pend.end());
        pend.clear();
        cur.insert(cur.end(), v.data, v.data + v.size);
        have_pic = true;
    }
    if (!cur.empty()) aus.push_back(std::move(cur));
    return aus;
}

/* Encode `frames` frames through the named engine (bypasses the chain:
 * both engines get the exact same session shape). Empty result =
 * engine unavailable -> caller skips. */
inline std::vector<Packet> encode_with(const char* engine_id,
                                       const ucodec::EncConfig& cfg,
                                       int frames) {
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed || !ed->create_encoder) return {};
    std::string reason;
    ucodec_status status = UCODEC_ERR_SW_FAILED;
    auto enc = ed->create_encoder(ed->id, cfg, ucodec::probe_cached(), &reason,
                                  &status);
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
    std::unique_ptr<HeapFillScope> ref_fill;
    if (std::strcmp(engine_id, "de265") == 0)
        ref_fill = std::make_unique<HeapFillScope>(255);
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed || !ed->create_decoder) {
        if (::getenv("E5CVDbg"))
            fprintf(stderr, "[cv] %s: engine missing\n", engine_id);
        return {};
    }
    ucodec::DecConfig cfg;
    cfg.codec = codec;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    if (!dec) {
        if (::getenv("E5CVDbg"))
            fprintf(stderr, "[cv] %s: create fail %s\n", engine_id,
                    reason.c_str());
        return {};
    }
    FrameSink sink;
    ucodec::FrameCb cb{};
    cb.ram = FrameSink::cb;
    cb.user = &sink;
    /* Feed per-AU for the Annex-B codecs and per-IVF-block for vp9
     * (frames are not self-delimiting in-band; the container carries
     * the boundaries). av1 streams are OBUs - one packet. */
    const bool annexb = std::strcmp(codec, "h264") == 0 ||
                        std::strcmp(codec, "hevc") == 0;
    const bool hevc = std::strcmp(codec, "hevc") == 0;
    const bool vp9 = std::strcmp(codec, "vp9") == 0;
    int64_t pts = 0;
    if (annexb) {
        for (const std::vector<uint8_t>& au :
             hevc ? split_annexb_aus_hevc(stream, len)
                  : split_annexb_aus(stream, len)) {
            ucodec_status st =
                dec->decode(au.data(), (int)au.size(), pts++, cb);
            if (st != UCODEC_OK) {
                if (::getenv("E5CVDbg"))
                    fprintf(stderr, "[cv] %s: decode au %lld st=%d "
                                    "err=%s\n",
                            engine_id, (long long)pts - 1, (int)st,
                            dec->last_error().c_str());
                return {};
            }
        }
    } else if (vp9) {
        /* vp9 corpus streams are IVF containers: frames are not
         * self-delimiting in-band, the container carries the
         * boundaries - feed per IVF block (the container AU shape,
         * identical input for both engines). */
        size_t off = 32;
        while (off + 12 <= len) {
            const uint32_t sz =
                static_cast<uint32_t>(stream[off]) |
                (static_cast<uint32_t>(stream[off + 1]) << 8) |
                (static_cast<uint32_t>(stream[off + 2]) << 16) |
                (static_cast<uint32_t>(stream[off + 3]) << 24);
            if (off + 12 + sz > len) break;
            ucodec_status st =
                dec->decode(stream + off + 12, static_cast<int>(sz),
                            pts++, cb);
            if (st != UCODEC_OK) {
                if (::getenv("E5CVDbg"))
                    fprintf(stderr, "[cv] %s: decode frame %lld st=%d "
                                    "err=%s\n",
                            engine_id, (long long)pts - 1, (int)st,
                            dec->last_error().c_str());
                return {};
            }
            off += 12 + sz;
        }
    } else {
        if (dec->decode(stream, static_cast<int>(len), pts, cb) != UCODEC_OK)
            return {};
    }
    if (::getenv("E5CVDbg"))
        fprintf(stderr, "[cv] %s: fed %d aus, %zu frames before flush\n",
                engine_id, (int)pts, sink.frames.size());
    if (dec->flush(cb) != UCODEC_OK) return {};
    if (::getenv("UCODEC_CV_PTS_DUMP")) {
        fprintf(stderr, "[pts:%s]", engine_id);
        for (const auto& fr : sink.frames)
            fprintf(stderr, " %lld", (long long)fr.pts);
        fprintf(stderr, "\n");
    }
    return sink.frames;
}

/* Debug aid: dump both streams when the bit-exact gate trips, for
 * offline decode comparison with an external decoder. */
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
    /* An empty side is a hard failure, never a skip: the software
     * engines are build dependencies (0.3.0) and the caller already
     * gated the hardware side, so "no packets" means the leg under
     * test broke. (The old skip hid a real engine bug behind a green
     * suite; TESTING.md: "不把 SKIP 当通过".) */
    ASSERT_FALSE(direct.empty())
        << shape << ": engine under test produced no packets";
    ASSERT_FALSE(ff.empty())
        << shape << ": reference engine produced no packets";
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
                           const std::vector<FrameSink::Frame>& ff,
                           const char* shape = "") {
    /* Same rule as compare_packets: a missing side is a failure of the
     * leg, not a skip. */
    ASSERT_FALSE(direct.empty())
        << shape << ": engine under test produced no frames";
    ASSERT_FALSE(ff.empty())
        << shape << ": reference engine produced no frames";
    ASSERT_EQ(direct.size(), ff.size())
        << shape << " frame count differs (direct=" << direct.size()
        << " ff=" << ff.size() << ")";
    for (size_t k = 0; k < direct.size(); ++k) {
        ASSERT_EQ(direct[k].width, ff[k].width) << "frame " << k;
        ASSERT_EQ(direct[k].height, ff[k].height) << "frame " << k;
        ASSERT_EQ(direct[k].pts, ff[k].pts)
            << shape << " pts differs at frame " << k;
        /* Row-wise pixel compare: linesizes may differ between engines.
         * Layout note (E5a): the direct VA decoder delivers NV12 (hw
         * surfaces), the software reference delivers YUV420P - the same
         * picture in different layouts. Compare luma rows directly and
         * the chroma de-interleaving NV12's UV rows against the planar
         * U/V. The 10-bit pair (E5d) is P010 (VA hw, 10 bits in the
         * high bits) vs YUV420P10 (sw, low bits) - the cross-format
         * branch shifts and de-interleaves. Equal formats take the
         * direct plane compare. */
        if (direct[k].format != ff[k].format) {
            const bool nv12_vs_420p =
                (direct[k].format == UCODEC_FMT_NV12 &&
                 ff[k].format == UCODEC_FMT_YUV420P) ||
                (direct[k].format == UCODEC_FMT_YUV420P &&
                 ff[k].format == UCODEC_FMT_NV12);
            const bool p010_vs_p10 =
                (direct[k].format == UCODEC_FMT_P010 &&
                 ff[k].format == UCODEC_FMT_YUV420P10) ||
                (direct[k].format == UCODEC_FMT_YUV420P10 &&
                 ff[k].format == UCODEC_FMT_P010);
            ASSERT_TRUE(nv12_vs_420p || p010_vs_p10)
                << "frame " << k << ": layout pair not comparable ("
                << direct[k].format << " vs " << ff[k].format << ")";
            if (p010_vs_p10) {
                const auto& p010 = direct[k].format == UCODEC_FMT_P010
                                       ? direct[k]
                                       : ff[k];
                const auto& p10 = direct[k].format == UCODEC_FMT_P010
                                      ? ff[k]
                                      : direct[k];
                auto sample = [](const FrameSink::Frame& fr, int plane,
                                 int row, int col) {
                    uint16_t v = 0;
                    std::memcpy(&v,
                                fr.planes[plane].data() +
                                    static_cast<size_t>(row) *
                                        fr.linesize[plane] +
                                    static_cast<size_t>(col) * 2,
                                sizeof(v));
                    return v;
                };
                for (int y = 0; y < p010.height; ++y)
                    for (int x = 0; x < p010.width; ++x)
                        ASSERT_EQ(sample(p010, 0, y, x) >> 6,
                                  sample(p10, 0, y, x))
                            << "luma differs at frame " << k << " row " << y
                            << " col " << x;
                for (int row = 0; row < p010.height / 2; ++row) {
                    for (int x = 0; x < p010.width / 2; ++x) {
                        /* P010 plane 1 interleaves U,V as 16-bit
                         * words; the planar reference separates them */
                        ASSERT_EQ(sample(p010, 1, row, 2 * x) >> 6,
                                  sample(p10, 1, row, x))
                            << "U differs at frame " << k << " row " << row
                            << " col " << x;
                        ASSERT_EQ(sample(p010, 1, row, 2 * x + 1) >> 6,
                                  sample(p10, 2, row, x))
                            << "V differs at frame " << k << " row " << row
                            << " col " << x;
                    }
                }
                continue;
            }
            const auto& nv = direct[k].format == UCODEC_FMT_NV12
                                 ? direct[k]
                                 : ff[k];
            const auto& pl = direct[k].format == UCODEC_FMT_NV12 ? ff[k]
                                                                 : direct[k];
            for (int y = 0; y < nv.height; ++y) {
                const uint8_t* a =
                    nv.planes[0].data() + static_cast<size_t>(y) * nv.linesize[0];
                const uint8_t* b =
                    pl.planes[0].data() + static_cast<size_t>(y) * pl.linesize[0];
                if (std::memcmp(a, b, static_cast<size_t>(nv.width)) == 0)
                    continue;
                int bad = 0, first = -1, worst = 0;
                for (int x = 0; x < nv.width; ++x) {
                    if (a[x] == b[x]) continue;
                    ++bad;
                    if (first < 0) first = x;
                    worst = std::max(worst, std::abs(int(a[x]) - int(b[x])));
                }
                ASSERT_EQ(0, bad) << "luma differs at frame " << k << " row "
                                  << y << " (" << bad << "/" << nv.width
                                  << " pixels, first col " << first
                                  << ", worst delta " << worst << ")";
            }
            for (int row = 0; row < nv.height / 2; ++row) {
                for (int x = 0; x < nv.width / 2; ++x) {
                    const uint8_t u = nv.planes[1].data()[static_cast<size_t>(
                        row * nv.linesize[1] + 2 * x)];
                    const uint8_t v = nv.planes[1].data()[static_cast<size_t>(
                        row * nv.linesize[1] + 2 * x + 1)];
                    const uint8_t eu = pl.planes[1].data()[static_cast<size_t>(
                        row * pl.linesize[1] + x)];
                    const uint8_t ev = pl.planes[2].data()[static_cast<size_t>(
                        row * pl.linesize[2] + x)];
                    ASSERT_EQ(eu, u) << "U differs at frame " << k << " row "
                                     << row << " col " << x;
                    ASSERT_EQ(ev, v) << "V differs at frame " << k << " row "
                                     << row << " col " << x;
                }
            }
            continue;
        }
        const int planes = ucodec_format_plane_count(direct[k].format);
        /* row bytes by layout: 8-bit luma = width, 16-bit luma = 2*width;
         * 8-bit chroma = width/2 planar or width interleaved, 16-bit
         * planar = width, 16-bit interleaved (P010) = 2*width */
        auto row_bytes = [](int fmt, int plane, int width) {
            if (fmt == UCODEC_FMT_P010) return width * 2;
            if (fmt == UCODEC_FMT_YUV420P10)
                return (plane == 0 ? width : width / 2) * 2;
            if (fmt == UCODEC_FMT_NV12 || fmt == UCODEC_FMT_NV16)
                return width;
            return plane == 0 ? width : width / 2;
        };
        for (int p = 0; p < planes && p < 4; ++p) {
            const int rows = (p == 0) ? direct[k].height : direct[k].height / 2;
            const int w = row_bytes(direct[k].format, p, direct[k].width);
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
