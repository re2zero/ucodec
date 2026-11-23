// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct OpenH264 engine: the h264 software decoder bound to Cisco
 * OpenH264 instead of libavcodec's native decoder. Fills the
 * "openh264" chain slot (the software tail of the h264 decode chain).
 *
 * OpenH264 has no per-frame timestamp hand-off in the decode API, so
 * the adapter keeps the submitted PTS in a FIFO: one entry per input
 * access unit, popped per output picture. Streams without display
 * reordering (the SW fallback's usual shape) get exact PTS; streams
 * with B-frames keep their decode-order timestamps. The decoder
 * itself is unchanged - output is I420/NV12 as OpenH264 produces it. */
#include "../decode/decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"

#include <wels/codec_api.h>

#include <climits>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>

namespace ucodec {

namespace {

class OpenH264Decoder final : public IDecoderImpl {
public:
    explicit OpenH264Decoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "h264" || !desc_) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "openh264 engine serves h264 only");
        }
        if (cfg_.output != UCODEC_OUTPUT_RAM) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "openh264 engine delivers RAM frames only");
        }
        if (WelsCreateDecoder(&dec_) != 0 || !dec_) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "WelsCreateDecoder failed");
        }
        SDecodingParam param{};
        param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        param.eEcActiveIdc = ERROR_CON_SLICE_COPY;
        param.uiTargetDqLayer = static_cast<unsigned char>(UCHAR_MAX);
        param.bParseOnly = false;
        if (dec_->Initialize(&param) != 0) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "openh264 decoder Initialize failed");
        }
        return UCODEC_OK;
    }

    ~OpenH264Decoder() override {
        if (dec_) {
            dec_->Uninitialize();
            WelsDestroyDecoder(dec_);
        }
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (!cb.ram) return UCODEC_OK; /* DMABUF sessions never pick SW */

        /* One AU in, at most one picture out; keep the submitted PTS
         * for the output path (the API carries no timestamp). */
        pts_q_.push_back(pts);
        const int got = decode_one(data, size, cb, pts, false);
        if (got < 0) {
            pts_q_.pop_back();
            return UCODEC_ERR_SW_FAILED;
        }
        return UCODEC_OK;
    }

    ucodec_status flush(const FrameCb& cb) override {
        if (!dec_ || !cb.ram) return UCODEC_OK;
        /* FlushFrame is the API's explicit "decoded picture remaining
         * in the reorder buffer" drain (profile != Baseline). */
        while (true) {
            const int got = flush_one(cb);
            if (got <= 0) break;
        }
        pts_q_.clear();
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "openh264"; }
    const std::string& last_error() const override { return err_; }

private:
    int flush_one(const FrameCb& cb) {
        unsigned char* dst0 = nullptr;
        SBufferInfo info{};
        const DECODING_STATE st = dec_->FlushFrame(&dst0, &info);
        if (st != dsErrorFree) {
            err_ = "openh264 flush state=0x" + hex(st);
            ULOG_DEBUG("openh264-direct: %s", err_.c_str());
        }
        if (info.iBufferStatus != 1) return 0;
        unsigned char* dst[3] = {dst0, info.pDst[1], info.pDst[2]};
        if (!dst[1] && dst0) {
            const auto& sys = info.UsrData.sSystemBuffer;
            dst[1] = dst0 + static_cast<size_t>(sys.iStride[0]) * sys.iHeight;
            dst[2] = dst[1] + static_cast<size_t>(sys.iStride[1]) *
                                  (sys.iHeight / 2);
        }
        deliver(dst, info, cb);
        return 1;
    }

    int decode_one(const uint8_t* data, int size, const FrameCb& cb,
                   int64_t pts_hint, bool flush) {
        unsigned char* dst[3] = {nullptr, nullptr, nullptr};
        SBufferInfo info{};
        info.uiInBsTimeStamp = pts_hint == INT64_MIN
                                   ? 0
                                   : static_cast<unsigned long long>(pts_hint);
        const DECODING_STATE st =
            flush ? dec_->DecodeFrame2(nullptr, 0, dst, &info)
                  : dec_->DecodeFrameNoDelay(data, size, dst, &info);
        (void)flush;
        if (st != dsErrorFree) {
            err_ = "openh264 decode state=0x" + hex(st);
            ULOG_DEBUG("openh264-direct: %s", err_.c_str());
            if (info.iBufferStatus != 1) return -1;
        }
        if (info.iBufferStatus != 1) return 0;
        deliver(dst, info, cb);
        return 1;
    }

    void deliver(unsigned char* dst[3], const SBufferInfo& info,
                 const FrameCb& cb) {
        const auto& sys = info.UsrData.sSystemBuffer;
        const int width = sys.iWidth;
        const int height = sys.iHeight;
        if (width <= 0 || height <= 0 || !dst[0]) {
            err_ = "openh264 returned an empty picture";
            ULOG_DEBUG("openh264-direct: %s", err_.c_str());
            return;
        }
        ucodec_frame out{};
        if (sys.iFormat == videoFormatNV12 && dst[1]) {
            out.data[0] = dst[0];
            out.linesize[0] = sys.iStride[0];
            out.data[1] = dst[1];
            out.linesize[1] = sys.iStride[1];
            out.format = UCODEC_FMT_NV12;
        } else {
            /* I420 is the decoder's default. YV12 only swaps U/V. */
            const bool yv12 = sys.iFormat == videoFormatYV12;
            out.data[0] = dst[0];
            out.linesize[0] = sys.iStride[0];
            out.data[1] = yv12 ? dst[2] : dst[1];
            out.linesize[1] = sys.iStride[1];
            out.data[2] = yv12 ? dst[1] : dst[2];
            out.linesize[2] = sys.iStride[1];
            out.format = UCODEC_FMT_YUV420P;
        }
        out.width = width;
        out.height = height;
        if (info.uiOutYuvTimeStamp != 0) {
            out.pts = static_cast<int64_t>(info.uiOutYuvTimeStamp);
            /* Consume the FIFO entry that belongs to this picture. */
            if (!pts_q_.empty()) pts_q_.pop_front();
        } else if (!pts_q_.empty()) {
            out.pts = pts_q_.front();
            pts_q_.pop_front();
        } else {
            out.pts = 0;
        }
        cb.ram(&out, cb.user);
    }

    static std::string hex(unsigned v) {
        static const char* d = "0123456789abcdef";
        std::string s;
        for (int shift = 28; shift >= 0; shift -= 4)
            s.push_back(d[(v >> shift) & 0xf]);
        return s;
    }

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("openh264-direct: %s", msg.c_str());
        return st;
    }

    DecConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    ISVCDecoder* dec_ = nullptr;
    std::deque<int64_t> pts_q_;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_openh264_decoder(const DecConfig& cfg,
                                                       std::string* reason) {
    auto dec = std::make_unique<OpenH264Decoder>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
