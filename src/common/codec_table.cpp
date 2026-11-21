// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "codec_table.h"

#include "test_vectors.h"

#include <cctype>
#include <cstring>

namespace ucodec {

namespace {

/* Alias lists, nullptr-terminated. Standard container tags (avc1/hvc1/
 * hev1/vp09/av01) ride along so a player can pass what its demuxer
 * reports without a translation table of its own. */
const char* const kH264Aliases[] = {"avc", "avc1", nullptr};
const char* const kHevcAliases[] = {"h265", "hvc1", "hev1", nullptr};
const char* const kVp9Aliases[] = {"vp09", nullptr};
const char* const kAv1Aliases[] = {"av01", nullptr};

/* Software encoder option lists (flat key/value pairs). */
const char* const kX264Ll[] = {"preset", "veryfast", "tune", "zerolatency",
                                nullptr};
const char* const kX264Rec[] = {"preset", "medium", nullptr};
const char* const kX265Ll[] = {"preset", "ultrafast", "tune", "zerolatency",
                               nullptr};
const char* const kVpxLl[] = {"deadline", "realtime", "cpu-used", "8",
                              nullptr};
const char* const kVpxRec[] = {"deadline", "good", "cpu-used", "4", nullptr};
const char* const kSvtLl[] = {"preset", "10", nullptr};
const char* const kSvtRec[] = {"preset", "6", nullptr};

/* E0 engine chains: ordered registry ids (src/engine/engine_registry),
 * chain order == create-time try order, software slot last. Ids name
 * the slot (the direct engine to come); E0 backings are the libavcodec
 * wrappers. ff-h264/ff-hevc keep their libav backing by decision
 * (DESIGN-ENGINES.md section 1.1). */
const char* const kH264EncChain[] = {"va", "nvenc", "x264", nullptr};
const char* const kH264DecChain[] = {"va", "cuvid", "ff-h264", nullptr};
const char* const kHevcEncChain[] = {"va", "nvenc", "x265", nullptr};
const char* const kHevcDecChain[] = {"va", "cuvid", "ff-hevc", nullptr};
const char* const kVp9EncChain[] = {"va", "nvenc", "vpx-vp9", nullptr};
const char* const kVp9DecChain[] = {"va", "cuvid", "vpx-vp9", nullptr};
const char* const kAv1EncChain[] = {"va", "nvenc", "svt-av1", nullptr};
const char* const kAv1DecChain[] = {"va", "cuvid", "dav1d", nullptr};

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
        kX264Ll,
        kX264Rec,
        64,  /* vaapi trial: validated S1 shape */
        256, /* nvenc trial: HEVC-min motivated, S2 */
        3,      /* nvenc recording bf, S7 */
        nullptr, /* vaapi low-latency rc_mode: encoder default */
        "h264_mp4toannexb",
        kH264EncChain,
        kH264DecChain,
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
        kX265Ll,
        kX264Rec,
        64, /* vaapi trial: validated S1 shape */
        256,
        0,     /* pre-Turing NVENC has no HEVC B-frames, S7 */
        "CBR", /* VAAPI low-latency rc_mode since S1 */
        "hevc_mp4toannexb",
        kHevcEncChain,
        kHevcDecChain,
    },
    {
        "vp9",
        kVp9Aliases,
        AV_CODEC_ID_VP9,
        "libvpx-vp9",
        "vp9_vaapi",
        /* Not compiled into every libavcodec (absent from the distro 6.1
         * build): the probe trial fails honestly with "not in build" and
         * the bit stays 0 - where it does exist the trial discovers real
         * capability instead of the row guessing. */
        "vp9_nvenc",
        "vp9",
        "vp9_cuvid",
        testvec::vp9_hw_trial,
        testvec::vp9_hw_trial_len,
        (1u << UCODEC_FMT_YUV420P), /* libvpx has no nv12 input */
        kVpxLl,
        kVpxRec,
        256, /* clears VCU/VP9 encoder minimums */
        256,
        0,      /* VP9 has no classic B-frames */
        nullptr,
        nullptr, /* samples already are raw frames: both modes identical */
        kVp9EncChain,
        kVp9DecChain,
    },
    {
        "av1",
        kAv1Aliases,
        AV_CODEC_ID_AV1,
        "libsvtav1",
        "av1_vaapi",
        "av1_nvenc",
        /* FFmpeg's native "av1" decoder is an hwaccel-only stub (it
         * fails outright without pixel-format hardware: caught live on
         * the AV1 roundtrip) - dav1d is the de-facto software decoder;
         * the VAAPI path still goes through avcodec_find_decoder's
         * native stub, which is exactly the hwaccel frame it wants. */
        "libdav1d",
        "av1_cuvid",
        testvec::av1_hw_trial,
        testvec::av1_hw_trial_len,
        (1u << UCODEC_FMT_YUV420P), /* SVT-AV1 8-bit: yuv420p */
        kSvtLl,
        kSvtRec,
        256, /* VA-API AV1 encoders start around 128x128 minimums */
        256,
        0,      /* AV1 nvenc B-frames unproven on this fleet, request later */
        nullptr,
        nullptr, /* samples already are low-overhead OBU */
        kAv1EncChain,
        kAv1DecChain,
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
