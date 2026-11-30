// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct OpenH264 engine: the h264 software decoder bound to Cisco
 * OpenH264 instead of libavcodec's native decoder. Fills the
 * "openh264" chain slot (the software tail of the h264 decode chain).
 *
 * PTS: OpenH264 echoes the per-packet `uiInBsTimeStamp` in
 * `uiOutYuvTimeStamp` for the picture it belongs to, including through
 * the display-order reorder buffer. With packets fed in decode order
 * and pts = decode index, the echoed timestamps therefore form the
 * display permutation of the stream (they are not increasing) - the
 * adapter trusts the echo, a decode-order FIFO would mislabel every
 * reordered picture.
 *
 * Periodic IDR: 2.3.1's reorder buffer keys on the raw POC lsb and has
 * no sequence-boundary reset, so a new IDR (POC lsb 0) arriving while
 * the previous GOP's pictures are still buffered gets mis-ordered:
 * measured on an x264 keyint=5, bframes=3 stream, 2.3.1 never surfaced
 * frames 4/9/14, emitted 7/12/17 twice and failed the last B picture
 * with dsBitstreamError. An IDR is an output-order boundary by the
 * spec (every picture before it in decode order precedes it in display
 * order), so draining the reorder buffer at each IDR is safe; it makes
 * the stream come out in exact display order (20/20 on that vector,
 * pinned by VaDirectCrossval.PeriodicIdrSoftwareLegDecodesEveryFrame
 * and ...PeriodicIdrBFrameStreamDecodesEveryFrame).
 *
 * Threads (P1-7): this engine has no thread knob on purpose and answers
 * UCODEC_ERR_UNSUPPORTED from ucodec_decoder_set_threads(). OpenH264
 * 2.3.1 does export DECODER_OPTION_NUM_OF_THREADS, but it is not a
 * usable one (measured 2026-11-27, 720p/1080p x264 streams):
 *  - the option must be set before Initialize(); called after it - or
 *    once decoding started - SetOption() crashes with SIGSEGV;
 *  - threaded output is not reproducible: with 4 threads two runs of the
 *    same stream differed in 3 frames (Y plane blocks, max |diff| 120),
 *    and every threaded run differs from the single-threaded decode in
 *    every frame. Pixel-exact cross validation against it would flake
 *    and pictures would corrupt at random. The single-threaded decode
 *    is bit-stable run to run. See docs/TECH-DEBT.md.
 *
 * states: DECODING_STATE is a bitmask of *recoverable* stream
 * conditions (dsFramePending, dsRefLost, dsBitstreamError,
 * dsNoParamSets, dsDataErrorConcealed, ...) plus a few hard failures.
 * Only dsOutOfMemory / dsInvalidArgument / dsInitialOptExpected kill
 * the session; the recoverable bits are logged and the session keeps
 * its state, exactly the console decoder's contract. Treating
 * dsNoParamSets as fatal used to kill a whole session on one malformed
 * or parameter-set-less access unit.
 *
 * The decoder is unchanged - output is I420/NV12 as OpenH264 produces
 * it. Stream shapes outside 8-bit 4:2:0 (High10/High422/High444,
 * CAVLC444, or a high-family SPS declaring another chroma format/bit
 * depth) are refused with UNSUPPORTED at the first SPS: OpenH264 itself
 * answers those with recoverable "bitstream error" states and no
 * picture, which reads as a healthy zero-frame session (TD-31). */
#include "../decode/decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"
#include "../parse/bitreader.h"
#include "../parse/h264_ps.h"

#include <wels/codec_api.h>

#include <climits>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ucodec {

