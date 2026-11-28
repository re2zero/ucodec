// SPDX-License-Identifier: LGPL-3.0-or-later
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

#include "../decode/decoder_impl.h"
#include "../encode/encoder_impl.h"
#include "codec_table.h"

#include <cstring>
#include <vector>

namespace ucodec {

namespace {

bool nvenc_serves(const char* codec) {
    return std::strcmp(codec, "h264") == 0 ||
           std::strcmp(codec, "hevc") == 0 ||
           std::strcmp(codec, "av1") == 0;
}

bool trial_nvenc_encode(const CodecDesc& d) {
    if (!nvenc_serves(d.name)) return false;
    EncConfig cfg;
    cfg.codec = d.name;
    cfg.width = d.nvenc_trial_size;
    cfg.height = d.nvenc_trial_size;
    cfg.fps = 25;
    cfg.bitrate = 500000;
    cfg.low_latency = true;
    std::unique_ptr<IEncoderImpl> enc =
        create_nvenc_encoder(cfg, nullptr, nullptr);
    if (!enc) return false;

    const int size = d.nvenc_trial_size;
    std::vector<uint8_t> y(static_cast<size_t>(size) * size, 0x80);
    std::vector<uint8_t> uv(static_cast<size_t>(size) * (size / 2), 0x80);
    ucodec_frame frame{};
    frame.data[0] = y.data();
    frame.data[1] = uv.data();
    frame.linesize[0] = size;
    frame.linesize[1] = size;
    frame.width = size;
    frame.height = size;
    frame.format = UCODEC_FMT_NV12;
    int packets = 0;
    PacketCb cb = [](const uint8_t*, int, int64_t, int64_t, int, void* u) {
        ++*static_cast<int*>(u);
    };
    if (enc->encode_ram(&frame, cb, &packets) != UCODEC_OK) return false;
    enc->flush(cb, &packets);
    return packets > 0;
}

bool trial_nvdec_decode(const CodecDesc& d) {
    DecConfig cfg;
    cfg.codec = d.name;
    cfg.output = UCODEC_OUTPUT_RAM;
    std::unique_ptr<IDecoderImpl> dec = create_nvdec_decoder(cfg, nullptr);
    if (!dec) return false;
    int frames = 0;
    FrameCb cb;
    cb.ram = [](const ucodec_frame*, void* user) {
        ++*static_cast<int*>(user);
    };
    cb.user = &frames;
    dec->decode(d.trial_stream, static_cast<int>(d.trial_stream_len), 0, cb);
    dec->flush(cb);
    return frames > 0;
}

} // namespace

void run_cuda_trials(ucodec_probe_result* pub, std::string* reason) {
    pub->has_nvenc = 0;
    pub->has_nvdec = 0;
    for (int i = 0; i < codec_table_size(); ++i) {
        const CodecDesc* d = &codec_table()[i];
        ucodec_codec_caps* caps = &pub->codec_caps[i];

        const bool enc_claimed = nvenc_serves(d->name);
        caps->nvenc = (enc_claimed && trial_nvenc_encode(*d)) ? 1 : 0;
        if (caps->nvenc) pub->has_nvenc = 1;
        ULOG_INFO("probe: trial encode %s/nvenc: %s", d->name,
                  enc_claimed ? (caps->nvenc ? "ok" : "fail") : "not-claimed");
        if (reason)
            *reason += std::string("nvenc-enc-") + d->name + "=" +
                       (enc_claimed ? (caps->nvenc ? "ok" : "fail")
                                    : "not-claimed") + ";";

        caps->nvdec = (d->trial_stream && d->trial_stream_len > 0 &&
                       trial_nvdec_decode(*d))
                          ? 1
                          : 0;
        if (caps->nvdec) pub->has_nvdec = 1;
        ULOG_INFO("probe: trial decode %s/nvdec: %s", d->name,
                  caps->nvdec ? "ok" : "fail");
        if (reason)
            *reason += std::string("nvdec-dec-") + d->name + "=" +
                       (caps->nvdec ? "ok" : "fail") + ";";
    }
}

} // namespace ucodec

#endif /* UCODEC_WITH_NVENC */
