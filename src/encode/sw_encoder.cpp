// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Software encoder: libx264 / libx265 through libavcodec (Annex-B output).
 * This is the fallback baseline; no trial needed at session creation. */
#include "encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/ffmpeg_util.h"
#include "../common/uc_log.h"

#include <cstdlib>

namespace ucodec {

namespace {

class SwEncoder final : public IEncoderImpl {
public:
    SwEncoder(const EncConfig& cfg, const char* engine_id)
        : cfg_(cfg), engine_id_(engine_id ? engine_id : "sw") {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        const char* name = desc_->sw_encoder;
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (!codec) {
            fail(reason, std::string("encoder ") + name + " not in libavcodec build");
            return UCODEC_ERR_SW_FAILED;
        }
        ctx_.reset(avcodec_alloc_context3(codec));
        if (!ctx_) {
            fail(reason, "avcodec_alloc_context3 oom");
            return UCODEC_ERR_SW_FAILED;
        }
        ctx_->width = cfg_.width;
        ctx_->height = cfg_.height;
        ctx_->time_base = AVRational{1, cfg_.fps};
        ctx_->framerate = AVRational{cfg_.fps, 1};
        ctx_->bit_rate = cfg_.bitrate;
        ctx_->gop_size = cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10;
        /* S7: recording sessions (low_latency=0) allow B-frames - the
         * packet callback carries dts, so decode-order output with dts
         * running ahead of pts is mux-correct. Remote-assist sessions
         * stay zerolatency: no reorder delay, dts == pts. */
        ctx_->max_b_frames = cfg_.low_latency ? 0 : 3;
        /* Default pix_fmt; re-decided lazily at first frame (yuv420p/nv12). */
        ctx_->pix_fmt = AV_PIX_FMT_YUV420P;

        if (const char* t = ::getenv("UCODEC_ENC_THREADS")) {
            int n = std::atoi(t);
            if (n > 0) ctx_->thread_count = n;
        }

        /* Per-codec option lists from the descriptor row: preset/tune for
         * x264/x265, deadline/cpu-used for libvpx, preset for SVT-AV1.
         * av_opt_set failures are non-fatal (a wrapper without the option
         * keeps its default). */
        const char* const* opts =
            cfg_.low_latency ? desc_->sw_ll_opts : desc_->sw_rec_opts;
        for (const char* const* o = opts; o && *o; o += 2)
            av_opt_set(ctx_->priv_data, o[0], o[1], 0);

        /* Open lazily at the first frame so the input pix_fmt can decide
         * between yuv420p/nv12; libx265 only takes yuv420p. */
        opened_ = false;
        pkt_ = ff::make_packet();
        return UCODEC_OK;
    }

    bool accepts_format(int fmt) const override {
        return fmt > 0 && fmt < 32 && (desc_->sw_enc_fmts & (1u << fmt)) != 0;
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (!accepts_format(frame->format)) {
            err_ = "sw encoder does not accept input format";
            return UCODEC_ERR_INVALID_ARG;
        }

        if (!opened_) {
            ctx_->pix_fmt =
                static_cast<AVPixelFormat>(avpixfmt_from_ucodec_fmt(frame->format));
            const AVCodec* codec = avcodec_find_encoder_by_name(desc_->sw_encoder);
            if (avcodec_open2(ctx_.get(), codec, nullptr) < 0) {
                err_ = "avcodec_open2(sw) failed";
                ULOG_DEBUG("sw-encoder: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            opened_ = true;
        }

        AVFrame f{};
        f.data[0] = frame->data[0];
        f.data[1] = frame->data[1];
        f.data[2] = frame->data[2];
        f.linesize[0] = frame->linesize[0];
        f.linesize[1] = frame->linesize[1];
        f.linesize[2] = frame->linesize[2];
        f.format = ctx_->pix_fmt;
        f.width = frame->width;
        f.height = frame->height;
        f.pts = frame->pts;

        return drive(&f, cb, user);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        if (!opened_) return UCODEC_OK;
        return drive(nullptr, cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return engine_id_; }
    const std::string& last_error() const override { return err_; }

private:
    void fail(std::string* reason, const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("sw-encoder: %s", msg.c_str());
    }

    ucodec_status drive(AVFrame* frame, PacketCb cb, void* user) {
        int err = avcodec_send_frame(ctx_.get(), frame);
        if (err < 0) {
            err_ = "send_frame: " + ff::err2str(err);
            ULOG_DEBUG("sw-encoder: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        return drain(cb, user);
    }

    ucodec_status drain(PacketCb cb, void* user) {
        while (true) {
            int err = avcodec_receive_packet(ctx_.get(), pkt_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                err_ = "receive_packet: " + ff::err2str(err);
                ULOG_DEBUG("sw-encoder: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            const int64_t dts =
                pkt_->dts == AV_NOPTS_VALUE ? pkt_->pts : pkt_->dts;
            const int key = (pkt_->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
            if (cb) cb(pkt_->data, pkt_->size, pkt_->pts, dts, key, user);
            av_packet_unref(pkt_.get());
        }
    }

    EncConfig cfg_;
    const char* engine_id_; /* injected chain-slot identity, E0 */
    const CodecDesc* desc_ = nullptr; /* resolved in init (canonical codec) */
    ff::CodecCtxPtr ctx_;
    ff::PacketPtr pkt_;
    bool opened_ = false;
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_sw_encoder(const char* engine_id,
                                                const EncConfig& cfg,
                                                std::string* reason) {
    auto enc = std::make_unique<SwEncoder>(cfg, engine_id);
    if (enc->init(reason) != UCODEC_OK) return nullptr;
    return enc;
}

} // namespace ucodec
