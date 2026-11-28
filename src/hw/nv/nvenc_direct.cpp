// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct NVENC engine (E1, DESIGN-ENGINES.md section 5): nvEncodeAPI
 * called through the driver-shipped libnvidia-encode, CUDA context
 * dlopen'd from libcuda. Fills the "nvenc" chain slot; validated by the
 * NVENC -> NVDEC round-trip and pts-order tests in test_nvenc.cpp. The
 * libavcodec wrapper (and its bit-exact comparison) was removed in
 * 0.3.0.
 *
 * Pipeline model = the libavcodec wrapper's proven sync-mode shape
 * (source-verified against FFmpeg n6.1 nvenc.c): EncodePicture submits
 * and returns NV_ENC_ERR_NEED_MORE_INPUT while the driver pipeline
 * holds pictures, NV_ENC_SUCCESS once everything submitted so far has a
 * finished bitstream. SUCCESS moves every pending surface into the
 * ready queue (decode-order-completed inside the driver); the drain
 * pops the ready queue front and locks it with doNotWait=0 - locks
 * only ever touch finished bitstreams, so B-frames never deadlock and
 * no completion events are needed (async mode was tried first: the
 * driver rejects it with "invalid param" here, and the wrapper itself
 * runs enableEncodeAsync=0). Delivery order = submission (display)
 * order; dts = the submitted-pts FIFO dequeued per output minus
 * (frameIntervalP-1) frame steps, the same arithmetic the wrapper's
 * time_base=1/fps session produces.
 *
 * P1-2 bitrate retarget: nvEncReconfigureEncoder updates rcParams in
 * place (reInitEncoder=0, no forced IDR); the submission FIFO and the
 * dts arithmetic stay untouched.
 *
 * P1-5e 10-bit: HEVC uses NV_ENC_HEVC_PROFILE_MAIN10_GUID +
 * pixelBitDepthMinus8=2, AV1 uses the Main profile GUID with
 * input/pixelBitDepthMinus8=2. Input buffers are
 * NV_ENC_BUFFER_FORMAT_YUV420_10BIT - semi-planar 16-bit samples with
 * the 10 significant bits in the MSBs (the nvEncodeAPI.h comment, i.e.
 * the P010 layout): P010 passes through, YUV420P10 is shifted left 6
 * and interleaved. NV_ENC_CAPS_SUPPORT_10BIT_ENCODE gates the shape
 * (P600: hevc=1, h264=0, no AV1 encoder); a GPU without the capability
 * refuses at create. */
#include "../../encode/encoder_impl.h"

#include "../../common/codec_table.h"
#include "../../common/uc_log.h"
#include "nv_dl.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <vector>

