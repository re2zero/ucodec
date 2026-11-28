// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* E5a cross-validation: the direct VAAPI h264 decoder (va slot) vs
 * the direct OpenH264 software decoder on
 * identical input. Gate = pixel-exact NV12 + identical pts sequences
 * per corpus shape; plus a lossless encode->decode loop through the
 * public API and a DMABUF output leg. Self-skips on machines without
 * VAAPI h264 decode (same honest shape as the other crossvals). */
#include "crossval_util.h"

#include "parse/hevc_ps.h"
#include "corpus_gen.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <map>
#include <set>
#include <string>
#include <algorithm>
#include <utility>
#include <vector>

using namespace ucodec_test;
using namespace ucodec_crossval;

namespace {

/* Corpus shapes (x264 API via corpus_gen.h, machine-adaptive): covers
 * POC type 0 (B frames) and type 2, CABAC/CAVLC, multi-slice, ref=4,
 * cropped (non-MB-aligned) height. */
struct CorpusShape {
    const char* name;
    const char* x264_params;
    const char* size;
    int frames;
};

const CorpusShape kCorpus[] = {
    {"default", "", "320x240", 40},
    {"no_b", "bframes=0", "320x240", 32},
    {"cavlc", "cabac=0", "320x240", 32},
    {"ref4_b3", "ref=4:bframes=3", "352x288", 40},
    {"slices4", "slices=4", "320x240", 32},
    {"crop_h", "", "320x200", 24},
};

std::vector<uint8_t> read_file(const std::string& path) {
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

std::vector<std::string> list_dir(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent* de = ::readdir(d)) {
        std::string n = de->d_name;
        if (n.size() > 2 && n[0] != '.') out.push_back(dir + "/" + n);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

/* Engine run with the terminal status surfaced: UNSUPPORTED is the
 * session gate's honest refusal, everything else that leaves no frames
 * is a host bug (the 5.13 flip-test convention). */
struct EngineRun {
    std::vector<FrameSink::Frame> frames;
    ucodec_status status = UCODEC_OK;
    std::string err;
};

EngineRun decode_engine_status(const char* engine_id, const char* codec,
                               const std::vector<uint8_t>& stream) {
    EngineRun r;
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed) {
        r.status = UCODEC_ERR_UNSUPPORTED;
        r.err = "engine missing";
        return r;
    }
    ucodec::DecConfig cfg;
    cfg.codec = codec;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    if (!dec) {
        r.status = UCODEC_ERR_UNSUPPORTED;
        r.err = "create failed: " + reason;
        return r;
    }
    FrameSink sink;
    ucodec::FrameCb cb{};
    cb.ram = FrameSink::cb;
    cb.user = &sink;
    int64_t pts = 0;
    const bool hevc = std::strcmp(codec, "hevc") == 0;
    for (const std::vector<uint8_t>& au :
         hevc ? split_annexb_aus_hevc(stream.data(), stream.size())
              : split_annexb_aus(stream.data(), stream.size())) {
        const ucodec_status st =
            dec->decode(au.data(), static_cast<int>(au.size()), pts++, cb);
        if (st != UCODEC_OK) {
            r.status = st;
            r.err = dec->last_error();
            break;
        }
    }
    if (r.status == UCODEC_OK) dec->flush(cb);
    r.frames = std::move(sink.frames);
    return r;
}

/* First SPS shape of a HEVC conformance stream (the E5d Main10
 * discovery: the vector names are not the authority, the bitstream
 * is). */
struct HevcShape {
    bool parsed = false;
    int profile = -1;
    int depth = 0;
    int chroma = 0;
    int chroma_bits = 0;
    int prog = 0, interlaced = 0, separate_planes = 0;
    int range_ext = 0, ml_ext = 0, d3_ext = 0, scc_ext = 0;
};

HevcShape scan_hevc_shape(const std::vector<uint8_t>& stream) {
    HevcShape out;
    ucodec::parse::HevcParamSets ps;
    for (const AnnexbView& v : split_annexb(stream.data(), stream.size())) {
        const size_t sc = static_cast<size_t>(v.data - stream.data());
        size_t h = sc;
        while (h < stream.size() && stream[h] == 0) ++h;
        ++h; /* the 0x01 */
        if (h + 2 > stream.size() || v.size < 2) continue;
        const int nal_type = (stream[h] >> 1) & 0x3f;
        /* SPS validation needs the VPS in the same store (FFmpeg
         * shape) - feed both in stream order */
        if (nal_type != 32 && nal_type != 33) continue;
        const int payload = static_cast<int>(v.size - (h + 2 - sc));
        if (payload <= 0) continue;
        std::vector<uint8_t> scratch;
        const uint8_t* rbsp = ucodec::parse::unescape_rbsp(
            stream.data() + h + 2, payload, &scratch);
        const int rbsp_size = rbsp == scratch.data()
                                  ? static_cast<int>(scratch.size())
                                  : payload;
        ucodec::parse::BitReader rb(rbsp, rbsp_size);
        if (nal_type == 32) {
            ps.put_vps(&rb);
            continue;
        }
        if (!ps.put_sps(&rb)) continue;
        for (int id = 0; id < 16; ++id) {
            const ucodec::parse::HevcSps* sps = ps.sps(id);
            if (!sps) continue;
            out.parsed = true;
            out.profile = sps->ptl.profile_idc;
            out.depth = sps->bit_depth;
            out.chroma = sps->chroma_format_idc;
            out.chroma_bits = sps->bit_depth_chroma;
            out.prog = sps->ptl.progressive_source_flag;
            out.interlaced = sps->ptl.interlaced_source_flag;
            out.separate_planes = sps->separate_colour_plane_flag;
            out.range_ext = sps->sps_range_extension_flag;
            out.ml_ext = sps->sps_multilayer_extension_flag;
            out.d3_ext = sps->sps_3d_extension_flag;
            out.scc_ext = sps->sps_scc_extension_flag;
            break;
        }
        if (out.parsed) break;
    }
    return out;
}

/* Build the corpus once per process; empty when x264 encoding fails. */
const std::string& corpus_dir() {
    static const std::string dir = [] {
        char tmp[] = "/tmp/uc-e5-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        ucodec_corpus::register_temp_dir(d);
        for (const CorpusShape& shape : kCorpus) {
            int w = 0, h = 0;
            if (!ucodec_corpus::parse_size(shape.size, &w, &h))
                return std::string();
            const std::string params = shape.x264_params[0]
                                           ? std::string(shape.x264_params)
                                           : std::string("bframes=3:ref=2");
            if (!ucodec_corpus::encode_x264(
                    d + "/" + shape.name + ".h264", w, h, shape.frames,
                    params)) {
                fprintf(stderr, "[corpus] encode failed: %s (%s)\n",
                        shape.name, params.c_str());
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

bool va_h264_available() {
    ucodec_probe_result probe{};
    if (ucodec_probe(&probe) != UCODEC_OK) return false;
    for (int i = 0; i < probe.n_codec_caps; ++i) {
        if (std::strcmp(probe.codec_caps[i].codec, "h264") == 0)
            return probe.codec_caps[i].vaapi_dec == 1;
    }
    return false;
}

bool va_hevc_available() {
    ucodec_probe_result probe{};
    if (ucodec_probe(&probe) != UCODEC_OK) return false;
    for (int i = 0; i < probe.n_codec_caps; ++i) {
        if (std::strcmp(probe.codec_caps[i].codec, "hevc") == 0)
            return probe.codec_caps[i].vaapi_dec == 1;
    }
    return false;
}

/* E5b hevc corpus (x265): a shape matrix of the x265 wrappers the
 * fleet encodes with, including wpp=0 (its inverse exercises entry
 * points) and crop/non-MB-aligned heights. */
struct HevcCorpusShape {
    const char* name;
    const char* x265_params;
    const char* size;
    int frames;
};

const HevcCorpusShape kHevcCorpus[] = {
    {"default", "", "320x240", 40},
    {"no_b", "bframes=0", "320x240", 32},
    {"b4_ref4", "bframes=4:ref=4", "352x288", 40},
    {"sao_off", "sao=0", "320x240", 32},
    {"wpp_off", "wpp=0", "320x240", 32},
    {"crop_h", "", "320x200", 24},
};

const std::string& hevc_corpus_dir() {
    static const std::string dir = [] {
        char tmp[] = "/tmp/uc-e5b-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        ucodec_corpus::register_temp_dir(d);
        for (const HevcCorpusShape& shape : kHevcCorpus) {
            int w = 0, h = 0;
            if (!ucodec_corpus::parse_size(shape.size, &w, &h))
                return std::string();
            /* b-pyramid=0: keep the crossval corpus on its long-verified
             * non-pyramid shape. 0.3.2 root-caused the historical last
             * frame loss to ucodec's double release at EOS (not to
             * pyramid coding); decoder_ram covers B-pyramid streams
             * frame-exact, and the direct VAAPI decoder still covers
             * pyramid streams via the hardware legs. */
            const std::string params =
                shape.x265_params[0]
                    ? std::string("keyint=16:min-keyint=16:b-pyramid=0:") +
                          shape.x265_params
                    : std::string("keyint=16:min-keyint=16:b-pyramid=0");
            if (!ucodec_corpus::encode_x265(
                    d + "/" + shape.name + ".hevc", w, h, shape.frames,
                    params)) {
                fprintf(stderr, "[corpus] x265 encode failed: %s\n",
                        shape.name);
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

/* E5d 10-bit hevc corpus: the Main10 face of the same x265 shape
 * matrix (10-bit source -> libx265 picks Main 10). The direct decoder
 * must deliver P010 and cross-check against the software decoder's
 * yuv420p10le. */
const HevcCorpusShape kHevc10Corpus[] = {
    {"main10_default", "", "320x240", 32},
    {"main10_b4_ref4", "bframes=4:ref=4", "352x288", 32},
    {"main10_wpp_off", "wpp=0", "320x240", 24},
    {"main10_crop_h", "", "320x200", 20},
};

const std::string& hevc10_corpus_dir() {
    static const std::string dir = [] {
        char tmp[] = "/tmp/uc-e5d-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) return std::string();
        const std::string d = tmp;
        ucodec_corpus::register_temp_dir(d);
        for (const HevcCorpusShape& shape : kHevc10Corpus) {
            int w = 0, h = 0;
            if (!ucodec_corpus::parse_size(shape.size, &w, &h))
                return std::string();
            const std::string params =
                shape.x265_params[0]
                    ? std::string("keyint=16:min-keyint=16:b-pyramid=0:") +
                          shape.x265_params
                    : std::string("keyint=16:min-keyint=16:b-pyramid=0");
            if (!ucodec_corpus::encode_x265(
                    d + "/" + shape.name + ".hevc", w, h, shape.frames,
                    params, 10)) {
                fprintf(stderr, "[corpus] x265 10-bit encode failed: %s\n",
                        shape.name);
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

/* E5c vp9 corpus (libvpx API via corpus_gen.h): the fleet's encode
 * surface - default lag=0, the alt-ref shape (invisible frames +
 * show_existing display), two tile columns, lossless, error-resilient
 * (frame-parallel), and a non-mod-64 frame size. IVF containers: frames are
 * not self-delimiting in-band, the container carries the boundaries
 * (the crossval feeds per-block - identical input both sides). */
struct Vp9CorpusShape {
    const char* name;
    const char* vpx_params;
    const char* size;
    int frames;
};

const Vp9CorpusShape kVp9Corpus[] = {
    {"default", "g=16", "320x240", 24},
    /* passes=2 is what makes this an alt-ref stream at all: libvpx
     * emits auto-alt-ref (invisible ARF subframes, two subframes per
     * superframe) only on the last pass - one-pass lag=15 measured 0
     * hidden frames (TD-14) */
    {"altref", "g=30:lag-in-frames=15:passes=2", "320x240", 40},
    {"tiles2", "g=16:tile-columns=2", "512x240", 24},
    {"lossless", "g=16:lossless=1", "320x240", 16},
    {"er", "g=16:error-resilient=1", "320x240", 16},
    {"odd_size", "g=16", "322x200", 16},
};

const std::string& vp9_corpus_dir() {
    static const std::string dir = [] {
        char tmp[] = "/tmp/uc-e5c-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        ucodec_corpus::register_temp_dir(d);
        for (const Vp9CorpusShape& shape : kVp9Corpus) {
            int w = 0, h = 0;
            if (!ucodec_corpus::parse_size(shape.size, &w, &h))
                return std::string();
            if (!ucodec_corpus::encode_vp9_ivf(
                    d + "/" + shape.name + ".ivf", w, h, shape.frames,
                    shape.vpx_params)) {
                fprintf(stderr, "[corpus] vpx encode failed: %s\n",
                        shape.name);
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

/* E5d vp9 Profile2 corpus: 10-bit 4:2:0 shapes (default / alt-ref /
 * tiles). libvpx signals profile 2 for yuv420p10le input. */
const Vp9CorpusShape kVp9P2Corpus[] = {
    {"p2_default", "g=16", "320x240", 24},
    {"p2_altref", "g=30:lag-in-frames=15", "320x240", 32},
    {"p2_tiles2", "g=16:tile-columns=2", "512x240", 24},
};

const std::string& vp9_p2_corpus_dir() {
    static const std::string dir = [] {
        char tmp[] = "/tmp/uc-e5d-vp9-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) return std::string();
        const std::string d = tmp;
        ucodec_corpus::register_temp_dir(d);
        for (const Vp9CorpusShape& shape : kVp9P2Corpus) {
            int w = 0, h = 0;
            if (!ucodec_corpus::parse_size(shape.size, &w, &h))
                return std::string();
            if (!ucodec_corpus::encode_vp9_ivf(
                    d + "/" + shape.name + ".ivf", w, h, shape.frames,
                    shape.vpx_params, true)) {
                fprintf(stderr, "[corpus] vpx profile2 encode failed: %s\n",
                        shape.name);
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

bool va_vp9_available() {
    ucodec_probe_result probe{};
    if (ucodec_probe(&probe) != UCODEC_OK) return false;
    for (int i = 0; i < probe.n_codec_caps; ++i) {
        if (std::strcmp(probe.codec_caps[i].codec, "vp9") == 0)
            return probe.codec_caps[i].vaapi_dec == 1;
    }
    return false;
}

} // namespace

/* ---- E5c: vp9 legs (va slot vs vpx-vp9 software decode) ------------ */

TEST(VaDirectCrossvalVp9, DecodePixelExactVsSoftware) {
    if (!va_vp9_available())
        UC_SKIP_NO_HW("va", "no VAAPI vp9 decode on this machine");
    if (vp9_corpus_dir().empty()) GTEST_SKIP() << "corpus encode unavailable";

    for (const Vp9CorpusShape& shape : kVp9Corpus) {
        const std::vector<uint8_t> stream =
            read_file(vp9_corpus_dir() + "/" + shape.name + ".ivf");
        ASSERT_FALSE(stream.empty()) << shape.name;
        const auto direct = decode_with("va", "vp9", stream.data(),
                                        static_cast<unsigned>(stream.size()));
        /* the 2-pass altref stream rides [invisible ARF, visible frame]
         * superframes: one delivery per block, hidden frames never
         * surface (TD-14/P0-3b) */
        if (std::strcmp(shape.name, "altref") == 0) {
            ASSERT_EQ(static_cast<size_t>(shape.frames), direct.size())
                << "altref: one display per block, hidden ARFs suppressed";
        }
        compare_frames(direct,
                       decode_with("vpx-vp9", "vp9", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossvalVp9, PublicApiRoundtrip) {
    if (!va_vp9_available())
        UC_SKIP_NO_HW("va", "no VAAPI vp9 decode on this machine");

    constexpr int kFrames = 24;
    constexpr int kWidth = 320, kHeight = 240;

    /* Encode through the public API: the va slot rides the direct vp9
     * encoder on VCE machines and libvpx SW elsewhere; low_latency keeps
     * the stream invisible-frame-free (one packet per frame, RA
     * shape). */
    ucodec_enc_config ec{};
    ec.codec = "vp9";
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(ucodec_encoder_create(&ec, &enc), UCODEC_OK);
    ASSERT_NE(enc, nullptr);

    PacketSink encoded;
    YuvFrame src;
    src.alloc(kWidth, kHeight);
    for (int i = 0; i < kFrames; ++i) {
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(ucodec_encoder_encode_ram(enc, &src.frame, PacketSink::cb,
                                            &encoded),
                  UCODEC_OK);
    }
    ASSERT_EQ(ucodec_encoder_flush(enc, PacketSink::cb, &encoded), UCODEC_OK);
    ucodec_encoder_destroy(enc);
    ASSERT_FALSE(encoded.packets.empty());

    /* Decode through the public API: the va slot must ride the direct
     * vp9 decoder (SW fallback denied). vp9 frames are not
     * self-delimiting in-band, so the feed unit is the encoder's packet
     * boundary - the low-latency producer emits one visible frame per
     * packet (a superframe shape would trip this count gate, not be
     * silently mis-split). */
    ucodec_dec_config dc{};
    dc.codec = "vp9";
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0;
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(ucodec_decoder_create(&dc, &dec), UCODEC_OK);
    ASSERT_NE(dec, nullptr);
    ASSERT_EQ(ucodec_decoder_get_path(dec), UCODEC_PATH_VAAPI)
        << "decode must ride va";

    FrameSink sink;
    ucodec_decoder_set_ram_cb(
        dec, [](const ucodec_frame* f, void* user) { FrameSink::cb(f, user); },
        &sink);
    for (const Packet& p : encoded.packets) {
        ASSERT_EQ(ucodec_decoder_decode(dec, p.bytes.data(),
                                        static_cast<int>(p.bytes.size()),
                                        p.pts),
                  UCODEC_OK);
    }
    ASSERT_EQ(ucodec_decoder_flush(dec), UCODEC_OK);
    ucodec_decoder_destroy(dec);

    ASSERT_EQ(sink.frames.size(), encoded.packets.size())
        << "one visible frame per low-latency packet";
    for (size_t k = 0; k < sink.frames.size(); ++k) {
        const FrameSink::Frame& f = sink.frames[k];
        EXPECT_EQ(f.width, kWidth) << "frame " << k;
        EXPECT_EQ(f.height, kHeight) << "frame " << k;
        EXPECT_EQ(f.format, UCODEC_FMT_NV12) << "frame " << k;
        EXPECT_EQ(f.pts, encoded.packets[k].pts) << "frame " << k;
        if (k > 0) {
            EXPECT_GT(f.pts, sink.frames[k - 1].pts) << "frame " << k;
        }
        /* the corpus fill starts at 0x40: a zeroed staging buffer would
         * pass a frame count while delivering nothing */
        bool nonzero = false;
        for (uint8_t b : f.planes[0]) nonzero = nonzero || b != 0;
        EXPECT_TRUE(nonzero) << "frame " << k << ": luma is all zero";
    }
}

TEST(VaDirectCrossvalVp9, DmabufOutputLeg) {
    if (!va_vp9_available())
        UC_SKIP_NO_HW("va", "no VAAPI vp9 decode on this machine");
    const std::string& dir = vp9_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "corpus encode unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/default.ivf");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "vp9";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    ASSERT_NE(dec, nullptr) << reason;

    struct DmabufSink {
        int frames = 0;
        int last_planes = 0;
        int last_w = 0;
        int last_h = 0;
    } sink;
    ucodec::FrameCb cb{};
    cb.dmabuf = [](const ucodec_dmabuf_frame* f, void* user) {
        auto* s = static_cast<DmabufSink*>(user);
        ++s->frames;
        s->last_planes = f->plane_count;
        s->last_w = f->width;
        s->last_h = f->height;
        EXPECT_GE(f->fd[0], 0);
    };
    cb.user = &sink;
    int64_t pts = 0;
    /* per IVF block (the container AU shape) */
    size_t off = 32;
    while (off + 12 <= stream.size()) {
        const uint32_t sz =
            static_cast<uint32_t>(stream[off]) |
            (static_cast<uint32_t>(stream[off + 1]) << 8) |
            (static_cast<uint32_t>(stream[off + 2]) << 16) |
            (static_cast<uint32_t>(stream[off + 3]) << 24);
        if (off + 12 + sz > stream.size()) break;
        ASSERT_EQ(dec->decode(stream.data() + off + 12,
                              static_cast<int>(sz), pts++, cb),
                  UCODEC_OK);
        off += 12 + sz;
    }
    ASSERT_EQ(dec->flush(cb), UCODEC_OK);
    dec.reset();
    EXPECT_EQ(sink.frames, 24) << "dmabuf frames delivered";
    EXPECT_EQ(sink.last_planes, 2); /* NV12 flatten */
    EXPECT_EQ(sink.last_w, 320);
    EXPECT_EQ(sink.last_h, 240);
}

/* E5d: VP9 Profile2 10-bit - direct P010 vs the software decoder's
 * yuv420p10le, plus the dmabuf face (DRM_FORMAT_P010). */
TEST(VaDirectCrossvalVp9P2, DecodePixelExactVsSoftware) {
    if (!va_vp9_available())
        UC_SKIP_NO_HW("va", "no VAAPI vp9 decode on this machine");
    if (vp9_p2_corpus_dir().empty())
        GTEST_SKIP() << "libvpx 10-bit encode unavailable";

    for (const Vp9CorpusShape& shape : kVp9P2Corpus) {
        const std::vector<uint8_t> stream =
            read_file(vp9_p2_corpus_dir() + "/" + shape.name + ".ivf");
        ASSERT_FALSE(stream.empty()) << shape.name;
        const auto direct = decode_with("va", "vp9", stream.data(),
                                        static_cast<unsigned>(
                                            stream.size()));
        ASSERT_FALSE(direct.empty()) << shape.name << ": direct no frames";
        EXPECT_EQ(direct[0].format, UCODEC_FMT_P010)
            << shape.name << ": direct delivery face";
        compare_frames(direct,
                       decode_with("vpx-vp9", "vp9", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossvalVp9P2, DmabufOutputLeg) {
    if (!va_vp9_available())
        UC_SKIP_NO_HW("va", "no VAAPI vp9 decode on this machine");
    const std::string& dir = vp9_p2_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "libvpx 10-bit encode unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/p2_default.ivf");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "vp9";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    ASSERT_NE(dec, nullptr) << reason;

    struct DmabufSink {
        int frames = 0;
        int last_planes = 0;
        int last_fmt = 0;
        int last_w = 0;
        int last_h = 0;
    } sink;
    ucodec::FrameCb cb{};
    cb.dmabuf = [](const ucodec_dmabuf_frame* f, void* user) {
        auto* s = static_cast<DmabufSink*>(user);
        ++s->frames;
        s->last_planes = f->plane_count;
        s->last_fmt = f->drm_format;
        s->last_w = f->width;
        s->last_h = f->height;
        EXPECT_GE(f->fd[0], 0);
    };
    cb.user = &sink;
    int64_t pts = 0;
    size_t off = 32; /* IVF file header */
    while (off + 12 <= stream.size()) {
        const uint32_t sz =
            static_cast<uint32_t>(stream[off]) |
            (static_cast<uint32_t>(stream[off + 1]) << 8) |
            (static_cast<uint32_t>(stream[off + 2]) << 16) |
            (static_cast<uint32_t>(stream[off + 3]) << 24);
        if (off + 12 + sz > stream.size()) break;
        ASSERT_EQ(dec->decode(stream.data() + off + 12,
                              static_cast<int>(sz), pts++, cb),
                  UCODEC_OK);
        off += 12 + sz;
    }
    ASSERT_EQ(dec->flush(cb), UCODEC_OK);
    dec.reset();
    EXPECT_EQ(sink.frames, 24) << "dmabuf frames delivered";
    EXPECT_EQ(sink.last_planes, 2);        /* P010 flatten */
    EXPECT_EQ(sink.last_fmt, 0x30313050);  /* DRM_FORMAT_P010 */
    EXPECT_EQ(sink.last_w, 320);
    EXPECT_EQ(sink.last_h, 240);
}

/* E5d conformance: the staged webm profile2 10-bit vector
 * (vp92-2-20-10bit-yuv420) decodes direct into P010 and matches the
 * software decoder - the real-hw gate the host layer cannot give. */
TEST(VaDirectCrossvalVp9P2, ConformanceProfile2Vector) {
    const char* dir = ::getenv("UCODEC_VP9_CONFORMANCE_DIR");
    if (!dir || !*dir) GTEST_SKIP() << "conformance vectors not staged";
    if (!va_vp9_available())
        UC_SKIP_NO_HW("va", "no VAAPI vp9 decode on this machine");
    const std::string path =
        std::string(dir) + "/vp92-2-20-10bit-yuv420.ivf";
    const std::vector<uint8_t> stream = read_file(path);
    if (stream.empty()) GTEST_SKIP() << "vector not staged: " << path;
    const auto direct = decode_with("va", "vp9", stream.data(),
                                    static_cast<unsigned>(stream.size()));
    ASSERT_FALSE(direct.empty()) << "direct no frames";
    EXPECT_EQ(direct[0].format, UCODEC_FMT_P010) << "direct delivery face";
    compare_frames(direct,
                   decode_with("vpx-vp9", "vp9", stream.data(),
                               static_cast<unsigned>(stream.size())),
                   "vp92-2-20-10bit-yuv420");
}

/* TD-14/P0-3b: the libvpx conformance shapes with hidden frames and
 * show_existing_frame re-displays. Each block displays exactly one
 * frame, so the display sequence is the block order 0..n-1; both
 * engines must agree on pixels too (the show_existing frame shows the
 * held slot's picture, which is where a wrong slot mapping would show
 * up). The audit's "reuse the held slot's pts" rule measures
 * 0 1 1 3 3 3 6 6 7 9 10 9 10 on vp90-2-10 - the tail walks
 * backwards, hence the display-time rule in the engines. */
TEST(VaDirectCrossvalVp9, ShowExistingConformancePts) {
    const char* dir = ::getenv("UCODEC_VP9_CONFORMANCE_DIR");
    if (!dir || !*dir) GTEST_SKIP() << "conformance vectors not staged";
    if (!va_vp9_available())
        UC_SKIP_NO_HW("va", "no VAAPI vp9 decode on this machine");
    struct Vector {
        const char* name;
        size_t frames;
    };
    static const Vector kVecs[] = {
        {"vp90-2-10-show-existing-frame.ivf", 13},
        {"vp90-2-10-show-existing-frame2.ivf", 16},
        {"vp90-2-16-intra-only.ivf", 7},
    };
    for (const Vector& v : kVecs) {
        const std::string path = std::string(dir) + "/" + v.name;
        const std::vector<uint8_t> stream = read_file(path);
        if (stream.empty()) {
            fprintf(stderr, "[vp9] vector not staged: %s\n", path.c_str());
            continue;
        }
        const auto direct = decode_with("va", "vp9", stream.data(),
                                        static_cast<unsigned>(stream.size()));
        const auto sw = decode_with("vpx-vp9", "vp9", stream.data(),
                                    static_cast<unsigned>(stream.size()));
        ASSERT_EQ(v.frames, direct.size()) << v.name << " direct frames";
        ASSERT_EQ(v.frames, sw.size()) << v.name << " sw frames";
        for (size_t k = 0; k < direct.size(); ++k)
            EXPECT_EQ(static_cast<int64_t>(k), direct[k].pts)
                << v.name << " display pts at frame " << k;
        compare_frames(direct, sw, v.name);
    }
}

TEST(VaDirectCrossvalHevc, DecodePixelExactVsSoftware) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");
    if (hevc_corpus_dir().empty()) GTEST_SKIP() << "corpus encode unavailable";

    for (const HevcCorpusShape& shape : kHevcCorpus) {
        const std::vector<uint8_t> stream =
            read_file(hevc_corpus_dir() + "/" + shape.name + ".hevc");
        ASSERT_FALSE(stream.empty()) << shape.name;
        compare_frames(decode_with("va", "hevc", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       decode_with("de265", "hevc", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

/* E5d: the Main10 face - direct P010 delivery vs the software
 * decoder's yuv420p10le (the cross-format branch of compare_frames). */
TEST(VaDirectCrossvalHevc10, DecodePixelExactVsSoftware) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");
    if (hevc10_corpus_dir().empty())
        GTEST_SKIP() << "x265 10-bit encode unavailable";

    for (const HevcCorpusShape& shape : kHevc10Corpus) {
        const std::vector<uint8_t> stream =
            read_file(hevc10_corpus_dir() + "/" + shape.name + ".hevc");
        ASSERT_FALSE(stream.empty()) << shape.name;
        const auto direct = decode_with("va", "hevc", stream.data(),
                                        static_cast<unsigned>(
                                            stream.size()));
        ASSERT_FALSE(direct.empty()) << shape.name << ": direct no frames";
        /* the direct delivery face is P010 (not a planar mirror) */
        EXPECT_EQ(direct[0].format == UCODEC_FMT_P010 ||
                      direct[0].format == UCODEC_FMT_NV12,
                  true)
            << shape.name << ": unexpected format " << direct[0].format;
        compare_frames(direct,
                       decode_with("de265", "hevc", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossvalHevc10, DmabufOutputLeg) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");
    const std::string& dir = hevc10_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "x265 10-bit encode unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/main10_default.hevc");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "hevc";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    ASSERT_NE(dec, nullptr) << reason;

    struct DmabufSink {
        int frames = 0;
        int last_planes = 0;
        int last_fmt = 0;
        int last_w = 0;
        int last_h = 0;
    } sink;
    ucodec::FrameCb cb{};
    cb.dmabuf = [](const ucodec_dmabuf_frame* f, void* user) {
        auto* s = static_cast<DmabufSink*>(user);
        ++s->frames;
        s->last_planes = f->plane_count;
        s->last_fmt = f->drm_format;
        s->last_w = f->width;
        s->last_h = f->height;
        EXPECT_GE(f->fd[0], 0);
    };
    cb.user = &sink;
    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         split_annexb_aus_hevc(stream.data(), stream.size()))
        ASSERT_EQ(dec->decode(au.data(), (int)au.size(), pts++, cb),
                  UCODEC_OK);
    ASSERT_EQ(dec->flush(cb), UCODEC_OK);
    dec.reset();
    EXPECT_EQ(sink.frames, 32) << "dmabuf frames delivered";
    EXPECT_EQ(sink.last_planes, 2);           /* P010 flatten */
    EXPECT_EQ(sink.last_fmt, 0x30313050);     /* DRM_FORMAT_P010 */
    EXPECT_EQ(sink.last_w, 320);
    EXPECT_EQ(sink.last_h, 240);
}

/* The 5.13 contract-flip vectors (conformance): temporal sub-layer
 * PTLs (max_sub_layers > 1) and the no-op-payload PPS multilayer
 * extension (PS_A_VIDYO_3 - FFmpeg keeps the truncated extension with
 * a warning). Gate: pixel-exact vs the de265 software reference on the real
 * machine; a session-gate UNSUPPORTED (gate-unsupported) is reported
 * honestly; any other decode failure is a host bug and fails. */
TEST(VaDirectCrossvalHevc, ConformanceFlipVectors) {
    const char* dir = ::getenv("UCODEC_HEVC_CONFORMANCE_DIR");
    if (!dir || !*dir)
        GTEST_SKIP() << "conformance vectors not staged";
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");

    static const char* kFlipVectors[] = {
        "PS_A_VIDYO_3.bit",
        "BUMPING_A_ericsson_1.bit",  "NUT_A_ericsson_4.bit",
        "NUT_A_ericsson_5.bit",      "RPS_C_ericsson_4.bit",
        "RPS_C_ericsson_5.bit",      "RPS_D_ericsson_5.bit",
        "RPS_D_ericsson_6.bit",      "SLPPLP_A_VIDYO_1.bit",
        "SLPPLP_A_VIDYO_2.bit",      "TSCL_A_VIDYO_5.bit",
        "TSCL_B_VIDYO_4.bit",        "VPSID_A_VIDYO_1.bit",
        "VPSID_A_VIDYO_2.bit",
    };

    /* decode_with with the terminal decode status surfaced: UNSUPPORTED
     * = session-gate refusal (honest), anything else that leaves no
     * frames = host bug. */
    struct RunResult {
        std::vector<FrameSink::Frame> frames;
        ucodec_status status;
        std::string err;
    };
    auto decode_status = [&](const char* engine_id,
                             const std::vector<uint8_t>& stream) {
        RunResult r{ {}, UCODEC_OK, "" };
        const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
        ucodec::DecConfig cfg;
        cfg.codec = "hevc";
        std::string reason;
        auto dec = ed->create_decoder(ed->id, cfg,
                                      ucodec::probe_cached(), &reason, nullptr);
        if (!dec) {
            r.status = UCODEC_ERR_UNSUPPORTED;
            r.err = "create failed: " + reason;
            return r;
        }
        FrameSink sink;
        ucodec::FrameCb cb{};
        cb.ram = FrameSink::cb;
        cb.user = &sink;
        int64_t pts = 0;
        r.status = UCODEC_OK;
        for (const std::vector<uint8_t>& au :
             split_annexb_aus_hevc(stream.data(),
                                   static_cast<unsigned>(stream.size()))) {
            const ucodec_status st =
                dec->decode(au.data(), static_cast<int>(au.size()), pts++,
                            cb);
            if (st != UCODEC_OK) {
                r.status = st;
                r.err = dec->last_error();
                break;
            }
        }
        if (r.status == UCODEC_OK) dec->flush(cb);
        r.frames = std::move(sink.frames);
        if (::getenv("UCODEC_CV_PTS_DUMP")) {
            fprintf(stderr, "[pts:va-direct]");
            for (const FrameSink::Frame& f : r.frames)
                fprintf(stderr, " %lld", (long long)f.pts);
            fprintf(stderr, "\n");
        }
        return r;
    };

    int compared = 0, gate_unsupported = 0;
    for (const char* name : kFlipVectors) {
        const std::vector<uint8_t> stream =
            read_file(std::string(dir) + "/" + name);
        ASSERT_FALSE(stream.empty()) << name;
        const auto ref =
            decode_with("de265", "hevc", stream.data(),
                        static_cast<unsigned>(stream.size()));
        const auto direct = decode_status("va", stream);
        if (direct.status == UCODEC_ERR_UNSUPPORTED) {
            /* the session gate declined it (PPS extension payload) - honest refusal, report */
            ++gate_unsupported;
            printf("[==     ] %s: gate-unsupported (%s)\n", name,
                   direct.err.c_str());
            continue;
        }
        ASSERT_EQ(direct.status, UCODEC_OK)
            << name << ": direct decode failed: " << direct.err;
        ASSERT_FALSE(ref.empty()) << name << ": reference produced no frames";
        /* BUMPING_A_ericsson_1 is the pic_output_flag vector: libde265
         * 1.0.16 ignores the flag and returns all 66 decoded pictures,
         * while the direct DPB outputs the 49 flagged for output -
         * FFmpeg's native HEVC decoder also returns 49 (arbitrated
         * 2026-11-24, ffprobe -count_frames). Pin the conformant count
         * and compare picture-by-picture by pts (the AU index, which
         * both engines carry), not by list position. */
        if (std::strcmp(name, "BUMPING_A_ericsson_1.bit") == 0) {
            ASSERT_EQ(direct.frames.size(), 49u)
                << name << ": output pictures (pic_output_flag=1)";
            for (const FrameSink::Frame& f : direct.frames) {
                const FrameSink::Frame* match = nullptr;
                for (const FrameSink::Frame& cand : ref)
                    if (cand.pts == f.pts) { match = &cand; break; }
                ASSERT_NE(nullptr, match)
                    << name << ": reference has no picture at pts " << f.pts;
                compare_frames(std::vector<FrameSink::Frame>{f},
                               std::vector<FrameSink::Frame>{*match}, name);
            }
            ++compared;
            printf("[==     ] %s: direct %zu/%zu frames pixel-exact "
                   "(pic_output_flag)\n", name, direct.frames.size(),
                   ref.size());
            continue;
        }
        compare_frames(direct.frames, ref, name);
        ++compared;
        printf("[==     ] %s: direct %zu frames pixel-exact\n", name,
               direct.frames.size());
    }
    printf("[==     ] flip vectors: compared=%d gate_unsupported=%d\n",
           compared, gate_unsupported);
}

/* E5d conformance gate: every Main 10-profile vector in the staged set
 * (profile_idc 2, discovered from the SPS - the fleet set carries 15,
 * 11 of them 10-bit) decodes direct and matches the software decoder.
 * The 10-bit leg crosses P010 against yuv420p10le; the 8-bit Main10
 * declarations cross NV12 against YUV420P like the base vectors. */
TEST(VaDirectCrossvalHevc, ConformanceMain10Vectors) {
    const char* dir = ::getenv("UCODEC_HEVC_CONFORMANCE_DIR");
    if (!dir || !*dir) GTEST_SKIP() << "conformance vectors not staged";
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");

    const std::vector<std::string> files = list_dir(dir);
    ASSERT_FALSE(files.empty()) << dir;
    int main10 = 0, depth10 = 0, compared = 0, gate_unsupported = 0;
    int ref_missing = 0, failed = 0;
    std::string failed_names;
    for (const std::string& path : files) {
        const std::vector<uint8_t> stream = read_file(path);
        if (stream.empty()) continue;
        const std::string name = path.substr(path.find_last_of('/') + 1);
        const HevcShape shape = scan_hevc_shape(stream);
        if (!shape.parsed || shape.profile != 2) continue;
        ++main10;
        if (shape.depth == 10) ++depth10;
        const auto ref = decode_with("de265", "hevc", stream.data(),
                                     static_cast<unsigned>(stream.size()));
        const EngineRun direct =
            decode_engine_status("va", "hevc", stream);
        if (direct.status == UCODEC_ERR_UNSUPPORTED) {
            ++gate_unsupported;
            printf("[==     ] %s: gate-unsupported (%s) [prof=%d dep=%d "
                   "cdep=%d ch=%d prog=%d inter=%d sep=%d ext=%d%d%d%d]\n",
                   name.c_str(), direct.err.c_str(), shape.profile,
                   shape.depth, shape.chroma_bits, shape.chroma,
                   shape.prog, shape.interlaced, shape.separate_planes,
                   shape.range_ext, shape.ml_ext, shape.d3_ext,
                   shape.scc_ext);
            continue;
        }
        if (direct.status != UCODEC_OK) {
            ++failed;
            failed_names += name + "(" + direct.err + ") ";
            continue;
        }
        if (ref.empty()) {
            ++ref_missing;
            continue;
        }
        compare_frames(direct.frames, ref, name.c_str());
        ++compared;
        printf("[==     ] %s: direct %zu frames pixel-exact (%d-bit)\n",
               name.c_str(), direct.frames.size(), shape.depth);
    }
    printf("[==     ] hevc main10 conformance: profile2=%d depth10=%d "
           "compared=%d gate_unsupported=%d ref_missing=%d failed=%d %s\n",
           main10, depth10, compared, gate_unsupported, ref_missing, failed,
           failed_names.c_str());
    EXPECT_GE(depth10, 8) << "the 10-bit leg shrank - vector set not staged?";
    EXPECT_EQ(failed, 0) << failed_names;
    EXPECT_EQ(compared + gate_unsupported + ref_missing, main10)
        << "bookkeeping drift";
}

TEST(VaDirectCrossvalHevc, PublicApiRoundtrip) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");

    constexpr int kFrames = 32;
    constexpr int kWidth = 320, kHeight = 240;

    /* Encode through the public API: the va slot rides the direct
     * encoder on VCE machines, x265 SW elsewhere; low_latency keeps
     * the stream B-free (one packet per frame, RA shape). */
    ucodec_enc_config ec{};
    ec.codec = "hevc";
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(ucodec_encoder_create(&ec, &enc), UCODEC_OK);
    ASSERT_NE(enc, nullptr);

    std::vector<uint8_t> bitstream;
    YuvFrame src;
    src.alloc(kWidth, kHeight);
    for (int i = 0; i < kFrames; ++i) {
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(ucodec_encoder_encode_ram(
                      enc, &src.frame,
                      [](const uint8_t* data, int size, int64_t, int64_t,
                         int, void* user) {
                          auto* out = static_cast<std::vector<uint8_t>*>(
                              user);
                          out->insert(out->end(), data, data + size);
                      },
                      &bitstream),
                  UCODEC_OK);
    }
    ASSERT_EQ(ucodec_encoder_flush(
                  enc,
                  [](const uint8_t* data, int size, int64_t, int64_t, int,
                     void* user) {
                      auto* out = static_cast<std::vector<uint8_t>*>(user);
                      out->insert(out->end(), data, data + size);
                  },
                  &bitstream),
              UCODEC_OK);
    ucodec_encoder_destroy(enc);
    ASSERT_FALSE(bitstream.empty());

    /* Decode through the public API: the va slot must ride the direct
     * VLD hevc decoder (SW fallback denied). */
    ucodec_dec_config dc{};
    dc.codec = "hevc";
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0;
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(ucodec_decoder_create(&dc, &dec), UCODEC_OK);
    EXPECT_EQ(ucodec_decoder_get_path(dec), UCODEC_PATH_VAAPI)
        << "decode must ride va";

    FrameSink sink;
    ucodec_decoder_set_ram_cb(
        dec, [](const ucodec_frame* f, void* user) { FrameSink::cb(f, user); },
        &sink);

    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         split_annexb_aus_hevc(bitstream.data(), bitstream.size())) {
        ASSERT_EQ(ucodec_decoder_decode(dec, au.data(), (int)au.size(),
                                        pts++),
                  UCODEC_OK);
    }
    ASSERT_EQ(ucodec_decoder_flush(dec), UCODEC_OK);
    ucodec_decoder_destroy(dec);

    ASSERT_EQ(sink.frames.size(), static_cast<size_t>(kFrames));
    for (size_t k = 0; k < sink.frames.size(); ++k) {
        ASSERT_EQ(sink.frames[k].pts, static_cast<int64_t>(k))
            << "pts order at " << k;
        ASSERT_EQ(sink.frames[k].width, kWidth);
        ASSERT_EQ(sink.frames[k].height, kHeight);
        ASSERT_EQ(sink.frames[k].format, UCODEC_FMT_NV12);
    }
}

TEST(VaDirectCrossvalHevc, DmabufOutputLeg) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");
    const std::string& dir = hevc_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "corpus encode unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/no_b.hevc");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "hevc";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    ASSERT_NE(dec, nullptr) << reason;

    struct DmabufSink {
        int frames = 0;
        int last_planes = 0;
        int last_w = 0;
        int last_h = 0;
    } sink;
    ucodec::FrameCb cb{};
    cb.dmabuf = [](const ucodec_dmabuf_frame* f, void* user) {
        auto* s = static_cast<DmabufSink*>(user);
        ++s->frames;
        s->last_planes = f->plane_count;
        s->last_w = f->width;
        s->last_h = f->height;
        EXPECT_GE(f->fd[0], 0);
    };
    cb.user = &sink;
    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         split_annexb_aus_hevc(stream.data(), stream.size()))
        ASSERT_EQ(dec->decode(au.data(), (int)au.size(), pts++, cb),
                  UCODEC_OK);
    ASSERT_EQ(dec->flush(cb), UCODEC_OK);
    dec.reset();
    EXPECT_EQ(sink.frames, 32) << "dmabuf frames delivered";
    EXPECT_EQ(sink.last_planes, 2); /* NV12 flatten */
    EXPECT_EQ(sink.last_w, 320);
    EXPECT_EQ(sink.last_h, 240);
}

TEST(VaDirectCrossval, DecodePixelExactVsSoftware) {
    if (!va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI h264 decode on this machine");
    if (corpus_dir().empty()) GTEST_SKIP() << "corpus encode unavailable";

    for (const CorpusShape& shape : kCorpus) {
        const std::vector<uint8_t> stream =
            read_file(corpus_dir() + "/" + shape.name + ".h264");
        ASSERT_FALSE(stream.empty()) << shape.name;
        /* direct = the va chain slot (h264 rides the VLD engine);
         * reference = the OpenH264 software decoder. */
        compare_frames(decode_with("va", "h264", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       decode_with("openh264", "h264", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossval, PublicApiRoundtrip) {
    if (!va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI h264 decode on this machine");

    constexpr int kFrames = 40;
    constexpr int kWidth = 320, kHeight = 240;

    /* Encode through the public API: the va slot rides the E4 direct
     * encoder on VCE machines, x264 SW elsewhere; low_latency keeps
     * the stream B-free (one packet per frame, RA shape). */
    ucodec_enc_config ec{};
    ec.codec = "h264";
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(ucodec_encoder_create(&ec, &enc), UCODEC_OK);
    ASSERT_NE(enc, nullptr);

    std::vector<uint8_t> bitstream;
    YuvFrame src;
    src.alloc(kWidth, kHeight);
    for (int i = 0; i < kFrames; ++i) {
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(ucodec_encoder_encode_ram(
                      enc, &src.frame,
                      [](const uint8_t* data, int size, int64_t, int64_t,
                         int, void* user) {
                          auto* out = static_cast<std::vector<uint8_t>*>(
                              user);
                          out->insert(out->end(), data, data + size);
                      },
                      &bitstream),
                  UCODEC_OK);
    }
    ASSERT_EQ(ucodec_encoder_flush(
                  enc,
                  [](const uint8_t* data, int size, int64_t, int64_t, int,
                     void* user) {
                      auto* out = static_cast<std::vector<uint8_t>*>(user);
                      out->insert(out->end(), data, data + size);
                  },
                  &bitstream),
              UCODEC_OK);
    ucodec_encoder_destroy(enc);
    ASSERT_FALSE(bitstream.empty());

    /* Decode through the public API (prefer_hw: the va slot rides the
     * direct VLD decoder for h264; sw fallback denied - the va leg
     * must take it). */
    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0;
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(ucodec_decoder_create(&dc, &dec), UCODEC_OK);
    EXPECT_EQ(ucodec_decoder_get_path(dec), UCODEC_PATH_VAAPI)
        << "decode must ride va";

    FrameSink sink;
    ucodec_decoder_set_ram_cb(
        dec, [](const ucodec_frame* f, void* user) { FrameSink::cb(f, user); },
        &sink);

    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         split_annexb_aus(bitstream.data(), bitstream.size())) {
        ASSERT_EQ(ucodec_decoder_decode(dec, au.data(), (int)au.size(),
                                        pts++),
                  UCODEC_OK);
    }
    ASSERT_EQ(ucodec_decoder_flush(dec), UCODEC_OK);
    ucodec_decoder_destroy(dec);

    ASSERT_EQ(sink.frames.size(), static_cast<size_t>(kFrames));
    if (::getenv("E5PtsDump"))
        for (size_t k = 0; k < sink.frames.size(); ++k)
            fprintf(stderr, "[pts] k=%zu pts=%lld\n", k,
                    (long long)sink.frames[k].pts);
    for (size_t k = 0; k < sink.frames.size(); ++k) {
        ASSERT_EQ(sink.frames[k].pts, static_cast<int64_t>(k))
            << "pts order at " << k;
        ASSERT_EQ(sink.frames[k].width, kWidth);
        ASSERT_EQ(sink.frames[k].height, kHeight);
        ASSERT_EQ(sink.frames[k].format, UCODEC_FMT_NV12);
    }
}

TEST(VaDirectCrossval, DmabufOutputLeg) {
    if (!va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI h264 decode on this machine");
    const std::string& dir = corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "corpus encode unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/no_b.h264");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "h264";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    ASSERT_NE(dec, nullptr) << reason;

    struct DmabufSink {
        int frames = 0;
        int last_planes = 0;
        int last_w = 0;
        int last_h = 0;
    } sink;
    ucodec::FrameCb cb{};
    cb.dmabuf = [](const ucodec_dmabuf_frame* f, void* user) {
        auto* s = static_cast<DmabufSink*>(user);
        ++s->frames;
        s->last_planes = f->plane_count;
        s->last_w = f->width;
        s->last_h = f->height;
        EXPECT_GE(f->fd[0], 0);
    };
    cb.user = &sink;
    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         split_annexb_aus(stream.data(), stream.size()))
        ASSERT_EQ(dec->decode(au.data(), (int)au.size(), pts++, cb),
                  UCODEC_OK);
    ASSERT_EQ(dec->flush(cb), UCODEC_OK);
    dec.reset();
    EXPECT_EQ(sink.frames, 32) << "dmabuf frames delivered";
    EXPECT_EQ(sink.last_planes, 2); /* NV12 flatten */
    EXPECT_EQ(sink.last_w, 320);
    EXPECT_EQ(sink.last_h, 240);
}

/* ---------------- P1-1: keyframe request on the va encoder ----------------
 *
 * The direct VA encoders rewrite the slice header/POC/DPB for the forced
 * IDR (h264: nal 5, frame_num 0, POC reset, idr_pic_id++; hevc: nal 19,
 * POC 0, empty RPS). The stream must decode back through the va VLD leg
 * (SW fallback denied) with every picture present. Segments are counted
 * as bytes, not callbacks: one picture can arrive as several segments
 * and every segment carries the picture's key flag. */
namespace {

struct VaKeySink {
    std::vector<uint8_t> stream;
    std::vector<std::pair<int64_t, int>> pkts; /* pts, key per segment */

    static void cb(const uint8_t* data, int size, int64_t pts, int64_t dts,
                   int key, void* user) {
        auto* s = static_cast<VaKeySink*>(user);
        s->stream.insert(s->stream.end(), data, data + size);
        s->pkts.emplace_back(pts, key);
        /* low_latency=1 keeps the dts == pts identity on every packet */
        EXPECT_EQ(pts, dts);
    }
};

void va_keyframe_request_case(const char* codec) {
    const bool hevc = std::strcmp(codec, "hevc") == 0;
    if (hevc ? !va_hevc_available() : !va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI VLD on this machine");

    constexpr int kWidth = 320, kHeight = 240;
    constexpr int kWarmup = 5, kAfter = 3;
    ucodec_enc_config ec{};
    ec.codec = codec;
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(ucodec_encoder_create(&ec, &enc), UCODEC_OK);
    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(enc);
        ucodec_encoder_destroy(enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }

    VaKeySink sink;
    YuvFrame src;
    src.alloc(kWidth, kHeight);
    for (int i = 0; i < kWarmup; ++i) {
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaKeySink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_request_keyframe(enc));
    for (int i = kWarmup; i < kWarmup + kAfter; ++i) {
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaKeySink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, VaKeySink::cb, &sink));
    ucodec_encoder_destroy(enc);

    /* Periodic GOP is fps*2 = 60: the only key pictures are frame 0 and
     * the requested frame, once each (per-picture, not per-segment). */
    std::set<int64_t> key_pts;
    for (const auto& p : sink.pkts)
        if (p.second) key_pts.insert(p.first);
    ASSERT_EQ(2u, key_pts.size());
    EXPECT_EQ(1u, key_pts.count(0));
    EXPECT_EQ(1u, key_pts.count(kWarmup));
    for (const auto& p : sink.pkts) {
        if (p.first != 0 && p.first != kWarmup) {
            EXPECT_EQ(0, p.second) << "pts " << p.first;
        }
    }

    /* Decode through the va VLD leg (denied SW fallback). */
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0;
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &dec));
    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_decoder_get_path(dec));
    FrameSink frames;
    ucodec_decoder_set_ram_cb(
        dec,
        [](const ucodec_frame* f, void* user) { FrameSink::cb(f, user); },
        &frames);
    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         hevc ? split_annexb_aus_hevc(sink.stream.data(), sink.stream.size())
              : split_annexb_aus(sink.stream.data(), sink.stream.size())) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(dec, au.data(), (int)au.size(),
                                        pts++));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(dec));
    ucodec_decoder_destroy(dec);

    ASSERT_EQ(static_cast<size_t>(kWarmup + kAfter), frames.frames.size());
    for (size_t k = 0; k < frames.frames.size(); ++k) {
        EXPECT_EQ(static_cast<int64_t>(k), frames.frames[k].pts)
            << "pts order at " << k;
        EXPECT_EQ(kWidth, frames.frames[k].width);
        EXPECT_EQ(kHeight, frames.frames[k].height);
    }
}

} // namespace

TEST(VaDirectCrossval, KeyframeRequestH264) {
    va_keyframe_request_case("h264");
}

TEST(VaDirectCrossvalHevc, KeyframeRequestHevc) {
    va_keyframe_request_case("hevc");
}

/* ---------------- P1-2: dynamic bitrate on the va encoder ----------------
 *
 * The direct encoders rebuild the misc rate-control/HRD buffer on every
 * submission, so a retarget applies from the next frame with no session
 * restart and no forced IDR. Windows are summed by pts, so per-picture
 * segment splitting does not distort the measurement. */
namespace {

struct VaBitrateSink {
    std::vector<uint8_t> stream;
    std::vector<std::pair<int64_t, long long>> sizes; /* pts, bytes */
    std::set<int64_t> key_pts;

    static void cb(const uint8_t* data, int size, int64_t pts, int64_t dts,
                   int key, void* user) {
        auto* s = static_cast<VaBitrateSink*>(user);
        s->stream.insert(s->stream.end(), data, data + size);
        s->sizes.emplace_back(pts, static_cast<long long>(size));
        if (key) s->key_pts.insert(pts);
        EXPECT_EQ(pts, dts);
    }
    long long bytes_in(int64_t from, int64_t to) const {
        long long sum = 0;
        for (const auto& p : sizes)
            if (p.first >= from && p.first < to) sum += p.second;
        return sum;
    }
};

void va_bitrate_reconfigure_case(const char* codec) {
    const bool hevc = std::strcmp(codec, "hevc") == 0;
    if (hevc ? !va_hevc_available() : !va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI VLD on this machine");

    constexpr int kWidth = 320, kHeight = 240;
    constexpr int kWindow = 20, kChange = 2 * kWindow;
    ucodec_enc_config ec{};
    ec.codec = codec;
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 200000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(ucodec_encoder_create(&ec, &enc), UCODEC_OK);
    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(enc);
        ucodec_encoder_destroy(enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }

    VaBitrateSink sink;
    YuvFrame src;
    src.alloc(kWidth, kHeight);
    for (int i = 0; i < kChange; ++i) {
        fill_textured(&src, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaBitrateSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(enc, 4000000));
    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_encoder_get_path(enc));
    for (int i = kChange; i < kChange + kWindow; ++i) {
        fill_textured(&src, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaBitrateSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, VaBitrateSink::cb, &sink));
    ucodec_encoder_destroy(enc);

    const long long low = sink.bytes_in(kWindow, kChange);
    const long long high = sink.bytes_in(kChange, kChange + kWindow);
    EXPECT_GT(low, 0);
    EXPECT_GT(high, low * 2)
        << codec << " window did not follow the target: low=" << low
        << " high=" << high;
    /* Only the session's first picture is key (periodic GOP is 60 and
     * the run stops at 59): no restart, no forced IDR. */
    ASSERT_EQ(1u, sink.key_pts.size());
    EXPECT_EQ(1u, sink.key_pts.count(0));

    /* Decode through the va VLD leg (denied SW fallback). */
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0;
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &dec));
    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_decoder_get_path(dec));
    FrameSink frames;
    ucodec_decoder_set_ram_cb(
        dec,
        [](const ucodec_frame* f, void* user) { FrameSink::cb(f, user); },
        &frames);
    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         hevc ? split_annexb_aus_hevc(sink.stream.data(), sink.stream.size())
              : split_annexb_aus(sink.stream.data(), sink.stream.size())) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(dec, au.data(), (int)au.size(),
                                        pts++));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(dec));
    ucodec_decoder_destroy(dec);

    ASSERT_EQ(static_cast<size_t>(kChange + kWindow), frames.frames.size());
    for (size_t k = 0; k < frames.frames.size(); ++k)
        EXPECT_EQ(static_cast<int64_t>(k), frames.frames[k].pts)
            << "pts order at " << k;
}

} // namespace

TEST(VaDirectCrossval, BitrateReconfigureH264) {
    va_bitrate_reconfigure_case("h264");
}

TEST(VaDirectCrossvalHevc, BitrateReconfigureHevc) {
    va_bitrate_reconfigure_case("hevc");
}

/* ---------------- P1-3: runtime fallback on the va encoder -------------
 *
 * UCODEC_INJECT_ENCODE_HW_FAIL makes the next submission answer
 * HW_FAILED before the impl runs. With allow_sw_fallback=1 the public
 * layer rebuilds on the codec row's software engine and hands it the
 * same picture (nothing was delivered), so no frame is lost and the
 * resumed stream starts with a key picture. The mixed stream must still
 * decode through the va VLD leg (SW fallback denied). */
namespace {

struct VaFallbackSink {
    std::vector<uint8_t> stream;
    struct Seg {
        int64_t pts;
        int64_t dts;
        int key;
    };
    std::vector<Seg> segs;

    static void cb(const uint8_t* data, int size, int64_t pts, int64_t dts,
                   int key, void* user) {
        auto* s = static_cast<VaFallbackSink*>(user);
        s->stream.insert(s->stream.end(), data, data + size);
        s->segs.push_back({pts, dts, key});
    }
};

/* Decode a concatenated elementary stream through the va VLD slot with
 * software fallback denied; returns the delivered frame count and pts. */
std::vector<int64_t> va_vld_pts(const char* codec,
                                const std::vector<uint8_t>& stream) {
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0;
    ucodec_decoder* dec = nullptr;
    std::vector<int64_t> out;
    if (ucodec_decoder_create(&dc, &dec) != UCODEC_OK) return out;
    FrameSink frames;
    ucodec_decoder_set_ram_cb(
        dec,
        [](const ucodec_frame* f, void* user) { FrameSink::cb(f, user); },
        &frames);
    int64_t pts = 0;
    const auto aus =
        std::strcmp(codec, "hevc") == 0
            ? split_annexb_aus_hevc(stream.data(), stream.size())
            : split_annexb_aus(stream.data(), stream.size());
    for (const std::vector<uint8_t>& au : aus) {
        ucodec_decoder_decode(dec, au.data(), (int)au.size(), pts);
        ++pts;
    }
    ucodec_decoder_flush(dec);
    ucodec_decoder_destroy(dec);
    for (const auto& f : frames.frames) out.push_back(f.pts);
    return out;
}

void va_runtime_fallback_case(const char* codec) {
    const bool hevc = std::strcmp(codec, "hevc") == 0;
    if (hevc ? !va_hevc_available() : !va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI VLD on this machine");

    constexpr int kFrames = 12, kSwitch = 6;
    ucodec_enc_config ec{};
    ec.codec = codec;
    ec.width = 320;
    ec.height = 240;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&ec, &enc));
    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(enc);
        ucodec_encoder_destroy(enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }

    VaFallbackSink sink;
    YuvFrame src;
    src.alloc(320, 240);
    for (int i = 0; i < kFrames; ++i) {
        if (i == kSwitch) ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaFallbackSink::cb, &sink))
            << "frame " << i;
    }
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, VaFallbackSink::cb, &sink));

    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(enc));
    const char* why = ucodec_encoder_get_path_reason(enc);
    ASSERT_NE(nullptr, why);
    EXPECT_NE(nullptr, std::strstr(why, "-> sw fallback")) << why;
    EXPECT_NE(nullptr, std::strstr(why, "hw-failed(va")) << why;
    ucodec_encoder_destroy(enc);

    /* Every picture exactly once; 0..11 all present (LL: the va session
     * buffered nothing). dts == pts survives the switch. */
    std::set<int64_t> pts;
    std::map<int64_t, int> keys_per_pts;
    for (const auto& s : sink.segs) {
        pts.insert(s.pts);
        if (s.key) ++keys_per_pts[s.pts];
        EXPECT_EQ(s.pts, s.dts) << "LL dts == pts at " << s.pts;
    }
    for (int64_t i = 0; i < kFrames; ++i)
        ASSERT_EQ(1u, pts.count(i)) << "picture " << i;
    ASSERT_EQ(2u, keys_per_pts.size());
    EXPECT_EQ(1, keys_per_pts[0]);
    EXPECT_EQ(1, keys_per_pts[kSwitch]);

    /* The mixed stream (va segment + software segment) decodes on the va
     * VLD leg with every picture in presentation order. */
    const auto dec_pts = va_vld_pts(codec, sink.stream);
    ASSERT_EQ(static_cast<size_t>(kFrames), dec_pts.size());
    for (size_t i = 0; i < dec_pts.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), dec_pts[i]) << "decode pts " << i;
}

} // namespace

TEST(VaDirectCrossval, RuntimeFallbackH264) {
    va_runtime_fallback_case("h264");
}

TEST(VaDirectCrossvalHevc, RuntimeFallbackHevc) {
    va_runtime_fallback_case("hevc");
}

/* Same-size SPS join, HEVC leg (TD-29 class): a va-encoded segment
 * followed by an x265 recording segment. The HEVC adapter clears the
 * reference state and bumps the DPB sequence on an SPS content change,
 * so the joined stream must decode completely and match the software
 * reference picture by picture. */
TEST(VaDirectCrossvalHevc, CrossSpsJoinDecodes) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI hevc decode on this machine");

    constexpr int kFrames = 10;
    constexpr int kWidth = 320, kHeight = 240;
    VaFallbackSink sink;

    /* Segment A: va hevc encoder, recording shape. */
    ucodec_enc_config ec{};
    ec.codec = "hevc";
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 0;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&ec, &enc));
    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(enc);
        ucodec_encoder_destroy(enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }
    YuvFrame src;
    src.alloc(kWidth, kHeight);
    for (int i = 0; i < kFrames; ++i) {
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaFallbackSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, VaFallbackSink::cb, &sink));
    ucodec_encoder_destroy(enc);

    /* Segment B: x265 recording shape, same size, fresh POC domain. */
    ec.prefer_hw = 0;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&ec, &enc));
    for (int i = 0; i < kFrames; ++i) {
        src.fill(kFrames + i);
        src.frame.pts = kFrames + i;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaFallbackSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, VaFallbackSink::cb, &sink));
    ucodec_encoder_destroy(enc);

    const auto va_frames = decode_with(
        "va", "hevc", sink.stream.data(),
        static_cast<unsigned>(sink.stream.size()));
    const auto sw_frames = decode_with(
        "de265", "hevc", sink.stream.data(),
        static_cast<unsigned>(sink.stream.size()));
    compare_frames(va_frames, sw_frames, "cross-sps-join-hevc");
    ASSERT_EQ(static_cast<size_t>(2 * kFrames), va_frames.size());
    std::vector<int64_t> dec_pts;
    for (const auto& f : va_frames) dec_pts.push_back(f.pts);
    std::sort(dec_pts.begin(), dec_pts.end());
    for (size_t i = 0; i < dec_pts.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), dec_pts[i]) << "pts set " << i;
}

/* Recording shape: the va session delivers dts == pts while the rebuilt
 * x264 recording session derives dts from its own reorder window (below
 * the va values). The public layer shifts the resumed segment by one
 * constant so decode order stays strictly increasing; no picture is lost
 * (the va encoder buffered nothing) and the switch frame is the key
 * picture of the resumed stream. */
TEST(VaDirectCrossval, RuntimeFallbackRecordingH264) {
    if (!va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI VLD on this machine");

    constexpr int kFrames = 20, kSwitch = 10;
    ucodec_enc_config ec{};
    ec.codec = "h264";
    ec.width = 320;
    ec.height = 240;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 0; /* recording: B-frames allowed on the software leg */
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&ec, &enc));
    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(enc);
        ucodec_encoder_destroy(enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }

