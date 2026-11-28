// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct dav1d engine (E2, DESIGN-ENGINES.md section 5): the AV1
 * decoder bound to upstream dav1d. Fills the "dav1d" chain slot; the
 * libavcodec wrapper that used to back the ff-av1 comparison engine was
 * removed in 0.3.0.
 *
 * Settings mirror the historical wrapper's effective shape (n6.1
 * libdav1d.c): defaults everywhere - n_threads 0 (auto), apply_grain 1,
 * all_layers 0 (the wrapper's option default) - so decode output is the
 * same dav1d output. 8/10-bit I420: 8-bit maps to YUV420P, 10-bit to
 * the YUV420P10 public face (dav1d's 16-bit samples are low-bit
 * aligned).
 *
 * PTS (TD-14/P0-3d): dav1d carries the input packet's timestamp on
 * every picture, so one-frame packets (the container norm) deliver the
 * caller's PTS verbatim even when frame threading delays the output.
 * A packet holding several frames (concatenated temporal units - the
 * dav1d API accepts "one or multiple AV1 OBUs") stamps them all with
 * the same timestamp; the engine then applies the documented rule
 * "first frame keeps the packet PTS, each further frame steps one
 * tick" (display_pts below). EAGAIN from dav1d_send_data never drops
 * or leaks the packet: feed() follows dav1d.h's send/get retry loop. */
#include "../decode/decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"

#include <dav1d/dav1d.h>

#include <cstring>
#include <new>
#include <vector>

#include <unistd.h>

namespace ucodec {

namespace {

class Dav1dDecoder final : public IDecoderImpl {
public:
    explicit Dav1dDecoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "av1") {
            err_ = "dav1d engine serves av1 only";
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }
        dav1d_default_settings(&settings_);
        settings_.all_layers = 0; /* wrapper option default (n6.1) */
        /* P1-7 thread budget: dav1d's n_threads is the whole count (1 =
         * single-threaded, the picture is decoded inside the send call);
         * dav1d splits n >= 2 into frame and tile threads itself and
         * buffers up to dav1d_get_frame_delay() pictures while frame
         * threads work (16 threads: 4). 0 keeps dav1d's default (one
         * thread per logical CPU). dav1d_open refuses counts above
         * DAV1D_MAX_THREADS (256), which is also the public ceiling. */
        if (cfg_.threads > 0) settings_.n_threads = cfg_.threads;
        if (dav1d_open(&ctx_, &settings_) < 0) {
            err_ = "dav1d_open failed";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        return UCODEC_OK;
    }

    /* P1-7: every thread count yields the same picture stream (1/2/4/8/
     * 16/auto threads and max_frame_delay 0/1 hash identically on 2- and
     * 4-tile 720p/1080p/4K streams, measured 2026-11-27). */
    bool supports_threads() const override { return true; }

    ~Dav1dDecoder() override {
        if (ctx_) dav1d_close(&ctx_);
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (!cb.ram) return UCODEC_OK; /* no sink attached yet: drop */
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;

        /* Own the bytes: dav1d may retain the wrapped data past this
         * call; the release callback frees our copy when it is done. */
        uint8_t* copy = new (std::nothrow) uint8_t[static_cast<size_t>(size)];
        if (!copy) return UCODEC_ERR_SW_FAILED;
        std::memcpy(copy, data, static_cast<size_t>(size));

        Dav1dData d{};
        if (dav1d_data_wrap(&d, copy, static_cast<size_t>(size),
                            data_release, copy) < 0) {
            delete[] copy;
            err_ = "dav1d_data_wrap failed";
            ULOG_DEBUG("dav1d-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        d.m.timestamp = pts;
        return feed(&d, cb);
    }

    ucodec_status flush(const FrameCb& cb) override {
        /* No EOS packet in dav1d: buffered pictures drain through
         * get_picture until EAGAIN (wrapper draining shape). */
        if (!cb.ram) return UCODEC_OK;
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        return drain(cb);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "dav1d"; }
    const std::string& last_error() const override { return err_; }

private:
    static void data_release(const uint8_t* buf, void* cookie) {
        (void)buf;
        delete[] static_cast<uint8_t*>(cookie);
    }

    /* dav1d.h's documented loop (TD-14/P0-3d): send, and while the
     * packet still has bytes, drain one picture and retry the send.
     * EAGAIN from dav1d_send_data means the reference was NOT consumed
     * (dav1d.h: "The reference remains owned by the caller") - the
     * pre-fix shape unref'd nothing and never retried, losing the
     * packet and leaking the copy. `d->sz` is the "not consumed" marker
     * (dav1d zeroes it on success, and may keep a parsed prefix on
     * EAGAIN, so the retry continues where it stopped). */
    ucodec_status feed(Dav1dData* d, const FrameCb& cb) {
        int stalls = 0;
        while (d->sz > 0) {
            const int sent = dav1d_send_data(ctx_, d);
            if (sent == 0) break; /* consumed: dav1d owns the reference */
            if (sent != DAV1D_ERR(EAGAIN)) {
                dav1d_data_unref(d);
                err_ = "dav1d_send_data failed";
                ULOG_DEBUG("dav1d-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            /* queue full: one output picture has to come out first */
            Dav1dPicture pic{};
            const int got = dav1d_get_picture(ctx_, &pic);
            if (got == 0) {
                const ucodec_status st = deliver(pic, cb);
                dav1d_picture_unref(&pic);
                if (st != UCODEC_OK) {
                    dav1d_data_unref(d);
                    return st;
                }
                stalls = 0;
                continue;
            }
            if (got != DAV1D_ERR(EAGAIN)) {
                dav1d_data_unref(d);
                err_ = "dav1d_get_picture failed";
                ULOG_DEBUG("dav1d-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            /* send wants a picture drained and get has none: the frame
             * threads are still finishing one. Bounded wait, then an
             * honest failure - never a silent drop. */
            if (++stalls > kStallLimit) {
                dav1d_data_unref(d);
                err_ = "dav1d queue stalled (send EAGAIN, no picture)";
                ULOG_WARN("dav1d-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            ::usleep(1000);
        }
        return drain(cb);
    }

    ucodec_status drain(const FrameCb& cb) {
        while (true) {
            Dav1dPicture pic{};
            const int res = dav1d_get_picture(ctx_, &pic);
            if (res < 0) {
                if (res != DAV1D_ERR(EAGAIN)) {
                    err_ = "dav1d_get_picture failed";
                    ULOG_DEBUG("dav1d-direct: %s", err_.c_str());
                    return UCODEC_ERR_SW_FAILED;
                }
                return UCODEC_OK; /* drained */
            }
            const ucodec_status st = deliver(pic, cb);
            dav1d_picture_unref(&pic);
            if (st != UCODEC_OK) return st;
        }
    }

    /* Multi-frame packets (TD-14/P0-3d rule): dav1d stamps every
     * picture in one buffer with that buffer's single input timestamp,
     * so the k-th frame sharing a timestamp gets base + k - "first
     * frame keeps the packet PTS, the rest step one frame tick" (the
     * caller's pts unit is one frame tick, API.md). One-frame packets,
     * the container norm, keep the caller's PTS verbatim; the
     * classification uses the timestamp VALUE, not the delivery call,
     * so frame-threading delay cannot shift it. INT64_MIN is dav1d's
     * "no timestamp" and keeps its historical 0 face. */
    int64_t display_pts(int64_t ts) {
        if (ts == INT64_MIN) ts = 0;
        if (have_ts_ && ts == last_ts_) return last_ts_ + (++dup_);
        have_ts_ = true;
        last_ts_ = ts;
        dup_ = 0;
        return ts;
    }

    ucodec_status deliver(const Dav1dPicture& pic, const FrameCb& cb) {
        /* consume the display slot even when the shape gate refuses the
         * picture: the packet's remaining frames keep their ordinals */
        const int64_t pts = display_pts(pic.m.timestamp);
        if (pic.p.layout != DAV1D_PIXEL_LAYOUT_I420 ||
            (pic.p.bpc != 8 && pic.p.bpc != 10)) {
            /* A permanent stream-shape verdict, never a silently dropped
             * frame: the decode call fails and the chain machine (P1-4)
             * sees the engine refusal (TD-31). Sticky: every later
             * picture of this stream has the same shape. */
            shape_unsupported_ = true;
            err_ = "dav1d direct: 8/10-bit I420 output only (stream shape "
                   "outside the direct decode contract)";
            ULOG_WARN("dav1d-direct: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        ucodec_frame out{};
        out.data[0] = static_cast<uint8_t*>(pic.data[0]);
        out.linesize[0] = static_cast<int>(pic.stride[0]);
        out.data[1] = static_cast<uint8_t*>(pic.data[1]);
        out.linesize[1] = static_cast<int>(pic.stride[1]);
        out.data[2] = static_cast<uint8_t*>(pic.data[2]);
        out.linesize[2] = static_cast<int>(pic.stride[1]);
        out.format =
            pic.p.bpc == 10 ? UCODEC_FMT_YUV420P10 : UCODEC_FMT_YUV420P;
        out.width = pic.p.w;
        out.height = pic.p.h;
        out.pts = pts;
        cb.ram(&out, cb.user);
        return UCODEC_OK;
    }

    /* send-EAGAIN / get-EAGAIN bound: a full queue with no picture to
     * drain is a broken state, not something to spin on */
    static constexpr int kStallLimit = 1000;

    DecConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    Dav1dSettings settings_{};
    Dav1dContext* ctx_ = nullptr;
    std::string err_;
    /* an out-of-face picture is a permanent stream verdict (TD-31) */
    bool shape_unsupported_ = false;
    /* display-ordinal state for multi-frame packets (display_pts) */
    bool have_ts_ = false;
    int64_t last_ts_ = 0;
    int64_t dup_ = 0;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_dav1d_decoder(const DecConfig& cfg,
                                                   std::string* reason) {
    auto dec = std::make_unique<Dav1dDecoder>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
