// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* encode_harness - encoding reference for screen recorders (S5) and the
 * E2E-1/E2E-2/E2E-6 driver: generates synthetic frames -> ucodec encode ->
 * IVF mux. Muxing lives in the harness on purpose (封装不进库); IVF is
 * frame-boundary-explicit for every codec and needs no external muxer.
 *
 * --dmabuf switches to the E2E-2 two-pass zero-copy loopback: pass A
 * encodes synthetic frames (RAM), the decoder exports them as dma-bufs,
 * pass B feeds those to encode_dmabuf. Machines without a VCE encode
 * engine must refuse every frame honestly (UNSUPPORTED); machines
 * without VAAPI cannot even produce the dmabuf input (not-run).
 *
 * Two long-run modes serve the S5 soak (E2E-7 precursor), monitored
 * externally via /proc/<pid> by run_soak_encode.sh:
 *   --secs N        realtime-paced continuous encode (recorder fidelity:
 *                   one session wall-clock alive, frames = N*fps)
 *   --churn-secs N  in-process session churn: full create -> encode ->
 *                   flush -> destroy rounds until N seconds elapse
 *                   (per-session resource leaks show up as fd/RSS drift)
 *
 * usage: encode_harness [-o out.ivf] [-w W] [-h H] [-n FRAMES] [-f FPS]
 *                       [-c h264|hevc] [--bitrate BITS] [--sw]
 *                       [--low-latency|--no-low-latency] [--dmabuf]
 *                       [--secs N] [--churn-secs N]
 * Prints a JSON summary on stdout (last line). */
#include "ucodec/ucodec.h"


#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Args {
    std::string out = "out.ivf";
    int w = 1920, h = 1080, n = 300, fps = 60;
    std::string codec = "h264";
    int64_t bitrate = 8000000;
    int low_latency = 1;
    int prefer_hw = 1;
    int dmabuf = 0;
    int secs = 0;       /* >0: paced continuous encode of secs*fps frames */
    int churn_secs = 0;  /* >0: session-churn rounds until the deadline */
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (s == "-o") a.out = next("-o");
        else if (s == "-w") a.w = std::atoi(next("-w"));
        else if (s == "-h") a.h = std::atoi(next("-h"));
        else if (s == "-n") a.n = std::atoi(next("-n"));
        else if (s == "-f") a.fps = std::atoi(next("-f"));
        else if (s == "-c") a.codec = next("-c");
        else if (s == "--bitrate") a.bitrate = std::atoll(next("--bitrate"));
        else if (s == "--sw") a.prefer_hw = 0;
        else if (s == "--dmabuf") a.dmabuf = 1;
        else if (s == "--secs") a.secs = std::atoi(next("--secs"));
        else if (s == "--churn-secs") a.churn_secs = std::atoi(next("--churn-secs"));
        else if (s == "--low-latency") a.low_latency = 1;
        else if (s == "--no-low-latency") a.low_latency = 0;
        else { std::fprintf(stderr, "unknown arg %s\n", s.c_str()); std::exit(2); }
    }
    return a;
}

/* Moving gradient pattern: static enough for perf, textured enough to
 * encode something other than skip blocks. */
struct SynthYuv {
    std::vector<uint8_t> y, u, v;
    int w, h;
    void alloc(int w_, int h_) {
        w = w_; h = h_;
        y.resize(static_cast<size_t>(w) * h);
        u.resize(static_cast<size_t>(w / 2) * h / 2);
        v.resize(static_cast<size_t>(w / 2) * h / 2);
    }
    void fill(int frame) {
        for (int r = 0; r < h; ++r) {
            uint8_t* row = y.data() + static_cast<size_t>(r) * w;
            for (int c = 0; c < w; ++c)
                row[c] = static_cast<uint8_t>((c / 8 + r / 8 + frame) & 0xff);
        }
        for (size_t i = 0; i < u.size(); ++i) u[i] = static_cast<uint8_t>((i * 5 + frame * 3) & 0xff);
        for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<uint8_t>((i * 7 + frame) & 0xff);
    }
};

struct Muxer {
    FILE* f = nullptr;
    uint32_t frames = 0;
    bool ok = false;

    static void put16(uint8_t* p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
    }
    static void put32(uint8_t* p, uint32_t v) {
        for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
    }

    static const char* fourcc_for(const char* codec) {
        if (std::strcmp(codec, "hevc") == 0) return "HEVC";
        if (std::strcmp(codec, "vp9") == 0) return "VP90";
        if (std::strcmp(codec, "av1") == 0) return "AV01";
        return "H264";
    }