    VaFallbackSink sink;
    YuvFrame src;
    src.alloc(320, 240);
    for (int i = 0; i < kFrames; ++i) {
        if (i == kSwitch) ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
        src.fill(i);
        src.frame.pts = i;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 enc, &src.frame, VaFallbackSink::cb, &sink))
            << "frame " << i;
    }
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, VaFallbackSink::cb, &sink));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(enc));
    EXPECT_NE(nullptr, std::strstr(ucodec_encoder_get_path_reason(enc),
                                   "-> sw fallback"));
    ucodec_encoder_destroy(enc);

    std::set<int64_t> pts;
    std::map<int64_t, int> keys_per_pts;
    for (size_t i = 0; i < sink.segs.size(); ++i) {
        const auto& s = sink.segs[i];
        pts.insert(s.pts);
        if (s.key) ++keys_per_pts[s.pts];
        if (i > 0) {
            EXPECT_LT(sink.segs[i - 1].dts, s.dts)
                << "dts not increasing at packet " << i;
        }
    }
    for (int64_t i = 0; i < kFrames; ++i)
        ASSERT_EQ(1u, pts.count(i)) << "picture " << i;
    ASSERT_EQ(2u, keys_per_pts.size());
    EXPECT_EQ(1, keys_per_pts[0]);
    EXPECT_EQ(1, keys_per_pts[kSwitch]);

    /* The mixed stream is a same-size SPS join (TD-29): the va VLD leg
     * must deliver every picture - and the pictures must be exact, not
     * just counted, so the va output is compared with the software
     * reference frame by frame. */
    const auto va_frames = decode_with(
        "va", "h264", sink.stream.data(),
        static_cast<unsigned>(sink.stream.size()));
    const auto sw_frames = decode_with(
        "openh264", "h264", sink.stream.data(),
        static_cast<unsigned>(sink.stream.size()));
    compare_frames(va_frames, sw_frames, "cross-sps-join-h264");
    ASSERT_EQ(static_cast<size_t>(kFrames), va_frames.size());
    /* pts is the feeding AU index (decode position): display order is a
     * permutation of 0..N-1, identical to the reference's (the frame
     * compare above already pins order and pixels). */
    std::vector<int64_t> dec_pts;
    for (const auto& f : va_frames) dec_pts.push_back(f.pts);
    std::sort(dec_pts.begin(), dec_pts.end());
    for (size_t i = 0; i < dec_pts.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), dec_pts[i]) << "pts set " << i;
}

