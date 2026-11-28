// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct NVDEC engine (E1, DESIGN-ENGINES.md section 5): cuvid parser
 * + decoder through the driver-shipped libnvcuvid/libcuda (dlopen'd,
 * ffnvcodec dynlink tables). The parser owns NAL parsing, DPB and
 * reference handling - the host only plumbs callbacks, exactly the
 * "RAM 统一底座" contract: mapped frames are downloaded to system
 * memory and delivered as views valid until the next decode call.
 * Fills the "cuvid" chain slot; cross-validated pixel-exact against the
 * direct software references (de265 / vpx-vp9) by the nvenc_crossval
 * tests. The libavcodec wrapper was removed in 0.3.0.
 *
 * Output formats (E5d completion): 8-bit NV12 and 10-bit P010 (the
 * driver's P016 surface carries the same 10-bit-in-high-bits layout as
 * VAAPI's P010, so the public face is UCODEC_FMT_P010). Shapes outside
 * 4:2:0 8/10-bit are honestly refused at the sequence callback. */
#include "../../decode/decoder_impl.h"

#include "../../common/codec_table.h"
#include "../../common/uc_log.h"
#include "../../parse/bitreader.h"
#include "../../parse/vp9_frame.h"
#include "nv_dl.h"
#include "nv_dmabuf.h"

#include <cstring>
#include <string>
#include <vector>

namespace ucodec {

namespace {

cudaVideoCodec cuvid_codec_for(const std::string& codec) {
    if (codec == "h264") return cudaVideoCodec_H264;
    if (codec == "hevc") return cudaVideoCodec_HEVC;
    if (codec == "vp9") return cudaVideoCodec_VP9;
    if (codec == "av1") return cudaVideoCodec_AV1;
    return cudaVideoCodec_NumCodecs; /* invalid marker */
}

class CuvidDirect;

/* Parser callback context: statics because the callbacks are plain C
 * function pointers. One session per instance; a session is never
 * called concurrently with itself (handle contract). */
struct ParserCtx {
    CuvidDirect* self = nullptr;
};

class CuvidDirect final : public IDecoderImpl {
public:
    explicit CuvidDirect(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        const cudaVideoCodec codec = cuvid_codec_for(cfg_.codec);
        if (codec == cudaVideoCodec_NumCodecs) {
            err_ = "no cuvid decoder for " + cfg_.codec;
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }
        api_ = nv::api(&load_reason_);
        if (!api_) {
            if (reason) *reason = load_reason_;
            return UCODEC_ERR_HW_FAILED;
        }

        ctx_ = nv::make_context(*api_, &init_reason_);
        if (!ctx_) {
            if (reason) *reason = init_reason_;
            return UCODEC_ERR_HW_FAILED;
        }
        nv::CtxGuard guard(*api_, ctx_);

        if (api_->cuvid->cuvidCtxLockCreate(&vidlock_, ctx_) !=
            CUDA_SUCCESS) {
            init_reason_ = "cuvidCtxLockCreate failed";
            if (reason) *reason = init_reason_;
            return UCODEC_ERR_HW_FAILED;
        }

        CUVIDPARSERPARAMS pp{};
        pp.CodecType = codec;
        pp.ulMaxNumDecodeSurfaces = 16; /* parser DPB ceiling */
        pp.ulClockRate = 1;             /* 1 Hz: pts passes through 1:1 */
        pp.ulMaxDisplayDelay = 0;       /* deliver as soon as shown */
        pp.pUserData = &pctx_;
        pp.pfnSequenceCallback = seq_cb;
        pp.pfnDecodePicture = decode_cb;
        pp.pfnDisplayPicture = display_cb;
        if (api_->cuvid->cuvidCreateVideoParser(&parser_, &pp) !=
            CUDA_SUCCESS) {
            init_reason_ = "cuvidCreateVideoParser failed";
            if (reason) *reason = init_reason_;
            return UCODEC_ERR_HW_FAILED;
        }
        return UCODEC_OK;
    }

    ~CuvidDirect() override {
        if (api_) {
            nv::CtxGuard guard(*api_, ctx_);
            /* the dma-buf exporter unregisters its CUDA-EGL resource:
             * do it while the session context is current */
#if defined(UCODEC_NV_DMABUF)
            dmabuf_.reset();
#endif
            if (parser_)
                api_->cuvid->cuvidDestroyVideoParser(parser_);
            if (decoder_)
                api_->cuvid->cuvidDestroyDecoder(decoder_);
            if (vidlock_) api_->cuvid->cuvidCtxLockDestroy(vidlock_);
        }
        if (api_ && ctx_) api_->cu->cuCtxDestroy(ctx_);
    }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        nv::CtxGuard guard(*api_, ctx_);
        err_pending_ = false;
        display_failed_ = false;
        seq_rejected_ = false;
        active_cb_ = &cb;

        if (vp9_shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;

        CUVIDSOURCEDATAPACKET pkt{};
        pkt.payload = data;
        pkt.payload_size = static_cast<unsigned long>(size);
        pkt.flags = CUVID_PKT_TIMESTAMP;
        pkt.timestamp = static_cast<unsigned long long>(pts);
        /* VP9 profile gate (TD-31): CUVIDEOFORMAT carries no VP9 profile
         * (the parser reports 4:2:0 for every VP9 stream), so the
         * driver's decoder silently produces nothing for Profile 1/3
         * (4:4:4) while every call answers OK - the shape never reaches
         * the sequence checkpoint and only the 64-call silent watchdog
         * would notice. The profile is the first three bits of the
         * uncompressed frame header; refuse out-of-face profiles here. */
        if (cfg_.codec == "vp9" && !vp9_profile_in_face(data, size)) {
            vp9_shape_unsupported_ = true; /* permanent stream verdict */
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        const CUresult parse_rc =
            api_->cuvid->cuvidParseVideoData(parser_, &pkt);
        if (dmabuf_failed_) {
            /* The sequence callback accepted the stream but the dma-buf
             * export (GBM/EGL/CUDA interop) could not be set up: a
             * device-path failure, not a stream-shape verdict. */
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        if (display_failed_) {
            /* A display callback could not deliver (map/copy failure);
             * keep its detailed reason instead of the generic parse
             * verdict below. */
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        if (seq_rejected_) {
            /* The sequence callback refused the stream shape; surface
             * the contract verdict instead of silently dropping packets
             * or blaming the driver. The parser answers success for
             * most codecs and CUDA_ERROR_* for some sequence refusals
             * (measured: AV1 4:4:4 on RTX 5090), so this check must come
             * before the generic parse-failure branch. */
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        if (parse_rc != CUDA_SUCCESS) {
            err_ = "cuvidParseVideoData failed";
            ULOG_DEBUG("cuvid-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        if (err_pending_) {
            err_ = "cuvidDecodePicture failed on this stream";
            ULOG_DEBUG("cuvid-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        return UCODEC_OK;
    }

    ucodec_status flush(const FrameCb& cb) override {
        /* the VP9 profile verdict is permanent for the session (TD-31) */
        if (vp9_shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        nv::CtxGuard guard(*api_, ctx_);
        err_pending_ = false;
        display_failed_ = false;
        seq_rejected_ = false;
        active_cb_ = &cb;
        CUVIDSOURCEDATAPACKET pkt{};
        pkt.flags = CUVID_PKT_ENDOFSTREAM;
        if (api_->cuvid->cuvidParseVideoData(parser_, &pkt) != CUDA_SUCCESS) {
            err_ = "cuvidParseVideoData(EOF) failed";
            ULOG_DEBUG("cuvid-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        if (dmabuf_failed_) return UCODEC_ERR_HW_FAILED;
        if (display_failed_) return UCODEC_ERR_HW_FAILED;
        if (seq_rejected_) return UCODEC_ERR_UNSUPPORTED;
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_NVDEC; }
    const char* engine_id() const override { return "cuvid"; }
    const std::string& last_error() const override { return err_; }

private:
    /* VP9 profile is the first three bits of the uncompressed frame
     * header: frame marker (2), profile_low, profile_high, plus the
     * reserved bit when the profile reads 3. Profiles 0 (8-bit) and 2
     * (10-bit) are the 4:2:0 faces the driver decodes; 1/3 (4:4:4)
     * produce no picture at all. Malformed framing/headers are not a
     * verdict - the parser owns them. */
    bool vp9_profile_in_face(const uint8_t* data, int size) {
        std::vector<parse::Vp9Subframe> frames;
        if (parse::split_vp9_frames(data, size, &frames) <= 0 ||
            frames.empty())
            return true;
        const parse::Vp9Subframe& f0 = frames[0];
        parse::BitReader rb(data + f0.offset, f0.size);
        if (rb.u(2) != 2) return true; /* frame_marker mismatch */
        const int profile_low = static_cast<int>(rb.u1());
        const int profile_high = static_cast<int>(rb.u1());
        const int profile = (profile_high << 1) | profile_low;
        if (profile == 3) (void)rb.u1(); /* reserved_zero_bit */
        if (rb.overread()) return true;
        if (profile == 0 || profile == 2) return true;
        err_ = "cuvid direct: VP9 profile " + std::to_string(profile) +
               " outside the 4:2:0 8/10-bit output contract";
        return false;
    }

    /* ---- parser callbacks (static, CUDAAPI) ------------------------ */

    static int CUDAAPI seq_cb(void* user, CUVIDEOFORMAT* fmt) {
        auto* p = static_cast<ParserCtx*>(user);
        /* Return > 1: overrides the parser DPB to the decoder's surface
         * count (cuviddec.c shape) - CurrPicIdx must stay in range. */
        return p->self->on_sequence(fmt);
    }

    static int CUDAAPI decode_cb(void* user, CUVIDPICPARAMS* pic) {
        auto* p = static_cast<ParserCtx*>(user);
        return p->self->on_decode(pic) ? 1 : 0;
    }

    static int CUDAAPI display_cb(void* user, CUVIDPARSERDISPINFO* disp) {
        auto* p = static_cast<ParserCtx*>(user);
        return p->self->on_display(disp) ? 1 : 0;
    }

    /* ---- callback bodies ------------------------------------------- */

    int on_sequence(const CUVIDEOFORMAT* fmt) {
        if (decoder_) return 1; /* already sized; format changes are
                                   beyond the fleet's shapes */
        /* E5d completion: 4:2:0 at 8 or 10 bits. P016 is the driver's
         * 16-bit semi-planar output (10-bit samples in the high bits -
         * the same layout VAAPI exports as P010); 12-bit and non-420
         * chroma stay outside the public face. */
        const int bpp = 8 + fmt->bit_depth_luma_minus8;
        if (fmt->chroma_format != cudaVideoChromaFormat_420 ||
            (bpp != 8 && bpp != 10)) {
            err_ = "cuvid direct: only 4:2:0 8/10-bit is in the output "
                   "contract (honest refusal)";
            ULOG_WARN("cuvid-direct: %s (chroma %d, depth %d)",
                      err_.c_str(), (int)fmt->chroma_format, bpp);
            seq_rejected_ = true;
            return 0;
        }
        bpp_ = bpp;
        /* Creation recipe = the libavcodec wrapper's proven shape
         * (cuviddec.c n6.1): dedicated video engines, surfaces =
         * minimum + 3, explicit display/target rects. */
        CUVIDDECODECREATEINFO di{};
        di.ulWidth = fmt->coded_width;
        di.ulHeight = fmt->coded_height;
        di.ulNumDecodeSurfaces = fmt->min_num_decode_surfaces + 3;
        di.CodecType = fmt->codec;
        di.ChromaFormat = fmt->chroma_format;
        di.ulCreationFlags = cudaVideoCreate_PreferCUVID;
        di.bitDepthMinus8 = fmt->bit_depth_luma_minus8;
        di.display_area.left = fmt->display_area.left;
        di.display_area.top = fmt->display_area.top;
        di.display_area.right = fmt->display_area.right;
        di.display_area.bottom = fmt->display_area.bottom;
        di.OutputFormat = bpp_ > 8 ? cudaVideoSurfaceFormat_P016
                                   : cudaVideoSurfaceFormat_NV12;
        di.DeinterlaceMode = cudaVideoDeinterlaceMode_Weave;
        di.ulTargetWidth = (fmt->coded_width + 1) & ~1;
        di.ulTargetHeight = (fmt->coded_height + 1) & ~1;
        di.ulNumOutputSurfaces = 2;
        di.vidLock = vidlock_;
        di.target_rect.left = 0;
        di.target_rect.top = 0;
        di.target_rect.right = static_cast<short>(di.ulTargetWidth);
        di.target_rect.bottom = static_cast<short>(di.ulTargetHeight);
        if (api_->cuvid->cuvidCreateDecoder(&decoder_, &di) != CUDA_SUCCESS) {
            err_ = "cuvidCreateDecoder failed";
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            seq_rejected_ = true;
            return 0;
        }
        coded_w_ = static_cast<int>(di.ulTargetWidth);
        coded_h_ = static_cast<int>(di.ulTargetHeight);
        /* Deliver display dimensions (the wrapper's contract): the
         * mapped surface spans the coded size, but consumers see the
         * display crop - e.g. 640x360 streams decode on a 640x368
         * coded grid and must not surface the padding rows. */
        disp_w_ = fmt->display_area.right - fmt->display_area.left;
        disp_h_ = fmt->display_area.bottom - fmt->display_area.top;
        if (disp_w_ <= 0 || disp_h_ <= 0) {
            disp_w_ = coded_w_;
            disp_h_ = coded_h_;
        }
        if (cfg_.output == UCODEC_OUTPUT_DMABUF) {
#if defined(UCODEC_NV_DMABUF)
            /* The export needs the coded size; the display crop rides on
             * top of it exactly as the RAM path delivers it. */
            dmabuf_ = std::make_unique<nv::DmabufExporter>();
            std::string why;
            if (!dmabuf_->init(api_->cu, coded_w_, coded_h_, bpp_, &why)) {
                err_ = why.empty() ? "nvdec dmabuf export init failed" : why;
                ULOG_WARN("cuvid-direct: %s", err_.c_str());
                dmabuf_.reset();
                dmabuf_failed_ = true;
                return 0;
            }
#else
            err_ = "nvdec dmabuf export not built (EGL/gbm missing at "
                   "configure time)";
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            dmabuf_failed_ = true;
            return 0;
#endif
        }
        return static_cast<int>(di.ulNumDecodeSurfaces);
    }

    bool on_decode(CUVIDPICPARAMS* pic) {
        if (!decoder_ || !pic) return true; /* parser buffers pre-seq */
        const CUresult r = api_->cuvid->cuvidDecodePicture(decoder_, pic);
        if (r != CUDA_SUCCESS) {
            ULOG_DEBUG("cuvid-direct: DecodePicture idx=%d %s", pic->CurrPicIdx,
                       nv::cu_err(r).c_str());
            err_pending_ = true; /* surfaced as HW_FAILED after parse */
        }
        return true;
    }

    bool on_display(const CUVIDPARSERDISPINFO* disp) {
        if (!disp) return true; /* EOF notice: nothing to deliver */
        if (!active_cb_) return true;
        const bool want_dmabuf = cfg_.output == UCODEC_OUTPUT_DMABUF;
        if (want_dmabuf ? !active_cb_->dmabuf : !active_cb_->ram) return true;

        CUVIDPROCPARAMS pp{};
        pp.progressive_frame = disp->progressive_frame;
        pp.top_field_first = disp->top_field_first;
        pp.second_field = 0;
        unsigned long long dev = 0;
        unsigned pitch = 0;
        const CUresult mr = api_->cuvid->cuvidMapVideoFrame(
            decoder_, disp->picture_index, &dev, &pitch, &pp);
        if (mr != CUDA_SUCCESS) {
            err_ = "cuvidMapVideoFrame: " + nv::cu_err(mr);
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            display_failed_ = true;
            return false;
        }
        if (want_dmabuf) {
#if defined(UCODEC_NV_DMABUF)
            if (!dmabuf_) {
                err_ = "nvdec dmabuf export was not initialized";
                api_->cuvid->cuvidUnmapVideoFrame(decoder_, dev);
                display_failed_ = true;
                return false;
            }
            ucodec_dmabuf_frame out{};
            std::string why;
            /* GPU-side copy into the linear GBM/EGL dma-buf: no host
             * download on this branch (DESIGN section 4 invariant). */
            const bool copied = dmabuf_->copy_frame(
                dev, pitch, disp_w_, disp_h_,
                static_cast<int64_t>(disp->timestamp), &out, &why);
            api_->cuvid->cuvidUnmapVideoFrame(decoder_, dev);
            if (!copied) {
                err_ = why.empty() ? "nvdec dmabuf copy failed" : why;
                ULOG_WARN("cuvid-direct: %s", err_.c_str());
                display_failed_ = true;
                return false;
            }
            active_cb_->dmabuf(&out, active_cb_->user);
            dmabuf_->release_frame();
            return true;
#else
            api_->cuvid->cuvidUnmapVideoFrame(decoder_, dev);
            err_ = "nvdec dmabuf export not built";
            display_failed_ = true;
            return false;
#endif
        }
        /* One contiguous staging buffer, views into it - the download is
         * a single DtoH, no per-plane copy. The view dies with the next
         * decode call (library contract, same shape as the wrapper). */
        const size_t need = static_cast<size_t>(pitch) * coded_h_ * 3 / 2;
        if (staging_.size() < need) staging_.resize(need);
        const CUresult r = api_->cu->cuMemcpyDtoH(staging_.data(), dev, need);
        api_->cuvid->cuvidUnmapVideoFrame(decoder_, dev);
        if (r != CUDA_SUCCESS) {
            err_ = "cuMemcpyDtoH: " + nv::cu_err(r);
            ULOG_WARN("cuvid-direct: %s", err_.c_str());
            display_failed_ = true;
            return false;
        }

        ucodec_frame out{};
        out.data[0] = staging_.data();
        out.linesize[0] = static_cast<int>(pitch);
        out.data[1] = staging_.data() + static_cast<size_t>(pitch) * coded_h_;
        out.linesize[1] = static_cast<int>(pitch);
        out.format = bpp_ > 8 ? UCODEC_FMT_P010 : UCODEC_FMT_NV12;
        out.width = disp_w_;
        out.height = disp_h_;
        /* PTS (P0-3a): disp->timestamp is the parser's per-picture
         * timestamp and it survives the DPB reorder - measured on
         * 580.173.02 / P600 with x265+x264 bframes=3: display callbacks
         * arrive in display order carrying 0..N-1 while packets are fed
         * in decode order (disp->timestamp == the picture's packet PTS).
         * Do NOT map CurrPicIdx at decode time instead: the parser
         * decodes an AU one packet late (the callback fires while the
         * next AU is being parsed), so a decode-time map labels every
         * picture with its successor's PTS. */
        out.pts = static_cast<int64_t>(disp->timestamp);
        active_cb_->ram(&out, active_cb_->user);
        return true;
    }

    DecConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    const nv::Api* api_ = nullptr;
    std::string load_reason_;
    std::string init_reason_;
    CUcontext ctx_ = nullptr;
    CUvideoctxlock vidlock_ = nullptr;
    CUvideoparser parser_ = nullptr;
    CUvideodecoder decoder_ = nullptr;
    ParserCtx pctx_{this};
    const FrameCb* active_cb_ = nullptr;
    int coded_w_ = 0, coded_h_ = 0;
    int disp_w_ = 0, disp_h_ = 0;
    int bpp_ = 8; /* sequence depth: 8 (NV12) or 10 (P016 -> P010 face) */
    std::vector<uint8_t> staging_;
    /* P1-9 dma-buf output: GPU-side copy into a linear GBM/EGL buffer.
     * Only one of the two delivery faces is active per session. */
#if defined(UCODEC_NV_DMABUF)
    std::unique_ptr<nv::DmabufExporter> dmabuf_;
#endif
    bool err_pending_ = false;
    bool display_failed_ = false; /* on_display could not deliver */
    bool seq_rejected_ = false; /* sequence callback refused the stream */
    /* dma-buf export setup failed after the stream shape was accepted:
     * a device-path failure (HW_FAILED), never a shape verdict. */
    bool dmabuf_failed_ = false;
    /* VP9 P1/P3 verdict is permanent for the session (TD-31) */
    bool vp9_shape_unsupported_ = false;
    std::string err_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_nvdec_decoder(const DecConfig& cfg,
                                                   std::string* reason) {
    if (cfg.output == UCODEC_OUTPUT_DMABUF) {
#if defined(UCODEC_NV_DMABUF)
        /* Desktop NVIDIA has no CUDA dma-buf export: the session needs
         * the EGL device/GBM backend (see nv_dmabuf.h) and answers
         * NO_DEVICE-style HW failure with the recorded reason when the
         * machine cannot provide it. */
        std::string why;
        if (!nv::dmabuf_export_available(&why)) {
            if (reason)
                *reason = "nvdec dmabuf output unavailable: " +
                          (why.empty() ? std::string("unknown cause") : why);
            return nullptr;
        }
#else
        if (reason)
            *reason = "nvdec dmabuf output not built (EGL/gbm missing at "
                      "configure time)";
        return nullptr;
#endif
    }
    auto dec = std::make_unique<CuvidDirect>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