namespace ucodec {

namespace {

const GUID* encode_guid_for(const std::string& codec) {
    if (codec == "h264") return &NV_ENC_CODEC_H264_GUID;
    if (codec == "hevc") return &NV_ENC_CODEC_HEVC_GUID;
    if (codec == "av1") return &NV_ENC_CODEC_AV1_GUID;
    return nullptr; /* vp9: no NVENC encoder in the SDK (12.1 header) */
}

class NvencDirect final : public IEncoderImpl {
public:
    explicit NvencDirect(const EncConfig& cfg)
        : cfg_(cfg), bitrate_(cfg.bitrate) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        /* P1-5e: 10-bit is a session contract like the software engines'.
         * NVENC serves it for HEVC (Main 10) and AV1 (Main has a 10-bit
         * arm); h264 10-bit is outside the public contract and vp9 has
         * no NVENC encoder at all. The driver's per-GUID capability bit
         * decides whether this GPU actually has a 10-bit encoder. */
        if (cfg_.bit_depth == 10 && cfg_.codec != "hevc" &&
            cfg_.codec != "av1") {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "nvenc has no 10-bit " + cfg_.codec + " encoder");
        }
        const GUID* guid = encode_guid_for(cfg_.codec);
        if (!guid) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "no nvenc encoder for " + cfg_.codec);
        }
        api_ = nv::api(&load_reason_);
        if (!api_) {
            return fail(reason, UCODEC_ERR_HW_FAILED, load_reason_);
        }

        ctx_ = nv::make_context(*api_, &init_reason_);
        if (!ctx_) return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
        nv::CtxGuard guard(*api_, ctx_);

        funcs_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        NVENCSTATUS st = api_->NvEncodeAPICreateInstance(&funcs_);
        if (st != NV_ENC_SUCCESS) {
            init_reason_ = "NvEncodeAPICreateInstance: " + nv::nv_enc_err(st);
            return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
        }

        /* P1-6: the linked SDK (ffnvcodec 12.1) has no HDR10 mastering/
         * CLL fields in the VUI structs, so a description asking for
         * those groups is refused as a whole (SDR triples ride VUI). */
        if (cfg_.has_color && (cfg_.color.mastering_display_present ||
                               cfg_.color.content_light_level_present)) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "linked NVENC SDK has no HDR10 mastering/CLL fields");
        }
        return open_encoder(reason);
    }

    /* Opens the driver session and its buffer pool with the current
     * config: the init path, and the P1-6 colour-info reopen before the
     * first picture. */
    ucodec_status open_encoder(std::string* reason) {
        const GUID* guid = encode_guid_for(cfg_.codec);
        NVENCSTATUS st = NV_ENC_SUCCESS;
        nv::CtxGuard guard(*api_, ctx_);
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp{};
        sp.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        sp.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        sp.device = ctx_;
        sp.apiVersion = NVENCAPI_VERSION;
        st = funcs_.nvEncOpenEncodeSessionEx(&sp, &encoder_);
        if (st != NV_ENC_SUCCESS) {
            init_reason_ = "nvEncOpenEncodeSessionEx: " + nv::nv_enc_err(st);
            return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
        }

        /* Codec presence, straight from the driver (the probe bit gated
         * us; this guards per-generation support honestly). */
        uint32_t guid_count = 0;
        if (funcs_.nvEncGetEncodeGUIDCount(encoder_, &guid_count) ==
            NV_ENC_SUCCESS) {
            std::vector<GUID> guids(guid_count);
            uint32_t got = 0;
            if (funcs_.nvEncGetEncodeGUIDs(encoder_, guids.data(), guid_count,
                                           &got) == NV_ENC_SUCCESS) {
                bool found = false;
                for (uint32_t i = 0; i < got; ++i)
                    if (std::memcmp(&guids[i], guid, sizeof(GUID)) == 0)
                        found = true;
                if (!found) {
                    init_reason_ = "gpu has no " + cfg_.codec + " nvenc encoder";
                    return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
                }
            }
        }

        /* P1-5e: the 10-bit input/output format is a per-GUID driver
         * capability, not a header constant - a GPU without one refuses
         * the shape honestly instead of failing later inside the
         * pipeline. */
        if (cfg_.bit_depth == 10) {
            NV_ENC_CAPS_PARAM cp{};
            cp.version = NV_ENC_CAPS_PARAM_VER;
            cp.capsToQuery = NV_ENC_CAPS_SUPPORT_10BIT_ENCODE;
            int supported = 0;
            st = funcs_.nvEncGetEncodeCaps(encoder_, *guid, &cp, &supported);
            if (st != NV_ENC_SUCCESS || supported == 0) {
                init_reason_ = std::string("gpu has no 10-bit ") +
                               cfg_.codec + " nvenc encoder";
                return fail(reason, UCODEC_ERR_UNSUPPORTED, init_reason_);
            }
        }

        if (build_config(guid) != UCODEC_OK) {
            return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
        }
        if ((st = funcs_.nvEncInitializeEncoder(encoder_, &init_params_)) !=
            NV_ENC_SUCCESS) {
            init_reason_ = "nvEncInitializeEncoder: " + nv::nv_enc_err(st);
            return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
        }

        /* Ring depth: the driver pipeline can hold (bf+1) pictures
         * before the first SUCCESS, so the wrapper-style pool needs
         * in-flight + margin (the wrapper itself sizes
         * FFMAX(4, frameIntervalP * 2 * 2) = 16 for bf=3). */
        const int bf = desc_->nvenc_recording_bf;
        ring_.resize(static_cast<size_t>(8 + 2 * bf));
        for (size_t i = 0; i < ring_.size(); ++i) {
            NV_ENC_CREATE_INPUT_BUFFER ib{};
            ib.version = NV_ENC_CREATE_INPUT_BUFFER_VER;
            ib.width = static_cast<uint32_t>(cfg_.width);
            ib.height = static_cast<uint32_t>(cfg_.height);
            ib.bufferFmt = input_buffer_fmt();
            if ((st = funcs_.nvEncCreateInputBuffer(encoder_, &ib)) !=
                NV_ENC_SUCCESS) {
                init_reason_ = "nvEncCreateInputBuffer: " + nv::nv_enc_err(st);
                return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
            }
            ring_[i].input = ib.inputBuffer;

            NV_ENC_CREATE_BITSTREAM_BUFFER bb{};
            bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
            if ((st = funcs_.nvEncCreateBitstreamBuffer(encoder_, &bb)) !=
                NV_ENC_SUCCESS) {
                init_reason_ = "nvEncCreateBitstreamBuffer: " +
                               nv::nv_enc_err(st);
                return fail(reason, UCODEC_ERR_HW_FAILED, init_reason_);
            }
            ring_[i].bitstream = bb.bitstreamBuffer;
        }
        return UCODEC_OK;
    }

    ~NvencDirect() override {
        close_encoder();
        if (api_ && ctx_) api_->cu->cuCtxDestroy(ctx_);
    }

    void close_encoder() {
        if (!api_ || !encoder_) return;
        nv::CtxGuard guard(*api_, ctx_);
        /* NVENC contract (nvEncodeAPI.h, NvEncDestroyEncoder): flush
         * the encoder before freeing any resources. The runtime fallback
         * tears a live session down mid-stream, so pictures may still be
         * in flight; without EOS the driver is asked to free bitstreams
         * that it is still writing (measured: SEGV inside libnvcuvid at
         * nvEncDestroyEncoder on RTX 5090 under ASan). Outputs are
         * dropped - the stream resumes at a key picture on the fresh
         * session. A failed session may never complete; the teardown is
         * best effort and proceeds either way. */
        if (!pending_.empty()) {
            NV_ENC_PIC_PARAMS eos{};
            eos.version = NV_ENC_PIC_PARAMS_VER;
            eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
            funcs_.nvEncEncodePicture(encoder_, &eos);
            while (!pending_.empty()) {
                ready_.push_back(pending_.front());
                pending_.pop_front();
            }
            drain(nullptr, nullptr);
        }
        for (const Slot& s : ring_) {
            if (s.bitstream)
                funcs_.nvEncDestroyBitstreamBuffer(encoder_, s.bitstream);
            if (s.input) funcs_.nvEncDestroyInputBuffer(encoder_, s.input);
        }
        funcs_.nvEncDestroyEncoder(encoder_);
        encoder_ = nullptr;
        ring_.clear();
        pending_.clear();
        ready_.clear();
        submit_pts_.clear();
    }

    /* P1-6: the VUI is baked into the SPS at session init; rebuild the
     * driver session with the new description. The public layer refuses
     * the call after the first picture, so nothing is buffered or
     * delivered yet; queued keyframe requests survive in this object. */
    ucodec_status set_color_info(const ucodec_color_info& info) override {
        if (info.mastering_display_present ||
            info.content_light_level_present) {
            err_ = "linked NVENC SDK has no HDR10 mastering/CLL fields";
            return UCODEC_ERR_UNSUPPORTED;
        }
        close_encoder();
        cfg_.has_color = true;
        cfg_.color = info;
        std::string reason;
        const ucodec_status st = open_encoder(&reason);
        if (st != UCODEC_OK) {
            err_ = reason;
            return st;
        }
        return UCODEC_OK;
    }

    bool accepts_format(int fmt) const override {
        if (cfg_.bit_depth == 10) /* P1-5e: P010 / planar 16-bit input */
            return fmt == UCODEC_FMT_P010 || fmt == UCODEC_FMT_YUV420P10;
        return fmt == UCODEC_FMT_NV12 || fmt == UCODEC_FMT_YUV420P;
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (!accepts_format(frame->format)) {
            err_ = "nvenc encoder does not accept input format";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width % 2 || cfg_.height % 2) {
            err_ = "nvenc encoder requires even dimensions (4:2:0)";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.bit_depth == 10 &&
            (!frame->data[1] ||
             (frame->format == UCODEC_FMT_YUV420P10 && !frame->data[2]))) {
            err_ = "10-bit nvenc input needs all planes";
            return UCODEC_ERR_INVALID_ARG;
        }

        nv::CtxGuard guard(*api_, ctx_);

        /* Slot for this submission: the ring is sized above the driver's
         * in-flight depth, so a free slot always exists once the ring
         * has been drained; guard anyway with an honest error. */
        unsigned idx = next_free_slot();
        if (idx == kNoSlot) {
            err_ = "input ring exhausted (pipeline deeper than the pool)";
            ULOG_WARN("nvenc-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }

        NV_ENC_LOCK_INPUT_BUFFER lb{};
        lb.version = NV_ENC_LOCK_INPUT_BUFFER_VER;
        lb.inputBuffer = ring_[idx].input;
        NVENCSTATUS st = funcs_.nvEncLockInputBuffer(encoder_, &lb);
        if (st != NV_ENC_SUCCESS) {
            err_ = "nvEncLockInputBuffer: " + nv::nv_enc_err(st);
            ULOG_DEBUG("nvenc-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        if (cfg_.bit_depth == 10)
            copy_to_p010(frame, lb.bufferDataPtr, lb.pitch);
        else
            copy_to_nv12(frame, lb.bufferDataPtr, lb.pitch);
        funcs_.nvEncUnlockInputBuffer(encoder_, lb.inputBuffer);

        NV_ENC_PIC_PARAMS pic{};
        pic.version = NV_ENC_PIC_PARAMS_VER;
        pic.inputWidth = static_cast<uint32_t>(cfg_.width);
        pic.inputHeight = static_cast<uint32_t>(cfg_.height);
        pic.inputPitch = lb.pitch;
        pic.inputBuffer = ring_[idx].input;
        pic.outputBitstream = ring_[idx].bitstream;
        pic.bufferFmt = input_buffer_fmt();
        pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pic.inputTimeStamp = static_cast<uint64_t>(frame->pts);
        /* P1-1: NV_ENC_PIC_FLAG_FORCEIDR (nvEncodeAPI.h) applies to this
         * submission. The dts arithmetic below is unchanged - the IDR
         * only changes what is coded, not the submission-order FIFO. */
        const bool force_idr = pending_keyframes_ != 0;
        if (force_idr) pic.encodePicFlags |= NV_ENC_PIC_FLAG_FORCEIDR;
        st = funcs_.nvEncEncodePicture(encoder_, &pic);
        if (st != NV_ENC_SUCCESS && st != NV_ENC_ERR_NEED_MORE_INPUT) {
            err_ = "nvEncEncodePicture: " + nv::nv_enc_err(st);
            ULOG_DEBUG("nvenc-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        if (force_idr) --pending_keyframes_;
        submit_pts_.push_back(frame->pts);
        ring_[idx].pending = true;
        pending_.push_back(idx);
        if (st == NV_ENC_SUCCESS) {
            /* Driver pipeline drained: every pending surface now holds a
             * finished bitstream (wrapper semantics). */
            while (!pending_.empty()) {
                ready_.push_back(pending_.front());
                pending_.pop_front();
            }
        }
        return drain(cb, user);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        nv::CtxGuard guard(*api_, ctx_);
        /* EOS via EncodePicture (SDK 12.1 has no nvEncFlush member);
         * pending pictures complete at EOS. */
        NV_ENC_PIC_PARAMS eos{};
        eos.version = NV_ENC_PIC_PARAMS_VER;
        eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
        NVENCSTATUS st = funcs_.nvEncEncodePicture(encoder_, &eos);
        if (st != NV_ENC_SUCCESS && st != NV_ENC_ERR_NEED_MORE_INPUT) {
            err_ = "nvEncEncodePicture(EOS): " + nv::nv_enc_err(st);
            ULOG_DEBUG("nvenc-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        while (!pending_.empty()) {
            ready_.push_back(pending_.front());
            pending_.pop_front();
        }
        return drain(cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_NVENC; }
    const char* engine_id() const override { return "nvenc"; }
    const std::string& last_error() const override { return err_; }

    ucodec_status request_keyframe() override {
        ++pending_keyframes_;
        return UCODEC_OK;
    }

    /* P1-2: nvEncReconfigureEncoder applies new rate-control fields
     * without re-initializing the session (no IDR, no pipeline reset;
     * the submission-order dts FIFO is untouched). The VBV size follows
     * the same shape build_config opened with: one frame at CBR, two
     * seconds of target at VBR. */
    ucodec_status set_bitrate(int64_t bps) override {
        if (bps == bitrate_) return UCODEC_OK;
        if (!encoder_)
            return fail(nullptr, UCODEC_ERR_HW_FAILED,
                        "nvenc session is not open");
        const uint32_t old_average = enc_cfg_.rcParams.averageBitRate;
        const uint32_t old_vbv = enc_cfg_.rcParams.vbvBufferSize;
        enc_cfg_.rcParams.averageBitRate = static_cast<uint32_t>(bps);
        enc_cfg_.rcParams.vbvBufferSize = cfg_.low_latency
            ? static_cast<uint32_t>(std::max<int64_t>(bps / cfg_.fps, 1))
            : static_cast<uint32_t>(2 * bps);

        nv::CtxGuard guard(*api_, ctx_);
        NV_ENC_RECONFIGURE_PARAMS rp{};
        rp.version = NV_ENC_RECONFIGURE_PARAMS_VER;
        rp.reInitEncodeParams = init_params_;
        rp.reInitEncodeParams.encodeConfig = &enc_cfg_;
        rp.resetEncoder = 0;
        rp.forceIDR = 0;
        const NVENCSTATUS st =
            funcs_.nvEncReconfigureEncoder(encoder_, &rp);
        if (st != NV_ENC_SUCCESS) {
            enc_cfg_.rcParams.averageBitRate = old_average;
            enc_cfg_.rcParams.vbvBufferSize = old_vbv;
            return fail(nullptr, UCODEC_ERR_HW_FAILED,
                        "nvEncReconfigureEncoder: " + nv::nv_enc_err(st));
        }
        bitrate_ = bps;
        return UCODEC_OK;
    }

private:
    static constexpr unsigned kNoSlot = 0xffffffffu;

    struct Slot {
        void* input = nullptr;
        void* bitstream = nullptr;
        bool pending = false;
    };

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("nvenc-direct: %s", msg.c_str());
        return st;
    }

    /* Replicates the effective config the libavcodec wrapper produces
     * for our two session shapes (cross-validation target):
     *   low_latency: preset p1 + tuning ultra-low-latency, CBR, one-
     *     frame VBV (rc_buffer_size = bitrate/fps bytes, as the wrapper
     *     sees it), bf=0, delay 0, GOP = fps*2.
     *   recording: preset p4 (the wrapper's default when we set no
     *     preset), GOP = fps*10, B-frames per the codec row. */
    /* P1-6: the H.264 and HEVC VUI carry the same video-signal-type
     * block; the NVENC enums use the H.273 code points verbatim. */
    static void apply_vui(NV_ENC_CONFIG_HEVC_VUI_PARAMETERS& vui,
                          const ucodec_color_info& c) {
        vui.videoSignalTypePresentFlag = 1;
        vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag = static_cast<uint32_t>(c.range);
        vui.colourDescriptionPresentFlag = 1;
        vui.colourPrimaries =
            static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(c.primaries);
        vui.transferCharacteristics =
            static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(c.transfer);
        vui.colourMatrix = static_cast<NV_ENC_VUI_MATRIX_COEFFS>(c.matrix);
    }

    ucodec_status build_config(const GUID* guid) {
        NV_ENC_CONFIG& cfg = enc_cfg_;
        cfg = {};
        cfg.version = NV_ENC_CONFIG_VER;

        init_params_.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init_params_.encodeGUID = *guid;
        init_params_.encodeWidth = init_params_.darWidth =
            static_cast<uint32_t>(cfg_.width);
        init_params_.encodeHeight = init_params_.darHeight =
            static_cast<uint32_t>(cfg_.height);
        init_params_.frameRateNum = static_cast<uint32_t>(cfg_.fps);
        init_params_.frameRateDen = 1;
        init_params_.enableEncodeAsync = 0; /* wrapper shape, n6.1 source */
        init_params_.enablePTD = 1;

        if (cfg_.low_latency) {
            init_params_.presetGUID = NV_ENC_PRESET_P1_GUID;
            init_params_.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
            NV_ENC_PRESET_CONFIG pc{};
            pc.version = NV_ENC_PRESET_CONFIG_VER;
            pc.presetCfg.version = NV_ENC_CONFIG_VER; /* driver checks it */
            NVENCSTATUS st = funcs_.nvEncGetEncodePresetConfigEx(
                encoder_, *guid, NV_ENC_PRESET_P1_GUID,
                NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc);
            if (st != NV_ENC_SUCCESS) {
                init_reason_ = "nvEncGetEncodePresetConfigEx(p1,ull): " +
                               nv::nv_enc_err(st);
                return UCODEC_ERR_HW_FAILED;
            }
            cfg = pc.presetCfg;
            /* Keep the preset's own profile (Pascal ULL presets come
             * back Main; the wrapper never overrides it and the
             * cross-validation gate is bit-exact). */
            cfg.gopLength = static_cast<uint32_t>(cfg_.fps * 2);
            cfg.frameIntervalP = 1;
            cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
            cfg.rcParams.zeroReorderDelay = 1;
            cfg.rcParams.enableLookahead = 0;
            cfg.rcParams.lookaheadDepth = 0;
        } else {
            /* Wrapper defaults (n6.1 option table): preset P4, tuning
             * HIGH_QUALITY, profile MAIN. P4+UNDEFINED is refused by
             * the driver - the wrapper never asks for it. */
            init_params_.presetGUID = NV_ENC_PRESET_P4_GUID;
            init_params_.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
            NV_ENC_PRESET_CONFIG pc{};
            pc.version = NV_ENC_PRESET_CONFIG_VER;
            pc.presetCfg.version = NV_ENC_CONFIG_VER; /* driver checks it */
            NVENCSTATUS st = funcs_.nvEncGetEncodePresetConfigEx(
                encoder_, *guid, NV_ENC_PRESET_P4_GUID,
                NV_ENC_TUNING_INFO_HIGH_QUALITY, &pc);
            if (st != NV_ENC_SUCCESS) {
                init_reason_ = "nvEncGetEncodePresetConfigEx(p4): " +
                               nv::nv_enc_err(st);
                return UCODEC_ERR_HW_FAILED;
            }
            cfg = pc.presetCfg;
            cfg.gopLength = static_cast<uint32_t>(cfg_.fps * 10);
            cfg.frameIntervalP =
                1 + (desc_ ? desc_->nvenc_recording_bf : 0);
        }
        /* RC mapping = the wrapper's, verbatim (n6.1 nvenc.c
         * nvenc_setup_rate_control): multiPass forced DISABLED;
         * maxBitRate/vbvInitialDelay stay at the preset values (the
         * wrapper never overrides them for our shapes); vbvBufferSize
         * comes from rc_buffer_size verbatim - libavcodec BYTES into
         * the driver's bits field, which is what the wrapper actually
         * sends. */
        cfg.rcParams.version = NV_ENC_RC_PARAMS_VER;
        cfg.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
        cfg.rcParams.averageBitRate = static_cast<uint32_t>(bitrate_);
        if (cfg_.low_latency) {
            /* rc=cbr + rc_buffer_size = bitrate/fps bytes. */
            cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
            cfg.rcParams.vbvBufferSize = static_cast<uint32_t>(
                std::max<int64_t>(bitrate_ / cfg_.fps, 1));
        } else {
            /* No rc options on the recording shape: the wrapper falls
             * to default VBR + set_vbr()'s initial-QP hints (qmin/qmax
             * unset: P=26, I=26*0.71+0.5, B=26*1.25+0.5), and no
             * rc_buffer_size -> vbv = 2 * averageBitRate. */
            cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
            cfg.rcParams.enableInitialRCQP = 1;
            cfg.rcParams.initialRCQP.qpInterP = 26;
            cfg.rcParams.initialRCQP.qpIntra =
                static_cast<uint32_t>(26 * 0.71 + 0.5);
            cfg.rcParams.initialRCQP.qpInterB =
                static_cast<uint32_t>(26 * 1.25 + 0.5);
            cfg.rcParams.vbvBufferSize =
                static_cast<uint32_t>(2 * bitrate_);
        }

        /* Wrapper dressing (n6.1 nvenc.c): codec profile forced to
         * Main (Main 10 with a 10-bit session, P1-5e), SPS/PPS repeated
         * per IDR, IDR period = GOP, HRD buffering-period SEI on CBR,
         * picture-timing SEI always. Presentation-level settings - the
         * cross-validation gate is bit-exact against them, and they are
         * sane for our consumers (mid-stream joins, muxer timing). */
        if (cfg_.codec == "h264") {
            NV_ENC_CONFIG_H264& h = cfg.encodeCodecConfig.h264Config;
            cfg.profileGUID = NV_ENC_H264_PROFILE_MAIN_GUID;
            h.repeatSPSPPS = 1;
            h.outputAUD = 0;
            h.idrPeriod = cfg.gopLength;
            if (cfg.rcParams.rateControlMode == NV_ENC_PARAMS_RC_CBR)
                h.outputBufferingPeriodSEI = 1;
            h.outputPictureTimingSEI = 1;
            /* P1-6: SDR colour description in the VUI. */
            if (cfg_.has_color)
                apply_vui(h.h264VUIParameters, cfg_.color);
        } else if (cfg_.codec == "hevc") {
            NV_ENC_CONFIG_HEVC& e = cfg.encodeCodecConfig.hevcConfig;
            cfg.profileGUID = cfg_.bit_depth == 10
                                  ? NV_ENC_HEVC_PROFILE_MAIN10_GUID
                                  : NV_ENC_HEVC_PROFILE_MAIN_GUID;
            if (cfg_.bit_depth == 10)
                e.pixelBitDepthMinus8 = 2; /* Main 10 input depth */
            e.idrPeriod = cfg.gopLength;
            if (cfg.rcParams.rateControlMode == NV_ENC_PARAMS_RC_CBR)
                e.outputBufferingPeriodSEI = 1;
            e.outputPictureTimingSEI = 1;
            if (cfg_.has_color)
                apply_vui(e.hevcVUIParameters, cfg_.color);
        } else if (cfg_.codec == "av1") {
            /* AV1's Main profile carries 8- and 10-bit: the depth is
             * signalled by the bit-depth fields, not the profile GUID.
             * Input and coded depth move together (this engine never
             * asks for an 8->10 upconvert). */
            cfg.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
            NV_ENC_CONFIG_AV1& a = cfg.encodeCodecConfig.av1Config;
            if (cfg_.bit_depth == 10) {
                a.inputPixelBitDepthMinus8 = 2;
                a.pixelBitDepthMinus8 = 2;
            }
            if (cfg_.has_color) {
                /* AV1 always signals colour; the sequence header takes
                 * the raw H.273 triple and range. */
                a.colorPrimaries = static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(
                    cfg_.color.primaries);
                a.transferCharacteristics =
                    static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(
                        cfg_.color.transfer);
                a.matrixCoefficients =
                    static_cast<NV_ENC_VUI_MATRIX_COEFFS>(cfg_.color.matrix);
                a.colorRange = static_cast<uint32_t>(cfg_.color.range);
            }
        }

        init_params_.encodeConfig = &enc_cfg_;
        return UCODEC_OK;
    }

    unsigned next_free_slot() const {
        for (unsigned i = 0; i < ring_.size(); ++i)
            if (!ring_[i].pending) return i;
        return kNoSlot;
    }

    ucodec_status drain(PacketCb cb, void* user) {
        /* Ready queue = submission order; the wrapper drains it with
         * blocking locks (doNotWait=0) - every surface here already
         * holds a finished bitstream. */
        while (!ready_.empty()) {
            const unsigned idx = ready_.front();
            ready_.pop_front();
            NV_ENC_LOCK_BITSTREAM lock{};
            lock.version = NV_ENC_LOCK_BITSTREAM_VER;
            lock.outputBitstream = ring_[idx].bitstream;
            const NVENCSTATUS st =
                funcs_.nvEncLockBitstream(encoder_, &lock);
            if (st != NV_ENC_SUCCESS) {
                err_ = "nvEncLockBitstream: " + nv::nv_enc_err(st);
                ULOG_DEBUG("nvenc-direct: %s", err_.c_str());
                ring_[idx].pending = false;
                return UCODEC_ERR_HW_FAILED;
            }
            /* NOTE: hwEncodeStatus is not a gate - the libavcodec
             * wrapper never reads it either, and on this driver it
             * reports NV_ENC_ERR_UNSUPPORTED_DEVICE even for valid
             * output (probe-verified: bitstream decodes as High
             * profile). Trust the lock return status only. */
            const uint64_t pts = lock.outputTimeStamp;
            /* dts = submitted-pts FIFO dequeued per output, minus the
             * B-frame reorder delay in frame steps - the same
             * arithmetic the wrapper produces in the 1/fps timebase
             * (nvenc_set_timestamp in n6.1). Low latency: delay = 0,
             * dts == pts (the S7 invariant). */
            const int64_t fifo_pts = delivered_ < submit_pts_.size()
                                         ? submit_pts_[delivered_]
                                         : static_cast<int64_t>(pts);
            const int delay =
                init_params_.encodeConfig->frameIntervalP - 1;
            const int64_t dts = fifo_pts - delay;
            ++delivered_;
            const bool key = lock.pictureType == NV_ENC_PIC_TYPE_IDR ||
                             lock.pictureType == NV_ENC_PIC_TYPE_I;
            if (cb)
                cb(static_cast<const uint8_t*>(lock.bitstreamBufferPtr),
                   static_cast<int>(lock.bitstreamSizeInBytes),
                   static_cast<int64_t>(pts), dts, key ? 1 : 0, user);
            funcs_.nvEncUnlockBitstream(encoder_, lock.outputBitstream);
            ring_[idx].pending = false;
        }
        return UCODEC_OK;
    }

    /* P1-5e: the 10-bit 4:2:0 buffer is semi-planar with 2 bytes per
     * sample and the 10 significant bits in the MSBs - the P010 layout
     * (see the nvEncodeAPI.h comment on
     * NV_ENC_BUFFER_FORMAT_YUV420_10BIT), which is also the face VAAPI
     * delivers and UCODEC_FMT_P010 describes. */
    NV_ENC_BUFFER_FORMAT input_buffer_fmt() const {
        return cfg_.bit_depth == 10 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT
                                    : NV_ENC_BUFFER_FORMAT_NV12;
    }

    void copy_to_nv12(const ucodec_frame* src, void* dst_base,
                      uint32_t pitch) {
        const int w = src->width, h = src->height;
        uint8_t* dst = static_cast<uint8_t*>(dst_base);
        for (int y = 0; y < h; ++y)
            std::memcpy(dst + y * pitch,
                        src->data[0] + y * src->linesize[0], w);
        if (src->format == UCODEC_FMT_NV12) {
            for (int y = 0; y < h / 2; ++y)
                std::memcpy(dst + pitch * h + y * pitch,
                            src->data[1] + y * src->linesize[1], w);
        } else { /* yuv420p -> interleave U/V into semi-planar */
            for (int y = 0; y < h / 2; ++y) {
                uint8_t* d = dst + pitch * h + y * pitch;
                const uint8_t* u = src->data[1] + y * src->linesize[1];
                const uint8_t* v = src->data[2] + y * src->linesize[2];
                for (int x = 0; x < w / 2; ++x) {
                    d[2 * x] = u[x];
                    d[2 * x + 1] = v[x];
                }
            }
        }
    }

    void copy_to_p010(const ucodec_frame* src, void* dst_base,
                      uint32_t pitch) {
        const int w = src->width, h = src->height;
        uint8_t* dst = static_cast<uint8_t*>(dst_base);
        const size_t row_bytes = static_cast<size_t>(w) * 2;
        if (src->format == UCODEC_FMT_P010) {
            /* Already the target layout (10 bits in the high bits, UV
             * interleaved): straight row copies. */
            for (int y = 0; y < h; ++y)
                std::memcpy(dst + static_cast<size_t>(y) * pitch,
                            src->data[0] +
                                static_cast<size_t>(y) * src->linesize[0],
                            row_bytes);
            for (int y = 0; y < h / 2; ++y)
                std::memcpy(dst + static_cast<size_t>(pitch) * h +
                                static_cast<size_t>(y) * pitch,
                            src->data[1] +
                                static_cast<size_t>(y) * src->linesize[1],
                            row_bytes);
            return;
        }
        /* UCODEC_FMT_YUV420P10 (10 bits in the LOW bits, planar) -> P010:
         * shift left by 6, interleave U/V. */
        for (int y = 0; y < h; ++y) {
            uint8_t* d = dst + static_cast<size_t>(y) * pitch;
            const uint8_t* s =
                src->data[0] + static_cast<size_t>(y) * src->linesize[0];
            for (int x = 0; x < w; ++x) {
                uint16_t v = 0;
                std::memcpy(&v, s + 2 * x, sizeof(v));
                v = static_cast<uint16_t>(v << 6);
                std::memcpy(d + 2 * x, &v, sizeof(v));
            }
        }
        for (int y = 0; y < h / 2; ++y) {
            uint8_t* d = dst + static_cast<size_t>(pitch) * h +
                         static_cast<size_t>(y) * pitch;
            const uint8_t* u =
                src->data[1] + static_cast<size_t>(y) * src->linesize[1];
            const uint8_t* v =
                src->data[2] + static_cast<size_t>(y) * src->linesize[2];
            for (int x = 0; x < w / 2; ++x) {
                uint16_t su = 0, sv = 0;
                std::memcpy(&su, u + 2 * x, sizeof(su));
                std::memcpy(&sv, v + 2 * x, sizeof(sv));
                su = static_cast<uint16_t>(su << 6);
                sv = static_cast<uint16_t>(sv << 6);
                std::memcpy(d + 4 * x, &su, sizeof(su));
                std::memcpy(d + 4 * x + 2, &sv, sizeof(sv));
            }
        }
    }

    EncConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    const nv::Api* api_ = nullptr;
    std::string load_reason_;
    CUcontext ctx_ = nullptr;
    void* encoder_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST funcs_{};
    NV_ENC_INITIALIZE_PARAMS init_params_{};
    NV_ENC_CONFIG enc_cfg_{}; /* lives as long as init_params_ points at it */
    std::vector<Slot> ring_;
    std::deque<unsigned> pending_; /* submitted, bitstream not ready yet */
    std::deque<unsigned> ready_;   /* finished, waiting for the lock */
    std::vector<int64_t> submit_pts_;
    size_t delivered_ = 0;
    int64_t bitrate_ = 0;            /* target the live config carries */
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    std::string init_reason_;
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_nvenc_encoder(const EncConfig& cfg,
                                                   std::string* reason,
                                                   ucodec_status* status) {
    auto enc = std::make_unique<NvencDirect>(cfg);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

} // namespace ucodec