namespace {

/* Same-size SPS content change with no IDR anchor: the first SPS opens
 * the session, every later SPS copy (and one inserted ahead of the
 * `vcl_index`-th VCL NAL, a P picture) carries a flipped level_idc -
 * storage-only for the pixels, but enough to make the parameter-set
 * store differ from the active SPS. */
std::vector<uint8_t> sps_midgop_change(const std::vector<uint8_t>& in,
                                       int vcl_index) {
    std::vector<ucodec::parse::RawNal> nals;
    if (!ucodec::parse::split_annexb(in.data(), static_cast<int>(in.size()),
                                     &nals))
        return {};
    const ucodec::parse::RawNal* sps = nullptr;
    for (const ucodec::parse::RawNal& n : nals) {
        if (n.type == 7) {
            sps = &n;
            break;
        }
    }
    if (!sps || sps->size < 4) return {};
    /* data[0] = NAL header, [1] profile_idc, [2] constraint flags,
     * [3] level_idc: the first three bytes of an x264 SPS never hide
     * an emulation-prevention triplet, so the flip stays valid RBSP. */
    std::vector<uint8_t> patched(sps->data, sps->data + sps->size);
    patched[3] = static_cast<uint8_t>(patched[3] ^ 1);
    std::vector<uint8_t> out;
    out.reserve(in.size() + patched.size() + 4);
    const uint8_t sc[4] = {0, 0, 0, 1};
    int vcl = 0;
    for (const ucodec::parse::RawNal& n : nals) {
        if ((n.type == 1 || n.type == 5) && vcl++ == vcl_index) {
            out.insert(out.end(), sc, sc + 4);
            out.insert(out.end(), patched.begin(), patched.end());
        }
        out.insert(out.end(), sc, sc + 4);
        if (n.type == 7 && vcl > 0)
            out.insert(out.end(), patched.begin(), patched.end());
        else
            out.insert(out.end(), n.data, n.data + n.size);
    }
    return out;
}

} // namespace

