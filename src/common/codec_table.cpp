// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "codec_table.h"

#include "test_vectors.h"

#include <cctype>
#include <cstring>

namespace ucodec {

namespace {

/* Alias lists, nullptr-terminated. Standard container tags (avc1/hvc1/
 * hev1/vp08/vp09/av01) ride along so a player can pass what its demuxer
 * reports without a translation table of its own. */
const char* const kH264Aliases[] = {"avc", "avc1", nullptr};
const char* const kHevcAliases[] = {"h265", "hvc1", "hev1", nullptr};
const char* const kVp8Aliases[] = {"vp08", nullptr};
const char* const kVp9Aliases[] = {"vp09", nullptr};
const char* const kAv1Aliases[] = {"av01", nullptr};

/* Software encoder option lists (flat key/value pairs). */
const char* const kX264Ll[] = {"preset", "veryfast", "tune", "zerolatency",
                                nullptr};
/* P1-7 recording profile: veryfast + the bounded lookahead/thread shape
 * applied by the engine (sw_profile.h). The historic "medium" was an
 * offline quality preset: at 4K its 40-frame lookahead plus auto threads
 * (24 on a 16-core machine) plateaued at ~2.96 GB RSS - a screen
 * recorder must not hold gigabytes while the user keeps working. */
const char* const kX264Rec[] = {"preset", "veryfast", nullptr};
const char* const kX265Ll[] = {"preset", "ultrafast", "tune", "zerolatency",
                               nullptr};
/* Recording profile: medium preset, B-pyramid left to the encoder
 * default. The historic "de265 drops the last B-pyramid frame" symptom
 * was root-caused in 0.3.2 to ucodec's own double release at EOS, not
 * to pyramid coding; decoder_ram covers pyramid streams frame-exact. */
const char* const kX265Rec[] = {"preset", "medium", nullptr};
const char* const kVpxLl[] = {"deadline", "realtime", "cpu-used", "8",
                              nullptr};
const char* const kVpxRec[] = {"deadline", "good", "cpu-used", "4", nullptr};
const char* const kSvtLl[] = {"preset", "10", nullptr};
/* AV1 recording default: SVT-AV1 random access must sustain 1080p30
 * without dropping frames. Preset 6 (the old default) measured 14-17 fps
 * at 1080p with the 4-logical-processor cap; preset 9 runs 53-62 fps at
 * ~1.4-1.5 GB peak RSS and keeps the RA structure (B frames, 10 s intra
 * period). Preset 10 is faster still but costs ~1.1 dB PSNR at the same
 * rate. 4K stays below realtime on software (preset 9 ~11.5 fps). */
const char* const kSvtRec[] = {"preset", "9", nullptr};

/* Direct-engine chains: ordered registry ids, chain order == create-time
 * try order, software slot last. Every slot is a direct engine.
 *
 * VAAPI encode is offered for h264/hevc (the two direct VA encoders).
 * VAAPI VP9/AV1 encode and AV1 decode are not claimed: no direct engine
 * exists and no fleet device can verify them, so the chain falls through
 * to NVENC/software instead of faking a capability. VAAPI decode keeps
 * h264/hevc/vp9 (the direct VLD engines). */
const char* const kH264EncChain[] = {"va", "nvenc", "x264", nullptr};
const char* const kH264DecChain[] = {"va", "cuvid", "openh264", nullptr};
const char* const kHevcEncChain[] = {"va", "nvenc", "x265", nullptr};
const char* const kHevcDecChain[] = {"va", "cuvid", "de265", nullptr};
const char* const kVp9EncChain[] = {"nvenc", "vpx-vp9", nullptr};
const char* const kVp9DecChain[] = {"va", "cuvid", "vpx-vp9", nullptr};
/* VP8 has no direct hardware engine on this fleet; libvpx serves both
 * legs (8-bit I420 only, no in-band colour description). */
const char* const kVp8EncChain[] = {"vpx-vp8", nullptr};
const char* const kVp8DecChain[] = {"vpx-vp8", nullptr};
const char* const kAv1EncChain[] = {"nvenc", "svt-av1", nullptr};
const char* const kAv1DecChain[] = {"cuvid", "dav1d", nullptr};

const CodecDesc kCodecs[] = {
    {
        "h264",
        kH264Aliases,
        testvec::h264_annexb,
        testvec::h264_annexb_len,
        (1u << UCODEC_FMT_YUV420P) | (1u << UCODEC_FMT_NV12),
        kX264Ll,
        kX264Rec,
        64,  /* vaapi trial: validated S1 shape */
        256, /* nvenc trial: HEVC-min motivated, S2 */
        3,   /* nvenc recording bf, S7 */
        true, /* avcC/length-prefixed samples need the relay */
        kH264EncChain,
        kH264DecChain,
    },
    {
        "hevc",
        kHevcAliases,
        /* 256x256 trial stream: NVDEC rejects HEVC below 144x144 (64x64
         * caught live on P600); h264's 64x64 vector clears its own
         * minimum and stays as-is. */
        testvec::hevc_hw_trial_annexb,
        testvec::hevc_hw_trial_annexb_len,
        (1u << UCODEC_FMT_YUV420P), /* x265 has no nv12 input */
        kX265Ll,
        kX265Rec,
        256, /* vaapi trial: HEVC encode minimums */
        256,
        0,    /* pre-Turing NVENC has no HEVC B-frames, S7 */
        true, /* hvcC/length-prefixed samples need the relay */
        kHevcEncChain,
        kHevcDecChain,
    },
    {
        "vp9",
        kVp9Aliases,
        testvec::vp9_hw_trial,
        testvec::vp9_hw_trial_len,
        (1u << UCODEC_FMT_YUV420P), /* libvpx has no nv12 input */
        kVpxLl,
        kVpxRec,
        256, /* clears VCU/VP9 encoder minimums */
        256,
        0,     /* VP9 has no classic B-frames */
        false, /* samples already are raw frames */
        kVp9EncChain,
        kVp9DecChain,
    },
    {
        "vp8",
        kVp8Aliases,
        nullptr, /* no VAAPI trial: both chains are software-only */
        0,
        (1u << UCODEC_FMT_YUV420P), /* libvpx VP8: I420 8-bit only */
        kVpxLl,
        kVpxRec,
        0,
        0,
        0,
        false, /* samples already are raw frames */
        kVp8EncChain,
        kVp8DecChain,
    },
    {
        "av1",
        kAv1Aliases,
        testvec::av1_hw_trial,
        testvec::av1_hw_trial_len,
        (1u << UCODEC_FMT_YUV420P), /* SVT-AV1 8-bit: yuv420p */
        kSvtLl,
        kSvtRec,
        256, /* VA-API AV1 encoders start around 128x128 minimums */
        256,
        0,     /* AV1 nvenc B-frames unproven on this fleet */
        false, /* samples already are low-overhead OBU */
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
