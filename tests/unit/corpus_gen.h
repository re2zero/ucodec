// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Test-only corpus generator: upstream encoder APIs directly (x264,
 * x265, libvpx). Replaces the old ffmpeg-CLI corpus so the test suite
 * has no external executable dependency. Frames are deterministic
 * synthetic gradients; dimensions/frame counts/params come from the
 * callers. */
#ifndef UCODEC_TESTS_UNIT_CORPUS_GEN_H
#define UCODEC_TESTS_UNIT_CORPUS_GEN_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

/* x264.h requires a stdint/inttypes header first. */
#include <x264.h>
#include <x265.h>
#include <vpx/vp8cx.h>
#include <vpx/vpx_encoder.h>
#include <vpx/vpx_image.h>

namespace ucodec_corpus {

/* Corpus temporaries: the tests create their streams under a mkdtemp
 * directory that outlives the helper (the path is handed out by
 * const&), so nothing used to own it - every host/crossval run left a
 * "/tmp/uc-e5..." or "/tmp/uc-nv-..." tree behind (session-27 debt).
 * Register the created path here; the process-exit destructor removes
 * each tree. Dirs are unique per mkdtemp, so concurrent ctest jobs never
 * collide. */
class TempDirRegistry {
public:
    static TempDirRegistry& instance() {
        static TempDirRegistry registry;
        return registry;
    }
    void add(const std::string& dir) {
        if (!dir.empty()) dirs_.push_back(dir);
    }
    ~TempDirRegistry() {
        for (const std::string& dir : dirs_) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
    TempDirRegistry(const TempDirRegistry&) = delete;
    TempDirRegistry& operator=(const TempDirRegistry&) = delete;

private:
    TempDirRegistry() = default;
    std::vector<std::string> dirs_;
};

inline void register_temp_dir(const std::string& dir) {
    TempDirRegistry::instance().add(dir);
}

inline void fill_yuv420(uint8_t* y, uint8_t* u, uint8_t* v, int w, int h,
                        int frame, int stride) {
    for (int r = 0; r < h; ++r) {
        uint8_t* row = y + static_cast<size_t>(r) * stride;
        for (int c = 0; c < w; ++c)
            row[c] = static_cast<uint8_t>((c / 8 + r / 8 + frame * 3) & 0xff);
    }
    const int cw = w / 2;
    const int ch = h / 2;
    for (int r = 0; r < ch; ++r) {
        uint8_t* ru = u + static_cast<size_t>(r) * (stride / 2);
        uint8_t* rv = v + static_cast<size_t>(r) * (stride / 2);
        for (int c = 0; c < cw; ++c) {
            ru[c] = static_cast<uint8_t>((c * 3 + r * 5 + frame * 7) & 0xff);
            rv[c] = static_cast<uint8_t>((c * 7 + r * 3 + frame * 5) & 0xff);
        }
    }
}

/* 4:4:4 planes are all full size; same deterministic texture family.
 * Each plane walks its own stride (x264/libvpx I444 allocate all three
 * at the luma stride, but the callers pass what the image reports). */
inline void fill_yuv444(uint8_t* y, uint8_t* u, uint8_t* v, int w, int h,
                        int frame, int stride_y, int stride_u,
                        int stride_v) {
    for (int r = 0; r < h; ++r) {
        uint8_t* row = y + static_cast<size_t>(r) * stride_y;
        for (int c = 0; c < w; ++c)
            row[c] = static_cast<uint8_t>((c / 8 + r / 8 + frame * 3) & 0xff);
    }
    for (int r = 0; r < h; ++r) {
        uint8_t* ru = u + static_cast<size_t>(r) * stride_u;
        uint8_t* rv = v + static_cast<size_t>(r) * stride_v;
        for (int c = 0; c < w; ++c) {
            ru[c] = static_cast<uint8_t>((c * 3 + r * 5 + frame * 7) & 0xff);
            rv[c] = static_cast<uint8_t>((c * 7 + r * 3 + frame * 5) & 0xff);
        }
    }
}

/* "key=value[:key=value...]" - also accepts commas (x264 CLI style). */
inline std::vector<std::pair<std::string, std::string>> parse_params(
    const std::string& params) {
    std::vector<std::pair<std::string, std::string>> out;
    size_t start = 0;
    while (start < params.size()) {
        size_t end = params.find_first_of(":,", start);
        if (end == std::string::npos) end = params.size();
        std::string kv = params.substr(start, end - start);
        const size_t eq = kv.find('=');
        if (eq != std::string::npos)
            out.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        start = end + 1;
    }
    return out;
}

inline bool parse_size(const std::string& size, int* w, int* h) {
    const size_t x = size.find('x');
    if (x == std::string::npos) return false;
    *w = std::atoi(size.substr(0, x).c_str());
    *h = std::atoi(size.substr(x + 1).c_str());
    return *w > 0 && *h > 0;
}

inline bool write_nal(FILE* f, const void* data, int size) {
    return std::fwrite(data, 1, static_cast<size_t>(size), f) ==
           static_cast<size_t>(size);
}

/* ---- x264 ---------------------------------------------------------- */

/* `au_pts`, when set, receives one entry per non-empty access unit in
 * encoder output (decode) order: the picture's presentation PTS as
 * reported by x264 (pic_out.i_pts). A B-frame stream is therefore
 * paired with display-order timestamps while the AUs stay in decode
 * order - the container's packet shape. */
inline bool encode_x264(const std::string& path, int w, int h, int frames,
                        const std::string& params,
                        std::vector<int64_t>* au_pts = nullptr,
                        int csp = X264_CSP_I420, bool gray = false) {
    x264_param_t p;
    if (x264_param_default_preset(&p, "veryfast", nullptr) < 0) return false;
    for (const auto& kv : parse_params(params)) {
        if (x264_param_parse(&p, kv.first.c_str(), kv.second.c_str()) < 0)
            return false;
    }
    p.i_width = w;
    p.i_height = h;
    p.i_csp = csp;
    p.i_fps_num = 30;
    p.i_fps_den = 1;
    p.i_frame_total = frames;
    p.i_timebase_num = 1;
    p.i_timebase_den = 30;
    p.b_annexb = 1;
    x264_t* enc = x264_encoder_open(&p);
    if (!enc) return false;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        x264_encoder_close(enc);
        return false;
    }
    x264_picture_t pic;
    if (x264_picture_alloc(&pic, csp, w, h) < 0) {
        std::fclose(f);
        x264_encoder_close(enc);
        return false;
    }
    x264_picture_t out;
    x264_picture_init(&out);
    bool ok = true;
    auto emit = [&](x264_nal_t* nal, int nnal) {
        if (nnal <= 0) return;
        for (int n = 0; n < nnal; ++n)
            ok = ok && write_nal(f, nal[n].p_payload, nal[n].i_payload);
        if (au_pts) au_pts->push_back(out.i_pts);
    };
    for (int i = 0; i < frames && ok; ++i) {
        if (csp == X264_CSP_I444) {
            fill_yuv444(pic.img.plane[0], pic.img.plane[1], pic.img.plane[2],
                        w, h, i, pic.img.i_stride[0], pic.img.i_stride[1],
                        pic.img.i_stride[2]);
        } else {
            fill_yuv420(pic.img.plane[0], pic.img.plane[1], pic.img.plane[2],
                        w, h, i, pic.img.i_stride[0]);
        }
        if (gray) {
            /* neutral mid-gray texture: a decoded/imported gray frame must
             * survive YUV->RGB as a neutral pixel (P1-9 NVDEC EGL gate) */
            std::memset(pic.img.plane[0], 0x80,
                        static_cast<size_t>(pic.img.i_stride[0]) * h);
            std::memset(pic.img.plane[1], 0x80,
                        static_cast<size_t>(pic.img.i_stride[1]) * (h / 2));
            std::memset(pic.img.plane[2], 0x80,
                        static_cast<size_t>(pic.img.i_stride[2]) * (h / 2));
        }
        pic.i_pts = i;
        x264_nal_t* nal = nullptr;
        int nnal = 0;
        if (x264_encoder_encode(enc, &nal, &nnal, &pic, &out) < 0) {
            ok = false;
            break;
        }
        emit(nal, nnal);
    }
    /* drain delayed frames */
    x264_nal_t* nal = nullptr;
    int nnal = 0;
    while (ok && x264_encoder_delayed_frames(enc) > 0) {
        if (x264_encoder_encode(enc, &nal, &nnal, nullptr, &out) < 0) {
            ok = false;
            break;
        }
        emit(nal, nnal);
    }
    x264_picture_clean(&pic);
    x264_encoder_close(enc);
    std::fclose(f);
    return ok;
}

/* ---- x265 --------------------------------------------------------- */

/* `au_pts`, when set, receives one entry per access unit in encoder
 * output (decode) order: the picture's presentation PTS as reported by
 * x265 (pic_out->pts). Tests that feed decoder packets in decode order
 * use it to keep the container PTS mapping. */
inline bool encode_x265(const std::string& path, int w, int h, int frames,
                        const std::string& params, int bit_depth = 8,
                        int csp = X265_CSP_I420,
                        std::vector<int64_t>* au_pts = nullptr,
                        bool gray = false) {
    const x265_api* api = x265_api_get(bit_depth);
    if (!api) return false;
    x265_param* p = api->param_alloc();
    if (!p) return false;
    if (api->param_default_preset(p, "ultrafast", nullptr) < 0) {
        api->param_free(p);
        return false;
    }
    for (const auto& kv : parse_params(params)) {
        if (api->param_parse(p, kv.first.c_str(), kv.second.c_str()) < 0) {
            api->param_free(p);
            return false;
        }
    }
    p->sourceWidth = w;
    p->sourceHeight = h;
    p->internalCsp = csp;
    p->internalBitDepth = bit_depth;
    p->fpsNum = 30;
    p->fpsDenom = 1;
    p->totalFrames = frames;
    p->bAnnexB = 1;
    p->bRepeatHeaders = 1;
    x265_encoder* enc = api->encoder_open(p);
    if (!enc) {
        api->param_free(p);
        return false;
    }
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        api->encoder_close(enc);
        api->param_free(p);
        return false;
    }
    x265_picture* pic = api->picture_alloc();
    if (!pic) {
        std::fclose(f);
        api->encoder_close(enc);
        api->param_free(p);
        return false;
    }
    api->picture_init(p, pic);
    const int bps = bit_depth > 8 ? 2 : 1;
    const int stride = w * bps;
    int cw = w / 2, ch = h / 2;
    if (csp == X265_CSP_I422)
        ch = h;
    else if (csp == X265_CSP_I444)
        cw = w, ch = h;
    const int cstride = cw * bps;
    std::vector<uint8_t> y(static_cast<size_t>(stride) * h);
    std::vector<uint8_t> u(static_cast<size_t>(cstride) * ch);
    std::vector<uint8_t> v(static_cast<size_t>(cstride) * ch);
    bool ok = true;
    /* Returns the NAL count emitted by one encoder call (-1 on error);
     * 0 means the encoder is drained. */
    auto emit = [&](x265_picture* in) -> int {
        x265_nal* nal = nullptr;
        uint32_t nnal = 0;
        x265_picture out{};
        if (api->encoder_encode(enc, &nal, &nnal, in, &out) < 0) return -1;
        if (nnal > 0 && au_pts) au_pts->push_back(out.pts);
        for (uint32_t n = 0; n < nnal; ++n)
            if (!write_nal(f, nal[n].payload,
                           static_cast<int>(nal[n].sizeBytes)))
                return -1;
        return static_cast<int>(nnal);
    };
    for (int i = 0; i < frames && ok; ++i) {
        if (bps == 1) {
            if (csp == X265_CSP_I420) {
                fill_yuv420(y.data(), u.data(), v.data(), w, h, i, stride);
            } else {
                for (int r = 0; r < h; ++r)
                    for (int c = 0; c < w; ++c)
                        y[static_cast<size_t>(r) * stride + c] =
                            static_cast<uint8_t>((c / 8 + r / 8 + i * 3) & 0xff);
                for (int r = 0; r < ch; ++r)
                    for (int c = 0; c < cw; ++c) {
                        u[static_cast<size_t>(r) * cstride + c] =
                            static_cast<uint8_t>((c * 3 + r * 5 + i * 7) & 0xff);
                        v[static_cast<size_t>(r) * cstride + c] =
                            static_cast<uint8_t>((c * 7 + r * 3 + i * 5) & 0xff);
                    }
            }
        } else {
            auto* y16 = reinterpret_cast<uint16_t*>(y.data());
            auto* u16 = reinterpret_cast<uint16_t*>(u.data());
            auto* v16 = reinterpret_cast<uint16_t*>(v.data());
            for (int r = 0; r < h; ++r)
                for (int c = 0; c < w; ++c)
                    y16[r * (stride / 2) + c] = static_cast<uint16_t>(
                        ((c / 8 + r / 8 + i * 3) & 0xff) << 2);
            for (int r = 0; r < ch; ++r)
                for (int c = 0; c < cw; ++c) {
                    u16[r * (cstride / 2) + c] = static_cast<uint16_t>(
                        ((c * 3 + r * 5 + i * 7) & 0xff) << 2);
                    v16[r * (cstride / 2) + c] = static_cast<uint16_t>(
                        ((c * 7 + r * 3 + i * 5) & 0xff) << 2);
                }
        }
        if (gray) {
            if (bps == 1) {
                std::memset(y.data(), 0x80,
                            static_cast<size_t>(stride) * h);
                std::memset(u.data(), 0x80,
                            static_cast<size_t>(cstride) * ch);
                std::memset(v.data(), 0x80,
                            static_cast<size_t>(cstride) * ch);
            } else {
                auto* y16 = reinterpret_cast<uint16_t*>(y.data());
                auto* u16 = reinterpret_cast<uint16_t*>(u.data());
                auto* v16 = reinterpret_cast<uint16_t*>(v.data());
                std::fill(y16, y16 + static_cast<size_t>(stride / 2) * h,
                          static_cast<uint16_t>(512));
                std::fill(u16, u16 + static_cast<size_t>(cstride / 2) * ch,
                          static_cast<uint16_t>(512));
                std::fill(v16, v16 + static_cast<size_t>(cstride / 2) * ch,
                          static_cast<uint16_t>(512));
            }
        }
        pic->planes[0] = y.data();
        pic->planes[1] = u.data();
        pic->planes[2] = v.data();
        pic->stride[0] = stride;
        pic->stride[1] = cstride;
        pic->stride[2] = cstride;
        pic->bitDepth = bit_depth;
        pic->colorSpace = csp;
        pic->pts = i;
        ok = emit(pic) >= 0;
    }
    /* x265 has no delayed-frame query in the public API struct: feed
     * null pictures until it stops producing NAL units. */
    for (int guard = 0; ok && guard < 64; ++guard) {
        const int nnal = emit(nullptr);
        if (nnal < 0) {
            ok = false;
            break;
        }
        if (nnal == 0) break;
    }
    api->picture_free(pic);
    api->encoder_close(enc);
    api->param_free(p);
    std::fclose(f);
    return ok;
}

