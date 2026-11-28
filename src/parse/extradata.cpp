// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2007 Benoit Fouet
// SPDX-FileCopyrightText: 2015 Anton Khirnov
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* MP4 -> Annex-B conversion (see extradata.h). Every branch mirrors
 * the FFmpeg n6.1 h264/hevc_mp4toannexb filters - the byte-level
 * subtleties matter: the h264 writer emits a 4-byte start code for the
 * first NAL of a packet and for in-band parameter sets, a 3-byte one
 * for the rest, while inserted parameter-set blobs carry their own
 * start codes and are copied verbatim (count_or_copy's ps/-1 modes);
 * the hevc writer emits 4-byte codes for every NAL. */
#include "extradata.h"

#include "../common/uc_log.h"

#include <cstring>
#include <cstdint>

namespace ucodec {
namespace parse {

namespace {

constexpr uint8_t kStartCode[4] = {0, 0, 0, 1};

uint32_t rb24(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) | p[2];
}

uint32_t rb32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

bool looks_annexb(const uint8_t* xd, int size) {
    return (size >= 3 && rb24(xd) == 1) || (size >= 4 && rb32(xd) == 1);
}

/* Append one NAL with a start code of `sc_size` bytes: a 3-byte code
 * is the TAIL of the 4-byte one (000001), not the head (000000) - the
 * bsf drops the leading zero byte on continuation NALs. */
void emit_nal(std::vector<uint8_t>* out, const uint8_t* nal, int size,
              int sc_size) {
    if (sc_size >= 4) out->insert(out->end(), kStartCode, kStartCode + 4);
    else if (sc_size == 3) out->insert(out->end(), kStartCode + 1,
                                       kStartCode + 4);
    out->insert(out->end(), nal, nal + size);
}

} // namespace

bool Mp4ToAnnexb::init(Family family, const uint8_t* xd, int xd_size) {
    family_ = family;
    parsed_ = false;
    ps_.clear();
    sps_.clear();
    pps_.clear();
    if (family_ == Family::H264) return init_h264(xd, xd_size);
    return init_hevc(xd, xd_size);
}

bool Mp4ToAnnexb::init_h264(const uint8_t* xd, int xd_size) {
    /* Nothing to filter / invalid size - the bsf's init branches. */
    if (!xd_size || looks_annexb(xd, xd_size)) return true; /* pass-through */
    if (xd_size < 7) return false; /* "Invalid extradata size" */

    /* h264_extradata_to_annexb: avcC walk, NALs emitted with 4-byte
     * start codes into one blob; truncation = malformed. */
    int pos = 4; /* configurationVersion + profile/compat/level */
    length_size_ = (xd[pos] & 0x3) + 1;
    ++pos;
    int sps_done = 0;
    int pps_offset = -1;
    int unit_nb = xd[pos] & 0x1f;
    ++pos;
    while (unit_nb-- > 0) {
        if (pos + 2 > xd_size) return false; /* truncated */
        const int unit_size = (xd[pos] << 8) | xd[pos + 1];
        pos += 2;
        if (xd_size - pos < unit_size + !sps_done) return false;
        emit_nal(&ps_, xd + pos, unit_size, 4);
        pos += unit_size;
        if (!unit_nb && !sps_done++) {
            unit_nb = xd[pos]; /* number of pps unit(s) */
            ++pos;
            pps_offset = static_cast<int>(ps_.size());
        }
    }
    sps_.assign(ps_.begin(), ps_.begin() + (pps_offset < 0 ? 0 : pps_offset));
    pps_.assign(ps_.begin() + (pps_offset < 0 ? 0 : pps_offset), ps_.end());
    new_idr_ = 1;
    idr_sps_seen_ = 0;
    idr_pps_seen_ = 0;
    parsed_ = true;
    return true;
}

bool Mp4ToAnnexb::init_hevc(const uint8_t* xd, int xd_size) {
    /* MIN_HEVCC_LENGTH (23) or already-Annex-B: pass-through. */
    if (xd_size < 23 || looks_annexb(xd, xd_size)) return true;

    int pos = 21;
    length_size_ = (xd[pos] & 0x3) + 1;
    ++pos;
    const int num_arrays = xd[pos];
    ++pos;
    for (int a = 0; a < num_arrays; ++a) {
        if (pos >= xd_size) return false;
        const int type = xd[pos] & 0x3f;
        ++pos;
        /* VPS/SPS/PPS/SEI_PREFIX/SEI_SUFFIX - the bsf refuses others. */
        if (type != 32 && type != 33 && type != 34 && type != 39 &&
            type != 40) {
            return false;
        }
        if (pos + 2 > xd_size) return false;
        const int cnt = (xd[pos] << 8) | xd[pos + 1];
        pos += 2;
        for (int j = 0; j < cnt; ++j) {
            if (pos + 2 > xd_size) return false;
            const int nalu_len = (xd[pos] << 8) | xd[pos + 1];
            pos += 2;
            if (xd_size - pos < nalu_len) return false;
            emit_nal(&ps_, xd + pos, nalu_len, 4);
            pos += nalu_len;
        }
    }
    parsed_ = true;
    return true;
}

bool Mp4ToAnnexb::convert(const uint8_t* in, int size,
                          std::vector<uint8_t>* out) {
    if (!parsed_) {
        /* Pass-through mode: the packet moves unchanged (bsf
         * move-ref branch). */
        out->assign(in, in + size);
        return true;
    }
    if (family_ == Family::H264) return convert_h264(in, size, out);
    return convert_hevc(in, size, out);
}

bool Mp4ToAnnexb::convert_h264(const uint8_t* in, int size,
                               std::vector<uint8_t>* out) {
    out->clear();
    const uint8_t* buf = in;
    const uint8_t* buf_end = in + size;
    uint8_t new_idr = new_idr_;
    uint8_t sps_seen = idr_sps_seen_;
    uint8_t pps_seen = idr_pps_seen_;
    int warned_sps = 0, warned_pps = 0; /* LOG_ONCE per packet */

    do {
        if (buf_end - buf < static_cast<int>(length_size_)) return false;
        uint32_t nal_size = 0;
        for (unsigned i = 0; i < length_size_; ++i)
            nal_size = (nal_size << 8) | buf[i];
        buf += length_size_;
        if (static_cast<int64_t>(nal_size) > buf_end - buf) return false;
        if (!nal_size) continue;
        const uint8_t unit_type = buf[0] & 0x1f;
        if (unit_type == 7) { /* SPS */
            sps_seen = new_idr = 1;
        } else if (unit_type == 8) { /* PPS */
            pps_seen = new_idr = 1;
            if (!sps_seen) {
                if (sps_.empty()) {
                    if (!warned_sps++)
                        ULOG_WARN("parse: SPS not present in the stream, "
                                  "nor in AVCC, stream may be unreadable");
                } else {
                    out->insert(out->end(), sps_.begin(), sps_.end());
                    sps_seen = 1;
                }
            }
        }
        /* New IDR picture after an IDR picture: first_mb_in_slice == 0
         * (the bsf reads buf[1] without a size guard; a 1-byte NAL is
         * degenerate and the guard keeps us overread-free). */
        if (!new_idr && unit_type == 5 && nal_size >= 2 && (buf[1] & 0x80))
            new_idr = 1;
        /* Prepend the parameter sets to the first type-5 NAL of an IDR
         * picture, in the bsf's three shapes. */
        if (new_idr && unit_type == 5 && !sps_seen && !pps_seen) {
            if (!ps_.empty()) out->insert(out->end(), ps_.begin(), ps_.end());
            new_idr = 0;
        } else if (new_idr && unit_type == 5 && sps_seen && !pps_seen) {
            if (pps_.empty()) {
                if (!warned_pps++)
                    ULOG_WARN("parse: PPS not present in the stream, nor "
                              "in AVCC, stream may be unreadable");
            } else {
                out->insert(out->end(), pps_.begin(), pps_.end());
            }
        }
        /* The NAL itself: 4-byte start code for the first NAL of the
         * packet and for parameter sets, 3-byte otherwise
         * (count_or_copy). */
        const int sc = out->empty() || unit_type == 7 || unit_type == 8 ? 4
                                                                        : 3;
        emit_nal(out, buf, static_cast<int>(nal_size), sc);
        if (!new_idr && unit_type == 1) { /* non-IDR slice */
            new_idr = 1;
            sps_seen = 0;
            pps_seen = 0;
        }
        buf += nal_size;
    } while (buf < buf_end);

    new_idr_ = new_idr;
    idr_sps_seen_ = sps_seen;
    idr_pps_seen_ = pps_seen;
    return true;
}

bool Mp4ToAnnexb::convert_hevc(const uint8_t* in, int size,
                               std::vector<uint8_t>* out) {
    out->clear();
    int pos = 0;
    int got_irap = 0;
    while (pos < size) {
        if (size - pos < static_cast<int>(length_size_)) return false;
        uint32_t nalu_size = 0;
        for (unsigned i = 0; i < length_size_; ++i)
            nalu_size = (nalu_size << 8) | in[pos + i];
        pos += static_cast<int>(length_size_);
        /* The bsf refuses sizes < 2 outright (hevc NALs carry a 2-byte
         * header). */
        if (nalu_size < 2 || nalu_size > static_cast<uint32_t>(size - pos))
            return false;
        const int nalu_type = (in[pos] >> 1) & 0x3f;
        /* Prepend the parameter-set blob to the first IRAP NAL of the
         * packet (got_irap resets per packet - bsf shape). */
        const bool is_irap = nalu_type >= 16 && nalu_type <= 23;
        if (is_irap && !got_irap && !ps_.empty())
            out->insert(out->end(), ps_.begin(), ps_.end());
        got_irap |= is_irap;
        emit_nal(out, in + pos, static_cast<int>(nalu_size), 4);
        pos += static_cast<int>(nalu_size);
    }
    return true;
}

void Mp4ToAnnexb::reset() {
    /* h264_mp4toannexb_flush: seen flags clear, new_idr re-arms. */
    idr_sps_seen_ = 0;
    idr_pps_seen_ = 0;
    new_idr_ = parsed_ ? 1 : 0;
}

} // namespace parse
} // namespace ucodec