    bool open(const std::string& path, const char* codec, int w, int h,
              int fps, int64_t) {
        f = std::fopen(path.c_str(), "wb+");
        if (!f) return false;
        uint8_t hdr[32] = {0};
        std::memcpy(hdr, "DKIF", 4);
        put16(hdr + 4, 0);   /* version */
        put16(hdr + 6, 32);  /* header size */
        std::memcpy(hdr + 8, fourcc_for(codec), 4);
        put16(hdr + 12, static_cast<uint16_t>(w));
        put16(hdr + 14, static_cast<uint16_t>(h));
        put32(hdr + 16, static_cast<uint32_t>(fps > 0 ? fps : 30));
        put32(hdr + 20, 1);
        put32(hdr + 24, 0); /* frame count patched on close */
        ok = std::fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
        return ok;
    }

    void write(const uint8_t* data, int size, int64_t pts, int64_t,
               bool) {
        if (!ok || !f) return;
        uint8_t fh[12] = {0};
        put32(fh, static_cast<uint32_t>(size));
        for (int i = 0; i < 8; ++i)
            fh[4 + i] = static_cast<uint8_t>(
                static_cast<uint64_t>(pts) >> (8 * i));
        if (std::fwrite(fh, 1, sizeof(fh), f) != sizeof(fh) ||
            std::fwrite(data, 1, static_cast<size_t>(size), f) !=
                static_cast<size_t>(size)) {
            ok = false;
            return;
        }
        ++frames;
    }

    void close() {
        if (!f) return;
        if (ok) {
            uint8_t n[4];
            put32(n, frames);
            if (std::fseek(f, 24, SEEK_SET) == 0)
                ok = std::fwrite(n, 1, sizeof(n), f) == sizeof(n);
        }
        std::fclose(f);
        f = nullptr;
    }
};

/* -------- E2E-2: dmabuf-input loopback (--dmabuf) -------- */

const char* path_name(ucodec_path p) {
    switch (p) {
    case UCODEC_PATH_VAAPI: return "vaapi";
    case UCODEC_PATH_NVENC: return "nvenc";
    case UCODEC_PATH_NVDEC: return "nvdec";
    default: return "sw";
    }
}

struct RawPacket {
    std::vector<uint8_t> bytes;
    int64_t pts = 0;
    int64_t dts = 0;
    int key = 0;
};
struct RawSink {
    std::vector<RawPacket> packets;
    int64_t bytes = 0;
    static void cb(const uint8_t* data, int size, int64_t pts, int64_t dts,
                   int key, void* user) {
        auto* s = static_cast<RawSink*>(user);
        RawPacket p;
        p.bytes.assign(data, data + size);
        p.pts = pts;
        p.dts = dts;
        p.key = key;
        s->bytes += size;
        s->packets.push_back(std::move(p));
    }
};

/* Counting-only packet sink: churn rounds must not accumulate packet bytes
 * for the whole run (that would grow RSS by design and mask real drift). */
struct CountingSink {
    int64_t packets = 0, bytes = 0;
    static void cb(const uint8_t* data, int size, int64_t, int64_t, int, void* user) {
        (void)data;
        auto* s = static_cast<CountingSink*>(user);
        ++s->packets;
        s->bytes += size;
    }
};

/* Pass A encodes synthetic frames from RAM (any path); pass B decodes
 * that stream with dmabuf output and feeds every exported frame to
 * encode_dmabuf on a second encoder. Honest outcome per machine:
 * "ok" (VAAPI+VCE zero-copy loop), "unsupported" (VAAPI without VCE:
 * every frame refused, nothing faked), "not-run" (no VAAPI: no dmabuf
 * input exists at all). */
