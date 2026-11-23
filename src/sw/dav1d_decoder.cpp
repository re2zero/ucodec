// SPDX-License-Identifier: MIT OR Apache-2.0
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
 * aligned). */
#include "../decode/decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"

#include <dav1d/dav1d.h>

#include <cstring>
#include <new>
#include <vector>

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
        if (dav1d_open(&ctx_, &settings_) < 0) {
            err_ = "dav1d_open failed";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        return UCODEC_OK;
    }

    ~Dav1dDecoder() override {
        if (ctx_) dav1d_close(&ctx_);
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (!cb.ram) return UCODEC_OK; /* no sink attached yet: drop */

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

        const int sent = dav1d_send_data(ctx_, &d);
        /* send_data consumes the reference on success; on EAGAIN the
         * data stays queued inside dav1d - both fine. */
        if (sent < 0 && sent != DAV1D_ERR(EAGAIN)) {
            dav1d_data_unref(&d);
            err_ = "dav1d_send_data failed";
            ULOG_DEBUG("dav1d-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        return drain(cb);
    }

    ucodec_status flush(const FrameCb& cb) override {
        /* No EOS packet in dav1d: buffered pictures drain through
         * get_picture until EAGAIN (wrapper draining shape). */
        if (!cb.ram) return UCODEC_OK;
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
            deliver(pic, cb);
            dav1d_picture_unref(&pic);
        }
    }

    void deliver(const Dav1dPicture& pic, const FrameCb& cb) {
        if (pic.p.layout != DAV1D_PIXEL_LAYOUT_I420 ||
            (pic.p.bpc != 8 && pic.p.bpc != 10)) {
            err_ = "dav1d direct: 8/10-bit I420 output only (honest refusal)";
            ULOG_WARN("dav1d-direct: %s", err_.c_str());
            return; /* frame dropped, session stays usable */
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
        out.pts = pic.m.timestamp == INT64_MIN
                      ? 0
                      : pic.m.timestamp;
        cb.ram(&out, cb.user);
    }

    DecConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    Dav1dSettings settings_{};
    Dav1dContext* ctx_ = nullptr;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_dav1d_decoder(const DecConfig& cfg,
                                                   std::string* reason) {
    auto dec = std::make_unique<Dav1dDecoder>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
