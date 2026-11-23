// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VAAPI decoder. RAM output: hw decode -> explicit av_hwframe_transfer_data
 * download. DMABUF output (S3): hw decode -> av_hwframe_map(DRM_PRIME) ->
 * ucodec_dmabuf_frame; the mapped frame is held for the callback scope so
 * the fd dies exactly when the consumer is done. No hwdownload ever runs
 * on this path (spec §2 invariant 3, gated by ff::hw_transfer). */
#include "decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/ffmpeg_util.h"
#include "../common/uc_log.h"

#include <cstring>

#include <cstring>

namespace ucodec {

namespace {

class VaapiDecoder final : public IDecoderImpl {
public:
    VaapiDecoder(const DecConfig& cfg, const char* node)
        : cfg_(cfg), node_(node ? node : "") {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (!desc_) {
            /* engine-level API misuse guard: an unknown codec name
             * (e.g. an empty DecConfig) must fail with a reason, not
             * dereference the null descriptor row */
            err_ = "unknown codec name '" + cfg_.codec + "'";
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }
        /* VAAPI decode rides the generic hwaccel path: the *software*
         * decoder + hw_device_ctx makes libavcodec decode on VA surfaces
         * (libavcodec has no h264_vaapi named decoder - unlike cuvid).
         * Output frames arrive as AV_PIX_FMT_VAAPI and deliver()
         * downloads them, same contract as before. */
        const AVCodec* codec = avcodec_find_decoder(desc_->av_codec_id);
        if (!codec) {
            err_ = cfg_.codec + " decoder not in libavcodec build";
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }

        AVBufferRef* dev_raw = nullptr;
        int err = av_hwdevice_ctx_create(&dev_raw, AV_HWDEVICE_TYPE_VAAPI,
                                         node_.c_str(), nullptr, 0);
        if (err < 0 || !dev_raw) {
            err_ = "hwdevice create: " +
                   ff::err2str(err < 0 ? err : AVERROR_UNKNOWN);
            if (reason) *reason = err_;
            return UCODEC_ERR_HW_FAILED;
        }
        dev_.reset(dev_raw);

        ctx_.reset(avcodec_alloc_context3(codec));
        if (!ctx_) {
            err_ = "alloc_context oom";
            if (reason) *reason = err_;
            return UCODEC_ERR_HW_FAILED;
        }
        ctx_->hw_device_ctx = av_buffer_ref(dev_.get());
        if (!ctx_->hw_device_ctx) {
            err_ = "device ref oom";
            if (reason) *reason = err_;
            return UCODEC_ERR_HW_FAILED;
        }
        /* surfaces or failure: the get_format callback pins the format
         * choice to VAAPI, forbidding the default negotiation's silent
         * software fallback (spec §2). The callback alone is not enough
         * though - when it returns NONE libavcodec falls back to the
         * first (software) format of the list, and get_format only
         * runs when the first packet is decoded, never at open. The
         * real gate is the post-first-packet pix_fmt check in
         * decode() (caught live on iHD: find_decoder(AV1) returns
         * libdav1d, which has no vaapi format at all). */
        ctx_->get_format = ff::require_vaapi_pixfmt;
        if ((err = avcodec_open2(ctx_.get(), codec, nullptr)) < 0) {
            err_ = "avcodec_open2(vaapi-dec): " + ff::err2str(err);
            if (reason) *reason = err_;
            return UCODEC_ERR_HW_FAILED;
        }
        pkt_ = ff::make_packet();
        frame_ = ff::make_frame();
        sw_ = ff::make_frame();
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
            return UCODEC_ERR_HW_FAILED;
        }
        /* get_format has now run (first packet). A software format here
         * means hw surfaces were refused or the hwaccel init failed and
         * libavcodec silently picked software - this session must not
         * decode software frames under a VAAPI badge (spec §2): fail so
         * the chain falls through honestly (fallback / error state
         * machine takes over). */
        if (ctx_->pix_fmt != AV_PIX_FMT_NONE &&
            ctx_->pix_fmt != AV_PIX_FMT_VAAPI) {
            err_ = "vaapi " + cfg_.codec +
                   " decode negotiated a software format (hw refused)";
            ULOG_WARN("vaapi-dec: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        return receive_loop(cb);
    }

    ucodec_status flush(const FrameCb& cb) override {
        avcodec_send_packet(ctx_.get(), nullptr);
        /* best-effort drain: trailing decode errors must not fail flush */
        int guard = 0;
        while (guard++ < 64) {
            int err = avcodec_receive_frame(ctx_.get(), frame_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                ULOG_DEBUG("vaapi-dec flush: receive error %s, continuing",
                           ff::err2str(err).c_str());
                continue;
            }
            deliver(cb);
            av_frame_unref(frame_.get());
        }
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_VAAPI; }
    const char* engine_id() const override { return "va"; }
    const std::string& last_error() const override { return err_; }

private:
    ucodec_status receive_loop(const FrameCb& cb) {
        while (true) {
            int err = avcodec_receive_frame(ctx_.get(), frame_.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return UCODEC_OK;
            if (err < 0) {
                err_ = "receive_frame: " + ff::err2str(err);
                return UCODEC_ERR_HW_FAILED;
            }
            deliver(cb);
            av_frame_unref(frame_.get());
        }
    }

    void deliver(const FrameCb& cb) {
        if (cfg_.output == UCODEC_OUTPUT_DMABUF) {
            if (!cb.dmabuf) return; /* no sink attached yet: drop */
            ucodec_dmabuf_frame out{};
            ff::DmabufHoldPtr hold;
            std::string err;
            if (!export_dmabuf_frame(frame_.get(), &out, &hold, &err)) {
                ULOG_WARN("vaapi-dec: dmabuf export failed, frame dropped: %s",
                          err.c_str());
                return;
            }
            out.pts = frame_->pts;
            /* Gate the callback scope: a download triggered from inside the
             * consumer (or a future refactor) trips the §2 invariant. */
            ff::hwdownload_forbidden() = true;
            cb.dmabuf(&out, cb.user);
            ff::hwdownload_forbidden() = false;
            return; /* `hold` dies here: fd closed after the consumer is done */
        }

        if (!cb.ram) return; /* no sink attached yet: drop */
        /* RAM mode: explicit download is the contract here. */
        av_frame_unref(sw_.get());
        if (ff::hw_transfer(sw_.get(), frame_.get(), 0) < 0) {
            ULOG_WARN("vaapi-dec: hwdownload failed, frame dropped");
            return;
        }
        sw_->pts = frame_->pts;
        ucodec_frame out{};
        for (int i = 0; i < 4; ++i) {
            out.data[i] = sw_->data[i];
            out.linesize[i] = sw_->linesize[i];
        }
        out.format = ucodec_fmt_from_avpixfmt(sw_->format);
        out.width = sw_->width;
        out.height = sw_->height;
        out.pts = sw_->pts;
        cb.ram(&out, cb.user);
    }

    DecConfig cfg_;
    const CodecDesc* desc_ = nullptr; /* resolved in init (canonical codec) */
    std::string node_;
    ff::BufferRefPtr dev_;
    ff::CodecCtxPtr ctx_;
    ff::PacketPtr pkt_;
    ff::FramePtr frame_;
    ff::FramePtr sw_;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_vaapi_decoder(const DecConfig& cfg,
                                                   const char* render_node,
                                                   std::string* reason) {
    auto dec = std::make_unique<VaapiDecoder>(cfg, render_node);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
