// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "probe_cuda.h"

#include "uc_log.h"

#ifndef UCODEC_WITH_NVENC

/* Stubby half: NVENC support not requested at configure time. Keeping the
 * symbol defined unconditionally lets probe.cpp / encoder.cpp / decoder.cpp
 * reference the CUDA path without their own #ifdef ladders. */
namespace ucodec {

void run_cuda_trials(ucodec_probe_result* pub, std::string* reason) {
    pub->has_nvenc = 0;
    pub->has_nvdec = 0;
    /* Matrix rows keep their names; nvenc/nvdec bits stay 0 - "not
     * verified" is the honest value for a build without the path. */
    if (reason) *reason += "nvenc-not-built;";
}

} // namespace ucodec

#else /* UCODEC_WITH_NVENC */

#include "codec_table.h"
#include "ffmpeg_util.h"

#include <cstring>

namespace ucodec {

namespace {

/* h264_nvenc accepts system-memory NV12 directly (the driver registers
 * the buffer as a sysmem input resource), so no hwframes context is
 * involved anywhere on the encode side. */
bool trial_nvenc_encode(const char* encoder_name, int size) {
    const AVCodec* codec = avcodec_find_encoder_by_name(encoder_name);
    if (!codec) return false;
    ff::CodecCtxPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) return false;
    ctx->time_base = AVRational{1, 25};
    ctx->framerate = AVRational{25, 1};
    ctx->width = size;
    ctx->height = size;
    ctx->pix_fmt = AV_PIX_FMT_NV12;
    ctx->bit_rate = 500000;
    ctx->max_b_frames = 0;
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return false;

    ff::FramePtr sw(av_frame_alloc());
    sw->format = AV_PIX_FMT_NV12;
    sw->width = size;
    sw->height = size;
    if (av_frame_get_buffer(sw.get(), 32) < 0) return false;
    av_frame_make_writable(sw.get());
    std::memset(sw->data[0], 0x80, static_cast<size_t>(sw->linesize[0]) * size);
    std::memset(sw->data[1], 0x80,
                static_cast<size_t>(sw->linesize[1]) * (size / 2));
    sw->pict_type = AV_PICTURE_TYPE_NONE;
    sw->pts = 0;

    if (avcodec_send_frame(ctx.get(), sw.get()) < 0) return false;
    if (avcodec_send_frame(ctx.get(), nullptr) < 0) return false;

    ff::PacketPtr pkt(av_packet_alloc());
    int got = 0;
    while (true) {
        int err = avcodec_receive_packet(ctx.get(), pkt.get());
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
        if (err < 0) return false;
        ++got;
    }
    return got > 0;
}

/* h264_cuvid without hw_device_ctx outputs system-memory NV12 (its
 * designed CLI mode), which is exactly the RAM contract of the probe. */
bool trial_nvdec_decode(const char* decoder_name, const unsigned char* annexb,
                        unsigned int len) {
    const AVCodec* codec = avcodec_find_decoder_by_name(decoder_name);
    if (!codec) return false;
    ff::CodecCtxPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) return false;
    ctx->pkt_timebase = AVRational{1, 25};
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return false;

    ff::PacketPtr pkt(av_packet_alloc());
    ff::FramePtr frame(av_frame_alloc());
    if (av_new_packet(pkt.get(), static_cast<int>(len)) < 0) return false;
    std::memcpy(pkt->data, annexb, len);
    if (avcodec_send_packet(ctx.get(), pkt.get()) < 0) return false;
    avcodec_send_packet(ctx.get(), nullptr);

    int frames = 0;
    while (true) {
        int err = avcodec_receive_frame(ctx.get(), frame.get());
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
        if (err < 0) return false;
        ++frames;
    }
    return frames > 0;
}

} // namespace

void run_cuda_trials(ucodec_probe_result* pub, std::string* reason) {
    pub->has_nvenc = 0;
    pub->has_nvdec = 0;
    for (int i = 0; i < codec_table_size(); ++i) {
        const CodecDesc* d = &codec_table()[i];
        ucodec_codec_caps* caps = &pub->codec_caps[i];

        caps->nvenc = (d->nvenc_encoder &&
                       trial_nvenc_encode(d->nvenc_encoder,
                                          d->nvenc_trial_size))
                          ? 1
                          : 0;
        if (caps->nvenc) pub->has_nvenc = 1;
        ULOG_INFO("probe: trial encode %s: %s",
                  d->nvenc_encoder ? d->nvenc_encoder : "-",
                  caps->nvenc ? "ok" : "fail");
        if (reason)
            *reason += std::string("nvenc-enc-") + d->name + "=" +
                       (caps->nvenc ? "ok" : "fail") + ";";

        caps->nvdec = (d->nvdec_decoder && d->trial_stream &&
                       d->trial_stream_len > 0 &&
                       trial_nvdec_decode(d->nvdec_decoder, d->trial_stream,
                                          d->trial_stream_len))
                          ? 1
                          : 0;
        if (caps->nvdec) pub->has_nvdec = 1;
        ULOG_INFO("probe: trial decode %s: %s",
                  d->nvdec_decoder ? d->nvdec_decoder : "-",
                  caps->nvdec ? "ok" : "fail");
        if (reason)
            *reason += std::string("nvdec-dec-") + d->name + "=" +
                       (caps->nvdec ? "ok" : "fail") + ";";
    }
}

} // namespace ucodec

#endif /* UCODEC_WITH_NVENC */