namespace {

/* Hard failures: the session cannot continue. Everything else in
 * DECODING_STATE is a stream condition that error concealment or a
 * later keyframe can recover from. */
bool fatal_state(DECODING_STATE st) {
    return (st & (dsOutOfMemory | dsInvalidArgument | dsInitialOptExpected)) !=
           0;
}

/* Does this Annex-B access unit carry an IDR slice (nal_unit_type 5)?
 * Only used to close the reorder window at sequence boundaries. */
bool has_idr_nal(const uint8_t* data, int size) {
    for (int i = 0; i + 3 < size; ++i) {
        if (data[i] != 0 || data[i + 1] != 0) continue;
        int hdr = -1;
        if (data[i + 2] == 1)
            hdr = i + 3;
        else if (data[i + 2] == 0 && i + 4 < size && data[i + 3] == 1)
            hdr = i + 4; /* 4-byte start code */
        if (hdr < 0 || hdr >= size) continue;
        if ((data[hdr] & 0x1f) == 5) return true;
    }
    return false;
}

/* ---- stream-shape gate (TD-31) ------------------------------------ */

/* The SPS header settles the public face before the body: profile
 * family, then (high-family profiles) chroma_format_idc, the
 * separate-colour-plane flag and the bit depths. Only those few ue()
 * reads are consumed - the rest of the SPS stays OpenH264's business,
 * and a header that cannot be read is never a refusal (no verdict
 * without evidence). */
enum class SpsShape { InFace, OutOfFace, Unknown };

/* RBSP view of one SPS NAL (header byte skipped, EP removed when
 * present - the scratch vector owns the unescaped copy). */
const uint8_t* h264_rbsp(const parse::RawNal& nal,
                         std::vector<uint8_t>* scratch, int* size) {
    const uint8_t* rbsp =
        parse::unescape_rbsp(nal.data + 1, nal.size - 1, scratch);
    *size = rbsp == scratch->data() ? static_cast<int>(scratch->size())
                                    : nal.size - 1;
    return rbsp;
}

SpsShape sps_shape(const parse::RawNal& nal) {
    if (!nal.data || nal.size < 4) return SpsShape::Unknown;
    std::vector<uint8_t> scratch;
    int rbsp_size = 0;
    const uint8_t* rbsp = h264_rbsp(nal, &scratch, &rbsp_size);
    parse::BitReader rb(rbsp, rbsp_size);
    const uint32_t profile = rb.u(8);
    rb.u(8);       /* constraint_set_flags */
    rb.u(8);       /* level_idc */
    (void)rb.ue(); /* seq_parameter_set_id */
    if (rb.overread()) return SpsShape::Unknown;

    switch (profile) {
        case 66: /* Baseline */
        case 77: /* Main */
        case 88: /* Extended: 4:2:0 8-bit face without the high syntax */
            return SpsShape::InFace;
        case 110: /* High 10 */
        case 122: /* High 4:2:2 */
        case 244: /* High 4:4:4 Predictive */
        case 44:  /* CAVLC 4:4:4 */
            return SpsShape::OutOfFace;
        default:
            break;
    }
    if (!parse::h264_high_family_profile(static_cast<int>(profile)))
        return SpsShape::Unknown; /* unknown family: decoder's call */

    const uint32_t chroma = rb.ue();
    uint32_t separate_plane = 0;
    if (chroma == 3) separate_plane = rb.u1();
    const uint32_t depth_luma = rb.ue();
    const uint32_t depth_chroma = rb.ue();
    if (rb.overread()) return SpsShape::Unknown;
    if (chroma != 1 || separate_plane || depth_luma != 0 ||
        depth_chroma != 0)
        return SpsShape::OutOfFace;
    return SpsShape::InFace;
}

class OpenH264Decoder final : public IDecoderImpl {
public:
    explicit OpenH264Decoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "h264" || !desc_) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "openh264 engine serves h264 only");
        }
        /* The IDR reorder drain below is only needed by OpenH264 < 2.4:
         * its reorder queue sorts by the raw POC lsb and loses GOP-tail
         * pictures when a periodic IDR reuses the lsb range (TD-30).
         * 2.4.0 added sequence-number-aware reordering and defers
         * unreferencing while an output picture is still held
         * (pSetUnRef); forcing the drain there releases the new IDR
         * early and leaves the DPB without a free slot on B-pyramid
         * streams. Let the decoder's own reorder window handle 2.4+. */
        const OpenH264Version ver = WelsGetCodecVersion();
        idr_drain_ = ver.uMajor < 2 || (ver.uMajor == 2 && ver.uMinor < 4);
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
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;

        /* A shape outside the public face is a permanent verdict: the
         * AU never reaches OpenH264 (which would keep answering
         * recoverable errors with no picture). The caller may keep
         * feeding packets - every one answers UNSUPPORTED. */
        if (!sps_shape_in_face(data, size)) return UCODEC_ERR_UNSUPPORTED;

        /* One AU in, at most one picture out of the decode call itself;
         * the decoder echoes the packet timestamp on the picture it
         * belongs to. */
        const int got = decode_one(data, size, cb, pts);
        if (got < 0) return UCODEC_ERR_SW_FAILED;
        /* OpenH264 < 2.4 only: an IDR closes the previous display
         * sequence, and that decoder's POC-lsb-keyed reorder queue must
         * be drained before the next AU enters it. */
        if (idr_drain_ && has_idr_nal(data, size)) return drain_reorder(cb);
        return UCODEC_OK;
    }

    ucodec_status flush(const FrameCb& cb) override {
        if (!dec_ || !cb.ram) return UCODEC_OK;
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        return drain_reorder(cb);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "openh264"; }
    const std::string& last_error() const override { return err_; }

