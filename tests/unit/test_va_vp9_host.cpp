// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* E5c host-layer gate (machine-independent): the pieces the direct VA
 * vp9 decoder rides - uncompressed header parse, segmentation
 * quantizer/loopfilter derivation, superframe + concatenated-frame
 * framing, the 8-slot refresh ring and its output semantics -
 * exercised without a GPU. Evidence tiers mirror the h264/hevc hosts:
 *   1. targeted unit tests (synthetic header writers -> reader
 *      roundtrips; framing; ring refresh/show_existing semantics),
 *   2. a libvpx corpus matrix (every shape the fleet encodes),
 *   3. the webm vp9 conformance vectors when staged
 *      (UCODEC_VP9_CONFORMANCE_DIR; honest skip otherwise). */
#include "../../src/hw/va/bitwriter.h"
#include "../../src/parse/bitreader.h"
#include "../../src/parse/vp9_frame.h"
#include "../../src/parse/vp9_refs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include "corpus_gen.h"
#include <cstring>
#include <dirent.h>
#include <string>
#include <vector>

namespace {

using namespace ucodec;
using ucodec::va::BitWriter;
namespace P = ucodec::parse;

/* ---- synthetic header writers (Profile0, 8-bit 4:2:0) -------------- */

/* Keyframe uncompressed header (the read_colorspace_details shape for
 * profile 0: no bit-depth field, no subsampling bits). */
std::vector<uint8_t> write_kf_header(int w, int h, int partition_size,
                                     int show_frame = 1, int errorres = 0) {
    BitWriter wr;
    wr.u(0x2, 2); /* frame marker */
    wr.u1(0);
    wr.u1(0);   /* profile 0 */
    wr.u1(0);   /* show_existing */
    wr.u1(0);   /* frame_type = KEY */
    wr.u1(show_frame);
    wr.u1(errorres);
    wr.u(0x498342, 24); /* sync code */
    wr.u(0, 3);         /* color space */
    wr.u1(0);           /* color range */
    wr.u(w - 1, 16);
    wr.u(h - 1, 16);
    wr.u1(0); /* render size absent */
    if (!errorres) {
        wr.u1(1); /* refresh_frame_context */
        wr.u1(1); /* frame_parallel_decoding_mode */
        wr.u(0, 2); /* frame_context_idx */
    }
    wr.u(20, 6); /* filter_level */
    wr.u(0, 3);  /* sharpness */
    wr.u1(0);    /* lf deltas absent */
    wr.u(100, 8); /* yac_qi */
    wr.u1(0);    /* ydc delta absent */
    wr.u1(0);    /* uvdc delta absent */
    wr.u1(0);    /* uvac delta absent */
    wr.u1(0);    /* segmentation disabled */
    /* tile columns: the min/max derivation pins the read count to the
     * sb geometry; for <=256 wide frames no bits are read */
    /* tile rows: unary */
    wr.u1(0);
    wr.u(partition_size, 16);
    wr.align_zero();
    std::vector<uint8_t> out = wr.bits();
    /* exactly the partition payload: frame length == buffer size */
    out.insert(out.end(), partition_size, 0x5a);
    return out;
}

/* Interframe header; refs carry the found_ref chain (0 = inline size). */
std::vector<uint8_t> write_inter_header(int w, int h, int partition_size,
                                        int show_frame = 1,
                                        int errorres = 0,
                                        int refresh_mask = 0x01,
                                        int found_ref = -1,
                                        int show_existing = 0,
                                        int seg_mode = 0) {
    BitWriter wr;
    wr.u(0x2, 2);
    wr.u1(0);
    wr.u1(0); /* profile 0 */
    wr.u1(show_existing);
    if (show_existing) {
        wr.u(0, 3); /* slot */
        wr.align_zero();
        return wr.bits();
    }
    wr.u1(1);   /* frame_type = INTER */
    wr.u1(show_frame);
    wr.u1(errorres);
    if (errorres) {
        wr.u(0, 2); /* resetctx skipped under error resilience */
    } else {
        wr.u(0, 2); /* resetctx */
    }
    wr.u(refresh_mask, 8);
    for (int i = 0; i < 3; ++i) {
        wr.u(i & 7, 3); /* refidx[i] = i */
        wr.u1(0);       /* sign bias */
    }
    if (found_ref >= 0) {
        for (int i = 0; i < found_ref; ++i) wr.u1(0);
        wr.u1(1); /* found_ref slot i */
    } else {
        wr.u1(0);
        wr.u1(0);
        wr.u1(0);
        wr.u(w - 1, 16);
        wr.u(h - 1, 16);
    }
    wr.u1(0); /* render size absent */
    wr.u1(0); /* high precision mv off */
    wr.u1(0); /* filter switchable off */
    wr.u(1, 2); /* filter = regular (FFmpeg FILTER_8TAP_REGULAR) */
    if (!errorres) {
        wr.u1(1); /* refresh_frame_context */
        wr.u1(1); /* frame_parallel_decoding_mode */
        wr.u(0, 2); /* frame_context_idx */
    }
    wr.u(20, 6); /* filter_level */
    wr.u(0, 3);  /* sharpness */
    wr.u1(0);    /* lf deltas absent */
    wr.u(100, 8);
    wr.u1(0);
    wr.u1(0);
    wr.u1(0);
    wr.u1(seg_mode); /* segmentation enabled flag */
    if (seg_mode) {
        wr.u1(0); /* update_map */
        wr.u1(1); /* update_data */
        wr.u1(0); /* absolute_vals */
        for (int i = 0; i < 8; ++i) {
            wr.u1(0); /* q_enabled */
            wr.u1(0); /* lf_enabled */
            wr.u1(0); /* ref_enabled */
            wr.u1(0); /* skip_enabled */
        }
    }
    wr.u1(0); /* tile rows */
    wr.u(partition_size, 16);
    wr.align_zero();
    std::vector<uint8_t> out = wr.bits();
    out.insert(out.end(), partition_size, 0xa5);
    return out;
}

std::vector<uint8_t> write_kf_two_tiles(int w, int h, int partition_size,
                                        int tile0, int tile1) {
    BitWriter wr;
    wr.u(0x2, 2);
    wr.u1(0);
    wr.u1(0); /* profile 0 */
    wr.u1(0); /* show_existing */
    wr.u1(0); /* KEY */
    wr.u1(1); /* show */
    wr.u1(0); /* errorres */
    wr.u(0x498342, 24);
    wr.u(0, 3);
    wr.u1(0);
    wr.u(w - 1, 16);
    wr.u(h - 1, 16);
    wr.u1(0);
    wr.u1(1);
    wr.u1(1);
    wr.u(0, 2);
    wr.u(20, 6);
    wr.u(0, 3);
    wr.u1(0);
    wr.u(100, 8);
    wr.u1(0);
    wr.u1(0);
    wr.u1(0);
    wr.u1(0);
    /* tile columns: 512 wide -> sb_cols 8 -> min_log2 0, max_log2 1;
     * one continuation bit -> log2_tile_cols = 1 (the loop terminates
     * on max, no stop bit exists at this width) */
    wr.u1(1);
    wr.u1(0); /* tile rows */
    wr.u(partition_size, 16);
    wr.align_zero();
    std::vector<uint8_t> out = wr.bits();
    out.insert(out.end(), partition_size, 0x77); /* partition 0 */
    const unsigned t0 = static_cast<unsigned>(tile0);
    (void)tile1; /* the last tile is the payload below - no size field */
    out.push_back(static_cast<uint8_t>(t0 >> 24));
    out.push_back(static_cast<uint8_t>(t0 >> 16));
    out.push_back(static_cast<uint8_t>(t0 >> 8));
    out.push_back(static_cast<uint8_t>(t0));
    out.insert(out.end(), tile0, 0x11); /* tile 0 payload */
    out.insert(out.end(), tile1, 0x22); /* tile 1 payload (last) */
    return out;
}

/* ---- slot pool stub + host replay harness -------------------------- */

struct StubPool {
    std::vector<int> busy;
    int alloc() {
        for (size_t i = 0; i < busy.size(); ++i)
            if (busy[i] == 0) {
                busy[i] = 1;
                return static_cast<int>(i);
            }
        busy.push_back(1);
        return static_cast<int>(busy.size()) - 1;
    }
    void release(int s) {
        if (s >= 0 && s < static_cast<int>(busy.size())) busy[s] = 0;
    }
    static int alloc_cb(void* user) {
        return static_cast<StubPool*>(user)->alloc();
    }
    static void release_cb(void* user, int s) {
        static_cast<StubPool*>(user)->release(s);
    }
};

struct HostRun {
    P::Vp9HeaderState hdr;
    P::Vp9RefRing ring;
    StubPool pool;
    int parse_failures = 0;
    int fed_frames = 0;
    int visible = 0;
    int invisible = 0;
    int shown_existing = 0;
    std::string first_error;

