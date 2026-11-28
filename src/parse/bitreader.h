// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Bitstream reading services for the direct decode engines (E5 host
 * layer, docs/DESIGN-ENGINES.md section 2 "L1 平台与码流服务"): u/ue/se
 * reading over an RBSP, Annex-B NAL splitting and RBSP extraction
 * (emulation-prevention removal). The slice data handed to VA hardware
 * stays the original EBSP form - the driver removes EP bytes itself
 * (libva va.h: slice_data_bit_offset counts bits after EP removal). */
#ifndef UCODEC_SRC_PARSE_BITREADER_H
#define UCODEC_SRC_PARSE_BITREADER_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ucodec {
namespace parse {

/* Big-endian bit reader over a byte range. All reads past the end
 * return zero bits with overread() set (the caller decides; header
 * parsing treats overread as a syntax failure at fixed checkpoints). */
class BitReader {
public:
    BitReader(const uint8_t* data, int size_bytes)
        : data_(data), size_(size_bytes) {}

    uint32_t u(int bits) {
        uint32_t v = 0;
        for (int i = 0; i < bits; ++i) v = (v << 1) | u1();
        return v;
    }
    uint32_t u1() {
        if (pos_ >= size_ * 8) {
            overread_ = true;
            return 0;
        }
        const uint32_t bit = (data_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1;
        ++pos_;
        return bit;
    }
    /* spec 9.1: ue(v) - leading zeros, then the value bit pattern. */
    uint32_t ue() {
        int zeros = 0;
        while (u1() == 0) {
            if (++zeros > 31 || overread()) return 0xffffffffu;
        }
        uint32_t v = 0;
        for (int i = 0; i < zeros; ++i) v = (v << 1) | u1();
        return (1u << zeros) - 1 + v;
    }
    /* spec 9.1.1 mapping to signed (se(0) is 0, not the mirror form). */
    int32_t se() {
        const uint32_t k = ue();
        if (k == 0xffffffffu) return -1; /* distinct failure marker */
        const int32_t v = static_cast<int32_t>((k + 1) / 2);
        return (k & 1) ? v : -v;
    }
    /* More RBSP data check per spec 7.2: at least one more bit, and
     * the remainder is not exactly the rbsp_trailing pattern. */
    bool more_rbsp_data() {
        if (overread()) return false;
        const int total = size_ * 8;
        /* find the last '1' bit in the buffer */
        int last1 = -1;
        for (int p = total - 1; p >= pos_; --p) {
            if ((data_[p >> 3] >> (7 - (p & 7))) & 1) {
                last1 = p;
                break;
            }
        }
        return last1 > pos_;
    }
    void byte_align() {
        while (pos_ % 8) u1();
    }
    int bit_pos() const { return pos_; }
    bool overread() const { return overread_; }
    /* Bits remaining (FFmpeg get_bits_left). */
    int bits_left() const { return size_ * 8 - pos_; }
    /* Read the next `bits` bits WITHOUT consuming (FFmpeg show_bits):
     * zero-padded past the end, never sets overread. bits <= 25. */
    uint32_t peek(int bits) const {
        uint32_t v = 0;
        for (int i = 0; i < bits; ++i) {
            const int p = pos_ + i;
            v = (v << 1) |
                (p < size_ * 8 ? (data_[p >> 3] >> (7 - (p & 7))) & 1 : 0);
        }
        return v;
    }

private:
    const uint8_t* data_;
    int size_;
    int pos_ = 0;
    bool overread_ = false;
};

/* Split an Annex-B byte range into NAL units. Each NAL keeps its raw
 * form: NAL header byte included, start code prefix excluded,
 * emulation prevention bytes NOT removed (the VA slice data buffer
 * contract). Type and ref_idc are read from the header byte. */
struct RawNal {
    const uint8_t* data; /* points into the source buffer */
    int size;            /* NAL header byte included */
    int type;            /* nal_unit_type (5 bits) */
    int ref_idc;         /* nal_ref_idc (2 bits, 0 for type<1||>5 layouts) */
};

inline bool split_annexb(const uint8_t* buf, int size,
                         std::vector<RawNal>* out) {
    out->clear();
    int i = 0;
    int nal_start = -1;
    int sc_len = 0;
    while (i < size) {
        if (i + 2 < size && buf[i] == 0 && buf[i + 1] == 0 &&
            (buf[i + 2] == 1 ||
             (buf[i + 2] == 0 && i + 3 < size && buf[i + 3] == 1))) {
            const int cur_sc = buf[i + 2] == 1 ? 3 : 4;
            if (nal_start >= 0) {
                /* a NAL ends here; trailing zeros before the start code
                 * belong to the start code (spec Annex B) */
                int end = i;
                while (end > nal_start && buf[end - 1] == 0) --end;
                RawNal n{};
                n.data = buf + nal_start;
                n.size = end - nal_start;
                if (n.size >= 1) {
                    n.type = n.data[0] & 0x1f;
                    n.ref_idc = (n.data[0] >> 5) & 0x3;
                    out->push_back(n);
                }
            }
            sc_len = cur_sc;
            nal_start = i + cur_sc;
            i += cur_sc;
        } else {
            ++i;
        }
    }
    (void)sc_len;
    if (nal_start >= 0) {
        RawNal n{};
        n.data = buf + nal_start;
        n.size = size - nal_start;
        if (n.size >= 1) {
            n.type = n.data[0] & 0x1f;
            n.ref_idc = (n.data[0] >> 5) & 0x3;
            out->push_back(n);
        }
    }
    return !out->empty();
}

/* Remove emulation prevention bytes (00 00 03 -> 00 00). Output may
 * alias the input when no EP bytes are present (zero copy). */
inline const uint8_t* unescape_rbsp(const uint8_t* nal, int size,
                                    std::vector<uint8_t>* scratch) {
    bool found = false;
    for (int i = 0; i + 2 < size; ++i) {
        if (nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] == 3) {
            found = true;
            break;
        }
    }
    if (!found) return nal;
    scratch->clear();
    scratch->reserve(static_cast<size_t>(size));
    for (int i = 0; i < size; ++i) {
        if (i + 2 < size && nal[i] == 0 && nal[i + 1] == 0 &&
            nal[i + 2] == 3) {
            scratch->push_back(0);
            scratch->push_back(0);
            i += 2; /* skip the 0x03 */
        } else {
            scratch->push_back(nal[i]);
        }
    }
    return scratch->data();
}

/* Length-prefixed (AVCC/HVCC-style) buffer -> Annex-B, for the direct
 * trial/probe legs that start from an extradata form. Not used by the
 * session decode path (the public layer already relays LP sessions). */
inline void length_prefixed_to_annexb(const uint8_t* in, int size,
                                      int length_size,
                                      std::vector<uint8_t>* out) {
    static const uint8_t sc4[4] = {0, 0, 0, 1};
    int i = 0;
    while (i + length_size <= size) {
        int n = 0;
        for (int b = 0; b < length_size; ++b)
            n = (n << 8) | in[i + b];
        i += length_size;
        if (n <= 0 || i + n > size) break;
        out->insert(out->end(), sc4, sc4 + 4);
        out->insert(out->end(), in + i, in + i + n);
        i += n;
    }
}

} // namespace parse
} // namespace ucodec

#endif
