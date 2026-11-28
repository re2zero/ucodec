// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2013 Ronald S. Bultje
// SPDX-FileCopyrightText: 2013 Clément Bœsch
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VP9 host-layer syntax (E5c) - see vp9_frame.h. Evidence base:
 * FFmpeg n6.1 vp9.c (decode_frame_header + the segmentation
 * derivation), vp9_superframe_split_bsf.c, libvpx get_tile_buffer
 * (4-byte big-endian tile size fields, row-major, last tile = rest). */
#include "vp9_frame.h"

#include "vp9_qlookup10.h"

namespace ucodec {
namespace parse {

namespace {

/* FFmpeg get_sbits_inv: the sign bit follows the value bits. */
int get_sbits_inv(BitReader* rb, int n) {
    const int v = static_cast<int>(rb->u(n));
    return rb->u1() ? -v : v;
}

/* FFmpeg decode012 (get_bits.h): {0: 0, 10: 1, 11: 2}. */
int decode012(BitReader* rb) {
    if (rb->u1() == 0) return 0;
    return 1 + static_cast<int>(rb->u1());
}

/* FFmpeg read_colorspace_details. Returns false on the reserved/
 * profile-mismatch shapes (AVERROR_INVALIDDATA). */
bool read_colorspace_details(Vp9HeaderState* st, BitReader* rb) {
    const int bits = st->profile <= 1 ? 0 : 1 + static_cast<int>(rb->u1());
    st->bpp = 8 + bits * 2;
    const int colorspace = static_cast<int>(rb->u(3));
    if (colorspace == 7) { /* RGB (profile 1 shape) */
        if (st->profile & 1) {
            if (rb->u1()) return false; /* reserved bit set in RGB */
        } else {
            return false; /* RGB not supported in this profile */
        }
    } else {
        rb->u1(); /* color range (no VA field; delivery is video range) */
        if (st->profile & 1) {
            const int ss_h = static_cast<int>(rb->u1());
            const int ss_v = static_cast<int>(rb->u1());
            if (ss_h == 1 && ss_v == 1)
                return false; /* 4:2:0 not supported in odd profiles */
            if (rb->u1()) return false; /* reserved color details bit */
        }
    }
    return true;
}

/* 8-bit row (ff_vp9_dc_qlookup[0]) - verbatim from FFmpeg n6.1 vp9data.c */
static const int16_t kVp9DcQ8[256] = {
        4,     8,     8,     9,    10,    11,    12,    12,
       13,    14,    15,    16,    17,    18,    19,    19,
       20,    21,    22,    23,    24,    25,    26,    26,
       27,    28,    29,    30,    31,    32,    32,    33,
       34,    35,    36,    37,    38,    38,    39,    40,
       41,    42,    43,    43,    44,    45,    46,    47,
       48,    48,    49,    50,    51,    52,    53,    53,
       54,    55,    56,    57,    57,    58,    59,    60,
       61,    62,    62,    63,    64,    65,    66,    66,
       67,    68,    69,    70,    70,    71,    72,    73,
       74,    74,    75,    76,    77,    78,    78,    79,
       80,    81,    81,    82,    83,    84,    85,    85,
       87,    88,    90,    92,    93,    95,    96,    98,
       99,   101,   102,   104,   105,   107,   108,   110,
      111,   113,   114,   116,   117,   118,   120,   121,
      123,   125,   127,   129,   131,   134,   136,   138,
      140,   142,   144,   146,   148,   150,   152,   154,
      156,   158,   161,   164,   166,   169,   172,   174,
      177,   180,   182,   185,   187,   190,   192,   195,
      199,   202,   205,   208,   211,   214,   217,   220,
      223,   226,   230,   233,   237,   240,   243,   247,
      250,   253,   257,   261,   265,   269,   272,   276,
      280,   284,   288,   292,   296,   300,   304,   309,
      313,   317,   322,   326,   330,   335,   340,   344,
      349,   354,   359,   364,   369,   374,   379,   384,
      389,   395,   400,   406,   411,   417,   423,   429,
      435,   441,   447,   454,   461,   467,   475,   482,
      489,   497,   505,   513,   522,   530,   539,   549,
      559,   569,   579,   590,   602,   614,   626,   640,
      654,   668,   684,   700,   717,   736,   755,   775,
      796,   819,   843,   869,   896,   925,   955,   988,
     1022,  1058,  1098,  1139,  1184,  1232,  1282,  1336,
};

/* 8-bit row (ff_vp9_ac_qlookup[0]) - verbatim from FFmpeg n6.1 vp9data.c */
static const int16_t kVp9AcQ8[256] = {
        4,     8,     9,    10,    11,    12,    13,    14,
       15,    16,    17,    18,    19,    20,    21,    22,
       23,    24,    25,    26,    27,    28,    29,    30,
       31,    32,    33,    34,    35,    36,    37,    38,
       39,    40,    41,    42,    43,    44,    45,    46,
       47,    48,    49,    50,    51,    52,    53,    54,
       55,    56,    57,    58,    59,    60,    61,    62,
       63,    64,    65,    66,    67,    68,    69,    70,
       71,    72,    73,    74,    75,    76,    77,    78,
       79,    80,    81,    82,    83,    84,    85,    86,
       87,    88,    89,    90,    91,    92,    93,    94,
       95,    96,    97,    98,    99,   100,   101,   102,
      104,   106,   108,   110,   112,   114,   116,   118,
      120,   122,   124,   126,   128,   130,   132,   134,
      136,   138,   140,   142,   144,   146,   148,   150,
      152,   155,   158,   161,   164,   167,   170,   173,
      176,   179,   182,   185,   188,   191,   194,   197,
      200,   203,   207,   211,   215,   219,   223,   227,
      231,   235,   239,   243,   247,   251,   255,   260,
      265,   270,   275,   280,   285,   290,   295,   300,
      305,   311,   317,   323,   329,   335,   341,   347,
      353,   359,   366,   373,   380,   387,   394,   401,
      408,   416,   424,   432,   440,   448,   456,   465,
      474,   483,   492,   501,   510,   520,   530,   540,
      550,   560,   571,   582,   593,   604,   615,   627,
      639,   651,   663,   676,   689,   702,   715,   729,
      743,   757,   771,   786,   801,   816,   832,   848,
      864,   881,   898,   915,   933,   951,   969,   988,
     1007,  1026,  1046,  1066,  1087,  1108,  1129,  1151,
     1173,  1196,  1219,  1243,  1267,  1292,  1317,  1343,
     1369,  1396,  1423,  1451,  1479,  1508,  1537,  1567,
     1597,  1628,  1660,  1692,  1725,  1759,  1793,  1828,
};

} // namespace

Vp9ParseResult parse_uncompressed_header(Vp9HeaderState* st, BitReader* rb,
                                         const Vp9RefView& refs) {
    /* general header */
    if (rb->u(2) != 0x2) return Vp9ParseResult::Invalid; /* frame marker */
    st->profile = static_cast<int>(rb->u1());
    st->profile |= static_cast<int>(rb->u1()) << 1;
    if (st->profile == 3) st->profile += static_cast<int>(rb->u1());
    if (st->profile > 3) return Vp9ParseResult::Invalid;

    if (rb->u1()) { /* show_existing_frame: FFmpeg early return */
        st->show_existing = true;
        st->show_existing_slot = static_cast<int>(rb->u(3));
        st->uncompressed_header_size = (rb->bit_pos() + 7) / 8;
        return rb->overread() ? Vp9ParseResult::Invalid
                              : Vp9ParseResult::Ok;
    }
    st->show_existing = false;

    /* (FFmpeg's use_last_frame_mvs rides the previous frame's
     * visibility - a software-decode concern; the VA path needs
     * nothing from it) */
    st->keyframe = rb->u1() == 0;
    st->invisible = rb->u1() == 0;
    st->errorres = rb->u1() != 0;

    int w = 0, h = 0;
    if (st->keyframe) {
        if (rb->u(24) != 0x498342) return Vp9ParseResult::Invalid; /* sync */
        if (!read_colorspace_details(st, rb))
            return Vp9ParseResult::Invalid;
        st->refreshrefmask = 0xff;
        w = static_cast<int>(rb->u(16)) + 1;
        h = static_cast<int>(rb->u(16)) + 1;
        if (rb->u1()) rb->u(32); /* render size (no VA field) */
    } else {
        st->intraonly = st->invisible ? rb->u1() != 0 : false;
        st->resetctx = st->errorres ? 0 : static_cast<int>(rb->u(2));
        if (st->intraonly) {
            if (rb->u(24) != 0x498342) return Vp9ParseResult::Invalid;
            if (st->profile >= 1) {
                if (!read_colorspace_details(st, rb))
                    return Vp9ParseResult::Invalid;
            } else {
                st->bpp = 8;
            }
            st->refreshrefmask = static_cast<uint8_t>(rb->u(8));
            w = static_cast<int>(rb->u(16)) + 1;
            h = static_cast<int>(rb->u(16)) + 1;
            if (rb->u1()) rb->u(32);
        } else {
            st->refreshrefmask = static_cast<uint8_t>(rb->u(8));
            for (int i = 0; i < 3; ++i) {
                st->refidx[i] = static_cast<int>(rb->u(3));
                st->signbias[i] = rb->u1() != 0 && !st->errorres;
            }
            /* FFmpeg: all three referenced slots must be alive
             * ("Not all references are available") */
            for (int i = 0; i < 3; ++i) {
                if (!refs.valid[st->refidx[i]])
                    return Vp9ParseResult::Invalid;
            }
            /* size from a reference or inline (FFmpeg found_ref chain) */
            if (rb->u1()) {
                w = refs.dims[st->refidx[0]][0];
                h = refs.dims[st->refidx[0]][1];
            } else if (rb->u1()) {
                w = refs.dims[st->refidx[1]][0];
                h = refs.dims[st->refidx[1]][1];
            } else if (rb->u1()) {
                w = refs.dims[st->refidx[2]][0];
                h = refs.dims[st->refidx[2]][1];
            } else {
                w = static_cast<int>(rb->u(16)) + 1;
                h = static_cast<int>(rb->u(16)) + 1;
            }
            if (rb->u1()) rb->u(32);
            st->highprecisionmvs = rb->u1() != 0;
            st->filtermode = rb->u1() ? static_cast<int>(VP9_FILTER_SWITCHABLE)
                                      : static_cast<int>(rb->u(2));
        }
    }
    /* FFmpeg allowcompinter derivation */
    st->allowcompinter = st->signbias[0] != st->signbias[1] ||
                         st->signbias[0] != st->signbias[2];

    st->refreshctx = st->errorres ? false : rb->u1() != 0;
    st->parallelmode = st->errorres ? true : rb->u1() != 0;
    st->framectxid = static_cast<int>(rb->u(2));
    if (st->intra_pic())
        st->framectxid = 0; /* libvpx ignores this field on keyframes */

    /* loopfilter */
    if (st->keyframe || st->errorres || st->intraonly) {
        /* FFmpeg: reset deltas + segmentation features (qmul/lflvl
         * recomputed below from the refreshed syntax) */
        st->lf_delta.ref[0] = 1;
        st->lf_delta.ref[1] = 0;
        st->lf_delta.ref[2] = -1;
        st->lf_delta.ref[3] = -1;
        st->lf_delta.mode[0] = 0;
        st->lf_delta.mode[1] = 0;
        for (Vp9SegFeat& f : st->feat) {
            f.q_enabled = f.lf_enabled = f.ref_enabled = f.skip_enabled =
                false;
            f.ref_val = f.q_val = f.lf_val = 0;
        }
    }
    st->filter_level = static_cast<int>(rb->u(6));
    st->sharpness = static_cast<int>(rb->u(3));
    st->lf_delta.enabled = rb->u1() != 0;
    if (st->lf_delta.enabled) {
        st->lf_delta.updated = rb->u1() != 0;
        if (st->lf_delta.updated) {
            for (int i = 0; i < 4; ++i)
                if (rb->u1())
                    st->lf_delta.ref[i] =
                        static_cast<int8_t>(get_sbits_inv(rb, 6));
            for (int i = 0; i < 2; ++i)
                if (rb->u1())
                    st->lf_delta.mode[i] =
                        static_cast<int8_t>(get_sbits_inv(rb, 6));
        }
    }

    /* quantizer */
    st->yac_qi = static_cast<int>(rb->u(8));
    st->ydc_qdelta = rb->u1() ? static_cast<int8_t>(get_sbits_inv(rb, 4)) : 0;
    st->uvdc_qdelta = rb->u1() ? static_cast<int8_t>(get_sbits_inv(rb, 4)) : 0;
    st->uvac_qdelta = rb->u1() ? static_cast<int8_t>(get_sbits_inv(rb, 4)) : 0;
    st->lossless = st->yac_qi == 0 && st->ydc_qdelta == 0 &&
                   st->uvdc_qdelta == 0 && st->uvac_qdelta == 0;

    /* segmentation */
    st->seg_enabled = rb->u1() != 0;
    st->seg_update_map = false;
    st->seg_update_data = false;
    st->seg_temporal = false;
    if (st->seg_enabled) {
        if ((st->seg_update_map = rb->u1() != 0)) {
            for (int i = 0; i < 7; ++i)
                st->seg_prob[i] =
                    rb->u1() ? static_cast<uint8_t>(rb->u(8)) : 255;
            if ((st->seg_temporal = rb->u1() != 0))
                for (int i = 0; i < 3; ++i)
                    st->seg_pred_prob[i] =
                        rb->u1() ? static_cast<uint8_t>(rb->u(8)) : 255;
        }
        if ((st->seg_update_data = rb->u1() != 0)) {
            st->seg_absolute_vals = rb->u1() != 0;
            for (int i = 0; i < 8; ++i) {
                Vp9SegFeat& f = st->feat[i];
                if ((f.q_enabled = rb->u1() != 0))
                    f.q_val = static_cast<int16_t>(get_sbits_inv(rb, 8));
                if ((f.lf_enabled = rb->u1() != 0))
                    f.lf_val = static_cast<int8_t>(get_sbits_inv(rb, 6));
                if ((f.ref_enabled = rb->u1() != 0))
                    f.ref_val = static_cast<int>(rb->u(2));
                f.skip_enabled = rb->u1() != 0;
            }
        }
    }

    /* tiling (FFmpeg: sb geometry from this frame's size) */
    if (w <= 0 || h <= 0) return Vp9ParseResult::Invalid;
    st->width = w;
    st->height = h;
    const int sb_cols = (w + 63) >> 6;
    int log2_tile_cols = 0;
    for (; sb_cols > (64 << log2_tile_cols); ++log2_tile_cols) {
    }
    int max = 0;
    for (; (sb_cols >> max) >= 4; ++max) {
    }
    max = max > 0 ? max - 1 : 0;
    while (max > log2_tile_cols) {
        if (rb->u1())
            ++log2_tile_cols;
        else
            break;
    }
    st->log2_tile_cols = log2_tile_cols;
    st->tile_cols = 1 << log2_tile_cols;
    st->log2_tile_rows = decode012(rb);
    st->tile_rows = 1 << st->log2_tile_rows;

    /* first_partition_size + byte-aligned header length (the VA
     * frame_header_length_in_bytes / first_partition_size pair) */
    st->compressed_header_size = static_cast<int>(rb->u(16));
    st->uncompressed_header_size = (rb->bit_pos() + 7) / 8;
    if (rb->overread()) return Vp9ParseResult::Invalid;
    /* FFmpeg: size2 > size - (data2 - data) -> invalid compressed
     * header size. bits_left covers the remaining bytes. */
    if (st->compressed_header_size * 8 > rb->bits_left())
        return Vp9ParseResult::Invalid;
    return Vp9ParseResult::Ok;
}

namespace {

/* av_clip_uintp2 shape: clamp to [0, 2^bits - 1] (negatives go to 0 -
 * the masking form would wrap a negative intermediate into a huge
 * quantizer/loopfilter value; caught by the hw-vs-sw crossval at the
 * first segmentation frame) */
inline int clip_u(int v, int bits) {
    const int max = (1 << bits) - 1;
    return v < 0 ? 0 : (v > max ? max : v);
}

} // namespace

void derive_vp9_seg_params(Vp9HeaderState* st) {
    /* quantizer tables are bit-depth dependent (FFmpeg bpp_index:
     * 8 -> row 0, 10 -> row 1, 12 -> row 2) */
    const int16_t* dcq = kVp9DcQ8;
    const int16_t* acq = kVp9AcQ8;
    if (st->bpp == 10) {
        dcq = kVp9DcQ10;
        acq = kVp9AcQ10;
    } else if (st->bpp == 12) {
        dcq = kVp9DcQ12;
        acq = kVp9AcQ12;
    }
    for (int i = 0; i < (st->seg_enabled ? 8 : 1); ++i) {
        Vp9SegFeat& f = st->feat[i];
        int qyac;
        if (st->seg_enabled && f.q_enabled) {
            qyac = st->seg_absolute_vals ? clip_u(f.q_val, 8)
                                         : clip_u(st->yac_qi + f.q_val, 8);
        } else {
            qyac = st->yac_qi;
        }
        const int qydc = clip_u(qyac + st->ydc_qdelta, 8);
        const int quvdc = clip_u(qyac + st->uvdc_qdelta, 8);
        const int quvac = clip_u(qyac + st->uvac_qdelta, 8);
        f.qmul[0][0] = dcq[qydc];
        f.qmul[0][1] = acq[qyac];
        f.qmul[1][0] = dcq[quvdc];
        f.qmul[1][1] = acq[quvac];

        const int sh = st->filter_level >= 32 ? 1 : 0;
        int lflvl;
        if (st->seg_enabled && f.lf_enabled) {
            lflvl = st->seg_absolute_vals ? clip_u(f.lf_val, 6)
                                          : clip_u(st->filter_level +
                                                       f.lf_val,
                                                   6);
        } else {
            lflvl = st->filter_level;
        }
        if (st->lf_delta.enabled) {
            f.lflvl[0][0] = f.lflvl[0][1] = static_cast<uint8_t>(
                clip_u(lflvl + (st->lf_delta.ref[0] << sh), 6));
            for (int j = 1; j < 4; ++j) {
                f.lflvl[j][0] = static_cast<uint8_t>(clip_u(
                    lflvl +
                        ((st->lf_delta.ref[j] + st->lf_delta.mode[0]) << sh),
                    6));
                f.lflvl[j][1] = static_cast<uint8_t>(clip_u(
                    lflvl +
                        ((st->lf_delta.ref[j] + st->lf_delta.mode[1]) << sh),
                    6));
            }
        } else {
            for (int j = 0; j < 4; ++j) {
                f.lflvl[j][0] = static_cast<uint8_t>(lflvl);
                f.lflvl[j][1] = static_cast<uint8_t>(lflvl);
            }
        }
    }
}

int split_vp9_frames(const uint8_t* data, int size,
                     std::vector<Vp9Subframe>* out) {
    out->clear();
    if (!data || size <= 0) return 0;

    /* superframe index (vp9_superframe_split_bsf): marker byte at the
     * tail, echoed at index start; malformed sizes = the bsf's
     * EINVAL -> packet error */
    if (size >= 2) {
        const int marker = data[size - 1];
        if ((marker & 0xe0) == 0xc0) {
            const int length_size = 1 + ((marker >> 3) & 0x3);
            const int nb_frames = 1 + (marker & 0x7);
            const int idx_size = 2 + nb_frames * length_size;
            if (size >= idx_size && data[size - idx_size] == marker) {
                const int base = size + 1 - idx_size;
                long long total = 0;
                int off = 0;
                for (int i = 0; i < nb_frames; ++i) {
                    int frame_size = 0;
                    for (int j = 0; j < length_size; ++j)
                        frame_size |= data[base + i * length_size + j]
                                      << (j * 8);
                    total += frame_size;
                    if (frame_size <= 0 || total > size - idx_size)
                        return 0; /* malformed index */
                    out->push_back(Vp9Subframe{off, frame_size});
                    off += frame_size;
                }
                return static_cast<int>(out->size());
            }
        }
    }

    /* plain packet: one frame spanning the whole buffer (frames are
     * not self-delimiting in-band; trailing bytes of a raw
     * concatenation are never consumed by the tile decoder - the
     * wrapper's one-frame-per-packet shape) */
    out->push_back(Vp9Subframe{0, size});
    return 1;
}

} // namespace parse
} // namespace ucodec