    HostRun() {
        P::Vp9RefHooks hooks;
        hooks.alloc = &StubPool::alloc_cb;
        hooks.release = &StubPool::release_cb;
        hooks.user = &pool;
        ring.reset(hooks);
    }

    /* One packet: framing + per-frame parse + ring update (the VA
     * adapter's flow, minus the VA pipeline itself). */
    bool run_packet(const uint8_t* data, int size) {
        std::vector<P::Vp9Subframe> frames;
        if (P::split_vp9_frames(data, size, &frames) == 0) {
            first_error = "no frames";
            return false;
        }
        for (const P::Vp9Subframe& sf : frames) {
            P::Vp9HeaderState st = hdr;
            P::BitReader rb(data + sf.offset, sf.size);
            if (P::parse_uncompressed_header(&st, &rb, ring.view()) !=
                P::Vp9ParseResult::Ok) {
                ++parse_failures;
                if (first_error.empty()) first_error = "header";
                return false;
            }
            hdr = st;
            ++fed_frames;
            if (hdr.show_existing) {
                if (!ring.slot(hdr.show_existing_slot).valid) {
                    ++parse_failures;
                    if (first_error.empty())
                        first_error = "show_existing empty slot";
                    return false;
                }
                ++shown_existing;
                continue;
            }
            P::derive_vp9_seg_params(&hdr);
            const int surface = ring.alloc_current();
            if (surface < 0) {
                ++parse_failures;
                if (first_error.empty()) first_error = "pool";
                return false;
            }
            ring.refresh(hdr.refreshrefmask, surface, hdr.width,
                         hdr.height, hdr.keyframe);
            if (hdr.invisible)
                ++invisible;
            else
                ++visible;
        }
        return true;
    }
};

/* ---- corpus helpers ------------------------------------------------- */

std::string env_or_empty(const char* name) {
    const char* v = ::getenv(name);
    return v ? std::string(v) : std::string();
}

std::vector<std::string> list_dir(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent* de = ::readdir(d)) {
        std::string n = de->d_name;
        if (n.size() > 2 && n[0] != '.') out.push_back(dir + "/" + n);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> data;
    FILE* f = ::fopen(path.c_str(), "rb");
    if (!f) return data;
    uint8_t buf[65536];
    size_t n;
    while ((n = ::fread(buf, 1, sizeof(buf), f)) > 0)
        data.insert(data.end(), buf, buf + n);
    ::fclose(f);
    return data;
}

/* libvpx corpus shapes (libvpx API via corpus_gen.h, machine-adaptive): the fleet's
 * encode surface - default lag=0, the alt-ref shape (invisible frames
 * + show_existing), two tile columns, lossless, error-resilient
 * (frame-parallel mode), and a non-mod-64 frame size. */
struct CorpusShape {
    const char* name;
    const char* vpx_params;
    const char* size;
    int frames;
};

const CorpusShape kCorpus[] = {
    {"default", "g=16", "320x240", 24},
    /* passes=2: only the last pass of a multi-pass encode emits
     * auto-alt-ref (invisible ARF subframes inside superframes) */
    {"altref", "g=30:lag-in-frames=15:passes=2", "320x240", 40},
    {"tiles2", "g=16:tile-columns=2", "512x240", 24},
    {"lossless", "g=16:lossless=1", "320x240", 16},
    {"er", "g=16:error-resilient=1", "320x240", 16},
    {"odd_size", "g=16", "322x200", 16},
};

const std::string& corpus_dir() {
    static const std::string dir = [] {
        char tmp[] = "/tmp/uc-e5c-host-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        ucodec_corpus::register_temp_dir(d);
        for (const CorpusShape& shape : kCorpus) {
            int w = 0, h = 0;
            if (!ucodec_corpus::parse_size(shape.size, &w, &h))
                return std::string();
            if (!ucodec_corpus::encode_vp9_ivf(
                    d + "/" + shape.name + ".ivf", w, h, shape.frames,
                    shape.vpx_params)) {
                fprintf(stderr, "[corpus] encode failed: %s\n",
                        shape.name);
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

/* ---- 1. synthetic units -------------------------------------------- */

TEST(Vp9Host, KeyframeHeaderRoundtrip) {
    const auto frame = write_kf_header(320, 240, 101);
    P::Vp9HeaderState hdr;
    P::BitReader rb(frame.data(), static_cast<int>(frame.size()));
    static const int kDims[8][2] = {};
    static const bool kValid[8] = {};
    ASSERT_EQ(P::parse_uncompressed_header(&hdr, &rb,
                                           P::Vp9RefView{kDims, kValid}),
              P::Vp9ParseResult::Ok);
    EXPECT_EQ(hdr.profile, 0);
    EXPECT_EQ(hdr.bpp, 8);
    EXPECT_TRUE(hdr.keyframe);
    EXPECT_FALSE(hdr.invisible);
    EXPECT_EQ(hdr.width, 320);
    EXPECT_EQ(hdr.height, 240);
    EXPECT_EQ(hdr.refreshrefmask, 0xff);
    EXPECT_EQ(hdr.filter_level, 20);
    EXPECT_EQ(hdr.yac_qi, 100);
    EXPECT_FALSE(hdr.seg_enabled);
    EXPECT_EQ(hdr.compressed_header_size, 101);
    EXPECT_EQ(hdr.tile_cols, 1);
    EXPECT_EQ(hdr.tile_rows, 1);
}

TEST(Vp9Host, InterframeAndShowExisting) {
    const auto kf = write_kf_header(320, 240, 20);
    HostRun run;
    ASSERT_TRUE(run.run_packet(kf.data(), static_cast<int>(kf.size())))
        << run.first_error;
    EXPECT_EQ(run.visible, 1);

    /* P frame inline size, refreshes slot 0 only */
    const auto inter = write_inter_header(320, 240, 30);
    ASSERT_TRUE(run.run_packet(inter.data(), static_cast<int>(inter.size())))
        << run.first_error;
    EXPECT_EQ(run.visible, 2);
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(run.ring.slot(i).valid, true) << "slot " << i;
    }

    /* show_existing of slot 0 (1 byte header 0x88) */
    const auto se = write_inter_header(0, 0, 0, 1, 0, 0, -1, 1);
    ASSERT_EQ(se.size(), 1u);
    ASSERT_TRUE(run.run_packet(se.data(), static_cast<int>(se.size())))
        << run.first_error;
    EXPECT_EQ(run.shown_existing, 1);
    EXPECT_EQ(run.visible, 2); /* show_existing is not a "visible" frame
                                  - it re-displays a held slot */
}

TEST(Vp9Host, RefreshMaskCarriesUnmaskedSlots) {
    const auto kf = write_kf_header(320, 240, 20);
    HostRun run;
    ASSERT_TRUE(run.run_packet(kf.data(), static_cast<int>(kf.size())));
    /* mark slot 5 with a distinguishable size: refresh mask 0x20 */
    const auto inter = write_inter_header(352, 288, 20, 1, 0, 0x20);
    ASSERT_TRUE(run.run_packet(inter.data(),
                               static_cast<int>(inter.size())))
        << run.first_error;
    for (int i = 0; i < 8; ++i) {
        if (i == 5) {
            EXPECT_EQ(run.ring.slot(i).width, 352) << "slot " << i;
            EXPECT_EQ(run.ring.slot(i).height, 288) << "slot " << i;
        } else {
            EXPECT_EQ(run.ring.slot(i).width, 320) << "slot " << i;
        }
    }
}

TEST(Vp9Host, MissingRefRejected) {
    /* inter frame before any keyframe: all three referenced slots are
     * empty -> FFmpeg "Not all references are available" shape. The
     * framing walk (seeded with the empty slot view) rejects the
     * packet outright - nothing decodable. */
    const auto inter = write_inter_header(320, 240, 20);
    HostRun run;
    EXPECT_FALSE(run.run_packet(inter.data(),
                                static_cast<int>(inter.size())));
    EXPECT_EQ(run.fed_frames, 0);
    /* and against a view where the slots exist but the parse is
     * driven directly, the header itself rejects (the adapter's
     * precise error path) */
    P::Vp9HeaderState hdr;
    P::BitReader rb(inter.data(), static_cast<int>(inter.size()));
    static const int kDims[8][2] = {};
    static const bool kValid[8] = {}; /* all slots empty */
    EXPECT_EQ(P::parse_uncompressed_header(
                  &hdr, &rb, P::Vp9RefView{kDims, kValid}),
              P::Vp9ParseResult::Invalid);
}

TEST(Vp9Host, SegDerivationQuantizerAndLflvl) {
    /* yac_qi = 100 -> the FFmpeg lookup: dc_qlookup[0][100],
     * ac_qlookup[0][100]; filter_level 40 -> sharp shift (>= 32) */
    const auto kf = write_kf_header(320, 240, 20);
    P::Vp9HeaderState hdr;
    P::BitReader rb(kf.data(), static_cast<int>(kf.size()));
    static const int kDims[8][2] = {};
    static const bool kValid[8] = {};
    ASSERT_EQ(P::parse_uncompressed_header(&hdr, &rb,
                                           P::Vp9RefView{kDims, kValid}),
              P::Vp9ParseResult::Ok);
    P::derive_vp9_seg_params(&hdr);
    EXPECT_EQ(hdr.feat[0].qmul[0][0], 93);  /* dc_qlookup[0][100] */
    EXPECT_EQ(hdr.feat[0].qmul[0][1], 112); /* ac_qlookup[0][100] */
    /* lflvl: base 20, no deltas -> uniform 20 */
    for (int j = 0; j < 4; ++j)
        for (int m = 0; m < 2; ++m)
            EXPECT_EQ(hdr.feat[0].lflvl[j][m], 20);
}

TEST(Vp9Host, SegDerivationTenBitQmulRow) {
    /* E5d: the quantizer tables are bit-depth dependent (FFmpeg
     * bpp_index). Same qindex on a Profile2 10-bit header must take
     * the row 1 values - dc_qlookup[1][100] / ac_qlookup[1][100]. */
    P::Vp9HeaderState hdr;
    hdr.profile = 2;
    hdr.bpp = 10;
    hdr.yac_qi = 100;
    P::derive_vp9_seg_params(&hdr);
    EXPECT_EQ(hdr.feat[0].qmul[0][0], 369);  /* dc_qlookup[1][100] */
    EXPECT_EQ(hdr.feat[0].qmul[0][1], 441);  /* ac_qlookup[1][100] */
    /* the 8-bit row stays the one the base contract takes */
    hdr.profile = 0;
    hdr.bpp = 8;
    P::derive_vp9_seg_params(&hdr);
    EXPECT_EQ(hdr.feat[0].qmul[0][0], 93);
    EXPECT_EQ(hdr.feat[0].qmul[0][1], 112);
}

TEST(Vp9Host, SuperframeSplit) {
    const auto f0 = write_kf_header(320, 240, 10);
    const auto f1 = write_inter_header(320, 240, 12);
    const auto f2 = write_inter_header(320, 240, 14);
    std::vector<uint8_t> pkt;
    pkt.insert(pkt.end(), f0.begin(), f0.end());
    pkt.insert(pkt.end(), f1.begin(), f1.end());
    pkt.insert(pkt.end(), f2.begin(), f2.end());
    /* 1-byte sizes, 3 frames: marker = 0xc0 | (0<<3) | 2 = 0xc2,
     * echoed at the index head (the bsf's double-marker shape) */
    pkt.push_back(0xc2);
    pkt.push_back(static_cast<uint8_t>(f0.size()));
    pkt.push_back(static_cast<uint8_t>(f1.size()));
    pkt.push_back(static_cast<uint8_t>(f2.size()));
    pkt.push_back(0xc2);
    std::vector<P::Vp9Subframe> out;
    ASSERT_EQ(P::split_vp9_frames(pkt.data(),
                                  static_cast<int>(pkt.size()), &out),
              3);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0].size, static_cast<int>(f0.size()));
    EXPECT_EQ(out[1].size, static_cast<int>(f1.size()));
    EXPECT_EQ(out[2].size, static_cast<int>(f2.size()));
    /* the whole superframe decodes through the harness */
    HostRun run;
    ASSERT_TRUE(run.run_packet(pkt.data(), static_cast<int>(pkt.size())))
        << run.first_error;
    EXPECT_EQ(run.fed_frames, 3);
}

TEST(Vp9Host, PlainPacketIsOneFrame) {
    /* frames are not self-delimiting in-band (the last tile's size is
     * never signaled): a plain packet is ONE frame spanning the whole
     * buffer - the wrapper's one-frame-per-packet shape */
    const auto f0 = write_kf_header(320, 240, 10);
    const auto f1 = write_inter_header(320, 240, 12);
    std::vector<uint8_t> pkt;
    pkt.insert(pkt.end(), f0.begin(), f0.end());
    pkt.insert(pkt.end(), f1.begin(), f1.end());
    std::vector<P::Vp9Subframe> out;
    ASSERT_EQ(P::split_vp9_frames(pkt.data(),
                                  static_cast<int>(pkt.size()), &out),
              1);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].offset, 0);
    EXPECT_EQ(out[0].size, static_cast<int>(pkt.size()));
    HostRun run;
    ASSERT_TRUE(run.run_packet(pkt.data(), static_cast<int>(pkt.size())))
        << run.first_error;
    EXPECT_EQ(run.fed_frames, 1);
}

