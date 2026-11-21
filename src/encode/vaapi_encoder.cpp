// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VAAPI encoder. RAM input: software frame -> explicit hwupload
 * (av_hwframe_transfer_data) -> VA surface. DMABUF input (S4): zero-copy -
 * the caller's dma-buf is imported as a VA surface (import_dmabuf_frame,
 * per-frame libavutil map; r600-validated) and encoded without any
 * transfer. HEVC support depends on the driver; the probe trial bit gates
 * session creation so we never "fake support". */
#include "encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/ffmpeg_util.h"
#include "../common/uc_log.h"

#include <cstring>

namespace ucodec {

namespace {

class VaapiEncoder final : public IEncoderImpl {
public:
    VaapiEncoder(const EncConfig& cfg, const char* node)
        : cfg_(cfg), node_(node ? node : "") {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        const char* name = desc_->vaapi_encoder;
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (!codec) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        std::string(name) + " not in libavcodec build");
        }

        AVBufferRef* dev_raw = nullptr;
        int err = av_hwdevice_ctx_create(&dev_raw, AV_HWDEVICE_TYPE_VAAPI,
                                         node_.c_str(), nullptr, 0);
        if (err < 0 || !dev_raw) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "hwdevice create: " + ff::err2str(err < 0 ? err : AVERROR_UNKNOWN));
        }
        dev_.reset(dev_raw);

        frames_.reset(av_hwframe_ctx_alloc(dev_.get()));
        if (!frames_) {
            return fail(reason, UCODEC_ERR_HW_FAILED, "hwframe_ctx_alloc oom");
        }
        auto* fi = reinterpret_cast<AVHWFramesContext*>(frames_->data);
        fi->format = AV_PIX_FMT_VAAPI;
        fi->sw_format = AV_PIX_FMT_NV12;
        fi->width = cfg_.width;
        fi->height = cfg_.height;
        fi->initial_pool_size = 4;
        if ((err = av_hwframe_ctx_init(frames_.get())) < 0) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "hwframe_ctx_init(" + std::to_string(cfg_.width) + "x" +
                            std::to_string(cfg_.height) + "): " + ff::err2str(err));
        }

        ctx_.reset(avcodec_alloc_context3(codec));
        if (!ctx_) return fail(reason, UCODEC_ERR_HW_FAILED, "alloc_context oom");
        ctx_->width = cfg_.width;
        ctx_->height = cfg_.height;
        ctx_->time_base = AVRational{1, cfg_.fps};
        ctx_->framerate = AVRational{cfg_.fps, 1};
        ctx_->bit_rate = cfg_.bitrate;
        ctx_->gop_size = cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10;
        /* S7 amended: no B-frames on the VAAPI path, any codec. iHD VCE
         * (Comet Lake UHD 630, media-driver 24.2.2) ACCEPTS an open with
         * bf=3 and then fails the first B-frame encode at runtime
         * (frame ~4, both h264 and hevc) - a create-time fallback chain
         * cannot catch that shape, and the encoder has no online switch
         * by design. Recording sessions still work, just without the
         * B-frame compression gain; SW keeps bf=3 and NVENC h264 keeps
         * bf=3 (P600/Pascal validated). Revisit when a VAAPI driver is
         * proven bf-capable. */
        ctx_->max_b_frames = 0;
        ctx_->pix_fmt = AV_PIX_FMT_VAAPI;
        ctx_->sw_pix_fmt = AV_PIX_FMT_NV12;
        if (cfg_.low_latency) {
            ctx_->rc_buffer_size = static_cast<int>(cfg_.bitrate / cfg_.fps);
            if (desc_->vaapi_ll_rc_mode)
                av_opt_set(ctx_->priv_data, "rc_mode", desc_->vaapi_ll_rc_mode,
                           0);
        }
        ctx_->hw_frames_ctx = av_buffer_ref(frames_.get());
        if (!ctx_->hw_frames_ctx) {
            return fail(reason, UCODEC_ERR_HW_FAILED, "frames ctx ref oom");
        }
        if ((err = avcodec_open2(ctx_.get(), codec, nullptr)) < 0) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "avcodec_open2(vaapi): " + ff::err2str(err));
        }
        pkt_ = ff::make_packet();
        return UCODEC_OK;
    }

    bool accepts_format(int fmt) const override {
        return fmt == UCODEC_FMT_NV12 || fmt == UCODEC_FMT_YUV420P;
    }

    /* Zero-copy input (S4): import the dma-buf as a VA surface and hand
     * it to the encode session. The imported frame is a fully refcounted
     * VAAPI frame; when the encoder drops it the surface is destroyed and
     * the caller's dma-buf reference is simply never taken away from
     * them (VA import holds its own kernel reference). */
    ucodec_status encode_dmabuf(const ucodec_dmabuf_frame* frame, PacketCb cb,
                               void* user) override {
        if (!frame) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        std::string imp_err;
        ff::FramePtr hw;
        const ucodec_status st =
            import_dmabuf_frame(frames_, frame, &hw, &imp_err);
        if (st != UCODEC_OK) {
            err_ = "dmabuf import: " + imp_err;
            ULOG_WARN("vaapi-encoder: %s", err_.c_str());
            return st;
        }
        hw->pict_type = AV_PICTURE_TYPE_NONE;
        hw->pts = frame->pts;

        const int err = avcodec_send_frame(ctx_.get(), hw.get());
        if (err < 0) {
            err_ = "send_frame: " + ff::err2str(err);
            return UCODEC_ERR_HW_FAILED;
        }
        return drain(cb, user);
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width % 2 || cfg_.height % 2) {
            err_ = "vaapi encoder requires even dimensions (nv12)";
            return UCODEC_ERR_INVALID_ARG;
        }

        /* Build an NV12 software frame; interleave yuv420p planes if needed. */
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

        ff::FramePtr hw(av_frame_alloc());
        if (av_hwframe_get_buffer(frames_.get(), hw.get(), 0) < 0) {
            err_ = "va surface pool empty";
            return UCODEC_ERR_HW_FAILED;
        }
        /* Explicit upload (allowed here; DMABUF output paths are where
         * implicit transfers are forbidden). */
        int err = av_hwframe_transfer_data(hw.get(), sw.get(), 0);
        if (err < 0) {
            err_ = "hwupload: " + ff::err2str(err);
            return UCODEC_ERR_HW_FAILED;
        }
        hw->pict_type = AV_PICTURE_TYPE_NONE;
        hw->pts = frame->pts;
        hw->width = cfg_.width;
        hw->height = cfg_.height;

        if ((err = avcodec_send_frame(ctx_.get(), hw.get())) < 0) {
            err_ = "send_frame: " + ff::err2str(err);
            return UCODEC_ERR_HW_FAILED;
        }
        return drain(cb, user);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        if (avcodec_send_frame(ctx_.get(), nullptr) < 0) return UCODEC_OK;
        return drain(cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_VAAPI; }
    const char* engine_id() const override { return "va"; }
    const std::string& last_error() const override { return err_; }

private:
    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("vaapi-encoder: %s", msg.c_str());
        return st;
    }

    void copy_to_nv12(const ucodec_frame* src, AVFrame* dst) {
        const int w = src->width, h = src->height;
        /* luma */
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
    std::string node_;
    ff::BufferRefPtr dev_;
    ff::BufferRefPtr frames_;
    ff::CodecCtxPtr ctx_;
    ff::PacketPtr pkt_;
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_vaapi_encoder(const EncConfig& cfg,
                                                   const char* render_node,
                                                   std::string* reason) {
    auto enc = std::make_unique<VaapiEncoder>(cfg, render_node);
    if (enc->init(reason) != UCODEC_OK) return nullptr;
    return enc;
}

} // namespace ucodec
