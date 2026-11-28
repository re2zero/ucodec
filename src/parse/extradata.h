// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Sample framing services for the direct decode engines (E3,
 * docs/DESIGN-ENGINES.md section 5): engine-neutral conversion of
 * length-prefixed container samples (MP4/Matroska) into the Annex-B
 * elementary form.
 *
 * The two families differ in how out-of-band parameter sets are
 * recovered:
 *   - H.264: an AVCDecoderConfigurationRecord (ISO/IEC 14496-15,
 *     clause 5.3.3.1) carries the SPS and PPS. The converter remembers
 *     them and splices the missing group in front of the first IDR
 *     slice of a packet, because an in-band stream may omit either
 *     group after the first access unit.
 *   - HEVC: an HEVCDecoderConfigurationRecord (ISO/IEC 14496-15,
 *     clause 8.3.3.1) carries VPS/SPS/PPS arrays. The converter
 *     splices the whole parameter-set blob in front of the first IRAP
 *     NAL of every packet.
 *
 * A blob that already starts with an Annex-B start code switches the
 * converter to pass-through: the sample is relayed untouched (the
 * container did not use length prefixes).
 *
 * Error semantics live in the caller (src/decode/decoder.cpp): an
 * init failure is a create-time INVALID_ARG; a convert failure is a
 * deferred config error (INVALID_ARG, bypassing the decode-health
 * machine). */
#ifndef UCODEC_SRC_PARSE_EXTRADATA_H
#define UCODEC_SRC_PARSE_EXTRADATA_H

#include <cstdint>
#include <vector>

namespace ucodec {
namespace parse {

class Mp4ToAnnexb {
public:
    enum class Family { H264, Hevc };

    /* Parse the extradata blob (avcC/hvcC). false = malformed -> the
     * create-time refusal. An Annex-B-looking blob (start code prefix)
     * or an empty one enables pass-through. */
    bool init(Family family, const uint8_t* xd, int xd_size);

    /* Convert one length-prefixed sample into Annex-B. false =
     * malformed sample framing -> the conversion-time refusal. One
     * input sample maps to one output packet. */
    bool convert(const uint8_t* in, int size, std::vector<uint8_t>* out);

    /* Session flush: the H.264 per-packet state machine re-arms (the
     * HEVC converter carries no cross-packet state). */
    void reset();

private:
    bool init_h264(const uint8_t* xd, int xd_size);
    bool init_hevc(const uint8_t* xd, int xd_size);
    bool convert_h264(const uint8_t* in, int size, std::vector<uint8_t>* out);
    bool convert_hevc(const uint8_t* in, int size, std::vector<uint8_t>* out);

    Family family_ = Family::H264;
    bool structured_ = false; /* false = pass-through mode */
    unsigned length_size_ = 4;
    /* Parameter-set blobs, each NAL already prefixed with its 4-byte
     * start code (the form the splice points expect). H.264 keeps the
     * two groups separately: the in-band recovery rules depend on
     * which group the stream itself delivered. */
    std::vector<uint8_t> h264_ps_;   /* SPS group followed by PPS group */
    std::vector<uint8_t> h264_sps_;  /* SPS group only */
    std::vector<uint8_t> h264_pps_;  /* PPS group only */
    std::vector<uint8_t> hevc_ps_;   /* one blob, all arrays */
    /* H.264 per-packet state (carried across packets until flush). */
    bool awaiting_idr_ = false;   /* an IDR's parameter sets may be due */
    bool sps_in_stream_ = false;  /* SPS arrived in-band this AU */
    bool pps_in_stream_ = false;  /* PPS arrived in-band this AU */
};

} // namespace parse
} // namespace ucodec

#endif