TEST(Vp9Host, MalformedSuperframeIndex) {
    const auto f0 = write_kf_header(320, 240, 10);
    std::vector<uint8_t> pkt(f0);
    pkt.push_back(0xc1);   /* 1-byte sizes, 2 frames */
    pkt.push_back(0);      /* frame size 0 -> the bsf EINVAL shape */
    pkt.push_back(16);
    pkt.push_back(0xc1);   /* the echo */
    std::vector<P::Vp9Subframe> out;
    ASSERT_EQ(P::split_vp9_frames(pkt.data(),
                                  static_cast<int>(pkt.size()), &out),
              0);
}

TEST(Vp9Host, TwoTileFrameLength) {
    const auto frame = write_kf_two_tiles(512, 240, 30, 100, 140);
    P::Vp9HeaderState hdr;
    P::BitReader rb(frame.data(), static_cast<int>(frame.size()));
    static const int kDims[8][2] = {};
    static const bool kValid[8] = {};
    ASSERT_EQ(P::parse_uncompressed_header(&hdr, &rb,
                                           P::Vp9RefView{kDims, kValid}),
              P::Vp9ParseResult::Ok);
    EXPECT_EQ(hdr.tile_cols, 2);
    /* the whole buffer is the frame (the last tile runs to the buffer
     * end; its size is never signaled) */
    std::vector<P::Vp9Subframe> out;
    ASSERT_EQ(P::split_vp9_frames(frame.data(),
                                  static_cast<int>(frame.size()), &out),
              1);
    EXPECT_EQ(out[0].size, static_cast<int>(frame.size()));
    HostRun run;
    ASSERT_TRUE(run.run_packet(frame.data(), static_cast<int>(frame.size())))
        << run.first_error;
    EXPECT_EQ(run.visible, 1);
}

