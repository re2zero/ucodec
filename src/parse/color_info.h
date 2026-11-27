// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public-layer colour description tracker (P1-6). The decoder parses the
 * elementary packets it already relays, so ucodec_decoder_get_color_info()
 * answers the same description on every engine: the answer comes from the
 * bitstream, not from a driver API, and it survives P1-3 rebuilds and P1-4
 * chain continuation.
 *
 * Sources per codec:
 *   h264  - SPS VUI (video_signal_type + colour_description) and the
 *           HDR10 mastering-display (SEI 137) / CLL (SEI 144) messages;
 *   hevc  - SPS VUI (same) and the prefix/suffix SEI 137/144 messages;
 *   vp9   - colour_config of the latest key / intra-only frame (VP9 has no
 *           in-band HDR10 static metadata; the groups stay cleared);
 *   av1   - sequence header colour_config and the HDR_CLL/HDR_MDCV
 *           metadata OBUs (types 1 and 2).
 *
 * Parameter sets are parsed with the same host parsers the direct engines
 * use (h264_ps/hevc_ps); malformed input leaves the previous description
 * in place. No guess is reported: has_info() stays false until the first
 * VUI/sequence header (or SEI-only metadata) has been seen. */
#ifndef UCODEC_SRC_PARSE_COLOR_INFO_H
#define UCODEC_SRC_PARSE_COLOR_INFO_H

#include <cstdint>
#include <string>

#include "h264_ps.h"
#include "hevc_ps.h"
#include "ucodec/ucodec.h"

namespace ucodec {
namespace parse {

/* AV1 sequence-header facts the decoder tracker parses but does not
 * report through ucodec_color_info: the signalled profile and depth.
 * Exposed for diagnostics/tests that arbitrate a stream's declared depth
 * independently of the decode output. */
struct Av1SequenceInfo {
    int seq_profile = 0;
    int bit_depth = 8;
    ucodec_color_info color{};
};

/* Parse the first OBU_SEQUENCE_HEADER of a low-overhead AV1 OBU stream
 * (one elementary packet or a concatenation). Returns false when the
 * stream carries none or the header overreads. */
bool parse_av1_sequence_header_obu(const uint8_t* data, int size,
                                   Av1SequenceInfo* out);

class ColorInfoTracker {
public:
    explicit ColorInfoTracker(const std::string& codec);

    /* Feed one elementary packet (the form the public layer hands to the
     * decoder implementations: Annex-B for h264/hevc, raw frames for vp9,
     * low-overhead OBUs for av1). */
    void feed(const uint8_t* data, int size);

    void reset();

    bool has_info() const { return has_info_; }
    const ucodec_color_info& info() const { return info_; }

    /* P2-3 shape guard: set when the latest successfully parsed h264 /
     * hevc SPS declares a coded picture larger than UCODEC_MAX_DIMENSION
     * in either direction (or a non-positive size). The public decoder
     * turns this into UCODEC_ERR_UNSUPPORTED before an engine sees the
     * packet, so a malicious parameter set cannot size surfaces. A later
     * SPS inside the limit clears it. */
    bool shape_rejected() const { return shape_rejected_; }
    const std::string& shape_reason() const { return shape_reason_; }

private:
    void feed_h264(const uint8_t* data, int size);
    void feed_hevc(const uint8_t* data, int size);
    void feed_vp9(const uint8_t* data, int size);
    void feed_av1(const uint8_t* data, int size);

    std::string codec_;
    ucodec_color_info info_{};
    bool has_info_ = false;
    /* Parameter-set stores persist across packets: HEVC SPS re-sends do
     * not always repeat the VPS, and an h264 SPS may be repeated alone.
     * Both stores are inline (no allocation that could throw through the
     * public C create); a session uses only its codec's store. */
    H264ParamSets h264_ps_;
    HevcParamSets hevc_ps_;
    bool shape_rejected_ = false;
    std::string shape_reason_;
};

} // namespace parse
} // namespace ucodec

#endif