/* TD-30: periodic-IDR + B-frame streams (x264 keyint=5, bframes=3)
 * restart the POC lsb every five pictures. Two independent failures
 * were pinned on this vector (both pre-existing, arbitrated against
 * ffmpeg 6.1: 20 pictures, per-frame luma hash):
 *  - the VA DPB kept the previous GOP's frame_num continuity across
 *    the IDR and fabricated gap fillers that entered short_ref_,
 *    poisoning the new GOP's reference lists (aliased/duplicated
 *    pixels);
 *  - OpenH264 2.3.1's POC-lsb-keyed reorder buffer dropped the last
 *    picture of each GOP and emitted others twice.
 * This software-leg test runs on every tree: the fixed decoder must
 * deliver each of the 20 pictures exactly once, in display order
 * (packets are fed in decode order, so the delivered pts sequence is a
 * permutation of 0..N-1), every picture unique. */
TEST(VaDirectCrossval, PeriodicIdrSoftwareLegDecodesEveryFrame) {
    char tmpl[] = "/tmp/ucodec-td30-XXXXXX";
    char* dir = ::mkdtemp(tmpl);
    ASSERT_NE(nullptr, dir);
    ucodec_corpus::register_temp_dir(dir);
    const std::string path = std::string(dir) + "/periodic.h264";
    ASSERT_TRUE(ucodec_corpus::encode_x264(
        path, 320, 240, 20,
        "bframes=3:ref=2:keyint=5:min-keyint=5:scenecut=0"));
    const std::vector<uint8_t> stream = read_file(path);
    ASSERT_FALSE(stream.empty());

    const auto sw = decode_with("openh264", "h264", stream.data(),
                                static_cast<unsigned>(stream.size()));
    ASSERT_EQ(20u, sw.size()) << "openh264 leg lost pictures";

    auto hash = [](const FrameSink::Frame& f) {
        uint64_t x = 0xcbf29ce484222325ull;
        for (int p = 0; p < 4; ++p) {
            if (f.planes[p].empty()) continue;
            for (uint8_t b : f.planes[p]) {
                x ^= b;
                x *= 0x100000001b3ull;
            }
        }
        return x;
    };
    std::vector<int64_t> pts;
    std::vector<uint64_t> hashes;
    for (const FrameSink::Frame& f : sw) {
        pts.push_back(f.pts);
        hashes.push_back(hash(f));
    }
    std::sort(pts.begin(), pts.end());
    for (size_t i = 0; i < pts.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), pts[i])
            << "duplicate/missing picture at display position " << i;
    std::sort(hashes.begin(), hashes.end());
    for (size_t i = 1; i < hashes.size(); ++i)
        EXPECT_NE(hashes[i - 1], hashes[i])
            << "pictures " << i - 1 << " and " << i
            << " carry identical pixels";
}

