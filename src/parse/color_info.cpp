// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public-layer colour description tracker (P1-6). See color_info.h. */
#include "color_info.h"

#include "bitreader.h"
#include "h264_ps.h"
#include "hevc_ps.h"
#include "vp9_frame.h"

#include <cstring>
#include <vector>

namespace ucodec {
namespace parse {

namespace {

constexpr int kUnspecified = 2; /* H.273 code point 2 */

void clear_hdr(ucodec_color_info* c) {
    c->mastering_display_present = 0;
    for (int i = 0; i < 3; ++i) {
        c->display_primaries_x[i] = 0;
        c->display_primaries_y[i] = 0;
    }
    c->white_point_x = 0;
    c->white_point_y = 0;
    c->max_luminance = 0;
    c->min_luminance = 0;
    c->content_light_level_present = 0;
    c->max_content_light_level = 0;
    c->max_pic_average_light_level = 0;
}

void set_description(ucodec_color_info* c, int primaries, int transfer,
                     int matrix, int range) {
    c->primaries = primaries;
    c->transfer = transfer;
    c->matrix = matrix;
    c->range = range;
}

/* P2-3 shape guard: remember the latest SPS verdict. Only successfully
 * parsed parameter sets reach here, so a malformed blob leaves the
 * previous verdict in place (the engine pipeline decides the syntax
 * outcome, as before). */
void note_h264_shape(const H264Sps& sps, bool* rejected,
                     std::string* why) {
    const int coded_w = sps.coded_width();
    const int coded_h = sps.coded_height();
    const int disp_w = sps.width();
    const int disp_h = sps.height();
    if (sps.mb_width <= 0 || sps.mb_height <= 0 || coded_w <= 0 ||
        coded_h <= 0 || disp_w <= 0 || disp_h <= 0 ||
        coded_w > UCODEC_MAX_DIMENSION || coded_h > UCODEC_MAX_DIMENSION ||
        disp_w > UCODEC_MAX_DIMENSION || disp_h > UCODEC_MAX_DIMENSION) {
        *rejected = true;
        *why = "h264 SPS declares a " + std::to_string(coded_w) + "x" +
               std::to_string(coded_h) + " coded picture (limit " +
               std::to_string(UCODEC_MAX_DIMENSION) + " per side)";
    } else {
        *rejected = false;
        why->clear();
    }
}

void note_hevc_shape(const HevcSps& sps, bool* rejected,
                     std::string* why) {
    if (sps.width <= 0 || sps.height <= 0 ||
        sps.width > UCODEC_MAX_DIMENSION ||
        sps.height > UCODEC_MAX_DIMENSION) {
        *rejected = true;
        *why = "hevc SPS declares a " + std::to_string(sps.width) + "x" +
               std::to_string(sps.height) + " coded picture (limit " +
               std::to_string(UCODEC_MAX_DIMENSION) + " per side)";
    } else {
        *rejected = false;
        why->clear();
    }
}

uint32_t be16(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 8) | p[1];
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

/* RBSP view of a NAL payload. Emulation prevention bytes shrink the
 * buffer, so the reader must use the size of the unescaped copy (same
 * contract as va_dec_h264/de265); passing the original NAL size would
 * read stale scratch bytes on any stream that carries 00 00 03. */
const uint8_t* rbsp_view(const uint8_t* nal, int size,
                         std::vector<uint8_t>* scratch, int* out_size) {
    const uint8_t* p = unescape_rbsp(nal, size, scratch);
    *out_size = p == scratch->data() ? static_cast<int>(scratch->size()) : size;
    return p;
}

/* H.264/HEVC SEI messages 137 (mastering display colour volume) and 144
 * (content light level) share their payload syntax. Returns true when
 * either message was found. */
bool parse_sei_messages(const uint8_t* rbsp, int size, ucodec_color_info* c) {
    bool found = false;
    int i = 0;
    while (i < size) {
        int type = 0;
        while (i < size && rbsp[i] == 0xff) {
            type += 255;
            ++i;
        }
        if (i >= size) break;
        type += rbsp[i++];
        int psize = 0;
        while (i < size && rbsp[i] == 0xff) {
            psize += 255;
            ++i;
        }
        if (i >= size) break;
        psize += rbsp[i++];
        if (psize < 0 || i + psize > size) break;
        const uint8_t* p = rbsp + i;
        if (type == 137 && psize >= 24) {
            int k = 0;
            for (int n = 0; n < 3; ++n) {
                c->display_primaries_x[n] = static_cast<int>(be16(p + k));
                c->display_primaries_y[n] =
                    static_cast<int>(be16(p + k + 2));
                k += 4;
            }
            c->white_point_x = static_cast<int>(be16(p + k));
            c->white_point_y = static_cast<int>(be16(p + k + 2));
            c->max_luminance = static_cast<int>(be32(p + k + 4));
            c->min_luminance = static_cast<int>(be32(p + k + 8));
            c->mastering_display_present = 1;
            found = true;
        } else if (type == 144 && psize >= 4) {
            c->max_content_light_level = static_cast<int>(be16(p));
            c->max_pic_average_light_level =
                static_cast<int>(be16(p + 2));
            c->content_light_level_present = 1;
            found = true;
        }
        i += psize;
    }
    return found;
}

/* VP9 color_space -> H.273 triple. The enum is the bitstream's 3-bit
 * field (VP9 spec 6.2 color_config); VP9 carries no mastering metadata,
 * so the HDR groups are never set from this leg. */
void vp9_colorspace_to_description(int colorspace, int* primaries,
                                   int* transfer, int* matrix) {
    switch (colorspace) {
        case 1: /* CS_BT_601 */
            *primaries = 5; /* BT.470BG */
            *transfer = 6;  /* SMPTE 170M */
            *matrix = 5;
            break;
        case 2: /* CS_BT_709 */
            *primaries = 1;
            *transfer = 1;
            *matrix = 1;
            break;
        case 3: /* CS_SMPTE_170 */
            *primaries = 6;
            *transfer = 6;
            *matrix = 6;
            break;
        case 4: /* CS_SMPTE_240 */
            *primaries = 7;
            *transfer = 7;
            *matrix = 7;
            break;
        case 5: /* CS_BT_2020 (10-bit NCL is the only transfer it names) */
            *primaries = 9;
            *transfer = 14;
            *matrix = 9;
            break;
        case 7: /* CS_SRGB: BT.709 primaries, sRGB transfer, identity */
            *primaries = 1;
            *transfer = 13;
            *matrix = 0;
            break;
        default: /* 0 unknown / 6 reserved */
            *primaries = kUnspecified;
            *transfer = kUnspecified;
            *matrix = kUnspecified;
            break;
    }
}

/* Read one leb128 value (AV1 OBU sizes/metadata types). */
bool read_leb128(const uint8_t* p, int size, int* pos, uint64_t* out) {
    uint64_t v = 0;
    int i = 0;
    while (*pos + i < size && i < 8) {
        const uint8_t b = p[*pos + i];
        v |= static_cast<uint64_t>(b & 0x7f) << (7 * i);
        ++i;
        if (!(b & 0x80)) {
            *pos += i;
            *out = v;
            return true;
        }
    }
    return false;
}

/* AV1 sequence header (5.5.1/5.5.2) up to colour_config - the fields
 * after it do not affect the colour description. Reports the signalled
 * profile/depth alongside the colour fields. */
bool parse_av1_sequence_header_payload(const uint8_t* p, int size,
                                       Av1SequenceInfo* out) {
    BitReader rb(p, size);
    const int seq_profile = static_cast<int>(rb.u(3));
    out->seq_profile = seq_profile;
    rb.u1(); /* still_picture */
    const bool reduced = rb.u1() != 0;
    if (reduced) {
        rb.u(5); /* seq_level_idx[0] */
    } else {
        const bool timing_present = rb.u1() != 0;
        /* The decoder model fields only exist behind timing info
         * (5.5.1: decoder_model_info_present_flag is read inside the
         * timing_info_present branch). */
        bool model_present = false;
        int buffer_delay_length = 0;
        if (timing_present) {
            rb.u(32); /* num_units_in_display_tick */
            rb.u(32); /* time_scale */
            if (rb.u1()) rb.ue(); /* num_ticks_per_picture_minus_1 */
            model_present = rb.u1() != 0;
            if (model_present) {
                buffer_delay_length = static_cast<int>(rb.u(5)) + 1;
                rb.u(32); /* num_units_in_decoding_tick */
                rb.u(5);  /* buffer_removal_time_length_minus_1 */
                rb.u(5);  /* frame_presentation_time_length_minus_1 */
            }
        }
        const bool initial_delay_present = rb.u1() != 0;
        const int op_count = static_cast<int>(rb.u(5)) + 1;
        for (int i = 0; i < op_count; ++i) {
            rb.u(12); /* operating_point_idc */
            const int level = static_cast<int>(rb.u(5));
            if (level > 7) rb.u1(); /* seq_tier */
            if (model_present && rb.u1()) {
                rb.u(buffer_delay_length); /* decoder_buffer_delay */
                rb.u(buffer_delay_length); /* encoder_buffer_delay */
                rb.u1();                   /* low_delay_mode_flag */
            }
            if (initial_delay_present && rb.u1()) rb.u(4);
        }
    }
    const int width_bits = static_cast<int>(rb.u(4)) + 1;
    const int height_bits = static_cast<int>(rb.u(4)) + 1;
    rb.u(width_bits);  /* max_frame_width_minus_1 */
    rb.u(height_bits); /* max_frame_height_minus_1 */
    if (!reduced) {
        if (rb.u1()) { /* frame_id_numbers_present_flag */
            rb.u(4);   /* delta_frame_id_length_minus_2 */
            rb.u(3);   /* additional_frame_id_length_minus_1 */
        }
    }
    rb.u1(); /* use_128x128_superblock */
    rb.u1(); /* enable_filter_intra */
    rb.u1(); /* enable_intra_edge_filter */
    if (!reduced) {
        rb.u1(); /* enable_interintra_compound */
        rb.u1(); /* enable_masked_compound */
        rb.u1(); /* enable_warped_motion */
        rb.u1(); /* enable_dual_filter */
        const bool order_hint = rb.u1() != 0;
        if (order_hint) {
            rb.u1(); /* enable_jnt_comp */
            rb.u1(); /* enable_ref_frame_mvs */
        }
        const bool choose_sct = rb.u1() != 0;
        const bool sct = choose_sct ? true : (rb.u1() != 0);
        if (sct) {
            const bool choose_imv = rb.u1() != 0;
            if (!choose_imv) rb.u1(); /* seq_force_integer_mv */
        }
        if (order_hint) rb.u(3); /* order_hint_bits_minus_1 */
        rb.u1();                 /* enable_superres */
        rb.u1();                 /* enable_cdef */
        rb.u1();                 /* enable_restoration */
    }
    if (rb.overread()) return false;

    /* colour_config (5.5.2) */
    const bool high_bitdepth = rb.u1() != 0;
    bool twelve_bit = false;
    if (seq_profile == 2 && high_bitdepth) twelve_bit = rb.u1() != 0;
    out->bit_depth = high_bitdepth ? (twelve_bit ? 12 : 10) : 8;
    const bool mono_chrome = seq_profile == 1 ? false : (rb.u1() != 0);
    int primaries = kUnspecified, transfer = kUnspecified;
    int matrix = kUnspecified;
    if (rb.u1()) { /* color_description_present_flag */
        primaries = static_cast<int>(rb.u(8));
        transfer = static_cast<int>(rb.u(8));
        matrix = static_cast<int>(rb.u(8));
    }
    int range = 0;
    if (mono_chrome) {
        range = static_cast<int>(rb.u1());
    } else if (primaries == 1 && transfer == 13 && matrix == 0) {
        /* sRGB identity: color_range and 4:4:4 subsampling are inferred
         * (5.5.2), not coded - reading a bit here would consume the next
         * syntax element. */
        range = 1;
    } else {
        range = static_cast<int>(rb.u1());
        bool subsampling_x = true, subsampling_y = true;
        if (seq_profile == 0) {
            /* 4:2:0 */
        } else if (seq_profile == 1) {
            subsampling_x = subsampling_y = false; /* 4:4:4 */
        } else if (twelve_bit) {
            subsampling_x = rb.u1() != 0;
            subsampling_y = subsampling_x ? (rb.u1() != 0) : false;
        } else {
            subsampling_y = false; /* 4:2:2 */
        }
        if (subsampling_x && subsampling_y) rb.u(2); /* chroma_sample_pos */
    }
    if (rb.overread()) return false;
    set_description(&out->color, primaries, transfer, matrix, range);
    return true;
}

/* OBU framing of a low-overhead AV1 stream (5.3): split payloads out of
 * one packet or a concatenation of temporal units. The visitor sees the
 * payload only; a malformed header stops the walk. */
template <typename Fn>
bool for_each_av1_obu(const uint8_t* data, int size, Fn&& fn) {
    int i = 0;
    while (i < size) {
        BitReader rb(data + i, size - i);
        if (rb.u1() != 0) return false; /* obu_forbidden_bit */
        const int type = static_cast<int>(rb.u(4));
        const bool extension = rb.u1() != 0;
        const bool has_size = rb.u1() != 0;
        rb.u1(); /* obu_reserved_1bit */
        int header = 1;
        if (extension) {
            rb.u(3); /* temporal_id */
            rb.u(2); /* spatial_id */
            rb.u(3); /* reserved */
            ++header;
        }
        int payload = size - i - header;
        if (has_size) {
            int pos = i + header;
            uint64_t sz = 0;
            if (!read_leb128(data, size, &pos, &sz)) return false;
            if (sz > static_cast<uint64_t>(size - pos)) return false;
            header = pos - i;
            payload = static_cast<int>(sz);
        }
        if (payload < 0 || i + header + payload > size) return false;
        fn(type, data + i + header, payload);
        i += header + payload;
        if (!has_size) return true; /* one trailing OBU without size: done */
    }
    return true;
}

/* AV1 HDR_MDCV uses 0.16 fixed point for the chromaticities and 24.8 /
 * 18.14 fixed point for max/min luminance (5.8.3); the public struct
 * carries the H.264/H.265 SEI units. Round to nearest. */
int av1_chroma_to_sei(uint32_t v) {
    return static_cast<int>(
        (static_cast<long long>(v) * 50000 + 32768) / 65536);
}
int av1_luminance_to_sei(uint32_t v, int scale) {
    long long n =
        (static_cast<long long>(v) * 10000 + scale / 2) / scale;
    if (n > 0x7fffffffLL) n = 0x7fffffffLL;
    return static_cast<int>(n);
}

/* AV1 metadata OBU: HDR_CLL (type 1) / HDR_MDCV (type 2). */
bool parse_av1_metadata(const uint8_t* p, int size, ucodec_color_info* c) {
    int pos = 0;
    uint64_t type = 0;
    if (!read_leb128(p, size, &pos, &type)) return false;
    const int remaining = size - pos;
    if (type == 1 && remaining >= 4) {
        c->max_content_light_level = static_cast<int>(be16(p + pos));
        c->max_pic_average_light_level =
            static_cast<int>(be16(p + pos + 2));
        c->content_light_level_present = 1;
        return true;
    }
    if (type == 2 && remaining >= 24) {
        int k = pos;
        int raw_x[3] = {0, 0, 0};
        int raw_y[3] = {0, 0, 0};
        for (int i = 0; i < 3; ++i) {
            raw_x[i] = av1_chroma_to_sei(be16(p + k));
            raw_y[i] = av1_chroma_to_sei(be16(p + k + 2));
            k += 4;
        }
        /* The AV1 HDR_MDCV carries R, G, B in that order (dav1d/FFmpeg
         * interpretation); the public struct follows the H.265 SEI's
         * G, B, R order. */
        c->display_primaries_x[0] = raw_x[1];
        c->display_primaries_y[0] = raw_y[1];
        c->display_primaries_x[1] = raw_x[2];
        c->display_primaries_y[1] = raw_y[2];
        c->display_primaries_x[2] = raw_x[0];
        c->display_primaries_y[2] = raw_y[0];
        c->white_point_x = av1_chroma_to_sei(be16(p + k));
        c->white_point_y = av1_chroma_to_sei(be16(p + k + 2));
        c->max_luminance = av1_luminance_to_sei(be32(p + k + 4), 256);
        c->min_luminance = av1_luminance_to_sei(be32(p + k + 8), 16384);
        c->mastering_display_present = 1;
        return true;
    }
    return false;
}

} // namespace

bool parse_av1_sequence_header_obu(const uint8_t* data, int size,
                                   Av1SequenceInfo* out) {
    if (!data || size <= 0 || !out) return false;
    bool found = false;
    for_each_av1_obu(data, size,
                     [&](int type, const uint8_t* p, int n) {
                         if (!found && type == 1)
                             found = parse_av1_sequence_header_payload(
                                 p, n, out);
                     });
    return found;
}

ColorInfoTracker::ColorInfoTracker(const std::string& codec) : codec_(codec) {
    reset();
}

void ColorInfoTracker::reset() {
    std::memset(&info_, 0, sizeof(info_));
    info_.primaries = kUnspecified;
    info_.transfer = kUnspecified;
    info_.matrix = kUnspecified;
    info_.range = 0;
    clear_hdr(&info_);
    has_info_ = false;
    shape_rejected_ = false;
    shape_reason_.clear();
}

void ColorInfoTracker::feed(const uint8_t* data, int size) {
    if (!data || size <= 0) return;
    if (codec_ == "h264") {
        feed_h264(data, size);
    } else if (codec_ == "hevc") {
        feed_hevc(data, size);
    } else if (codec_ == "vp9") {
        feed_vp9(data, size);
    } else if (codec_ == "av1") {
        feed_av1(data, size);
    }
}

void ColorInfoTracker::feed_h264(const uint8_t* data, int size) {
    std::vector<RawNal> nals;
    if (!split_annexb(data, size, &nals)) return;
    std::vector<uint8_t> scratch;
    for (const RawNal& n : nals) {
        if (n.type == 7 && n.size > 1) { /* SPS: header byte then RBSP */
            int rbsp_size = 0;
            const uint8_t* rbsp =
                rbsp_view(n.data, n.size, &scratch, &rbsp_size);
            if (rbsp_size <= 1) continue;
            BitReader rb(rbsp + 1, rbsp_size - 1);
            if (!h264_ps_.put_sps(&rb)) continue;
            const H264Sps* sps = h264_ps_.last_sps();
            if (!sps) continue;
            note_h264_shape(*sps, &shape_rejected_, &shape_reason_);
            if (sps->video_signal_type_present) {
                int primaries = kUnspecified, transfer = kUnspecified;
                int matrix = kUnspecified;
                if (sps->colour_description_present) {
                    primaries = sps->colour_primaries;
                    transfer = sps->transfer_characteristics;
                    matrix = sps->matrix_coefficients;
                }
                set_description(&info_, primaries, transfer, matrix,
                                sps->video_full_range_flag);
            } else {
                set_description(&info_, kUnspecified, kUnspecified,
                                kUnspecified, 0);
            }
            has_info_ = true;
        } else if (n.type == 6 && n.size > 1) { /* SEI */
            int rbsp_size = 0;
            const uint8_t* rbsp =
                rbsp_view(n.data, n.size, &scratch, &rbsp_size);
            if (rbsp_size <= 1) continue;
            if (parse_sei_messages(rbsp + 1, rbsp_size - 1, &info_))
                has_info_ = true;
        }
    }
}

void ColorInfoTracker::feed_hevc(const uint8_t* data, int size) {
    std::vector<RawNal> nals;
    if (!split_annexb(data, size, &nals)) return;
    std::vector<uint8_t> scratch;
    for (const RawNal& n : nals) {
        if (n.size < 2) continue;
        /* split_annexb reports the H.264 5-bit type layout; HEVC's
         * nal_unit_type is the top 6 bits of the first header byte. */
        const int type = (n.data[0] >> 1) & 0x3f;
        if (type == HEVC_NAL_VPS) {
            int rbsp_size = 0;
            const uint8_t* rbsp =
                rbsp_view(n.data, n.size, &scratch, &rbsp_size);
            if (rbsp_size <= 2) continue;
            BitReader rb(rbsp + 2, rbsp_size - 2);
            hevc_ps_.put_vps(&rb);
        } else if (type == HEVC_NAL_SPS) {
            int rbsp_size = 0;
            const uint8_t* rbsp =
                rbsp_view(n.data, n.size, &scratch, &rbsp_size);
            if (rbsp_size <= 2) continue;
            BitReader rb(rbsp + 2, rbsp_size - 2);
            if (!hevc_ps_.put_sps(&rb)) continue;
            const HevcSps* sps = hevc_ps_.last_sps();
            if (!sps) continue;
            note_hevc_shape(*sps, &shape_rejected_, &shape_reason_);
            if (sps->video_signal_type_present) {
                int primaries = kUnspecified, transfer = kUnspecified;
                int matrix = kUnspecified;
                if (sps->colour_description_present) {
                    primaries = sps->colour_primaries;
                    transfer = sps->transfer_characteristics;
                    matrix = sps->matrix_coefficients;
                }
                set_description(&info_, primaries, transfer, matrix,
                                sps->video_full_range_flag);
            } else {
                set_description(&info_, kUnspecified, kUnspecified,
                                kUnspecified, 0);
            }
            has_info_ = true;
        } else if (type == HEVC_NAL_SEI_PREFIX ||
                   type == HEVC_NAL_SEI_SUFFIX) {
            int rbsp_size = 0;
            const uint8_t* rbsp =
                rbsp_view(n.data, n.size, &scratch, &rbsp_size);
            if (rbsp_size <= 2) continue;
            if (parse_sei_messages(rbsp + 2, rbsp_size - 2, &info_))
                has_info_ = true;
        }
    }
}

void ColorInfoTracker::feed_vp9(const uint8_t* data, int size) {
    std::vector<Vp9Subframe> frames;
    if (split_vp9_frames(data, size, &frames) <= 0) return;
    for (const Vp9Subframe& sf : frames) {
        if (sf.size <= 0 || sf.offset < 0 ||
            sf.offset + sf.size > size)
            continue;
        BitReader rb(data + sf.offset, sf.size);
        if (rb.u(2) != 2) continue; /* frame_marker */
        const int profile =
            static_cast<int>(rb.u1()) + (static_cast<int>(rb.u1()) << 1);
        if (profile == 3 && rb.u1() != 0) continue; /* reserved bit */
        if (rb.u1()) continue; /* show_existing_frame: no colour config */
        const int frame_type = static_cast<int>(rb.u1());
        rb.u1(); /* show_frame */
        rb.u1(); /* error_resilient_mode */
        if (frame_type != 0 && frame_type != 2) continue; /* key/intra only */
        if (rb.u(24) != 0x498342) continue; /* frame_sync_code */
        if (profile > 1) rb.u1(); /* bit-depth field: 1 + f(1) marker */
        const int colorspace = static_cast<int>(rb.u(3));
        int range = 0;
        if (colorspace == 7) { /* RGB: range is implied full, not coded */
            if (!(profile & 1)) continue;
            if (rb.u1()) continue; /* reserved bit set */
            range = 1;
        } else {
            range = static_cast<int>(rb.u1());
            if (profile & 1) {
                rb.u1(); /* ss_h */
                rb.u1(); /* ss_v */
                rb.u1(); /* reserved colour details bit */
            }
        }
        if (rb.overread()) continue;
        int primaries = kUnspecified, transfer = kUnspecified;
        int matrix = kUnspecified;
        vp9_colorspace_to_description(colorspace, &primaries, &transfer,
                                      &matrix);
        set_description(&info_, primaries, transfer, matrix, range);
        clear_hdr(&info_); /* VP9 carries no in-band HDR10 metadata */
        has_info_ = true;
    }
}

void ColorInfoTracker::feed_av1(const uint8_t* data, int size) {
    for_each_av1_obu(data, size, [this](int type, const uint8_t* p, int n) {
        if (type == 1) { /* OBU_SEQUENCE_HEADER */
            Av1SequenceInfo seq;
            if (parse_av1_sequence_header_payload(p, n, &seq)) {
                info_ = seq.color;
                has_info_ = true;
            }
        } else if (type == 5) { /* OBU_METADATA */
            if (parse_av1_metadata(p, n, &info_)) has_info_ = true;
        }
    });
}

} // namespace parse
} // namespace ucodec