int run_dmabuf_loopback(const Args& a) {
    ucodec_enc_config c{};
    c.codec = a.codec.c_str();
    c.width = a.w;
    c.height = a.h;
    c.fps = a.fps;
    c.bitrate = a.bitrate;
    c.low_latency = a.low_latency;
    c.prefer_hw = a.prefer_hw;
    c.allow_sw_fallback = 1;

    SynthYuv yuv;
    yuv.alloc(a.w, a.h);
    RawSink pass_a;
    ucodec_encoder* enc1 = nullptr;
    ucodec_status st = ucodec_encoder_create(&c, &enc1);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "pass A encoder create failed: %d\n", (int)st);
        return 1;
    }
    for (int i = 0; i < a.n; ++i) {
        yuv.fill(i);
        ucodec_frame f{};
        f.data[0] = yuv.y.data();
        f.data[1] = yuv.u.data();
        f.data[2] = yuv.v.data();
        f.linesize[0] = yuv.w;
        f.linesize[1] = yuv.w / 2;
        f.linesize[2] = yuv.w / 2;
        f.format = UCODEC_FMT_YUV420P;
        f.width = a.w;
        f.height = a.h;
        f.pts = i;
        st = ucodec_encoder_encode_ram(enc1, &f, RawSink::cb, &pass_a);
        if (st != UCODEC_OK) {
            std::fprintf(stderr, "pass A encode failed at frame %d: %d\n", i,
                         (int)st);
            return 1;
        }
    }
    ucodec_encoder_flush(enc1, RawSink::cb, &pass_a);
    const std::string path1 = path_name(ucodec_encoder_get_path(enc1));
    const std::string reason1 = ucodec_encoder_get_path_reason(enc1);
    ucodec_encoder_destroy(enc1);

    /* dmabuf input requires a dmabuf-producing decode session: VAAPI-only
     * (S3 decision). Without it the loopback is honestly "not-run". */
    ucodec_probe_result pr;
    ucodec_probe(&pr);
    std::string decode_reason;
    if (!pr.has_vaapi) {
        std::printf(
            "{\"harness\":\"encode-dmabuf\",\"encode_dmabuf\":\"not-run\","
            "\"dmabuf_frames\":0,\"dmabuf_refusals\":0,\"failures\":0,"
            "\"encoded_packets\":0,\"pass_a_packets\":%zu,"
            "\"decode\":\"none\",\"reason\":\"no-vaapi\","
            "\"pass_a_path\":\"%s\",\"width\":%d,\"height\":%d}\n",
            pass_a.packets.size(), path1.c_str(), a.w, a.h);
        return 0;
    }

    ucodec_dec_config dc{};
    dc.codec = a.codec.c_str();
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 1;
    dc.max_consecutive_errors = 8;
    dc.output = UCODEC_OUTPUT_DMABUF;
    ucodec_decoder* dec = nullptr;
    st = ucodec_decoder_create(&dc, &dec);
    if (st != UCODEC_OK) {
        std::printf(
            "{\"harness\":\"encode-dmabuf\",\"encode_dmabuf\":\"not-run\","
            "\"dmabuf_frames\":0,\"dmabuf_refusals\":0,\"failures\":0,"
            "\"encoded_packets\":0,\"pass_a_packets\":%zu,"
            "\"decode\":\"failed\",\"reason\":\"decode create %d\","
            "\"pass_a_path\":\"%s\",\"width\":%d,\"height\":%d}\n",
            pass_a.packets.size(), (int)st, path1.c_str(), a.w, a.h);
        return 0;
    }

    ucodec_encoder* enc2 = nullptr;
    st = ucodec_encoder_create(&c, &enc2);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "pass B encoder create failed: %d\n", (int)st);
        ucodec_decoder_destroy(dec);
        return 1;
    }

    struct PassB {
        ucodec_encoder* enc = nullptr;
        RawSink* sink = nullptr;
        int frames = 0, refusals = 0, failures = 0;
        static void cb(const ucodec_dmabuf_frame* f, void* user) {
            auto* b = static_cast<PassB*>(user);
            ++b->frames;
            const ucodec_status s =
                ucodec_encoder_encode_dmabuf(b->enc, f, RawSink::cb, b->sink);
            if (s == UCODEC_OK) return;
            if (s == UCODEC_ERR_UNSUPPORTED) {
                ++b->refusals;
                return;
            }
            ++b->failures;
        }
    };
    RawSink pass_b;
    PassB pb{enc2, &pass_b};
    ucodec_decoder_set_dmabuf_cb(dec, PassB::cb, &pb);
    /* pass A produced one packet per access unit - the feeding granularity
     * r600 wants (HANDOFF session 4). */
    for (const RawPacket& p : pass_a.packets)
        ucodec_decoder_decode(dec, p.bytes.data(), (int)p.bytes.size(), p.pts);
    ucodec_decoder_flush(dec);
    const int encoded = pb.frames - pb.refusals - pb.failures;
    if (encoded > 0) ucodec_encoder_flush(enc2, RawSink::cb, &pass_b);

    std::string status;
    int rc = 0;
    if (pb.frames == 0) {
        status = "no-frames"; /* decoder session exists but exported nothing */
        rc = 1;
    } else if (pb.failures == 0 && pb.refusals == 0) {
        status = "ok";
    } else if (pb.failures == 0 && pb.refusals == pb.frames) {
        status = "unsupported";
    } else {
        status = "partial"; /* mixed outcomes: something is lying */
        rc = 1;
    }
    if (status == "ok" && pass_b.packets.empty()) {
        status = "ok-empty";
        rc = 1;
    }

    if (!pass_b.packets.empty()) {
        Muxer out;
        if (!out.open(a.out, a.codec.c_str(), a.w, a.h, a.fps, a.bitrate)) {
            std::fprintf(stderr, "cannot open %s\n", a.out.c_str());
            rc = 1;
        } else {
            for (const RawPacket& p : pass_b.packets)
                out.write(p.bytes.data(), static_cast<int>(p.bytes.size()),
                          p.pts, p.dts, p.key != 0);
            out.close();
            if (!out.ok) {
                std::fprintf(stderr, "ivf write failed for %s\n",
                             a.out.c_str());
                rc = 1;
            }
        }
    }

    const std::string path2 = path_name(ucodec_encoder_get_path(enc2));
    const std::string reason2 = ucodec_encoder_get_path_reason(enc2);
    std::printf(
        "{\"harness\":\"encode-dmabuf\",\"encode_dmabuf\":\"%s\","
        "\"dmabuf_frames\":%d,\"dmabuf_refusals\":%d,\"failures\":%d,"
        "\"encoded_packets\":%zu,\"encoded_bytes\":%lld,"
        "\"pass_a_packets\":%zu,\"decode\":\"vaapi\",\"pass_a_path\":\"%s\","
        "\"pass_b_path\":\"%s\",\"reason_a\":\"%s\",\"reason_b\":\"%s\","
        "\"width\":%d,\"height\":%d}\n",
        status.c_str(), pb.frames, pb.refusals, pb.failures,
        pass_b.packets.size(), (long long)pass_b.bytes, pass_a.packets.size(),
        path1.c_str(), path2.c_str(), reason1.c_str(), reason2.c_str(), a.w,
        a.h);
    ucodec_encoder_destroy(enc2);
    ucodec_decoder_destroy(dec);
    return rc;
}