/* The same vector through the VA VLD engine, pixel-exact against the
 * (now sequence-boundary-safe) software leg - the in-tree reference. */
TEST(VaDirectCrossval, PeriodicIdrBFrameStreamDecodesEveryFrame) {
    if (!va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI h264 decode on this machine");

    char tmpl[] = "/tmp/ucodec-td30-XXXXXX";
    char* dir = ::mkdtemp(tmpl);
    ASSERT_NE(nullptr, dir);
    ucodec_corpus::register_temp_dir(dir);
    const std::string path = std::string(dir) + "/periodic.h264";
    ASSERT_TRUE(ucodec_corpus::encode_x264(
        path, 320, 240, 20,
        "bframes=3:ref=2:keyint=5:min-keyint=5:scenecut=0"));
    const std::vector<uint8_t> stream = read_file(path);
    ASSERT_FALSE(stream.empty());

    const auto va = decode_with("va", "h264", stream.data(),
                                static_cast<unsigned>(stream.size()));
    const auto sw = decode_with("openh264", "h264", stream.data(),
                                static_cast<unsigned>(stream.size()));
    /* compare_frames is pts-matched, so a reordered delivery or a
     * duplicated picture fails here even when the counts line up. */
    compare_frames(va, sw, "periodic-idr");
}

/* TD-29, non-IDR leg: a same-size SPS content change that arrives
 * mid-GOP must not rebind the va session - the open GOP still
 * references pictures a rebuild would destroy (they would be dropped
 * as unrecovered until the next IDR). The adapter defers the rebuild
 * to the next IDR; the stream stays complete and pixel-exact in the
 * meantime (the level flip is storage-only for the pixels). */
TEST(VaDirectCrossval, MidGopSpsChangeDefersRebuild) {
    if (!va_h264_available())
        UC_SKIP_NO_HW("va", "no VAAPI VLD on this machine");

    constexpr int kFrames = 20;
    char tmpl[] = "/tmp/ucodec-td29-XXXXXX";
    char* dir = ::mkdtemp(tmpl);
    ASSERT_NE(nullptr, dir) << "mkdtemp failed";
    ucodec_corpus::register_temp_dir(dir);
    const std::string path = std::string(dir) + "/midgop.h264";
    ASSERT_TRUE(ucodec_corpus::encode_x264(
        path, 320, 240, kFrames,
        "keyint=5:min-keyint=5:scenecut=0:bframes=0"));
    const std::vector<uint8_t> orig = read_file(path);
    ASSERT_FALSE(orig.empty());
    const std::vector<uint8_t> patched = sps_midgop_change(orig, 1);
    ASSERT_FALSE(patched.empty());

    /* Reference: the va leg and the software decoder must agree on the
     * unpatched stream (no B frames here, so the sw leg has no
     * reorder ambiguity). Then the storage-only SPS change must leave
     * the va pictures untouched - the software decoder re-initializes
     * on an SPS change and drops the pictures whose references it just
     * discarded, so it cannot serve as the reference for the patched
     * run. */
    const auto va_orig = decode_with(
        "va", "h264", orig.data(), static_cast<unsigned>(orig.size()));
    const auto sw_orig = decode_with(
        "openh264", "h264", orig.data(), static_cast<unsigned>(orig.size()));
    ASSERT_EQ(static_cast<size_t>(kFrames), va_orig.size());
    compare_frames(va_orig, sw_orig, "midgop-sps-change-baseline");

    const auto va_patched = decode_with(
        "va", "h264", patched.data(),
        static_cast<unsigned>(patched.size()));
    ASSERT_EQ(static_cast<size_t>(kFrames), va_patched.size());
    compare_frames(va_patched, va_orig, "midgop-sps-change");
}

/* ---------------- P1-5d: HEVC Main10 encode on the va slot ----------------
 *
 * A 10-bit session selects VAProfileHEVCMain10, P010 surfaces and the
 * Main 10 packed parameter sets (profile_idc 2, bit_depth_minus8 2).
 * Evidence: the SPS parsed out of the encoded stream, the va VLD decode
 * of that stream (SW fallback denied) delivering P010 pictures, and the
 * de265 software decode delivering YUV420P10 - both pixel-compared
 * against the 10-bit source. Inputs alternate between the planar
 * (YUV420P10) and semi-planar (P010) public faces. */
namespace {

double psnr10_planar(const uint8_t* a, int stride_a, const uint8_t* b,
                     int stride_b, int w, int h) {
    auto sample = [](const uint8_t* p) {
        return static_cast<uint16_t>(p[0] |
                                     (static_cast<uint16_t>(p[1]) << 8));
    };
    double mse = 0.0;
    for (int row = 0; row < h; ++row) {
        const uint8_t* pa = a + static_cast<size_t>(row) * stride_a;
        const uint8_t* pb = b + static_cast<size_t>(row) * stride_b;
        for (int x = 0; x < w; ++x) {
            const double d = static_cast<double>(sample(pa + 2 * x)) -
                             static_cast<double>(sample(pb + 2 * x));
            mse += d * d;
        }
    }
    mse /= static_cast<double>(w) * h;
    if (mse == 0.0) return 99.0;
    return 10.0 * std::log10((1023.0 * 1023.0) / mse);
}

auto p010_hi = [](const uint8_t* p) {
    const uint16_t v =
        static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
    return static_cast<uint16_t>(v >> 6);
};
auto ten_lo = [](const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
};

/* Decoded P010 luma (planar, 10 bits in the high bits) vs the planar
 * low-bit source. */
double psnr10_p010_y(const uint8_t* a, int stride_a, const uint8_t* b,
                     int stride_b, int w, int h) {
    double mse = 0.0;
    for (int row = 0; row < h; ++row) {
        const uint8_t* pa = a + static_cast<size_t>(row) * stride_a;
        const uint8_t* pb = b + static_cast<size_t>(row) * stride_b;
        for (int x = 0; x < w; ++x) {
            const double d = static_cast<double>(p010_hi(pa + 2 * x)) -
                             static_cast<double>(ten_lo(pb + 2 * x));
            mse += d * d;
        }
    }
    mse /= static_cast<double>(w) * h;
    if (mse == 0.0) return 99.0;
    return 10.0 * std::log10((1023.0 * 1023.0) / mse);
}

/* Decoded P010 chroma: U/V interleaved as 16-bit pairs, so component
 * selects which slot of each pair is compared with the planar source. */
double psnr10_p010_uv(const uint8_t* a, int stride_a, const uint8_t* b,
                      int stride_b, int w, int h, int component) {
    double mse = 0.0;
    for (int row = 0; row < h; ++row) {
        const uint8_t* pa = a + static_cast<size_t>(row) * stride_a;
        const uint8_t* pb = b + static_cast<size_t>(row) * stride_b;
        for (int x = 0; x < w; ++x) {
            const double d =
                static_cast<double>(p010_hi(pa + 4 * x + 2 * component)) -
                static_cast<double>(ten_lo(pb + 2 * x));
            mse += d * d;
        }
    }
    mse /= static_cast<double>(w) * h;
    if (mse == 0.0) return 99.0;
    return 10.0 * std::log10((1023.0 * 1023.0) / mse);
}

/* First SPS of the Annex-B stream must be HEVC Main 10 at 10 bits. */
bool hevc_sps_is_main10(const std::vector<uint8_t>& stream,
                        ucodec::parse::HevcSps* out) {
    std::vector<ucodec::parse::RawNal> nals;
    if (!ucodec::parse::split_annexb(
            stream.data(), static_cast<int>(stream.size()), &nals))
        return false;
    ucodec::parse::HevcParamSets ps;
    for (const ucodec::parse::RawNal& n : nals) {
        /* split_annexb exposes the H.264 5-bit type; HEVC carries the
         * 6-bit unit type in the first header byte, MSB-first. */
        const int type = (n.data[0] >> 1) & 0x3f;
        if (type != 32 /* VPS */ && type != 33 /* SPS */ &&
            type != 34 /* PPS */)
            continue;
        if (n.size <= 2) continue;
        std::vector<uint8_t> scratch;
        const int rbsp_size = n.size - 2;
        const uint8_t* rbsp =
            ucodec::parse::unescape_rbsp(n.data + 2, rbsp_size, &scratch);
        const int unescaped = scratch.empty()
                                  ? rbsp_size
                                  : static_cast<int>(scratch.size());
        ucodec::parse::BitReader rb(rbsp, unescaped);
        /* The store mirrors FFmpeg: an SPS needs its VPS present. */
        if (type == 32) ps.put_vps(&rb);
        else if (type == 34) ps.put_pps(&rb);
        else if (!ps.put_sps(&rb)) return false;
    }
    const ucodec::parse::HevcSps* sps = ps.sps(0);
    if (!sps) return false;
    *out = *sps;
    return sps->ptl.profile_idc == 2 && sps->bit_depth == 10 &&
           sps->bit_depth_chroma == 10;
}

} // namespace

TEST(VaDirectCrossvalHevc, Main10EncodeRoundtrip) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI VLD on this machine");

    constexpr int kFrames = 8;
    constexpr int kWidth = 320, kHeight = 240;
    ucodec_enc_config ec{};
    ec.codec = "hevc";
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 2000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ec.bit_depth = 10;
    ucodec_encoder* enc = nullptr;
    if (ucodec_encoder_create(&ec, &enc) != UCODEC_OK)
        GTEST_SKIP() << "driver has no HEVC Main10 encode entrypoint";
    if (ucodec_encoder_get_path(enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(enc);
        ucodec_encoder_destroy(enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }

    Yuv10Frame yuv;
    yuv.alloc(kWidth, kHeight);
    P010Frame p010;
    PacketSink sink;
    for (int i = 0; i < kFrames; ++i) {
        yuv.fill(i); /* also sets pts = i */
        const ucodec_frame* f = &yuv.frame;
        if (i % 2) {
            p010.from(yuv); /* carries the source pts */
            f = &p010.frame;
        }
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(enc, f, PacketSink::cb, &sink))
            << "frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, PacketSink::cb, &sink));
    ucodec_encoder_destroy(enc);

    ASSERT_FALSE(sink.packets.empty());
    EXPECT_EQ(1, sink.packets.front().key);
    std::vector<uint8_t> stream;
    for (const auto& p : sink.packets)
        stream.insert(stream.end(), p.bytes.begin(), p.bytes.end());
    ucodec::parse::HevcSps sps;
    ASSERT_TRUE(hevc_sps_is_main10(stream, &sps))
        << "encoded stream does not declare HEVC Main 10";
    EXPECT_EQ(2, sps.ptl.profile_idc);
    EXPECT_EQ(10, sps.bit_depth);

    /* Hardware decode leg: the same driver family that encoded it
     * (SW fallback denied) must deliver P010 pictures, in order. */
    const auto va_frames = decode_with(
        "va", "hevc", stream.data(), static_cast<unsigned>(stream.size()));
    ASSERT_EQ(static_cast<size_t>(kFrames), va_frames.size());
    for (size_t k = 0; k < va_frames.size(); ++k) {
        EXPECT_EQ(static_cast<int64_t>(k), va_frames[k].pts) << "va pts " << k;
        EXPECT_EQ(UCODEC_FMT_P010, va_frames[k].format) << "va frame " << k;
        EXPECT_EQ(kWidth, va_frames[k].width);
        EXPECT_EQ(kHeight, va_frames[k].height);
        yuv.fill(static_cast<int>(k));
        const int cw = kWidth / 2, ch = kHeight / 2;
        EXPECT_GT(psnr10_p010_y(va_frames[k].planes[0].data(),
                               va_frames[k].linesize[0], yuv.y.data(),
                               kWidth * 2, kWidth, kHeight),
                  32.0)
            << "va Y pts " << k;
        EXPECT_GT(psnr10_p010_uv(va_frames[k].planes[1].data(),
                                va_frames[k].linesize[1], yuv.u.data(),
                                cw * 2, cw, ch, /*component=*/0),
                  32.0)
            << "va U pts " << k;
        EXPECT_GT(psnr10_p010_uv(va_frames[k].planes[1].data(),
                                va_frames[k].linesize[1], yuv.v.data(),
                                cw * 2, cw, ch, /*component=*/1),
                  32.0)
            << "va V pts " << k;
    }

    /* Independent decode: de265 is the shipped Main10 software
     * reference and delivers the planar low-bit face. */
    const auto sw_frames = decode_with(
        "de265", "hevc", stream.data(), static_cast<unsigned>(stream.size()));
    ASSERT_EQ(static_cast<size_t>(kFrames), sw_frames.size());
    for (size_t k = 0; k < sw_frames.size(); ++k) {
        EXPECT_EQ(UCODEC_FMT_YUV420P10, sw_frames[k].format) << "sw frame " << k;
        yuv.fill(static_cast<int>(k));
        const int cw = kWidth / 2, ch = kHeight / 2;
        EXPECT_GT(psnr10_planar(sw_frames[k].planes[0].data(),
                               sw_frames[k].linesize[0], yuv.y.data(),
                               kWidth * 2, kWidth, kHeight),
                  32.0)
            << "sw Y pts " << k;
        EXPECT_GT(psnr10_planar(sw_frames[k].planes[1].data(),
                               sw_frames[k].linesize[1], yuv.u.data(),
                               cw * 2, cw, ch),
                  32.0)
            << "sw U pts " << k;
        EXPECT_GT(psnr10_planar(sw_frames[k].planes[2].data(),
                               sw_frames[k].linesize[2], yuv.v.data(),
                               cw * 2, cw, ch),
                  32.0)
            << "sw V pts " << k;
    }
}

/* ---------------- P1-5d: P010 DMA-BUF input on the va encoder ----------------
 *
 * Zero-copy input leg: a Main10 stream decoded by the va VLD with
 * DMABUF output exports P010 frames; the public encoder must import
 * those descriptors directly (DRM_FORMAT_P010, shared fd, 2 planes)
 * and produce a stream that decodes back with the expected pixels.
 * This is the only leg that exercises the P010 surface import; the RAM
 * legs (YUV420P10/P010) are covered by Main10EncodeRoundtrip. */
namespace {

struct DmabufFeed {
    ucodec_encoder* enc = nullptr;
    PacketSink* sink = nullptr;
    int frames = 0;
    ucodec_status first = UCODEC_OK;
    ucodec_status last = UCODEC_OK;

    static void cb(const ucodec_dmabuf_frame* f, void* user) {
        auto* s = static_cast<DmabufFeed*>(user);
        const ucodec_status st = ucodec_encoder_encode_dmabuf(
            s->enc, f, PacketSink::cb, s->sink);
        if (s->frames == 0) s->first = st;
        s->last = st;
        ++s->frames;
    }
};

} // namespace

TEST(VaDirectCrossvalHevc, Main10DmabufInputRoundtrip) {
    if (!va_hevc_available())
        UC_SKIP_NO_HW("va", "no VAAPI VLD on this machine");

    constexpr int kFrames = 4;
    constexpr int kWidth = 320, kHeight = 240;
    ucodec_enc_config ec{};
    ec.codec = "hevc";
    ec.width = kWidth;
    ec.height = kHeight;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ec.bit_depth = 10;
    ucodec_encoder* ram_enc = nullptr;
    if (ucodec_encoder_create(&ec, &ram_enc) != UCODEC_OK)
        GTEST_SKIP() << "driver has no HEVC Main10 encode entrypoint";
    if (ucodec_encoder_get_path(ram_enc) != UCODEC_PATH_VAAPI) {
        const std::string why = ucodec_encoder_get_path_reason(ram_enc);
        ucodec_encoder_destroy(ram_enc);
        GTEST_SKIP() << "va encoder slot not taken: " << why;
    }

    /* Source stream: RAM-fed Main10 (the dmabuf frames below come from
     * decoding it). */
    Yuv10Frame yuv;
    yuv.alloc(kWidth, kHeight);
    PacketSink ram;
    for (int i = 0; i < kFrames; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 ram_enc, &yuv.frame, PacketSink::cb, &ram))
            << "frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(ram_enc, PacketSink::cb, &ram));
    ucodec_encoder_destroy(ram_enc);
    ASSERT_FALSE(ram.packets.empty());
    std::vector<uint8_t> stream;
    for (const auto& p : ram.packets)
        stream.insert(stream.end(), p.bytes.begin(), p.bytes.end());

    ucodec_encoder* dmabuf_enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&ec, &dmabuf_enc));
    ASSERT_EQ(UCODEC_PATH_VAAPI, ucodec_encoder_get_path(dmabuf_enc));

    ucodec_dec_config dc{};
    dc.codec = "hevc";
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0;
    dc.output = UCODEC_OUTPUT_DMABUF;
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &dec));
    ASSERT_EQ(UCODEC_PATH_VAAPI, ucodec_decoder_get_path(dec));

    PacketSink out;
    DmabufFeed feed;
    feed.enc = dmabuf_enc;
    feed.sink = &out;
    ucodec_decoder_set_dmabuf_cb(dec, DmabufFeed::cb, &feed);
    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         split_annexb_aus_hevc(stream.data(), stream.size())) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(dec, au.data(), (int)au.size(), pts++));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(dec));
    ucodec_decoder_destroy(dec);

    EXPECT_EQ(kFrames, feed.frames);
    EXPECT_EQ(UCODEC_OK, feed.first) << "P010 dmabuf import refused";
    EXPECT_EQ(UCODEC_OK, feed.last);
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_flush(dmabuf_enc, PacketSink::cb, &out));
    ucodec_encoder_destroy(dmabuf_enc);
    ASSERT_FALSE(out.packets.empty());

    /* The dmabuf-fed stream decodes (de265) to the source content; a
     * wrong P010 layout (bit alignment / plane swap) shows up here. */
    std::vector<uint8_t> out_stream;
    for (const auto& p : out.packets)
        out_stream.insert(out_stream.end(), p.bytes.begin(), p.bytes.end());
    const auto frames = decode_with(
        "de265", "hevc", out_stream.data(),
        static_cast<unsigned>(out_stream.size()));
    ASSERT_EQ(static_cast<size_t>(kFrames), frames.size());
    for (size_t k = 0; k < frames.size(); ++k) {
        EXPECT_EQ(UCODEC_FMT_YUV420P10, frames[k].format) << "frame " << k;
        yuv.fill(static_cast<int>(k));
        const int cw = kWidth / 2, ch = kHeight / 2;
        EXPECT_GT(psnr10_planar(frames[k].planes[0].data(),
                               frames[k].linesize[0], yuv.y.data(),
                               kWidth * 2, kWidth, kHeight),
                  32.0)
            << "Y pts " << k;
        EXPECT_GT(psnr10_planar(frames[k].planes[1].data(),
                               frames[k].linesize[1], yuv.u.data(),
                               cw * 2, cw, ch),
                  32.0)
            << "U pts " << k;
        EXPECT_GT(psnr10_planar(frames[k].planes[2].data(),
                               frames[k].linesize[2], yuv.v.data(),
                               cw * 2, cw, ch),
                  32.0)
            << "V pts " << k;
    }
}