private:
    /* Scan the AU's SPS NALs (if any) against the public face. Sets the
     * sticky verdict when one is out of face. NAL splitting failures
     * and unreadable headers are not a verdict - OpenH264 still owns
     * the packet. */
    bool sps_shape_in_face(const uint8_t* data, int size) {
        std::vector<parse::RawNal> nals;
        if (!parse::split_annexb(data, size, &nals)) return true;
        for (const parse::RawNal& nal : nals) {
            if (nal.type != 7) continue;
            if (sps_shape(nal) != SpsShape::OutOfFace) continue;
            shape_unsupported_ = true;
            err_ = "openh264 direct: stream shape outside the direct decode "
                   "contract (8-bit 4:2:0 only)";
            ULOG_WARN("openh264-direct: %s", err_.c_str());
            return false;
        }
        return true;
    }

    /* Release every picture the reorder buffer holds. Called at IDR
     * boundaries and at flush. DecodeFrame2(NULL, 0) flips the context's
     * bEndOfStreamFlag, which is what lets FlushFrame answer with
     * pictures at all; one pass can stop while more pictures are still
     * buffered (2.3.1 releases a window per call), so repeat until a
     * pass yields nothing. */
    ucodec_status drain_reorder(const FrameCb& cb) {
        for (int pass = 0; pass < 64; ++pass) {
            int yielded = 0;
            unsigned char* dst[3] = {nullptr, nullptr, nullptr};
            SBufferInfo info{};
            const DECODING_STATE st =
                dec_->DecodeFrame2(nullptr, 0, dst, &info);
            if (fatal_state(st)) {
                err_ = "openh264 drain state=0x" + hex(st);
                ULOG_WARN("openh264-direct: %s", err_.c_str());
                return UCODEC_ERR_SW_FAILED;
            }
            if (st != dsErrorFree)
                ULOG_DEBUG("openh264-direct: drain eos state=0x%x "
                           "(recoverable)", (unsigned)st);
            if (info.iBufferStatus == 1) {
                deliver(dst, info, cb);
                ++yielded;
            }
            while (true) {
                const int got = flush_one(cb);
                if (got < 0) return UCODEC_ERR_SW_FAILED;
                if (got == 0) break;
                ++yielded;
            }
            if (!yielded) return UCODEC_OK;
        }
        return UCODEC_OK;
    }

    int flush_one(const FrameCb& cb) {
        unsigned char* dst0 = nullptr;
        SBufferInfo info{};
        const DECODING_STATE st = dec_->FlushFrame(&dst0, &info);
        if (fatal_state(st)) {
            err_ = "openh264 flush state=0x" + hex(st);
            ULOG_WARN("openh264-direct: %s", err_.c_str());
            return -1;
        }
        if (st != dsErrorFree)
            ULOG_DEBUG("openh264-direct: FlushFrame state=0x%x (recoverable)",
                       (unsigned)st);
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
                   int64_t pts) {
        unsigned char* dst[3] = {nullptr, nullptr, nullptr};
        SBufferInfo info{};
        info.uiInBsTimeStamp = static_cast<unsigned long long>(pts);
        const DECODING_STATE st =
            dec_->DecodeFrameNoDelay(data, size, dst, &info);
        if (fatal_state(st)) {
            err_ = "openh264 decode state=0x" + hex(st);
            ULOG_WARN("openh264-direct: %s", err_.c_str());
            return -1;
        }
        /* Recoverable stream conditions (dsNoParamSets before the first
         * parameter sets, dsRefLost after packet loss, dsBitstreamError
         * on corrupt slices, ...) are not session failures: the decoder
         * keeps its state and the next AU can still produce pictures. */
        if (st != dsErrorFree)
            ULOG_DEBUG("openh264-direct: decode state=0x%x (recoverable)",
                       (unsigned)st);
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
        /* The echoed timestamp is the picture's own submission PTS, in
         * display order (see the file comment). */
        out.pts = static_cast<int64_t>(info.uiOutYuvTimeStamp);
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
    /* sticky TD-31 verdict: an out-of-face SPS keeps every subsequent
     * call at UNSUPPORTED (the stream cannot come back into the face
     * without a new sequence) */
    bool shape_unsupported_ = false;
    bool idr_drain_ = true; /* OpenH264 < 2.4 needs it; set in init() */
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
