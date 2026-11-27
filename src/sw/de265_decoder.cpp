// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct libde265 engine: the hevc software decoder bound to libde265.
 * Fills the "de265" chain slot (the software tail of the hevc decode
 * chain). Annex-B NALs are split locally and pushed one by one so the
 * decoder can attach the packet PTS to the picture it produces.
 *
 * Output is the decoder's native 4:2:0 layout: YUV420P for 8-bit and
 * YUV420P10 (planar, 10 bits in the low bits) for 10-bit streams -
 * the same public faces the VAAPI/software reference surfaces use.
 *
 * Stream shape contract: the public RAM face can only carry 4:2:0 at
 * 8 or 10 bits. libde265 happily allocates 4:2:2/4:4:4/12-bit images,
 * but nothing downstream can express them, so those combinations are
 * refused instead of decoded into a callback that never fires. The
 * shape is parsed engine-neutrally from the stream's own parameter
 * sets (src/parse/hevc_ps.h): hvcC extradata is checked at create,
 * Annex-B streams at the first VCL NAL (see docs/API.md). */
#include "../decode/decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"
#include "../parse/hevc_ps.h"

#include <libde265/de265.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace ucodec {

namespace {

struct NalView {
    const uint8_t* data = nullptr;
    int size = 0;
};

/* Annex-B iterator: returns NAL payloads without the start code and
 * without the zero bytes that belong to the next start code. */
std::vector<NalView> split_annexb(const uint8_t* data, int size) {
    std::vector<NalView> out;
    int i = 0;
    while (i + 3 <= size) {
        int sc = -1;
        int sc_len = 0;
        for (int p = i; p + 3 <= size; ++p) {
            if (data[p] == 0 && data[p + 1] == 0) {
                if (data[p + 2] == 1) {
                    sc = p;
                    sc_len = 3;
                    break;
                }
                if (p + 3 < size && data[p + 2] == 0 && data[p + 3] == 1) {
                    sc = p;
                    sc_len = 4;
                    break;
                }
            }
        }
        if (sc < 0) break;
        const int nal_start = sc + sc_len;
        int next_sc = -1;
        for (int p = nal_start; p + 3 <= size; ++p) {
            if (data[p] == 0 && data[p + 1] == 0 &&
                (data[p + 2] == 1 ||
                 (p + 3 < size && data[p + 2] == 0 && data[p + 3] == 1))) {
                next_sc = p;
                break;
            }
        }
        const int nal_end = next_sc < 0 ? size : next_sc;
        if (nal_end > nal_start) {
            out.push_back({data + nal_start, nal_end - nal_start});
        }
        if (next_sc < 0) break;
        i = next_sc;
    }
    return out;
}

/* Slice-bearing NAL types (0..9 non-IRAP, 16..22 IRAP). Reserved VCL
 * types 23..31 carry no slice header and must not be probed. */
bool is_slice_nal(int type) {
    return (type >= 0 && type <= 9) ||
           (type >= parse::HEVC_NAL_BLA_W_LP &&
            type <= parse::HEVC_NAL_RSV_IRAP_VCL23);
}

const char* chroma_name(int idc) {
    switch (idc) {
    case 0:
        return "4:0:0";
    case 1:
        return "4:2:0";
    case 2:
        return "4:2:2";
    case 3:
        return "4:4:4";
    default:
        return "unknown";
    }
}

/* The direct engine's public face is 4:2:0 8/10-bit (YUV420P /
 * YUV420P10). Everything else is undeliverable, not merely
 * undecodable - libde265 allocates the images, the callback contract
 * has no format to hand them out as. */
bool sps_supported(const parse::HevcSps& sps, std::string* why) {
    if (sps.chroma_format_idc != 1 || sps.separate_colour_plane_flag) {
        if (why) {
            *why = std::string("libde265 direct: chroma ") +
                   chroma_name(sps.chroma_format_idc) +
                   " outside the 4:2:0 output contract";
        }
        return false;
    }
    if ((sps.bit_depth != 8 && sps.bit_depth != 10) ||
        (sps.bit_depth_chroma != 8 && sps.bit_depth_chroma != 10) ||
        sps.bit_depth != sps.bit_depth_chroma) {
        if (why) {
            *why = "libde265 direct: bit depth " +
                   std::to_string(sps.bit_depth) + "/" +
                   std::to_string(sps.bit_depth_chroma) +
                   " outside the 8/10-bit output contract";
        }
        return false;
    }
    return true;
}

/* Parse one VPS/SPS/PPS NAL into the engine-neutral store. Returns
 * false for non-parameter-set NALs and for rejected syntax; the
 * caller treats both as "nothing new to record". */
bool parse_param_set(parse::HevcParamSets* ps, const uint8_t* data, int size) {
    if (!data || size < 3) return false;
    const int type = (data[0] >> 1) & 0x3f;
    if (type != parse::HEVC_NAL_VPS && type != parse::HEVC_NAL_SPS &&
        type != parse::HEVC_NAL_PPS) {
        return false;
    }
    std::vector<uint8_t> scratch;
    const uint8_t* rbsp = parse::unescape_rbsp(data + 2, size - 2, &scratch);
    const int rbsp_size = rbsp == scratch.data()
                              ? static_cast<int>(scratch.size())
                              : size - 2;
    parse::BitReader rb(rbsp, rbsp_size);
    if (type == parse::HEVC_NAL_VPS) return ps->put_vps(&rb);
    if (type == parse::HEVC_NAL_SPS) return ps->put_sps(&rb);
    return ps->put_pps(&rb);
}

/* Create-time shape gate for length-prefixed sessions: walk hvcC (or
 * an Annex-B extradata blob) and refuse when every SPS it carries is
 * outside the contract. A blob that cannot be walked, or that carries
 * no SPS at all, stays "unknown" - the first VCL NAL then decides, so
 * create never claims knowledge it does not have. */
bool extradata_supported(const std::vector<uint8_t>& xd,
                         parse::HevcParamSets* ps, std::string* why) {
    if (xd.size() < 2) return true;
    if (xd.size() >= 3 && xd[0] == 0 && xd[1] == 0 &&
        (xd[2] == 1 ||
         (xd.size() >= 4 && xd[2] == 0 && xd[3] == 1))) {
        /* Annex-B extradata: same NAL walk as the packet path. */
        std::vector<parse::RawNal> nals;
        if (!parse::split_annexb(xd.data(), static_cast<int>(xd.size()),
                                 &nals)) {
            return true;
        }
        for (const parse::RawNal& nal : nals)
            parse_param_set(ps, nal.data, nal.size);
    } else if (xd[0] == 1 && xd.size() >= 23) {
        /* ISO/IEC 14496-15 hvcC: 22 header bytes, then arrays. */
        int pos = 22;
        const int arrays = xd[static_cast<size_t>(pos++)];
        for (int a = 0; a < arrays; ++a) {
            if (pos + 3 > static_cast<int>(xd.size())) return true;
            const int type = xd[static_cast<size_t>(pos++)] & 0x3f;
            const int cnt = (xd[static_cast<size_t>(pos)] << 8) |
                            xd[static_cast<size_t>(pos + 1)];
            pos += 2;
            for (int j = 0; j < cnt; ++j) {
                if (pos + 2 > static_cast<int>(xd.size())) return true;
                const int len = (xd[static_cast<size_t>(pos)] << 8) |
                                xd[static_cast<size_t>(pos + 1)];
                pos += 2;
                if (len <= 0 || pos + len > static_cast<int>(xd.size()))
                    return true;
                if (type == parse::HEVC_NAL_VPS ||
                    type == parse::HEVC_NAL_SPS ||
                    type == parse::HEVC_NAL_PPS) {
                    parse_param_set(ps, xd.data() + pos, len);
                }
                pos += len;
            }
        }
    } else {
        return true; /* not hvcC / Annex-B: first VCL decides */
    }

    bool have_sps = false;
    bool any_supported = false;
    std::string rejected;
    for (int id = 0; id < parse::kHevcMaxSpsCount; ++id) {
        const parse::HevcSps* sps = ps->sps(id);
        if (!sps) continue;
        have_sps = true;
        std::string detail;
        if (sps_supported(*sps, &detail)) {
            any_supported = true;
        } else if (rejected.empty()) {
            rejected = detail;
        }
    }
    if (!have_sps || any_supported) return true;
    if (why) *why = rejected;
    return false;
}

class De265Decoder final : public IDecoderImpl {
public:
    explicit De265Decoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason, ucodec_status* status) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "hevc" || !desc_) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "libde265 engine serves hevc only");
        }
        if (cfg_.output != UCODEC_OUTPUT_RAM) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "libde265 engine delivers RAM frames only");
        }
        /* hvcC / Annex-B extradata pins the stream shape before a
         * single packet is fed: refuse the session instead of
         * answering OK and never delivering a frame. */
        if (!cfg_.extradata.empty()) {
            std::string shape_why;
            if (!extradata_supported(cfg_.extradata, &ps_, &shape_why)) {
                if (status) *status = UCODEC_ERR_UNSUPPORTED;
                return fail(reason, UCODEC_ERR_UNSUPPORTED, shape_why);
            }
        }
        ctx_ = de265_new_decoder();
        if (!ctx_) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "de265_new_decoder failed");
        }
        /* P1-7 thread budget (see worker_threads()): 1 = no workers, the
         * whole decode runs in the calling thread. */
        const int workers = worker_threads();
        if (workers > 0) {
            const de265_error werr =
                de265_start_worker_threads(ctx_, workers);
            /* libde265 answers a warning for "limited to the maximum"
             * and for streams without WPP (nothing to parallelise);
             * de265_isOK accepts warnings, only a hard error fails. */
            if (!de265_isOK(werr)) {
                return fail(reason, UCODEC_ERR_SW_FAILED,
                            std::string("de265_start_worker_threads: ") +
                                de265_get_error_text(werr));
            }
        }
        return UCODEC_OK;
    }

    /* P1-7: every thread count is the same picture stream - with the
     * heap made deterministic (MALLOC_PERTURB_), 0/1/2/4/8 workers hash
     * identically and match FFmpeg's native decoder frame for frame
     * (720p/1080p WPP + B-pyramid streams, measured 2026-11-27). */
    bool supports_threads() const override { return true; }

    ~De265Decoder() override {
        if (ctx_) de265_free_decoder(ctx_);
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (!cb.ram) return UCODEC_OK; /* DMABUF sessions never pick SW */
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;

        const auto nals = split_annexb(data, size);
        if (nals.empty()) {
            err_ = "annexb: no NAL found";
            return UCODEC_ERR_INVALID_ARG;
        }
        std::vector<uint8_t> scratch;
        /* Push every NAL; the VCL NALs carry the packet PTS. Close the
         * access unit with push_end_of_NAL (not end_of_frame: that
         * makes libde265 flush its reorder buffer on every AU and
         * deliver decode order). Leaving the AU open lets the parser
         * hold the slice until the next packet, which on 1.0.16
         * reconstructs the B pictures after their future reference
         * with stale state (E5b crossval frame 13). */
        for (const NalView& nal : nals) {
            if (nal.size <= 0 || !nal.data) continue;
            const int ntype = (nal.data[0] >> 1) & 0x3f;
            if (ntype == parse::HEVC_NAL_VPS || ntype == parse::HEVC_NAL_SPS ||
                ntype == parse::HEVC_NAL_PPS) {
                /* Engine-neutral store: resolves PPS/SPS for the VCL
                 * gate and keeps working across PS-less samples. */
                parse_param_set(&ps_, nal.data, nal.size);
            }
            const bool vcl = ntype <= 31;
            if (is_slice_nal(ntype)) {
                const ucodec_status shape = check_vcl_shape(nal, ntype,
                                                            &scratch);
                if (shape != UCODEC_OK) return shape;
            }
            const de265_PTS nts =
                vcl ? static_cast<de265_PTS>(pts) : DE265_PTS_NONE;
            const de265_error err =
                de265_push_NAL(ctx_, nal.data, nal.size, nts, nullptr);
            if (!de265_isOK(err)) {
                err_ = std::string("de265_push_NAL: ") +
                       de265_get_error_text(err);
                ULOG_DEBUG("de265-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
        }
        de265_push_end_of_NAL(ctx_);
        return drain_decode(cb);
    }

    ucodec_status flush(const FrameCb& cb) override {
        if (!ctx_ || !cb.ram) return UCODEC_OK;
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        /* Annex-B streams from live encoders need not carry an EOS NAL;
         * libde265's push_NAL path uses it to release the trailing
         * reordered pictures. Emit EOS_NUT (type 36) before the flush. */
        {
            static const uint8_t eos[2] = {36 << 1, 0x01};
            const de265_error eerr =
                de265_push_NAL(ctx_, eos, 2, DE265_PTS_NONE, nullptr);
            if (!de265_isOK(eerr)) {
                err_ = std::string("de265_push_NAL(EOS): ") +
                       de265_get_error_text(eerr);
                return UCODEC_ERR_SW_FAILED;
            }
        }
        const de265_error err = de265_flush_data(ctx_);
        if (!de265_isOK(err)) {
            err_ = std::string("de265_flush_data: ") +
                   de265_get_error_text(err);
            return UCODEC_ERR_SW_FAILED;
        }
        /* End-of-stream: keep calling de265_decode even if it reports
         * WAITING_FOR_INPUT_DATA until the output queue stops producing
         * pictures. The final display-order pictures can sit behind that
         * status (the last B-frame pump), and drain_decode's single
         * stall-return would drop them. */
        for (int guard = 0; guard < 64; ++guard) {
            int more = 1;
            const de265_error derr = de265_decode(ctx_, &more);
            const size_t before = delivered_;
            const ucodec_status drained = drain_pictures(cb);
            ULOG_DEBUG("de265 flush: err=%d more=%d pics=%zu->%zu pending_nals=%d",
                       static_cast<int>(derr), more, before, delivered_,
                       de265_get_number_of_NAL_units_pending(ctx_));
            if (drained != UCODEC_OK) return drained;
            if (!de265_isOK(derr) &&
                derr != DE265_ERROR_WAITING_FOR_INPUT_DATA) {
                err_ = std::string("de265_decode(flush): ") +
                       de265_get_error_text(derr);
                ULOG_DEBUG("de265-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            if (!more) break;
            if (derr == DE265_ERROR_WAITING_FOR_INPUT_DATA &&
                delivered_ == before)
                break;
        }
        return shape_unsupported_ ? UCODEC_ERR_UNSUPPORTED : UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "de265"; }
    const std::string& last_error() const override { return err_; }

private:
    static constexpr de265_PTS DE265_PTS_NONE =
        std::numeric_limits<de265_PTS>::min();

    /* Worker threads for this session. The session budget
     * (ucodec_decoder_set_threads) wins over the historic
     * UCODEC_DEC_THREADS process override; both are capped at libde265's
     * own maximum (it starts 32 workers and warns above that, measured:
     * requests of 40/100/256 all land on 32). Budget 1 means no workers:
     * libde265 decodes in the calling thread unless
     * de265_start_worker_threads() is called. */
    int worker_threads() const {
        if (cfg_.threads == 1) return 0;
        if (cfg_.threads >= 2) return std::min(cfg_.threads, kMaxWorkers);
        if (const char* t = ::getenv("UCODEC_DEC_THREADS")) {
            const int threads = std::atoi(t);
            if (threads > 0) return std::min(threads, kMaxWorkers);
        }
        return default_workers();
    }

    /* libde265's worker ceiling (de265.h: it limits the count itself). */
    static constexpr int kMaxWorkers = 32;
    /* Workers for a session without a budget: min(cpu, 4). 4 is the
     * throughput knee on every measured shape (interleaved A/B on a
     * 16-core desktop, 1080p WPP + B frames: 0 workers 58 fps, 4 ->
     * 118; 4K: 19 -> 36). The decode is bit-exact for every count, so
     * the default only trades cores for speed; the one caveat is the
     * upstream uninitialized read (docs/TECH-DEBT.md TD-35). */
    static constexpr int kDefaultMaxWorkers = 4;
    static int default_workers() {
        unsigned cores = std::thread::hardware_concurrency();
        if (cores == 0) cores = 1;
        return static_cast<int>(
            std::min<unsigned>(cores, kDefaultMaxWorkers));
    }

    ucodec_status drain_decode(const FrameCb& cb) {
        int more = 1;
        while (more) {
            const de265_error err = de265_decode(ctx_, &more);
            const ucodec_status drained = drain_pictures(cb);
            if (drained != UCODEC_OK) return drained;
            if (err == DE265_ERROR_WAITING_FOR_INPUT_DATA) {
                /* Not a failure: the fed NALs formed no complete AU
                 * yet, or the queue is drained. The next decode() call
                 * (or flush) continues. */
                return shape_unsupported_ ? UCODEC_ERR_UNSUPPORTED
                                          : UCODEC_OK;
            }
            if (!de265_isOK(err)) {
                err_ = std::string("de265_decode: ") +
                       de265_get_error_text(err);
                ULOG_DEBUG("de265-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
        }
        return shape_unsupported_ ? UCODEC_ERR_UNSUPPORTED : UCODEC_OK;
    }

    /* Shape gate for one VCL NAL: resolve its PPS/SPS through the
     * engine-neutral store before libde265 sees it. Returning OK lets
     * the decoder decide when the prefix is unreadable (truncated or
     * reserved syntax); the shape must never turn into a silent
     * "OK + zero frames". */
    ucodec_status check_vcl_shape(const NalView& nal, int ntype,
                                  std::vector<uint8_t>* scratch) {
        if (nal.size < 2) return UCODEC_OK;
        const uint8_t* rbsp =
            parse::unescape_rbsp(nal.data + 2, nal.size - 2, scratch);
        const int rbsp_size = rbsp == scratch->data()
                                  ? static_cast<int>(scratch->size())
                                  : nal.size - 2;
        parse::BitReader rb(rbsp, rbsp_size);
        const int first_slice = static_cast<int>(rb.u1());
        if (parse::hevc_is_irap(ntype)) rb.u1(); /* no_output_of_prior */
        const int pps_id = static_cast<int>(rb.ue());
        if (rb.overread()) return UCODEC_OK; /* libde265 reports it */
        const parse::HevcPps* pps = ps_.pps(pps_id);
        const parse::HevcSps* sps = pps ? ps_.sps(pps->sps_id) : nullptr;
        if (!sps) {
            if (!first_slice) return UCODEC_OK;
            shape_unsupported_ = true;
            err_ = "libde265 direct: slice references a parameter set the "
                   "session never received";
            ULOG_WARN("de265-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        std::string why;
        if (!sps_supported(*sps, &why)) {
            shape_unsupported_ = true;
            err_ = why;
            ULOG_WARN("de265-direct: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        return UCODEC_OK;
    }

    /* Drain the decoder output queue. de265_get_next_picture() already
     * removes (releases) the picture; calling de265_release_next_picture
     * a second time pops the NEXT queued picture - at EOS two pictures
     * become ready together and the second one was silently discarded.
     * That was the N-1 frame count on reordered streams. */
    ucodec_status drain_pictures(const FrameCb& cb) {
        ucodec_status st = UCODEC_OK;
        while (const de265_image* img = de265_get_next_picture(ctx_)) {
            if (!deliver(img, cb) && st == UCODEC_OK) {
                st = shape_unsupported_ ? UCODEC_ERR_UNSUPPORTED
                                        : UCODEC_ERR_SW_FAILED;
            }
        }
        return st;
    }

    bool deliver(const de265_image* img, const FrameCb& cb) {
        if (de265_get_chroma_format(img) != de265_chroma_420) {
            set_undeliverable("libde265 direct: decoded picture is not "
                              "4:2:0; no public frame face exists");
            return false;
        }
        const int bits = de265_get_bits_per_pixel(img, 0);
        const int cbits_u = de265_get_bits_per_pixel(img, 1);
        const int cbits_v = de265_get_bits_per_pixel(img, 2);
        if ((bits != 8 && bits != 10) || cbits_u != bits ||
            cbits_v != bits) {
            set_undeliverable("libde265 direct: decoded bit depth " +
                              std::to_string(bits) + "/" +
                              std::to_string(cbits_u) + "/" +
                              std::to_string(cbits_v) +
                              " outside the 8/10-bit output contract");
            return false;
        }
        int stride_y = 0, stride_u = 0, stride_v = 0;
        const uint8_t* y = de265_get_image_plane(img, 0, &stride_y);
        const uint8_t* u = de265_get_image_plane(img, 1, &stride_u);
        const uint8_t* v = de265_get_image_plane(img, 2, &stride_v);
        if (!y || !u || !v) {
            err_ = "libde265 returned a picture without planes";
            return false;
        }
        ucodec_frame out{};
        out.data[0] = const_cast<uint8_t*>(y);
        out.data[1] = const_cast<uint8_t*>(u);
        out.data[2] = const_cast<uint8_t*>(v);
        out.linesize[0] = stride_y;
        out.linesize[1] = stride_u;
        out.linesize[2] = stride_v;
        out.format = bits == 10 ? UCODEC_FMT_YUV420P10 : UCODEC_FMT_YUV420P;
        out.width = de265_get_image_width(img, 0);
        out.height = de265_get_image_height(img, 0);
        const de265_PTS pts = de265_get_image_PTS(img);
        out.pts = pts == DE265_PTS_NONE ? 0 : static_cast<int64_t>(pts);
        cb.ram(&out, cb.user);
        ULOG_DEBUG("de265 deliver: pts=%lld %dx%d fmt=%d",
                   (long long)out.pts, out.width, out.height, out.format);
        ++delivered_;
        return true;
    }

    void set_undeliverable(const std::string& msg) {
        err_ = msg;
        shape_unsupported_ = true;
        ULOG_WARN("de265-direct: %s", msg.c_str());
    }

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("de265-direct: %s", msg.c_str());
        return st;
    }

    DecConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    de265_decoder_context* ctx_ = nullptr;
    parse::HevcParamSets ps_;
    bool shape_unsupported_ = false;
    size_t delivered_ = 0;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_de265_decoder(const DecConfig& cfg,
                                                    std::string* reason,
                                                    ucodec_status* status) {
    auto dec = std::make_unique<De265Decoder>(cfg);
    if (dec->init(reason, status) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
