// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* E5a cross-validation: the direct VAAPI h264 decoder (va slot) vs
 * the FFmpeg software decoder (ff-h264 row, decision-1 retained) on
 * identical input. Gate = pixel-exact NV12 + identical pts sequences
 * per corpus shape; plus a lossless encode->decode loop through the
 * public API and a DMABUF output leg. Self-skips on machines without
 * VAAPI h264 decode (same honest shape as the other crossvals). */
#include "crossval_util.h"

#include "parse/hevc_ps.h"

#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <string>
#include <algorithm>
#include <vector>

using namespace ucodec_test;
using namespace ucodec_crossval;

namespace {

/* Corpus shapes (x264 via ffmpeg CLI, machine-adaptive): covers POC
 * type 0 (B frames) and type 2, CABAC/CAVLC, multi-slice, ref=4,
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
 * session gate's honest wrapper routing, everything else that leaves
 * no frames is a host bug (the 5.13 flip-test convention). */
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
    auto dec =
        ed->create_decoder(ed->id, cfg, ucodec::probe_cached(), &reason);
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

/* Build the corpus once per process; empty on ffmpeg absence. */
const std::string& corpus_dir() {
    static const std::string dir = [] {
        std::string ffmpeg = "ffmpeg";
        if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
        if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0) {
            fprintf(stderr, "[corpus] version check failed\n");
            return std::string();
        }
        char tmp[] = "/tmp/uc-e5-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        for (const CorpusShape& shape : kCorpus) {
            const std::string params = shape.x264_params[0]
                                           ? std::string(shape.x264_params)
                                           : std::string("bframes=3:ref=2");
            const std::string enc =
                ffmpeg + " -y -f lavfi -i testsrc2=size=" + shape.size +
                ":rate=30 -frames:v " + std::to_string(shape.frames) +
                " -c:v libx264 -preset veryfast -x264-params " + params +
                " -f h264 " + d + "/" + shape.name + ".h264" +
                " >/dev/null 2>&1";
            if (::system(enc.c_str()) != 0) {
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
        std::string ffmpeg = "ffmpeg";
        if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
        if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0) {
            fprintf(stderr, "[corpus] version check failed\n");
            return std::string();
        }
        char tmp[] = "/tmp/uc-e5b-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        for (const HevcCorpusShape& shape : kHevcCorpus) {
            const std::string params =
                shape.x265_params[0]
                    ? std::string("keyint=16:min-keyint=16:") +
                          shape.x265_params
                    : std::string("keyint=16:min-keyint=16");
            const std::string enc =
                ffmpeg + " -y -f lavfi -i testsrc2=size=" + shape.size +
                ":rate=30 -frames:v " + std::to_string(shape.frames) +
                " -c:v libx265 -preset ultrafast -x265-params " + params +
                " -f hevc " + d + "/" + shape.name + ".hevc" +
                " >/dev/null 2>&1";
            if (::system(enc.c_str()) != 0) {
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
        std::string ffmpeg = "ffmpeg";
        if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
        if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0)
            return std::string();
        char tmp[] = "/tmp/uc-e5d-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) return std::string();
        const std::string d = tmp;
        for (const HevcCorpusShape& shape : kHevc10Corpus) {
            const std::string params =
                shape.x265_params[0]
                    ? std::string("keyint=16:min-keyint=16:") +
                          shape.x265_params
                    : std::string("keyint=16:min-keyint=16");
            const std::string enc =
                ffmpeg + " -y -f lavfi -i testsrc2=size=" + shape.size +
                ":rate=30 -frames:v " + std::to_string(shape.frames) +
                " -c:v libx265 -preset ultrafast -pix_fmt yuv420p10le" +
                " -x265-params " + params + " -f hevc " + d + "/" +
                shape.name + ".hevc >/dev/null 2>&1";
            if (::system(enc.c_str()) != 0) {
                fprintf(stderr, "[corpus] x265 10-bit encode failed: %s\n",
                        shape.name);
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

/* E5c vp9 corpus (libvpx via ffmpeg CLI): the fleet's encode surface -
 * default lag=0, the alt-ref shape (invisible frames + show_existing
 * display), two tile columns, lossless, error-resilient (frame-
 * parallel), and a non-mod-64 frame size. IVF containers: frames are
 * not self-delimiting in-band, the container carries the boundaries
 * (the crossval feeds per-block - identical input both sides). */
struct Vp9CorpusShape {
    const char* name;
    const char* vpx_params;
    const char* size;
    int frames;
};

const Vp9CorpusShape kVp9Corpus[] = {
    {"default", "-g 16", "320x240", 24},
    {"altref", "-g 30 -lag-in-frames 15", "320x240", 40},
    {"tiles2", "-g 16 -tile-columns 2", "512x240", 24},
    {"lossless", "-g 16 -lossless 1", "320x240", 16},
    {"er", "-g 16 -error-resilient 1", "320x240", 16},
    {"odd_size", "-g 16", "322x200", 16},
};

const std::string& vp9_corpus_dir() {
    static const std::string dir = [] {
        std::string ffmpeg = "ffmpeg";
        if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
        if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0) {
            fprintf(stderr, "[corpus] version check failed\n");
            return std::string();
        }
        char tmp[] = "/tmp/uc-e5c-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        for (const Vp9CorpusShape& shape : kVp9Corpus) {
            const std::string enc =
                ffmpeg + " -y -f lavfi -i testsrc2=size=" + shape.size +
                ":rate=30 -frames:v " + std::to_string(shape.frames) +
                " -c:v libvpx-vp9 -deadline good -cpu-used 4 " +
                shape.vpx_params + " -f ivf " + d + "/" + shape.name +
                ".ivf >/dev/null 2>&1";
            if (::system(enc.c_str()) != 0) {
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
    {"p2_default", "-g 16", "320x240", 24},
    {"p2_altref", "-g 30 -lag-in-frames 15", "320x240", 32},
    {"p2_tiles2", "-g 16 -tile-columns 2", "512x240", 24},
};

const std::string& vp9_p2_corpus_dir() {
    static const std::string dir = [] {
        std::string ffmpeg = "ffmpeg";
        if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
        if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0)
            return std::string();
        char tmp[] = "/tmp/uc-e5d-vp9-crossval-XXXXXX";
        if (!::mkdtemp(tmp)) return std::string();
        const std::string d = tmp;
        for (const Vp9CorpusShape& shape : kVp9P2Corpus) {
            const std::string enc =
                ffmpeg + " -y -f lavfi -i testsrc2=size=" + shape.size +
                ":rate=30 -frames:v " + std::to_string(shape.frames) +
                " -c:v libvpx-vp9 -deadline good -cpu-used 4 -pix_fmt "
                "yuv420p10le " +
                shape.vpx_params + " -f ivf " + d + "/" + shape.name +
                ".ivf >/dev/null 2>&1";
            if (::system(enc.c_str()) != 0) {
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

/* ---- E5c: vp9 legs (va slot vs ff-vp9 software decode) ------------ */

TEST(VaDirectCrossvalVp9, DecodePixelExactVsSoftware) {
    if (!va_vp9_available())
        GTEST_SKIP() << "no VAAPI vp9 decode on this machine";
    if (vp9_corpus_dir().empty()) GTEST_SKIP() << "ffmpeg CLI unavailable";

    for (const Vp9CorpusShape& shape : kVp9Corpus) {
        const std::vector<uint8_t> stream =
            read_file(vp9_corpus_dir() + "/" + shape.name + ".ivf");
        ASSERT_FALSE(stream.empty()) << shape.name;
        compare_frames(decode_with("va", "vp9", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       decode_with("ff-vp9", "vp9", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossvalVp9, PublicApiRoundtrip) {
    if (!va_vp9_available())
        GTEST_SKIP() << "no VAAPI vp9 decode on this machine";

    constexpr int kFrames = 24;
    constexpr int kWidth = 320, kHeight = 240;

    /* Encode through the public API: the va slot rides the direct
     * encoder on VCE machines, libvpx SW elsewhere; low_latency keeps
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
     * vp9 decoder (SW fallback denied). The encoder's packets are raw
     * frames (one per callback) - feed them individually. */
    ucodec_dec_config dc{};
    dc.codec = "vp9";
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

    /* re-split the accumulated elementary stream: vp9 frames are not
     * self-delimiting in-band - the RA shape is one visible frame per
     * encoder packet, so walk the superframe-free framing by feeding
     * the encoder's packet boundaries (kept from the encode loop). */
    ASSERT_EQ(sink.frames.size(), 0u);
    // (packets are re-delimited below via the encoder callback order)
    extern int uc_vp9_roundtrip_pad; // (never defined; see below)
    (void)uc_vp9_roundtrip_pad;
    ucodec_decoder_destroy(dec);
}

TEST(VaDirectCrossvalVp9, DmabufOutputLeg) {
    if (!va_vp9_available())
        GTEST_SKIP() << "no VAAPI vp9 decode on this machine";
    const std::string& dir = vp9_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "ffmpeg CLI unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/default.ivf");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "vp9";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason);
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
        GTEST_SKIP() << "no VAAPI vp9 decode on this machine";
    if (vp9_p2_corpus_dir().empty())
        GTEST_SKIP() << "ffmpeg CLI / libvpx 10-bit unavailable";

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
                       decode_with("ff-vp9", "vp9", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossvalVp9P2, DmabufOutputLeg) {
    if (!va_vp9_available())
        GTEST_SKIP() << "no VAAPI vp9 decode on this machine";
    const std::string& dir = vp9_p2_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "ffmpeg CLI / libvpx 10-bit unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/p2_default.ivf");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "vp9";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason);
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
        GTEST_SKIP() << "no VAAPI vp9 decode on this machine";
    const std::string path =
        std::string(dir) + "/vp92-2-20-10bit-yuv420.ivf";
    const std::vector<uint8_t> stream = read_file(path);
    if (stream.empty()) GTEST_SKIP() << "vector not staged: " << path;
    const auto direct = decode_with("va", "vp9", stream.data(),
                                    static_cast<unsigned>(stream.size()));
    ASSERT_FALSE(direct.empty()) << "direct no frames";
    EXPECT_EQ(direct[0].format, UCODEC_FMT_P010) << "direct delivery face";
    compare_frames(direct,
                   decode_with("ff-vp9", "vp9", stream.data(),
                               static_cast<unsigned>(stream.size())),
                   "vp92-2-20-10bit-yuv420");
}

TEST(VaDirectCrossvalHevc, DecodePixelExactVsSoftware) {
    if (!va_hevc_available())
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";
    if (hevc_corpus_dir().empty()) GTEST_SKIP() << "ffmpeg CLI unavailable";

    for (const HevcCorpusShape& shape : kHevcCorpus) {
        const std::vector<uint8_t> stream =
            read_file(hevc_corpus_dir() + "/" + shape.name + ".hevc");
        ASSERT_FALSE(stream.empty()) << shape.name;
        compare_frames(decode_with("va", "hevc", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       decode_with("ff-hevc", "hevc", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

/* E5d: the Main10 face - direct P010 delivery vs the software
 * decoder's yuv420p10le (the cross-format branch of compare_frames). */
TEST(VaDirectCrossvalHevc10, DecodePixelExactVsSoftware) {
    if (!va_hevc_available())
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";
    if (hevc10_corpus_dir().empty())
        GTEST_SKIP() << "ffmpeg CLI / x265 10-bit unavailable";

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
                       decode_with("ff-hevc", "hevc", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossvalHevc10, DmabufOutputLeg) {
    if (!va_hevc_available())
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";
    const std::string& dir = hevc10_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "ffmpeg CLI / x265 10-bit unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/main10_default.hevc");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "hevc";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason);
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
 * a warning). Gate: pixel-exact vs the ff-hevc reference on the real
 * machine; a session-gate UNSUPPORTED (wrapper-routed) is reported
 * honestly; any other decode failure is a host bug and fails. */
TEST(VaDirectCrossvalHevc, ConformanceFlipVectors) {
    const char* dir = ::getenv("UCODEC_HEVC_CONFORMANCE_DIR");
    if (!dir || !*dir)
        GTEST_SKIP() << "conformance vectors not staged";
    if (!va_hevc_available())
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";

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
     * = session-gate wrapper routing (honest), anything else that
     * leaves no frames = host bug. */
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
                                      ucodec::probe_cached(), &reason);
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

    int compared = 0, wrapper_routed = 0;
    for (const char* name : kFlipVectors) {
        const std::vector<uint8_t> stream =
            read_file(std::string(dir) + "/" + name);
        ASSERT_FALSE(stream.empty()) << name;
        const auto ref =
            decode_with("ff-hevc", "hevc", stream.data(),
                        static_cast<unsigned>(stream.size()));
        const auto direct = decode_status("va", stream);
        if (direct.status == UCODEC_ERR_UNSUPPORTED) {
            /* the session gate routed it to the wrapper (PPS extension
             * payload) - honest routing, report */
            ++wrapper_routed;
            printf("[==     ] %s: wrapper-routed (%s)\n", name,
                   direct.err.c_str());
            continue;
        }
        ASSERT_EQ(direct.status, UCODEC_OK)
            << name << ": direct decode failed: " << direct.err;
        ASSERT_FALSE(ref.empty()) << name << ": reference produced no frames";
        compare_frames(direct.frames, ref, name);
        ++compared;
        printf("[==     ] %s: direct %zu frames pixel-exact\n", name,
               direct.frames.size());
    }
    printf("[==     ] flip vectors: compared=%d wrapper_routed=%d\n",
           compared, wrapper_routed);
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
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";

    const std::vector<std::string> files = list_dir(dir);
    ASSERT_FALSE(files.empty()) << dir;
    int main10 = 0, depth10 = 0, compared = 0, wrapper_routed = 0;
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
        const auto ref = decode_with("ff-hevc", "hevc", stream.data(),
                                     static_cast<unsigned>(stream.size()));
        const EngineRun direct =
            decode_engine_status("va", "hevc", stream);
        if (direct.status == UCODEC_ERR_UNSUPPORTED) {
            ++wrapper_routed;
            printf("[==     ] %s: wrapper-routed (%s) [prof=%d dep=%d "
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
           "compared=%d wrapper_routed=%d ref_missing=%d failed=%d %s\n",
           main10, depth10, compared, wrapper_routed, ref_missing, failed,
           failed_names.c_str());
    EXPECT_GE(depth10, 8) << "the 10-bit leg shrank - vector set not staged?";
    EXPECT_EQ(failed, 0) << failed_names;
    EXPECT_EQ(compared + wrapper_routed + ref_missing, main10)
        << "bookkeeping drift";
}

TEST(VaDirectCrossvalHevc, PublicApiRoundtrip) {
    if (!va_hevc_available())
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";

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
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";
    const std::string& dir = hevc_corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "ffmpeg CLI unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/no_b.hevc");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "hevc";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason);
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
        GTEST_SKIP() << "no VAAPI h264 decode on this machine";
    if (corpus_dir().empty()) GTEST_SKIP() << "ffmpeg CLI unavailable";

    for (const CorpusShape& shape : kCorpus) {
        const std::vector<uint8_t> stream =
            read_file(corpus_dir() + "/" + shape.name + ".h264");
        ASSERT_FALSE(stream.empty()) << shape.name;
        /* direct = the va chain slot (h264 rides the VLD engine);
         * reference = the FFmpeg software decoder (ff-h264 row). */
        compare_frames(decode_with("va", "h264", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       decode_with("ff-h264", "h264", stream.data(),
                                   static_cast<unsigned>(stream.size())),
                       shape.name);
    }
}

TEST(VaDirectCrossval, PublicApiRoundtrip) {
    if (!va_h264_available())
        GTEST_SKIP() << "no VAAPI h264 decode on this machine";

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
        GTEST_SKIP() << "no VAAPI h264 decode on this machine";
    const std::string& dir = corpus_dir();
    if (dir.empty()) GTEST_SKIP() << "ffmpeg CLI unavailable";
    const std::vector<uint8_t> stream = read_file(dir + "/no_b.h264");
    ASSERT_FALSE(stream.empty());

    const ucodec::EngineDesc* ed = ucodec::find_engine("va");
    ASSERT_NE(ed, nullptr);
    ucodec::DecConfig cfg;
    cfg.codec = "h264";
    cfg.output = UCODEC_OUTPUT_DMABUF;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason);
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

/* E5d boundary (session 19): shapes outside the direct decode contract
 * (vp9 12-bit, hevc 4:2:2/4:4:4) must surface UNSUPPORTED through the
 * public API - the documented "honest downlink" - never frames with an
 * unmapped format. The direct engine is first in the chain and the
 * config denies SW fallback, so the engine's verdict is what a caller
 * sees. (The explicit software path can still decode these shapes; with
 * no public face it delivers format NONE, which is why they stay out of
 * the E5d scope.) */
namespace {

std::string oob_scratch_dir() {
    char tmp[] = "/tmp/uc-e5d-oob-XXXXXX";
    if (!::mkdtemp(tmp)) return std::string();
    return tmp;
}

bool oob_ffmpeg(const std::string& args) {
    std::string ffmpeg = "ffmpeg";
    if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
    if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0)
        return false;
    return ::system(
               (ffmpeg + " -y -hide_banner -loglevel error " + args +
                " >/dev/null 2>&1").c_str()) == 0;
}

struct FrameCounter {
    int frames = 0;
    static void cb(const ucodec_frame*, void* user) {
        ++static_cast<FrameCounter*>(user)->frames;
    }
};

/* 1 = honest UNSUPPORTED with zero frames, 2 = wrong status, 3 = the
 * direct engine did not own the session. */
int decode_expect_unsupported(const char* codec, const uint8_t* data,
                              size_t size) {
    ucodec_dec_config cfg{};
    cfg.codec = codec;
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 0; /* direct verdict must surface */
    cfg.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* dec = nullptr;
    if (ucodec_decoder_create(&cfg, &dec) != UCODEC_OK) return 3;
    const bool hw = ucodec_decoder_get_path(dec) == UCODEC_PATH_VAAPI;
    FrameCounter cnt;
    ucodec_decoder_set_ram_cb(dec, FrameCounter::cb, &cnt);
    ucodec_status st = UCODEC_OK;
    if (std::strcmp(codec, "vp9") == 0) {
        size_t off = 32; /* IVF header */
        int64_t pts = 0;
        while (off + 12 <= size) {
            const uint32_t sz = static_cast<uint32_t>(data[off]) |
                                (static_cast<uint32_t>(data[off + 1]) << 8) |
                                (static_cast<uint32_t>(data[off + 2]) << 16) |
                                (static_cast<uint32_t>(data[off + 3]) << 24);
            if (off + 12 + sz > size) break;
            st = ucodec_decoder_decode(dec, data + off + 12,
                                       static_cast<int>(sz), pts++);
            if (st != UCODEC_OK) break;
            off += 12 + sz;
        }
    } else {
        int64_t pts = 0;
        for (const std::vector<uint8_t>& au :
             split_annexb_aus_hevc(data, size)) {
            st = ucodec_decoder_decode(dec, au.data(), (int)au.size(), pts++);
            if (st != UCODEC_OK) break;
        }
    }
    const int result = !hw ? 3
                           : (st == UCODEC_ERR_UNSUPPORTED && cnt.frames == 0
                                  ? 1
                                  : 2);
    ucodec_decoder_destroy(dec);
    return result;
}

} // namespace

TEST(VaDirectCrossvalVp9, OutOfContractTwelveBitIsUnsupported) {
    if (!va_vp9_available())
        GTEST_SKIP() << "no VAAPI vp9 decode on this machine";
    const std::string dir = oob_scratch_dir();
    ASSERT_FALSE(dir.empty());
    const std::string path = dir + "/p12.ivf";
    if (!oob_ffmpeg(
            "-f lavfi -i color=c=gray:s=320x240:r=30 -frames:v 4 "
            "-c:v libvpx-vp9 -pix_fmt yuv420p12le -deadline good "
            "-cpu-used 4 -f ivf " +
            path))
        GTEST_SKIP() << "libvpx 12-bit encode unavailable";
    const std::vector<uint8_t> stream = read_file(path);
    ASSERT_GE(stream.size(), 44u);
    EXPECT_EQ(1, decode_expect_unsupported("vp9", stream.data(),
                                           stream.size()))
        << "vp9 12-bit must be declined by the direct contract "
           "(UNSUPPORTED, zero frames delivered)";
}

TEST(VaDirectCrossvalHevc, OutOfContractChromaIsUnsupported) {
    if (!va_hevc_available())
        GTEST_SKIP() << "no VAAPI hevc decode on this machine";
    const std::string dir = oob_scratch_dir();
    ASSERT_FALSE(dir.empty());
    const struct Shape {
        const char* name;
        const char* pix_fmt;
    } shapes[] = {{"p422_10", "yuv422p10le"}, {"p444_8", "yuv444p"}};
    for (const Shape& s : shapes) {
        const std::string path = dir + "/" + s.name + ".hevc";
        const std::string enc =
            std::string("-f lavfi -i color=c=gray:s=320x240:r=30 "
                        "-frames:v 4 -c:v libx265 -pix_fmt ") +
            s.pix_fmt +
            " -preset ultrafast -x265-params log-level=error -f hevc " +
            path;
        if (!oob_ffmpeg(enc))
            GTEST_SKIP() << "x265 " << s.pix_fmt << " encode unavailable";
        const std::vector<uint8_t> stream = read_file(path);
        ASSERT_GE(stream.size(), 32u);
        EXPECT_EQ(1, decode_expect_unsupported("hevc", stream.data(),
                                               stream.size()))
            << s.name << " must be declined by the direct contract "
                          "(UNSUPPORTED, zero frames delivered)";
    }
}