/* ---- 2. libvpx corpus matrix ---------------------------------------- */

/* IVF blocks of the corpus file: {offset of payload, size} pairs. */
std::vector<std::pair<size_t, uint32_t>> ivf_blocks(
    const std::vector<uint8_t>& ivf) {
    std::vector<std::pair<size_t, uint32_t>> out;
    size_t off = 32;
    while (off + 12 <= ivf.size()) {
        const uint32_t sz =
            static_cast<uint32_t>(ivf[off]) |
            (static_cast<uint32_t>(ivf[off + 1]) << 8) |
            (static_cast<uint32_t>(ivf[off + 2]) << 16) |
            (static_cast<uint32_t>(ivf[off + 3]) << 24);
        if (off + 12 + sz > ivf.size()) break;
        out.emplace_back(off + 12, sz);
        off += 12 + sz;
    }
    return out;
}

TEST(Vp9Host, VpxCorpusMatrix) {
    if (corpus_dir().empty()) GTEST_SKIP() << "libvpx encode unavailable";
    for (const CorpusShape& shape : kCorpus) {
        const std::vector<uint8_t> ivf =
            read_file(corpus_dir() + "/" + shape.name + ".ivf");
        ASSERT_FALSE(ivf.empty()) << shape.name;
        const auto blocks = ivf_blocks(ivf);
        ASSERT_EQ(blocks.size(), static_cast<size_t>(shape.frames))
            << shape.name << " ivf blocks";
        HostRun run;
        for (const auto& blk : blocks) {
            ASSERT_TRUE(run.run_packet(ivf.data() + blk.first,
                                       static_cast<int>(blk.second)))
                << shape.name << " frame " << (&blk - blocks.data())
                << ": " << run.first_error;
        }
        EXPECT_EQ(run.parse_failures, 0) << shape.name;
        /* fed_frames counts subframes: every invisible alt-ref is one
         * extra subframe riding a visible frame's superframe */
        EXPECT_EQ(run.fed_frames, shape.frames + run.invisible)
            << shape.name << " frame accounting (invisible="
            << run.invisible << ")";
        /* every invisible alt-ref reaches the output through a later
         * show_existing_frame - deliveries = encoded frames */
        EXPECT_EQ(static_cast<size_t>(run.visible + run.shown_existing),
                  static_cast<size_t>(shape.frames))
            << shape.name << " deliveries (visible="
            << run.visible << " shown=" << run.shown_existing << ")";
        if (std::strcmp(shape.name, "altref") == 0) {
            /* the shape must actually be an alt-ref stream: one-pass
             * lag=15 silently produces none (measured), which would
             * turn this leg green without covering anything */
            EXPECT_GT(run.invisible, 0)
                << "altref corpus emitted no invisible ARF subframes";
        }
    }
}

