// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Length-prefixed sample framing -> Annex-B (see extradata.h).
 *
 * Normative references:
 *   - ITU-T Rec. H.264, Annex B (byte stream NAL unit syntax).
 *   - ITU-T Rec. H.265, Annex B (byte stream NAL unit syntax).
 *   - ISO/IEC 14496-15, 5.3.3.1 (AVCDecoderConfigurationRecord) and
 *     8.3.3.1 (HEVCDecoderConfigurationRecord).
 *
 * The H.264 converter keeps a small per-access-unit state machine: a
 * stream may repeat only one of the two parameter-set groups in-band,
 * and the container copy supplies the other. The HEVC converter needs
 * no such state - every packet that starts a random-access point gets
 * the complete parameter-set blob. */
#include "extradata.h"

#include "../common/uc_log.h"

#include <cstring>
#include <cstdint>

namespace ucodec {
namespace parse {

namespace {

constexpr uint8_t kStartCode[4] = {0, 0, 0, 1};

uint32_t be24(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) | p[2];
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

bool looks_annexb(const uint8_t* xd, int size) {
    return (size >= 3 && be24(xd) == 1) || (size >= 4 && be32(xd) == 1);
}

/* Append one NAL unit behind a start code of the requested width. A
 * 3-byte code is the tail of the 4-byte pattern (00 00 01), which is
 * what a byte stream needs between two NAL units. */
void append_nal(std::vector<uint8_t>* out, const uint8_t* nal, int size,
                int start_code_bytes) {
    if (start_code_bytes >= 4)
        out->insert(out->end(), kStartCode, kStartCode + 4);
    else if (start_code_bytes == 3)
        out->insert(out->end(), kStartCode + 1, kStartCode + 4);
    out->insert(out->end(), nal, nal + size);
}

/* Read one 2-byte big-endian NAL length. Caller checked two bytes are
 * available. */
uint32_t nal_length16(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 8) | p[1];
}

/* Walk a length-prefixed sample. Returns:
 *   1  - one NAL was read (payload/size set, cursor advanced),
 *   0  - a zero-length unit was skipped (cursor advanced),
 *  -1  - malformed framing. */
int next_nal(const uint8_t* data, int size, int* cursor, unsigned length_size,
             const uint8_t** nal, uint32_t* nal_size) {
    int pos = *cursor;
    if (size - pos < static_cast<int>(length_size)) return -1;
    uint32_t len = 0;
    for (unsigned i = 0; i < length_size; ++i) len = (len << 8) | data[pos + i];
    pos += static_cast<int>(length_size);
    if (len > static_cast<uint32_t>(size - pos)) return -1;
    *cursor = pos;
    *nal = data + pos;
    *nal_size = len;
    if (len == 0) {
        *cursor = pos; /* the caller advances past nothing */
        return 0;
    }
    *cursor = pos + static_cast<int>(len);
    return 1;
}

} // namespace

bool Mp4ToAnnexb::init(Family family, const uint8_t* xd, int xd_size) {
    family_ = family;
    structured_ = false;
    length_size_ = 4;
    h264_ps_.clear();
    h264_sps_.clear();
    h264_pps_.clear();
    hevc_ps_.clear();
    awaiting_idr_ = false;
    sps_in_stream_ = false;
    pps_in_stream_ = false;
    if (family_ == Family::H264) return init_h264(xd, xd_size);
    return init_hevc(xd, xd_size);
}

bool Mp4ToAnnexb::init_h264(const uint8_t* xd, int xd_size) {
    /* Empty or already-elementary input: nothing to convert. */
    if (!xd_size || looks_annexb(xd, xd_size)) return true;
    /* An AVC record needs the 6-byte fixed prefix plus the SPS count. */
    if (xd_size < 7) return false;

    /* ISO/IEC 14496-15, 5.3.3.1:
     *   byte 0      configurationVersion
     *   bytes 1..3  AVCProfileIndication / profile_compatibility /
     *               AVCLevelIndication
     *   byte 4      reserved(6) | lengthSizeMinusOne(2)
     *   byte 5      reserved(3) | numOfSequenceParameterSets(5)
     *   then        SPS entries: uint16 length + NAL bytes
     *   then        numOfPictureParameterSets: uint8
     *   then        PPS entries: uint16 length + NAL bytes
     * The record may stop after the PPS count (no PPS entries). */
    int pos = 4;
    length_size_ = (xd[pos] & 0x3) + 1;
    ++pos;
    int sps_count = xd[pos] & 0x1f;
    ++pos;

    size_t sps_end = 0;
    while (sps_count-- > 0) {
        if (pos + 2 > xd_size) return false;
        const int unit_size = static_cast<int>(nal_length16(xd + pos));
        pos += 2;
        /* The last SPS is followed by the one-byte PPS count. */
        const bool last_sps = sps_count == 0;
        if (xd_size - pos < unit_size + (last_sps ? 1 : 0)) return false;
        append_nal(&h264_ps_, xd + pos, unit_size, 4);
        pos += unit_size;
        if (last_sps) {
            const int pps_count = xd[pos];
            ++pos;
            sps_end = h264_ps_.size();
            for (int i = 0; i < pps_count; ++i) {
                if (pos + 2 > xd_size) return false;
                const int pps_size = static_cast<int>(nal_length16(xd + pos));
                pos += 2;
                if (xd_size - pos < pps_size) return false;
                append_nal(&h264_ps_, xd + pos, pps_size, 4);
                pos += pps_size;
            }
        }
    }

    h264_sps_.assign(h264_ps_.begin(), h264_ps_.begin() + sps_end);
    h264_pps_.assign(h264_ps_.begin() + sps_end, h264_ps_.end());
    awaiting_idr_ = true;
    sps_in_stream_ = false;
    pps_in_stream_ = false;
    structured_ = true;
    return true;
}

bool Mp4ToAnnexb::init_hevc(const uint8_t* xd, int xd_size) {
    /* An HEVC record is at least 23 bytes; a shorter blob or an
     * Annex-B one is relayed untouched. */
    if (xd_size < 23 || looks_annexb(xd, xd_size)) return true;

    /* ISO/IEC 14496-15, 8.3.3.1:
     *   bytes 0..21  configurationVersion + general profile/tier/level
     *                and the fixed feature fields
     *   byte 21      reserved(6) | lengthSizeMinusOne(2)
     *   byte 22      numOfArrays
     *   then        arrays: uint8(completeness|type) + uint16 count +
     *               count * (uint16 length + NAL bytes) */
    int pos = 21;
    length_size_ = (xd[pos] & 0x3) + 1;
    ++pos;
    const int num_arrays = xd[pos];
    ++pos;
    for (int a = 0; a < num_arrays; ++a) {
        if (pos >= xd_size) return false;
        const int nal_type = xd[pos] & 0x3f;
        ++pos;
        /* The record may carry VPS (32), SPS (33), PPS (34) and the
         * two SEI kinds (39/40). Other array types are not part of the
         * conversion contract. */
        if (nal_type != 32 && nal_type != 33 && nal_type != 34 &&
            nal_type != 39 && nal_type != 40) {
            return false;
        }
        if (pos + 2 > xd_size) return false;
        const int count = static_cast<int>(nal_length16(xd + pos));
        pos += 2;
        for (int i = 0; i < count; ++i) {
            if (pos + 2 > xd_size) return false;
            const int nalu_size = static_cast<int>(nal_length16(xd + pos));
            pos += 2;
            if (xd_size - pos < nalu_size) return false;
            append_nal(&hevc_ps_, xd + pos, nalu_size, 4);
            pos += nalu_size;
        }
    }
    structured_ = true;
    return true;
}

bool Mp4ToAnnexb::convert(const uint8_t* in, int size,
                          std::vector<uint8_t>* out) {
    if (!structured_) {
        out->assign(in, in + size);
        return true;
    }
    if (family_ == Family::H264) return convert_h264(in, size, out);
    return convert_hevc(in, size, out);
}

bool Mp4ToAnnexb::convert_h264(const uint8_t* in, int size,
                               std::vector<uint8_t>* out) {
    out->clear();
    bool awaiting_idr = awaiting_idr_;
    bool sps_seen = sps_in_stream_;
    bool pps_seen = pps_in_stream_;
    bool warned_sps = false;
    bool warned_pps = false;
    int pos = 0;

    for (;;) {
        const uint8_t* nal = nullptr;
        uint32_t nal_size = 0;
        const int rc = next_nal(in, size, &pos, length_size_, &nal, &nal_size);
        if (rc < 0) return false;
        if (rc == 0) {
            if (pos >= size) break;
            continue;
        }
        const uint8_t unit_type = nal[0] & 0x1f;

        /* An in-band parameter set re-arms the IDR guard: the slice
         * that follows may rely on it. */
        if (unit_type == 7) {
            sps_seen = true;
            awaiting_idr = true;
        } else if (unit_type == 8) {
            pps_seen = true;
            awaiting_idr = true;
            if (!sps_seen) {
                if (h264_sps_.empty()) {
                    if (!warned_sps) {
                        warned_sps = true;
                        ULOG_WARN("parse: SPS neither in the stream nor in "
                                  "the container extradata; the access unit "
                                  "may not decode");
                    }
                } else {
                    out->insert(out->end(), h264_sps_.begin(),
                                h264_sps_.end());
                    sps_seen = true;
                }
            }
        }

        /* A type-5 slice whose first_mb_in_slice is zero starts an IDR
         * picture (H.264 7.4.3); the first bit after the NAL header is
         * the leading bit of the ue(v) code, so a set MSB means 0. */
        if (!awaiting_idr && unit_type == 5 && nal_size >= 2 &&
            (nal[1] & 0x80)) {
            awaiting_idr = true;
        }

        /* Splice the container's missing group(s) in front of the IDR
         * slice. The two groups are inserted independently: a stream
         * that already sent its SPS still needs the PPS. */
        if (awaiting_idr && unit_type == 5 && !sps_seen && !pps_seen) {
            if (!h264_ps_.empty())
                out->insert(out->end(), h264_ps_.begin(), h264_ps_.end());
            awaiting_idr = false;
        } else if (awaiting_idr && unit_type == 5 && sps_seen &&
                   !pps_seen) {
            if (h264_pps_.empty()) {
                if (!warned_pps) {
                    warned_pps = true;
                    ULOG_WARN("parse: PPS neither in the stream nor in the "
                              "container extradata; the access unit may not "
                              "decode");
                }
            } else {
                out->insert(out->end(), h264_pps_.begin(), h264_pps_.end());
            }
        }

        /* First NAL and parameter sets carry a 4-byte start code; the
         * rest use the 3-byte separator. */
        const bool four_byte =
            out->empty() || unit_type == 7 || unit_type == 8;
        append_nal(out, nal, static_cast<int>(nal_size), four_byte ? 4 : 3);

        /* A non-IDR slice closes the access unit: the next IDR picture
         * needs its parameter sets again. */
        if (!awaiting_idr && unit_type == 1) {
            awaiting_idr = true;
            sps_seen = false;
            pps_seen = false;
        }
        if (pos >= size) break;
    }

    awaiting_idr_ = awaiting_idr;
    sps_in_stream_ = sps_seen;
    pps_in_stream_ = pps_seen;
    return true;
}

bool Mp4ToAnnexb::convert_hevc(const uint8_t* in, int size,
                               std::vector<uint8_t>* out) {
    out->clear();
    int pos = 0;
    bool spliced = false;
    while (pos < size) {
        const uint8_t* nal = nullptr;
        uint32_t nal_size = 0;
        const int rc = next_nal(in, size, &pos, length_size_, &nal, &nal_size);
        if (rc != 1) return false; /* zero-length and truncation both fail */
        /* HEVC NAL units carry a 2-byte header (H.265 7.3.1.2). */
        if (nal_size < 2) {
            /* A zero-length unit below the header size cannot be a NAL
             * unit; a one-byte unit is malformed. */
            return false;
        }
        const int nal_type = (nal[0] >> 1) & 0x3f;
        const bool irap = nal_type >= 16 && nal_type <= 23;
        /* The whole parameter-set blob precedes the first IRAP unit of
         * the packet (VPS/SPS/PPS order as stored). */
        if (irap && !spliced && !hevc_ps_.empty()) {
            out->insert(out->end(), hevc_ps_.begin(), hevc_ps_.end());
        }
        spliced |= irap;
        append_nal(out, nal, static_cast<int>(nal_size), 4);
    }
    return true;
}

void Mp4ToAnnexb::reset() {
    sps_in_stream_ = false;
    pps_in_stream_ = false;
    awaiting_idr_ = structured_;
}

} // namespace parse
} // namespace ucodec
