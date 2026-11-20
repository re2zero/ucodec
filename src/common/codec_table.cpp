// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "codec_table.h"

#include "test_vectors.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace ucodec {

namespace {

/* Alias lists, nullptr-terminated. */
const char* const kH264Aliases[] = {"avc", nullptr};
const char* const kHevcAliases[] = {"h265", nullptr};

const CodecDesc kCodecs[] = {
    {
        "h264",
        kH264Aliases,
        AV_CODEC_ID_H264,
        "libx264",
        "h264_vaapi",
        "h264_nvenc",
        "h264",
        "h264_cuvid",
        testvec::h264_annexb,
        testvec::h264_annexb_len,
        (1u << UCODEC_FMT_YUV420P) | (1u << UCODEC_FMT_NV12),
        "veryfast",
        3,      /* nvenc recording bf, S7 */
        nullptr, /* vaapi low-latency rc_mode: encoder default */
    },
    {
        "hevc",
        kHevcAliases,
        AV_CODEC_ID_HEVC,
        "libx265",
        "hevc_vaapi",
        "hevc_nvenc",
        "hevc",
        "hevc_cuvid",
        /* 256x256 trial stream: NVDEC rejects HEVC below 144x144 (64x64
         * caught live on P600); h264's 64x64 vector clears its own
         * minimum and stays as-is. */
        testvec::hevc_hw_trial_annexb,
        testvec::hevc_hw_trial_annexb_len,
        (1u << UCODEC_FMT_YUV420P), /* libx265 has no nv12 input */
        "ultrafast",
        0,     /* pre-Turing NVENC has no HEVC B-frames, S7 */
        "CBR", /* VAAPI low-latency rc_mode since S1 */
    },
};

} // namespace

const CodecDesc* codec_table() { return kCodecs; }

static_assert(sizeof(kCodecs) / sizeof(kCodecs[0]) <= UCODEC_MAX_CODECS,
              "codec table must fit the probe matrix");

int codec_table_size() {
    return static_cast<int>(sizeof(kCodecs) / sizeof(kCodecs[0]));
}

const CodecDesc* find_codec(const std::string& canonical_name) {
    for (int i = 0; i < codec_table_size(); ++i)
        if (canonical_name == kCodecs[i].name) return &kCodecs[i];
    return nullptr;
}

std::string canonical_codec(const char* codec) {
    if (!codec) return "";
    std::string s(codec);
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (int i = 0; i < codec_table_size(); ++i) {
        if (s == kCodecs[i].name) return kCodecs[i].name;
        for (const char* const* a = kCodecs[i].aliases; a && *a; ++a)
            if (s == *a) return kCodecs[i].name;
    }
    return "";
}

std::string codec_name_list() {
    std::string out;
    for (int i = 0; i < codec_table_size(); ++i) {
        if (!out.empty()) out += ", ";
        out += "\"";
        out += kCodecs[i].name;
        out += "\"";
    }
    return out;
}

const ucodec_codec_caps* find_caps(const ucodec_probe_result& probe,
                                  const std::string& canonical_name) {
    for (int i = 0; i < probe.n_codec_caps; ++i)
        if (canonical_name == probe.codec_caps[i].codec)
            return &probe.codec_caps[i];
    return nullptr;
}

} // namespace ucodec
