// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2007 Benoit Fouet
// SPDX-FileCopyrightText: 2015 Anton Khirnov
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Bitstream parsing services (E3, docs/DESIGN-ENGINES.md section 5):
 * engine-neutral MP4/Matroska sample -> Annex-B conversion, replacing
 * the libavcodec h264/hevc_mp4toannexb bsf relay. A byte-exact mirror
 * of the FFmpeg n6.1 filter semantics, cross-validated by the PktsBsfx
 * tests. The B2 error semantics live in the caller (decoder.cpp):
 * init failure = create-time INVALID_ARG; convert failure = deferred
 * config error (INVALID_ARG, bypasses the error machine). */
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
     * create-time refusal. Blobs that already look like Annex-B (start
     * code prefix) switch the converter to pass-through, exactly like
     * the bsf's "looks like it is Annex B already" branch. */
    bool init(Family family, const uint8_t* xd, int xd_size);

    /* Convert one length-prefixed sample into Annex-B. false =
     * malformed sample framing -> the conversion-time refusal. One
     * input sample maps to one output packet (1:1, like the bsf). */
    bool convert(const uint8_t* in, int size, std::vector<uint8_t>* out);

    /* Session flush: the h264 state machine resets (bsf flush shape);
     * the hevc converter is stateless per packet. */
    void reset();

private:
    bool init_h264(const uint8_t* xd, int xd_size);
    bool init_hevc(const uint8_t* xd, int xd_size);
    bool convert_h264(const uint8_t* in, int size, std::vector<uint8_t>* out);
    bool convert_hevc(const uint8_t* in, int size, std::vector<uint8_t>* out);

    Family family_ = Family::H264;
    bool parsed_ = false; /* false = pass-through mode */
    unsigned length_size_ = 4;
    /* Parameter-set blob(s), each NAL already prefixed with a 4-byte
     * start code (the bsf's par_out->extradata shape). */
    std::vector<uint8_t> ps_; /* hevc: whole blob; h264: sps+pps */
    std::vector<uint8_t> sps_; /* h264 split copies (count_or_copy -1) */
    std::vector<uint8_t> pps_;
    /* h264 cross-packet state machine (bsf priv_data shape). */
    uint8_t new_idr_ = 0;
    uint8_t idr_sps_seen_ = 0;
    uint8_t idr_pps_seen_ = 0;
};

} // namespace parse
} // namespace ucodec

#endif