/* -------- soak (E2E-7 precursor): session churn (--churn-secs) -------- */

/* Each round is a full create -> encode -> flush -> destroy lifecycle on a
 * fresh session, in one process. Per-session leaks (hwframes pools, driver
 * handles, registry entries) show up as fd/RSS drift while this loop runs;
 * the packets themselves are counted and dropped - the deliverable is the
 * JSON line, the file output is pointless here. */
int run_churn(const Args& a) {
    ucodec_enc_config c{};
    c.codec = a.codec.c_str();
    c.width = a.w;
    c.height = a.h;
    c.fps = a.fps;
    c.bitrate = a.bitrate;
    c.low_latency = a.low_latency;
    c.prefer_hw = a.prefer_hw;
    c.allow_sw_fallback = 1;

    SynthYuv yuv;
    yuv.alloc(a.w, a.h);
    CountingSink sink;
    const int kFramesPerRound = 12;
    int rounds = 0, errors = 0;
    int64_t frames = 0;
    std::string path, reason;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(a.churn_secs);
    do {
        ucodec_encoder* enc = nullptr;
        ucodec_status st = ucodec_encoder_create(&c, &enc);
        if (st != UCODEC_OK) {
            std::fprintf(stderr, "churn: encoder create failed: %d\n", (int)st);
            return 1;
        }
        path = path_name(ucodec_encoder_get_path(enc));
        reason = ucodec_encoder_get_path_reason(enc);
        for (int i = 0; i < kFramesPerRound; ++i) {
            yuv.fill(i);
            ucodec_frame f{};
            f.data[0] = yuv.y.data();
            f.data[1] = yuv.u.data();
            f.data[2] = yuv.v.data();
            f.linesize[0] = yuv.w;
            f.linesize[1] = yuv.w / 2;
            f.linesize[2] = yuv.w / 2;
            f.format = UCODEC_FMT_YUV420P;
            f.width = a.w;
            f.height = a.h;
            f.pts = frames; /* global counter: monotonic across rounds */
            st = ucodec_encoder_encode_ram(enc, &f, CountingSink::cb, &sink);
            if (st != UCODEC_OK) {
                std::fprintf(stderr, "churn: encode failed round %d: %d\n",
                             rounds, (int)st);
                ++errors;
                break;
            }
            ++frames;
        }
        ucodec_encoder_flush(enc, CountingSink::cb, &sink);
        ucodec_encoder_destroy(enc);
        ++rounds;
    } while (rounds == 1 || std::chrono::steady_clock::now() < deadline);

    std::printf(
        "{\"harness\":\"encode-churn\",\"churn_secs\":%d,\"rounds\":%d,"
        "\"frames_per_round\":%d,\"frames\":%lld,\"packets\":%lld,"
        "\"bytes\":%lld,\"errors\":%d,\"path\":\"%s\",\"reason\":\"%s\","
        "\"width\":%d,\"height\":%d}\n",
        a.churn_secs, rounds, kFramesPerRound, (long long)frames,
        (long long)sink.packets, (long long)sink.bytes, errors, path.c_str(),
        reason.c_str(), a.w, a.h);
    return errors == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    Args a = parse(argc, argv);

    if (a.dmabuf) return run_dmabuf_loopback(a);
    if (a.churn_secs > 0) return run_churn(a);

    ucodec_enc_config c{};
    c.codec = a.codec.c_str();
    c.width = a.w;
    c.height = a.h;
    c.fps = a.fps;
    c.bitrate = a.bitrate;
    c.low_latency = a.low_latency;
    c.prefer_hw = a.prefer_hw;
    c.allow_sw_fallback = 1;

    ucodec_encoder* enc = nullptr;
    ucodec_status st = ucodec_encoder_create(&c, &enc);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "encoder create failed: %d\n", (int)st);
        return 1;
    }
    const char* path = "sw";
    switch (ucodec_encoder_get_path(enc)) {
    case UCODEC_PATH_VAAPI: path = "vaapi"; break;
    case UCODEC_PATH_NVENC: path = "nvenc"; break;
    default: break;
    }

    Muxer muxer;
    if (!muxer.open(a.out, a.codec.c_str(), a.w, a.h, a.fps, a.bitrate)) {
        std::fprintf(stderr, "muxer open failed for %s\n", a.out.c_str());
        ucodec_encoder_destroy(enc);
        return 1;
    }

    SynthYuv yuv;
    yuv.alloc(a.w, a.h);

    /* --secs: recorder fidelity - one session kept wall-clock alive, frames
     * arriving at fps cadence. Encode faster than realtime -> sleep to the
     * next frame deadline; slower -> fall behind without dropping. */
    const bool paced = a.secs > 0;
    const int n = paced ? a.secs * a.fps : a.n;

    /* packet sink: mux every packet with the encoder's own key flag (S7:
     * mid-stream IDRs were mislabeled by the old first-packet guess). */
    struct Ctx { Muxer* m; int packets = 0; int keyframes = 0; int64_t bytes = 0; };
    Ctx ctx{&muxer};
    auto cb = [](const uint8_t* data, int size, int64_t pts, int64_t dts,
                 int key, void* user) {
        Ctx* c2 = static_cast<Ctx*>(user);
        c2->m->write(data, size, pts, dts, key != 0);
        ++c2->packets;
        c2->keyframes += key != 0;
        c2->bytes += size;
    };

    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) {
        yuv.fill(i);
        ucodec_frame f{};
        f.data[0] = yuv.y.data();
        f.data[1] = yuv.u.data();
        f.data[2] = yuv.v.data();
        f.linesize[0] = yuv.w;
        f.linesize[1] = yuv.w / 2;
        f.linesize[2] = yuv.w / 2;
        f.format = UCODEC_FMT_YUV420P;
        f.width = a.w;
        f.height = a.h;
        f.pts = i;
        st = ucodec_encoder_encode_ram(enc, &f, cb, &ctx);
        if (st != UCODEC_OK) {
            std::fprintf(stderr, "encode failed at frame %d: %d\n", i, (int)st);
            return 1;
        }
        if (paced)
            std::this_thread::sleep_until(
                t0 + std::chrono::nanoseconds(
                         (int64_t)(i + 1) * 1000000000ll / a.fps));
    }
    ucodec_encoder_flush(enc, cb, &ctx);
    auto t1 = std::chrono::steady_clock::now();

    muxer.close();
    double secs = std::chrono::duration<double>(t1 - t0).count();
    std::printf(
        "{\"harness\":\"encode\",\"file\":\"%s\",\"codec\":\"%s\","
        "\"width\":%d,\"height\":%d,\"fps_cap\":%d,\"frames\":%d,"
        "\"packets\":%d,\"keyframes\":%d,\"bytes\":%lld,\"encode_fps\":%.1f,"
        "\"paced\":%s,\"path\":\"%s\",\"reason\":\"%s\"}\n",
        a.out.c_str(), a.codec.c_str(), a.w, a.h, a.fps, n, ctx.packets,
        ctx.keyframes, (long long)ctx.bytes, n / secs,
        paced ? "true" : "false", path,
        ucodec_encoder_get_path_reason(enc));
    ucodec_encoder_destroy(enc);
    return 0;
}
