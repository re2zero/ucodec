// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Software decoder: FFmpeg native h264/hevc decoders, RAM output. */
#include "decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/ffmpeg_util.h"
#include "../common/uc_log.h"

#include <cstring>

namespace ucodec {

namespace {

class SwDecoder final : public IDecoderImpl {
public:
    SwDecoder(const DecConfig& cfg, const char* engine_id)
        : cfg_(cfg), engine_id_(engine_id ? engine_id : "sw") {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        const AVCodec* codec = avcodec_find_decoder_by_name(desc_->sw_decoder);
        if (!codec) {
            err_ = "native decoder missing from libavcodec build";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        ctx_.reset(avcodec_alloc_context3(codec));
        if (!ctx_) {
            err_ = "alloc_context oom";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        ctx_->thread_count = 0; /* auto */
        if (avcodec_open2(ctx_.get(), codec, nullptr) < 0) {
            err_ = "avcodec_open2(sw-dec) failed";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        pkt_ = ff::make_packet();
        frame_ = ff::make_frame();
        return UCODEC_OK;
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (av_new_packet(pkt_.get(), size) < 0) return UCODEC_ERR_SW_FAILED;
        std::memcpy(pkt_->data, data, static_cast<size_t>(size));
        pkt_->pts = pts;
        pkt_->dts = pts;
        return send_and_receive(cb);
    }

    ucodec_status flush(const FrameCb& cb) override {
        avcodec_send_packet(ctx_.get(), nullptr);
        /* best-effort drain: trailing decode errors (junk fed right
         * before flush) must not fail the flush itself */
        int guard = 0;
        while (guard++ < 64) {
            int err = avcodec_receive_frame(ctx_.get(), frame_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                ULOG_DEBUG("sw-dec flush: receive error %s, continuing",
                           ff::err2str(err).c_str());
                continue;
            }
            deliver(cb);
            av_frame_unref(frame_.get());
        }
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return engine_id_; }
    const std::string& last_error() const override { return err_; }

private:
    ucodec_status send_and_receive(const FrameCb& cb) {
        int err = avcodec_send_packet(ctx_.get(), pkt_.get());
        av_packet_unref(pkt_.get());
        if (err < 0 && err != AVERROR(EAGAIN)) {
            err_ = "send_packet: " + ff::err2str(err);
            return UCODEC_ERR_SW_FAILED;
        }
        return receive_loop(cb);
    }

    ucodec_status receive_loop(const FrameCb& cb) {
        while (true) {
            int err = avcodec_receive_frame(ctx_.get(), frame_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                err_ = "receive_frame: " + ff::err2str(err);
                return UCODEC_ERR_SW_FAILED;
            }
            deliver(cb);
            av_frame_unref(frame_.get());
        }
    }

    void deliver(const FrameCb& cb) {
        if (!cb.ram) return;
        ucodec_frame out{};
        for (int i = 0; i < 4; ++i) {
            out.data[i] = frame_->data[i];
            out.linesize[i] = frame_->linesize[i];
        }
        out.format = ucodec_fmt_from_avpixfmt(frame_->format);
        out.width = frame_->width;
        out.height = frame_->height;
        out.pts = frame_->pts;
        cb.ram(&out, cb.user);
    }

    DecConfig cfg_;
    const char* engine_id_; /* injected chain-slot identity, E0 */
    const CodecDesc* desc_ = nullptr; /* resolved in init (canonical codec) */
    ff::CodecCtxPtr ctx_;
    ff::PacketPtr pkt_;
    ff::FramePtr frame_;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_sw_decoder(const char* engine_id,
                                                const DecConfig& cfg,
                                                std::string* reason) {
    auto dec = std::make_unique<SwDecoder>(cfg, engine_id);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