/* ---- 3. conformance vectors (staged, honest skip) ------------------- */

/* The FATE vp9-test-vectors set, staged as IVF via
 * UCODEC_VP9_CONFORMANCE_DIR; raw (containerless) files ride the
 * one-frame-per-packet shape. */
TEST(Vp9Host, ConformanceVectors) {
    const std::string dir = env_or_empty("UCODEC_VP9_CONFORMANCE_DIR");
    if (dir.empty()) {
        GTEST_SKIP() << "conformance vectors not staged "
                        "(UCODEC_VP9_CONFORMANCE_DIR)";
    }
    std::vector<std::string> all = list_dir(dir);
    std::vector<std::string> files;
    for (const std::string& f : all)
        if (f.size() > 4 && f.compare(f.size() - 4, 4, ".ivf") == 0)
            files.push_back(f);
    ASSERT_FALSE(files.empty()) << dir << " (no .ivf staged)";
    int passed = 0, failed = 0, no_frames = 0;
    std::string failed_names;
    for (const std::string& path : files) {
        const std::vector<uint8_t> stream = read_file(path);
        if (stream.size() < 4) continue;
        HostRun run;
        if (::memcmp(stream.data(), "DKIF", 4) == 0) {
            for (const auto& blk : ivf_blocks(stream)) {
                run.run_packet(stream.data() + blk.first,
                               static_cast<int>(blk.second));
            }
        } else {
            run.run_packet(stream.data(),
                           static_cast<int>(stream.size()));
        }
        const std::string name =
            path.substr(path.find_last_of('/') + 1);
        if (run.parse_failures > 0) {
            ++failed;
            if (failed_names.size() < 400)
                failed_names += name + "(" + run.first_error + ") ";
        } else if (run.fed_frames == 0) {
            ++no_frames;
            failed_names += name + "(no frames) ";
        } else {
            ++passed;
        }
    }
    EXPECT_GT(passed, 0) << "no conformance vector parsed";
    EXPECT_EQ(failed + no_frames, 0) << "host-layer failures: "
                                     << failed_names;
    printf("[==     ] vp9 conformance: passed=%d failed=%d %s\n", passed,
           failed + no_frames, failed_names.c_str());
}

} // namespace
