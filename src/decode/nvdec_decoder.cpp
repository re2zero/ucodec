// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVDEC decoder, RAM output: h264_cuvid / hevc_cuvid through libavcodec.
 *
 * Without hw_device_ctx the cuvid wrapper delivers system-memory NV12
 * directly (it owns its CUDA context and downloads internally) - its
 * designed ffmpeg-CLI mode, and exactly the library's RAM contract, so
 * there is no explicit transfer step to write.
 *
 * DMABUF output is refused with evidence: libavutil 6.1 has no CUDA ->
 * DRM_PRIME mapping. av_hwdevice_ctx_create_derived(DRM <- CUDA) returns
 * ENOSYS (verified: quadro-p600, 580.173.02) and hwcontext_cuda only
 * implements sysmem transfer, so CUDA frames cannot leave the GPU as
 * dma-bufs without a hand-rolled CUDA-driver-API interop (cuMem* fd
 * export + EGL-CUDA), which would break the "no CUDA SDK dependency"
 * stance from S2. Revisit if a future libavutil grows the derive path. */
#include "decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/ffmpeg_util.h"
#include "../common/uc_log.h"

#include <cstring>

#ifndef UCODEC_WITH_NVENC

namespace ucodec {

std::unique_ptr<IDecoderImpl> create_nvdec_decoder(const DecConfig&,
                                                   std::string* reason) {
    if (reason) *reason = "nvdec not built (UCODEC_ENABLE_NVENC=OFF)";
    return nullptr;
}

} // namespace ucodec

#else /* UCODEC_WITH_NVENC */

namespace ucodec {

namespace {

class NvdecDecoder final : public IDecoderImpl {
public:
    explicit NvdecDecoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (!desc_->nvdec_decoder) {
            err_ = "no cuvid decoder for " + cfg_.codec;
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }
        const AVCodec* codec =
            avcodec_find_decoder_by_name(desc_->nvdec_decoder);
        if (!codec) {
            err_ = "cuvid decoder not in libavcodec build";
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }

        ctx_.reset(avcodec_alloc_context3(codec));
        if (!ctx_) {
            err_ = "alloc_context oom";
            if (reason) *reason = err_;
            return UCODEC_ERR_HW_FAILED;
        }
        /* arbitrary-but-set timebase keeps cuvid from warning about
         * passing timestamps through; pts is copied verbatim */
        ctx_->pkt_timebase = AVRational{1, 25};
        int err = avcodec_open2(ctx_.get(), codec, nullptr);
        if (err < 0) {
            err_ = "avcodec_open2(cuvid): " + ff::err2str(err) +
                   " (gpu may lack " + cfg_.codec + " nvdec)";
            if (reason) *reason = err_;
            return UCODEC_ERR_HW_FAILED;
        }
        pkt_ = ff::make_packet();
        frame_ = ff::make_frame();
        return UCODEC_OK;
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (av_new_packet(pkt_.get(), size) < 0) return UCODEC_ERR_HW_FAILED;
        std::memcpy(pkt_->data, data, static_cast<size_t>(size));
        pkt_->pts = pts;
        pkt_->dts = pts;
        int err = avcodec_send_packet(ctx_.get(), pkt_.get());
        av_packet_unref(pkt_.get());
        if (err < 0 && err != AVERROR(EAGAIN)) {
            err_ = "send_packet: " + ff::err2str(err);
            ULOG_DEBUG("cuvid-dec: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        return receive_loop(cb);
    }

    ucodec_status flush(const FrameCb& cb) override {
        avcodec_send_packet(ctx_.get(), nullptr);
        int guard = 0;
        while (guard++ < 64) {
            int err = avcodec_receive_frame(ctx_.get(), frame_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                ULOG_DEBUG("cuvid flush: receive error %s, continuing",
                           ff::err2str(err).c_str());
                continue;
            }
            deliver(cb);
            av_frame_unref(frame_.get());
        }
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_NVDEC; }
    const char* engine_id() const override { return "cuvid"; }
    const std::string& last_error() const override { return err_; }

private:
    ucodec_status receive_loop(const FrameCb& cb) {
        while (true) {
            int err = avcodec_receive_frame(ctx_.get(), frame_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                err_ = "receive_frame: " + ff::err2str(err);
                ULOG_DEBUG("cuvid-dec: %s", err_.c_str());
                return UCODEC_ERR_HW_FAILED;
            }
            deliver(cb);
            av_frame_unref(frame_.get());
        }
    }

    void deliver(const FrameCb& cb) {
        if (!cb.ram) return; /* no sink attached yet: drop */
        /* cuvid hands us sysmem NV12 already; nothing to download */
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
    const CodecDesc* desc_ = nullptr; /* resolved in init (canonical codec) */
    ff::CodecCtxPtr ctx_;
    ff::PacketPtr pkt_;
    ff::FramePtr frame_;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_nvdec_decoder(const DecConfig& cfg,
                                                   std::string* reason) {
    if (cfg.output == UCODEC_OUTPUT_DMABUF) {
        if (reason)
            *reason = "nvdec cannot export dmabuf: libavutil 6.1 has no "
                      "cuda->drm_prime map (device derive ENOSYS)";
        return nullptr;
    }
    auto dec = std::make_unique<NvdecDecoder>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec

#endif /* UCODEC_WITH_NVENC */