/* ---- P1-6: colour description through the direct VAAPI encoders ---- */

namespace {

struct VaColorRun {
    ucodec_path path = UCODEC_PATH_SW;
    std::string reason;
    ucodec_status set_status = UCODEC_ERR_INTERNAL;
    std::vector<Packet> packets;
};

VaColorRun va_encode_with_color(const char* codec,
                                const ucodec_color_info& color) {
    VaColorRun r;
    ucodec_enc_config ec{};
    ec.codec = codec;
    ec.width = 320;
    ec.height = 240;
    ec.fps = 30;
    ec.bitrate = 4000000;
    ec.low_latency = 1;
    ec.prefer_hw = 1;
    ec.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    if (ucodec_encoder_create(&ec, &enc) != UCODEC_OK || !enc) return r;
    r.path = ucodec_encoder_get_path(enc);
    r.reason = ucodec_encoder_get_path_reason(enc);
    if (r.path == UCODEC_PATH_VAAPI) {
        r.set_status = ucodec_encoder_set_color_info(enc, &color);
        if (r.set_status == UCODEC_OK) {
            PacketSink sink;
            YuvFrame src;
            src.alloc(ec.width, ec.height);
            for (int i = 0; i < 8; ++i) {
                src.fill(i);
                src.frame.pts = i;
                if (ucodec_encoder_encode_ram(enc, &src.frame, PacketSink::cb,
                                              &sink) != UCODEC_OK)
                    break;
            }
            ucodec_encoder_flush(enc, PacketSink::cb, &sink);
            r.packets = std::move(sink.packets);
        }
    }
    ucodec_encoder_destroy(enc);
    return r;
}

/* Decode the VA-encoded stream on the software engine and read the
 * description back: the public tracker parses the packed SPS VUI and the
 * HDR10 SEI the VA encoder wrote. */
ucodec_status va_decode_color(const char* codec,
                              const std::vector<Packet>& packets,
                              ucodec_color_info* out) {
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    ucodec_decoder* dec = nullptr;
    if (ucodec_decoder_create(&dc, &dec) != UCODEC_OK || !dec)
        return UCODEC_ERR_INTERNAL;
    FrameSink sink;
    ucodec_decoder_set_ram_cb(dec, FrameSink::cb, &sink);
    ucodec_status st = UCODEC_OK;
    for (const Packet& p : packets) {
        st = ucodec_decoder_decode(dec, p.bytes.data(),
                                   static_cast<int>(p.bytes.size()), p.pts);
        if (st != UCODEC_OK) break;
    }
    if (st == UCODEC_OK) st = ucodec_decoder_flush(dec);
    if (st == UCODEC_OK) st = ucodec_decoder_get_color_info(dec, out);
    ucodec_decoder_destroy(dec);
    return st;
}

ucodec_color_info va_sdr_color() {
    ucodec_color_info c{};
    c.primaries = 1; /* BT.709 */
    c.transfer = 1;
    c.matrix = 1;
    c.range = 0;
    return c;
}

ucodec_color_info va_hdr_color() {
    ucodec_color_info c{};
    c.primaries = 9;
    c.transfer = 16;
    c.matrix = 9;
    c.range = 0;
    c.mastering_display_present = 1;
    c.display_primaries_x[0] = 13250;
    c.display_primaries_y[0] = 34500;
    c.display_primaries_x[1] = 7500;
    c.display_primaries_y[1] = 3000;
    c.display_primaries_x[2] = 34000;
    c.display_primaries_y[2] = 16000;
    c.white_point_x = 15635;
    c.white_point_y = 16450;
    c.max_luminance = 10000000;
    c.min_luminance = 50;
    c.content_light_level_present = 1;
    c.max_content_light_level = 1000;
    c.max_pic_average_light_level = 400;
    return c;
}

void expect_va_color_equal(const ucodec_color_info& want,
                           const ucodec_color_info& got) {
    EXPECT_EQ(want.primaries, got.primaries);
    EXPECT_EQ(want.transfer, got.transfer);
    EXPECT_EQ(want.matrix, got.matrix);
    EXPECT_EQ(want.range, got.range);
    EXPECT_EQ(want.mastering_display_present, got.mastering_display_present);
    EXPECT_EQ(want.content_light_level_present,
              got.content_light_level_present);
    if (want.mastering_display_present) {
        for (int i = 0; i < 3; ++i) {
            EXPECT_EQ(want.display_primaries_x[i], got.display_primaries_x[i]);
            EXPECT_EQ(want.display_primaries_y[i], got.display_primaries_y[i]);
        }
        EXPECT_EQ(want.white_point_x, got.white_point_x);
        EXPECT_EQ(want.white_point_y, got.white_point_y);
        EXPECT_EQ(want.max_luminance, got.max_luminance);
        EXPECT_EQ(want.min_luminance, got.min_luminance);
    }
    if (want.content_light_level_present) {
        EXPECT_EQ(want.max_content_light_level,
                  got.max_content_light_level);
        EXPECT_EQ(want.max_pic_average_light_level,
                  got.max_pic_average_light_level);
    }
}

void va_color_roundtrip(const char* codec, const ucodec_color_info& color) {
    const VaColorRun run = va_encode_with_color(codec, color);
    ASSERT_EQ(UCODEC_PATH_VAAPI, run.path) << run.reason;
    ASSERT_EQ(UCODEC_OK, run.set_status);
    ASSERT_FALSE(run.packets.empty());
    ucodec_color_info got{};
    ASSERT_EQ(UCODEC_OK, va_decode_color(codec, run.packets, &got));
    expect_va_color_equal(color, got);
}

} // namespace

