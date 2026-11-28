// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* CAVLC bit writer for the self-generated H.264/HEVC headers (E4):
 * SPS/PPS/VPS and packed slice headers. u/se/gleb follow the H.264
 * spec; write_trailing stops the RBSP before the rbsp trailing bits
 * and appends them plus byte alignment. */
#ifndef UCODEC_SRC_HW_VA_BITWRITER_H
#define UCODEC_SRC_HW_VA_BITWRITER_H

#include <cstdint>
#include <cstddef>
#include <vector>

namespace ucodec {
namespace va {

class BitWriter {
public:
    void u(uint32_t value, int bits) {
        for (int i = bits - 1; i >= 0; --i)
            put((value >> i) & 1);
    }
    void u1(int bit) { put(static_cast<uint32_t>(bit)); }
    void ue(uint32_t value) {
        const uint32_t code_num = value + 1;
        const int bits = bits_used(code_num);
        for (int i = 0; i < bits - 1; ++i) put(0);
        for (int i = bits - 1; i >= 0; --i) put((code_num >> i) & 1);
    }
    void se(int32_t value) {
        /* spec 9.3.1 mapping: v<0 -> 2|v|-1, v>=0 -> 2v (0 -> 0). */
        ue(value < 0 ? static_cast<uint32_t>(2 * -value - 1)
                     : static_cast<uint32_t>(2 * value));
    }
    /* byte-aligned 32-bit start code emission helper for packed NALs */
    void align_zero() {
        while (bit_count_ % 8) put(0);
    }
    void rbsp_trailing() {
        put(1);
        align_zero();
    }
    /* FFmpeg-style byte count including the trailing bits written so
     * far (the caller appends the emulation-prevention copy). */
    size_t bit_count() const { return bit_count_; }
    const std::vector<uint8_t>& bits() const { return bits_; }

private:
    static int bits_used(uint32_t v) {
        int n = 0;
        while (v) {
            ++n;
            v >>= 1;
        }
        return n ? n : 1;
    }
    void put(uint32_t bit) {
        if (bit_count_ % 8 == 0) bits_.push_back(0);
        if (bit) bits_.back() |= (0x80u >> (bit_count_ % 8));
        ++bit_count_;
    }
    std::vector<uint8_t> bits_;
    size_t bit_count_ = 0;
};

/* Emulation-prevention copy: scan for 00 00 {0,1,2,3} and insert 03. */
inline std::vector<uint8_t> rbsp_to_ebsp(const std::vector<uint8_t>& rbsp) {
    std::vector<uint8_t> out;
    out.reserve(rbsp.size() + rbsp.size() / 16);
    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros == 2 && b <= 3) {
            out.push_back(3);
            zeros = 0;
        }
        out.push_back(b);
        zeros = (b == 0) ? zeros + 1 : 0;
    }
    return out;
}

} // namespace va
} // namespace ucodec

#endif