/* ---- libvpx VP9 (IVF) ---------------------------------------------- */

inline void ivf_header(uint8_t* h, int w, int h_, int fps, uint32_t frames) {
    auto put16 = [](uint8_t* p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
    };
    auto put32 = [](uint8_t* p, uint32_t v) {
        for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
    };
    std::memset(h, 0, 32);
    std::memcpy(h, "DKIF", 4);
    put16(h + 4, 0);
    put16(h + 6, 32);
    std::memcpy(h + 8, "VP90", 4);
    put16(h + 12, static_cast<uint16_t>(w));
    put16(h + 14, static_cast<uint16_t>(h_));
    put32(h + 16, static_cast<uint32_t>(fps));
    put32(h + 20, 1);
    put32(h + 24, frames);
}

inline bool encode_vp9_ivf(const std::string& path, int w, int h, int frames,
                           const std::string& params, bool ten_bit = false,
                           bool gray = false, bool i444 = false) {
    vpx_codec_enc_cfg_t cfg;
    if (vpx_codec_enc_config_default(vpx_codec_vp9_cx(), &cfg, 0) !=
        VPX_CODEC_OK)
        return false;
    cfg.g_w = static_cast<unsigned>(w);
    cfg.g_h = static_cast<unsigned>(h);
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 30;
    cfg.g_pass = VPX_RC_ONE_PASS;
    cfg.rc_target_bitrate = 800;
    cfg.g_lag_in_frames = 0;
    cfg.kf_max_dist = 16;
    cfg.g_threads = 1;
    /* libvpx keeps the default profile 0 / 8-bit input unless told:
     * the HIGHBITDEPTH flag alone still emits a profile-0 stream from
     * the top bytes of I42016. Pin profile and input depth. */
    if (ten_bit) {
        cfg.g_profile = 2;
        cfg.g_input_bit_depth = 10;
        cfg.g_bit_depth = VPX_BITS_10;
    } else if (i444) {
        /* Profile 1 = 4:2:2/4:4:4 8-bit: the out-of-face shape for the
         * direct VP9 decode contract (TD-31). */
        cfg.g_profile = 1;
    }
    bool lossless = false;
    bool error_resilient = false;
    int tile_columns = -1;
    int passes = 1;
    for (const auto& kv : parse_params(params)) {
        if (kv.first == "g" || kv.first == "keyint")
            cfg.kf_max_dist = static_cast<unsigned>(std::atoi(kv.second.c_str()));
        else if (kv.first == "lag-in-frames" || kv.first == "lag_in_frames")
            cfg.g_lag_in_frames = static_cast<unsigned>(
                std::atoi(kv.second.c_str()));
        else if (kv.first == "tile-columns" || kv.first == "tile_columns")
            tile_columns = std::atoi(kv.second.c_str());
        else if (kv.first == "lossless")
            lossless = std::atoi(kv.second.c_str()) != 0;
        else if (kv.first == "error-resilient" ||
                 kv.first == "error_resilient")
            error_resilient = std::atoi(kv.second.c_str()) != 0;
        else if (kv.first == "passes")
            passes = std::atoi(kv.second.c_str()) == 2 ? 2 : 1;
    }

    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    uint8_t hdr[32];
    ivf_header(hdr, w, h, 30, static_cast<uint32_t>(frames));
    bool ok = std::fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
    vpx_image_t img;
    vpx_img_fmt_t fmt = ten_bit ? VPX_IMG_FMT_I42016
                                : (i444 ? VPX_IMG_FMT_I444 : VPX_IMG_FMT_I420);
    if (!vpx_img_alloc(&img, fmt, static_cast<unsigned>(w),
                       static_cast<unsigned>(h), 1)) {
        std::fclose(f);
        return false;
    }

    /* 2-pass exists for one reason (params: passes=2): libvpx emits
     * auto-alt-ref - invisible ARF subframes inside two-subframe
     * superframes - only on the last pass of a multi-pass encode; a
     * one-pass "lag-in-frames" stream contains none (measured: 0
     * hidden frames in 40). Only the last pass writes IVF blocks; the
     * first pass contributes the stats buffer. */
    std::vector<uint8_t> stats;
    for (int pass = 0; pass < passes && ok; ++pass) {
        const bool write_frames = (pass == passes - 1);
        cfg.g_pass = passes == 1 ? VPX_RC_ONE_PASS
                                 : (pass == 0 ? VPX_RC_FIRST_PASS
                                              : VPX_RC_LAST_PASS);
        if (passes == 2 && pass == 1) {
            cfg.rc_twopass_stats_in.buf = stats.data();
            cfg.rc_twopass_stats_in.sz = stats.size();
        }
        vpx_codec_ctx_t codec;
        if (vpx_codec_enc_init(&codec, vpx_codec_vp9_cx(), &cfg,
                               ten_bit ? VPX_CODEC_USE_HIGHBITDEPTH : 0) !=
            VPX_CODEC_OK) {
            ok = false;
            break;
        }
        if (lossless)
            vpx_codec_control(&codec, VP9E_SET_LOSSLESS, 1);
        if (tile_columns >= 0)
            vpx_codec_control(&codec, VP9E_SET_TILE_COLUMNS, tile_columns);
#ifdef VP9E_SET_ERROR_RESILIENT_MODE
        if (error_resilient)
            vpx_codec_control(&codec, VP9E_SET_ERROR_RESILIENT_MODE, 1);
#else
        (void)error_resilient;
#endif
        auto drain = [&]() {
            bool got_frame = false;
            vpx_codec_iter_t it = nullptr;
            while (const vpx_codec_cx_pkt_t* pkt =
                       vpx_codec_get_cx_data(&codec, &it)) {
                if (pkt->kind == VPX_CODEC_STATS_PKT) {
                    if (!write_frames) {
                        const uint8_t* b =
                            static_cast<const uint8_t*>(
                                pkt->data.twopass_stats.buf);
                        stats.insert(stats.end(), b,
                                     b + pkt->data.twopass_stats.sz);
                    }
                    continue;
                }
                if (pkt->kind != VPX_CODEC_CX_FRAME_PKT) continue;
                got_frame = true;
                if (!write_frames) continue;
                uint8_t fh[12] = {0};
                const uint32_t size =
                    static_cast<uint32_t>(pkt->data.frame.sz);
                for (int b = 0; b < 4; ++b)
                    fh[b] = static_cast<uint8_t>(size >> (8 * b));
                for (int b = 0; b < 8; ++b)
                    fh[4 + b] = static_cast<uint8_t>(
                        static_cast<uint64_t>(pkt->data.frame.pts) >> (8 * b));
                ok = ok && std::fwrite(fh, 1, sizeof(fh), f) == sizeof(fh) &&
                     std::fwrite(pkt->data.frame.buf, 1, size, f) == size;
            }
            return got_frame;
        };
        for (int i = 0; i < frames && ok; ++i) {
            if (gray) {
                /* Neutral gray: 128 in 8-bit, 512 in 10-bit. memset(0)
                 * would encode black with zero chroma - after YUV->RGB
                 * that is a saturated green, not gray. */
                const int v = ten_bit ? 512 : 0x80;
                auto fill = [&](uint8_t* p, int plane, int rows) {
                    for (int r = 0; r < rows; ++r) {
                        uint8_t* row =
                            p + static_cast<size_t>(r) * img.stride[plane];
                        if (ten_bit) {
                            auto* w16 = reinterpret_cast<uint16_t*>(row);
                            for (int c = 0; c < img.stride[plane] / 2; ++c)
                                w16[c] = static_cast<uint16_t>(v);
                        } else {
                            std::memset(
                                row, v,
                                static_cast<size_t>(img.stride[plane]));
                        }
                    }
                };
                fill(img.planes[VPX_PLANE_Y], 0, h);
                fill(img.planes[VPX_PLANE_U], 1, h / 2);
                fill(img.planes[VPX_PLANE_V], 2, h / 2);
            } else if (i444) {
                fill_yuv444(img.planes[VPX_PLANE_Y], img.planes[VPX_PLANE_U],
                            img.planes[VPX_PLANE_V], w, h, i, img.stride[0],
                            img.stride[1], img.stride[2]);
            } else if (!ten_bit) {
                fill_yuv420(img.planes[VPX_PLANE_Y], img.planes[VPX_PLANE_U],
                            img.planes[VPX_PLANE_V], w, h, i, img.stride[0]);
            } else {
                for (int r = 0; r < h; ++r)
                    for (int c = 0; c < w; ++c)
                        reinterpret_cast<uint16_t*>(img.planes[VPX_PLANE_Y])[
                            r * (img.stride[0] / 2) + c] =
                            static_cast<uint16_t>(((c / 8 + r / 8 + i * 3) &
                                                   0xff)
                                                  << 2);
                for (int r = 0; r < h / 2; ++r)
                    for (int c = 0; c < w / 2; ++c) {
                        reinterpret_cast<uint16_t*>(img.planes[VPX_PLANE_U])[
                            r * (img.stride[1] / 2) + c] =
                            static_cast<uint16_t>(((c * 3 + r * 5 + i * 7) &
                                                   0xff)
                                                  << 2);
                        reinterpret_cast<uint16_t*>(img.planes[VPX_PLANE_V])[
                            r * (img.stride[2] / 2) + c] =
                            static_cast<uint16_t>(((c * 7 + r * 3 + i * 5) &
                                                   0xff)
                                                  << 2);
                    }
            }
            if (vpx_codec_encode(&codec, &img, i, 1, 0,
                                 VPX_DL_GOOD_QUALITY) != VPX_CODEC_OK) {
                ok = false;
                break;
            }
            drain();
        }
        while (ok && vpx_codec_encode(&codec, nullptr, frames, 1, 0,
                                      VPX_DL_GOOD_QUALITY) == VPX_CODEC_OK) {
            if (!drain()) break;
        }
        vpx_codec_destroy(&codec);
    }
    vpx_img_free(&img);
    std::fclose(f);
    return ok;
}

} // namespace ucodec_corpus

#endif /* UCODEC_TESTS_UNIT_CORPUS_GEN_H */