TEST(VaDirectColor, H264SdrRoundtrip) {
    const VaColorRun probe = va_encode_with_color("h264", va_sdr_color());
    if (probe.path != UCODEC_PATH_VAAPI)
        UC_SKIP_NO_HW("va", "va encoder slot not taken: " + probe.reason);
    va_color_roundtrip("h264", va_sdr_color());
}

TEST(VaDirectColor, H264Hdr10SeiRoundtrip) {
    const VaColorRun probe = va_encode_with_color("h264", va_hdr_color());
    if (probe.path != UCODEC_PATH_VAAPI)
        UC_SKIP_NO_HW("va", "va encoder slot not taken: " + probe.reason);
    va_color_roundtrip("h264", va_hdr_color());
}

TEST(VaDirectColor, HevcSdrRoundtrip) {
    const VaColorRun probe = va_encode_with_color("hevc", va_sdr_color());
    if (probe.path != UCODEC_PATH_VAAPI)
        UC_SKIP_NO_HW("va", "va encoder slot not taken: " + probe.reason);
    va_color_roundtrip("hevc", va_sdr_color());
}

TEST(VaDirectColor, HevcHdr10SeiRoundtrip) {
    const VaColorRun probe = va_encode_with_color("hevc", va_hdr_color());
    if (probe.path != UCODEC_PATH_VAAPI)
        UC_SKIP_NO_HW("va", "va encoder slot not taken: " + probe.reason);
    va_color_roundtrip("hevc", va_hdr_color());
}
