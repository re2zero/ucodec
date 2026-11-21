// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* FFmpeg-backed NVENC encoder - the "ff-nvenc" comparison engine (E1,
 * decision 1.2): h264_nvenc / hevc_nvenc through libavcodec. Not a
 * chain slot anymore (the direct engine owns "nvenc"); it exists for
 * bit-exact cross-validation against src/hw/nv/nvenc_direct.cpp and is
 * built while UCODEC_ENABLE_FFENGINE is on (one version cycle), then
 * retires with the rest of the FFmpeg adapters. */
#include "encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/ffmpeg_util.h"
#include "../common/uc_log.h"

#include <cstring>

#ifndef UCODEC_WITH_NVENC

namespace ucodec {

/* Stub pair: the direct engine ("nvenc" chain slot) and the FFmpeg
 * comparison adapter - both honest "not built" without NVENC. */
std::unique_ptr<IEncoderImpl> create_nvenc_encoder(const EncConfig&,
                                                   std::string* reason) {
    if (reason) *reason = "nvenc not built (UCODEC_ENABLE_NVENC=OFF)";
    return nullptr;
}

std::unique_ptr<IEncoderImpl> create_ffnvenc_encoder(const EncConfig&,
                                                     std::string* reason) {
    if (reason) *reason = "ff-nvenc not built (UCODEC_ENABLE_NVENC=OFF)";
    return nullptr;
}

} // namespace ucodec

#else /* UCODEC_WITH_NVENC */

namespace ucodec {

namespace {

class NvencEncoder final : public IEncoderImpl {
public:
    explicit NvencEncoder(const EncConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (!desc_->nvenc_encoder) {
            /* Row declares the path cannot serve this codec; the probe
             * bit stays 0 so this is only reachable via table drift. */
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "no nvenc encoder for " + cfg_.codec);
        }
        const char* name = desc_->nvenc_encoder;
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (!codec) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        std::string(name) + " not in libavcodec build");
        }

        ctx_.reset(avcodec_alloc_context3(codec));
        if (!ctx_) return fail(reason, UCODEC_ERR_HW_FAILED, "alloc_context oom");
        ctx_->width = cfg_.width;
        ctx_->height = cfg_.height;
        ctx_->time_base = AVRational{1, cfg_.fps};
        ctx_->framerate = AVRational{cfg_.fps, 1};
        ctx_->bit_rate = cfg_.bitrate;
        ctx_->gop_size = cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10;
        /* S7: recording sessions allow B-frames where the table row says
         * the GPU generation has them (h264 bf<=3 on Pascal); HEVC keeps
         * bf=0: pre-Turing NVENC has no HEVC B-frames, and requesting
         * them would fail session create for no recording gain. */
        ctx_->max_b_frames = cfg_.low_latency ? 0 : desc_->nvenc_recording_bf;
        ctx_->pix_fmt = AV_PIX_FMT_NV12;
        if (cfg_.low_latency) {
            ctx_->rc_buffer_size = static_cast<int>(cfg_.bitrate / cfg_.fps);
            /* best-effort tuning; option names are stable since 4.4 */
            av_opt_set(ctx_->priv_data, "preset", "p1", 0);
            av_opt_set(ctx_->priv_data, "tune", "ull", 0);
            av_opt_set(ctx_->priv_data, "rc", "cbr", 0);
        }
        /* zero output delay keeps packet order == frame order; with
         * B-frames (recording h264) nvenc needs its reorder buffer, so
         * delay stays at the driver default. */
        if (ctx_->max_b_frames == 0)
            av_opt_set_int(ctx_->priv_data, "delay", 0, 0);

        int err = avcodec_open2(ctx_.get(), codec, nullptr);
        if (err < 0) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "avcodec_open2(nvenc): " + ff::err2str(err) +
                            " (gpu may lack " + cfg_.codec + " nvenc)");
        }
        pkt_ = ff::make_packet();
        return UCODEC_OK;
    }

    bool accepts_format(int fmt) const override {
        return fmt == UCODEC_FMT_NV12 || fmt == UCODEC_FMT_YUV420P;
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width % 2 || cfg_.height % 2) {
            err_ = "nvenc encoder requires even dimensions (nv12)";
            return UCODEC_ERR_INVALID_ARG;
        }

        ff::FramePtr sw(av_frame_alloc());
        sw->format = AV_PIX_FMT_NV12;
        sw->width = cfg_.width;
        sw->height = cfg_.height;
        if (av_frame_get_buffer(sw.get(), 0) < 0) {
            err_ = "nv12 staging buffer alloc failed";
            return UCODEC_ERR_HW_FAILED;
        }
        av_frame_make_writable(sw.get());
        copy_to_nv12(frame, sw.get());
        sw->pict_type = AV_PICTURE_TYPE_NONE;
        sw->pts = frame->pts;

        int err = avcodec_send_frame(ctx_.get(), sw.get());
        if (err < 0) {
            err_ = "send_frame: " + ff::err2str(err);
            return UCODEC_ERR_HW_FAILED;
        }
        return drain(cb, user);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        if (avcodec_send_frame(ctx_.get(), nullptr) < 0) return UCODEC_OK;
        return drain(cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_NVENC; }
    const char* engine_id() const override { return "ff-nvenc"; }
    const std::string& last_error() const override { return err_; }

private:
    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("nvenc-encoder: %s", msg.c_str());
        return st;
    }

    void copy_to_nv12(const ucodec_frame* src, AVFrame* dst) {
        const int w = src->width, h = src->height;
        for (int y = 0; y < h; ++y)
            std::memcpy(dst->data[0] + y * dst->linesize[0],
                        src->data[0] + y * src->linesize[0], w);
        if (src->format == UCODEC_FMT_NV12) {
            for (int y = 0; y < h / 2; ++y)
                std::memcpy(dst->data[1] + y * dst->linesize[1],
                            src->data[1] + y * src->linesize[1], w);
        } else { /* yuv420p -> interleave U/V into semi-planar */
            for (int y = 0; y < h / 2; ++y) {
                uint8_t* d = dst->data[1] + y * dst->linesize[1];
                const uint8_t* u = src->data[1] + y * src->linesize[1];
                const uint8_t* v = src->data[2] + y * src->linesize[2];
                for (int x = 0; x < w / 2; ++x) {
                    d[2 * x] = u[x];
                    d[2 * x + 1] = v[x];
                }
            }
        }
    }

    ucodec_status drain(PacketCb cb, void* user) {
        while (true) {
            int err = avcodec_receive_packet(ctx_.get(), pkt_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                err_ = "receive_packet: " + ff::err2str(err);
                return UCODEC_ERR_HW_FAILED;
            }
            const int64_t dts =
                pkt_->dts == AV_NOPTS_VALUE ? pkt_->pts : pkt_->dts;
            const int key = (pkt_->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
            if (cb) cb(pkt_->data, pkt_->size, pkt_->pts, dts, key, user);
            av_packet_unref(pkt_.get());
        }
    }

    EncConfig cfg_;
    const CodecDesc* desc_ = nullptr; /* resolved in init (canonical codec) */
    ff::CodecCtxPtr ctx_;
    ff::PacketPtr pkt_;
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_ffnvenc_encoder(const EncConfig& cfg,
                                                     std::string* reason) {
    auto enc = std::make_unique<NvencEncoder>(cfg);
    if (enc->init(reason) != UCODEC_OK) return nullptr;
    return enc;
}

} // namespace ucodec

#endif /* UCODEC_WITH_NVENC */
