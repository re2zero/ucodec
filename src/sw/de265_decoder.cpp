// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct libde265 engine: the hevc software decoder bound to libde265.
 * Fills the "de265" chain slot (the software tail of the hevc decode
 * chain). Annex-B NALs are split locally and pushed one by one so the
 * decoder can attach the packet PTS to the picture it produces.
 *
 * Output is the decoder's native 4:2:0 layout: YUV420P for 8-bit and
 * YUV420P10 (planar, 10 bits in the low bits) for 10-bit streams -
 * the same public faces the VAAPI/software reference surfaces use. */
#include "../decode/decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"

#include <libde265/de265.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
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

class De265Decoder final : public IDecoderImpl {
public:
    explicit De265Decoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "hevc" || !desc_) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "libde265 engine serves hevc only");
        }
        if (cfg_.output != UCODEC_OUTPUT_RAM) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "libde265 engine delivers RAM frames only");
        }
        ctx_ = de265_new_decoder();
        if (!ctx_) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "de265_new_decoder failed");
        }
        if (const char* t = ::getenv("UCODEC_DEC_THREADS")) {
            const int threads = std::atoi(t);
            if (threads > 0) de265_start_worker_threads(ctx_, threads);
        }
        return UCODEC_OK;
    }

    ~De265Decoder() override {
        if (ctx_) de265_free_decoder(ctx_);
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (!cb.ram) return UCODEC_OK; /* DMABUF sessions never pick SW */

        const auto nals = split_annexb(data, size);
        if (nals.empty()) {
            err_ = "annexb: no NAL found";
            return UCODEC_ERR_INVALID_ARG;
        }
        /* Push every NAL; the VCL NALs carry the packet PTS. Close the
         * access unit with push_end_of_NAL (not end_of_frame: that
         * makes libde265 flush its reorder buffer on every AU and
         * deliver decode order). Leaving the AU open lets the parser
         * hold the slice until the next packet, which on 1.0.16
         * reconstructs the B pictures after their future reference
         * with stale state (E5b crossval frame 13). */
        for (const NalView& nal : nals) {
            if (nal.size <= 0) continue;
            const bool vcl = ((nal.data[0] >> 1) & 0x3f) <= 31;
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
         * pictures. The final display-order picture can sit behind that
         * status (the last B-frame pump), and drain_decode's single
         * stall-return would drop it. */
        for (int guard = 0; guard < 64; ++guard) {
            int more = 1;
            const de265_error derr = de265_decode(ctx_, &more);
            const size_t before = delivered_;
            drain_pictures(cb);
            ULOG_DEBUG("de265 flush: err=%d more=%d pics=%zu->%zu pending_nals=%d",
                       static_cast<int>(derr), more, before, delivered_,
                       de265_get_number_of_NAL_units_pending(ctx_));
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
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "de265"; }
    const std::string& last_error() const override { return err_; }

private:
    static constexpr de265_PTS DE265_PTS_NONE =
        std::numeric_limits<de265_PTS>::min();

    ucodec_status drain_decode(const FrameCb& cb) {
        int more = 1;
        while (more) {
            const de265_error err = de265_decode(ctx_, &more);
            if (err == DE265_ERROR_WAITING_FOR_INPUT_DATA) {
                /* Not a failure: the fed NALs formed no complete AU
                 * yet, or the queue is drained. The next decode() call
                 * (or flush) continues. */
                drain_pictures(cb);
                return UCODEC_OK;
            }
            if (!de265_isOK(err)) {
                err_ = std::string("de265_decode: ") +
                       de265_get_error_text(err);
                ULOG_DEBUG("de265-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            drain_pictures(cb);
        }
        return UCODEC_OK;
    }

    void drain_pictures(const FrameCb& cb) {
        while (const de265_image* img = de265_get_next_picture(ctx_)) {
            deliver(img, cb);
            de265_release_next_picture(ctx_);
        }
    }

    void deliver(const de265_image* img, const FrameCb& cb) {
        if (de265_get_chroma_format(img) != de265_chroma_420) {
            err_ = "libde265 direct: 4:2:0 output only";
            ULOG_WARN("de265-direct: %s", err_.c_str());
            return;
        }
        const int bits = de265_get_bits_per_pixel(img, 0);
        if (bits != 8 && bits != 10) {
            err_ = "libde265 direct: 8/10-bit output only";
            ULOG_WARN("de265-direct: %s", err_.c_str());
            return;
        }
        int stride_y = 0, stride_u = 0, stride_v = 0;
        const uint8_t* y = de265_get_image_plane(img, 0, &stride_y);
        const uint8_t* u = de265_get_image_plane(img, 1, &stride_u);
        const uint8_t* v = de265_get_image_plane(img, 2, &stride_v);
        if (!y || !u || !v) {
            err_ = "libde265 returned a picture without planes";
            return;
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
    size_t delivered_ = 0;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_de265_decoder(const DecConfig& cfg,
                                                    std::string* reason) {
    auto dec = std::make_unique<De265Decoder>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
