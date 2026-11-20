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
    if (reason) *reason += "nvenc-not-built;";
}

} // namespace ucodec

#else /* UCODEC_WITH_NVENC */

#include "ffmpeg_util.h"
#include "test_vectors.h"

#include <cstring>

namespace ucodec {

namespace {

constexpr int kTrialW = 256;
constexpr int kTrialH = 256;

/* h264_nvenc accepts system-memory NV12 directly (the driver registers
 * the buffer as a sysmem input resource), so no hwframes context is
 * involved anywhere on the encode side. */
bool trial_nvenc_encode(const char* encoder_name) {
    const AVCodec* codec = avcodec_find_encoder_by_name(encoder_name);
    if (!codec) return false;
    ff::CodecCtxPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) return false;
    ctx->time_base = AVRational{1, 25};
    ctx->framerate = AVRational{25, 1};
    ctx->width = kTrialW;
    ctx->height = kTrialH;
    ctx->pix_fmt = AV_PIX_FMT_NV12;
    ctx->bit_rate = 500000;
    ctx->max_b_frames = 0;
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return false;

    ff::FramePtr sw(av_frame_alloc());
    sw->format = AV_PIX_FMT_NV12;
    sw->width = kTrialW;
    sw->height = kTrialH;
    if (av_frame_get_buffer(sw.get(), 32) < 0) return false;
    av_frame_make_writable(sw.get());
    std::memset(sw->data[0], 0x80,
                static_cast<size_t>(sw->linesize[0]) * kTrialH);
    std::memset(sw->data[1], 0x80,
                static_cast<size_t>(sw->linesize[1]) * kTrialH / 2);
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
    pub->has_nvenc = trial_nvenc_encode("h264_nvenc") ? 1 : 0;
    ULOG_INFO("probe: trial encode h264_nvenc: %s",
              pub->has_nvenc ? "ok" : "fail");
    if (reason) *reason += "nvenc-enc-h264=" +
                           std::string(pub->has_nvenc ? "ok" : "fail") + ";";
    pub->has_nvdec = trial_nvdec_decode("h264_cuvid", testvec::h264_annexb,
                                        testvec::h264_annexb_len)
                         ? 1
                         : 0;
    ULOG_INFO("probe: trial decode h264_cuvid: %s",
              pub->has_nvdec ? "ok" : "fail");
    if (reason) *reason += "nvdec-dec-h264=" +
                           std::string(pub->has_nvdec ? "ok" : "fail") + ";";
}

} // namespace ucodec

#endif /* UCODEC_WITH_NVENC */
