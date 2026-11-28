// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct VAAPI H.264 encoder (E4 landed, docs/DESIGN-ENGINES.md
 * section 5.9): vaCreateConfig/Context + self-generated SPS/PPS
 * (CAVLC bit writer) + VAEnc*ParameterBuffer submission, serving the
 * "va" chain slot for h264 (the hevc leg has its own direct encoder in
 * va_enc_hevc.cpp; the registry dispatches by codec). Session-12
 * blocker root causes recorded in section 5.9: pic_fields drives the
 * driver's entropy/transform/frame-type state, and the PPS field
 * order must follow spec 7.3.2.2 (second_chroma last).
 *
 * Session shapes covered = the historical libavcodec wrapper's
 * effective ones (E2/E4 evidence): bf=0 (iHD quirk, VAAPI bf=0 per
 * DESIGN 3.10), one slice per frame, POC type 2, log2_max_frame_num
 * 12 bits (GOP wrap-free), intra_idr_period = session GOP, High
 * profile (CABAC + 8x8), VBR with per-session VBV (LL sessions: one-frame
 * VBV per the wrapper's rc_buffer_size mapping), hevc LL CBR is the
 * hevc leg's business. Bitstream shape deviation vs the wrapper: no SEI
 * (identifier/timing/recovery) and no HRD in VUI - the decode-lossless
 * gate does not need them, and the wrapper's SEI set was not
 * parity-tested.
 *
 * Flow per frame (libavutil/vaapi_encode.c shape): vaBeginPicture on
 * the input surface -> render misc/seq params, picture params, packed
 * headers (SPS/PPS at IDR) + slice header + slice params ->
 * vaEndPicture -> vaSyncBuffer(coded) -> vaMapBuffer(coded) -> deliver
 * segments.
 *
 * P1-2 bitrate retarget: the misc rate-control/HRD and sequence buffers
 * are rebuilt per submission, so a new target applies from the next
 * frame with no session restart; the packed SPS level follows at the
 * next IDR. */
#include "../../encode/encoder_impl.h"

#include "../../common/codec_table.h"
#include "../../common/uc_log.h"

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_h264.h>

#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "bitwriter.h"

#include <fcntl.h>
#include <unistd.h>

namespace ucodec {

using va::BitWriter;
using va::rbsp_to_ebsp;

namespace {

constexpr int kPoolSize = 8; /* input/recon surfaces */

/* Compact H.264 level table (idc, MaxMBPS, MaxFS, MaxBR kbps) - the
 * subset covering 240p..4K30 at the bitrates this library runs. */
struct H264Level {
    int idc;
    long max_mbps;
    long max_fs;
    long max_br;
};

const H264Level kLevels[] = {
    {30, 22050, 8100, 768},     {31, 40500, 18000, 1500},
    {32, 108000, 20250, 3000},  {40, 216000, 32768, 6000},
    {41, 409500, 32768, 10000}, {42, 438000, 32768, 12000},
    {50, 870400, 81920, 25000}, {51, 2073600, 87040, 62500},
    {52, 4704000, 87040, 80000},
};

int guess_level(int width, int height, int fps, int64_t bitrate) {
    const long mb_w = (width + 15) / 16;
    const long mb_h = (height + 15) / 16;
    const long mbs = mb_w * mb_h;
    const long mbps = mbs * fps;
    const long kbps = static_cast<long>(bitrate / 1000);
    for (const H264Level& l : kLevels)
        if (mbps <= l.max_mbps && mbs <= l.max_fs && kbps <= l.max_br)
            return l.idc;
    return 52;
}

/* ---- packed header + misc buffer builders ---- */

VABufferID make_misc_buffer(VADisplay dpy, VAContextID ctx,
                            VAEncMiscParameterType type, const void* data,
                            size_t data_size) {
    std::vector<uint8_t> buf(sizeof(VAEncMiscParameterBuffer) + data_size, 0);
    auto* header = reinterpret_cast<VAEncMiscParameterBuffer*>(buf.data());
    header->type = type;
    std::memcpy(header->data, data, data_size);
    VABufferID id = VA_INVALID_ID;
    vaCreateBuffer(dpy, ctx, VAEncMiscParameterBufferType, buf.size(), 1,
                   buf.data(), &id);
    return id;
}

/* ---- SPS/PPS/slice-header writers (CAVLC) ---- */

std::vector<uint8_t> write_sps(int width, int height, int fps,
                               int64_t bitrate,
                               const ucodec_color_info* color) {
    const int mb_w = (width + 15) / 16;
    const int mb_h = (height + 15) / 16;
    const int level = guess_level(width, height, fps, bitrate);

    BitWriter w;
    /* NAL unit header: forbidden(1)=0, nal_ref_idc(2)=3, type(5)=7 */
    w.u1(0); w.u(3, 2); w.u(7, 5);
    w.u(100, 8); /* profile_idc High */
    w.u1(0); w.u1(0); w.u1(0); /* constraint flags 1..3 */
    w.u1(1); /* constraint_set4 */
    w.u1(1); /* constraint_set5 (no B frames) */
    w.u1(0); w.u1(0); w.u1(0); /* reserved */
    w.u(static_cast<uint32_t>(level), 8);
    w.ue(0); /* seq_parameter_set_id */
    w.ue(1); /* chroma_format_idc = 4:2:0 */
    w.ue(0); /* bit_depth_luma_minus8 */
    w.ue(0); /* bit_depth_chroma_minus8 */
    w.u1(0); /* qpprime_y_zero_transform_bypass */
    w.u1(0); /* seq_scaling_matrix_present */
    w.ue(8); /* log2_max_frame_num_minus4 = 4 (12-bit frame_num) */
    w.ue(2); /* pic_order_cnt_type = 2 (no poc fields) */
    w.ue(1); /* max_num_ref_frames = 1 */
    w.u1(0); /* gaps_in_frame_num_allowed_flag */
    w.ue(static_cast<uint32_t>(mb_w - 1));
    w.ue(static_cast<uint32_t>(mb_h - 1));
    w.u1(1); /* frame_mbs_only_flag */
    w.u1(1); /* direct_8x8_inference_flag */
    const int mb_h_aligned = mb_h * 16;
    if (mb_h_aligned > height) {
        w.u1(1); /* frame_cropping_flag */
        w.ue(0); w.ue(0); /* left/right */
        w.ue(static_cast<uint32_t>((mb_h_aligned - height) / 2)); /* bottom */
        w.ue(0); /* top */
    } else {
        w.u1(0);
    }
    /* VUI: timing (fixed frame rate) + the requested colour description
     * (P1-6). Without a description the historic timing-only shape is
     * kept bit-exact. */
    w.u1(1); /* vui_parameters_present_flag */
    w.u1(0); /* aspect_ratio_info_present */
    w.u1(0); /* overscan_info_present */
    if (color) {
        w.u1(1); /* video_signal_type_present */
        w.u(5, 3); /* video_format = unspecified */
        w.u1(color->range);
        w.u1(1); /* colour_description_present */
        w.u(color->primaries, 8);
        w.u(color->transfer, 8);
        w.u(color->matrix, 8);
    } else {
        w.u1(0); /* video_signal_type_present */
    }
    w.u1(0); /* chroma_loc_info_present */
    w.u1(1); /* timing_info_present */
    w.u(1, 32); /* num_units_in_tick = 1 */
    w.u(static_cast<uint32_t>(2 * fps), 32); /* time_scale = 2*fps */
    w.u1(1); /* fixed_frame_rate_flag */
    w.u1(0); /* nal_hrd_parameters_present */
    w.u1(0); /* vcl_hrd_parameters_present */
    w.u1(0); /* pic_struct_present */
    w.u1(0); /* bitstream_restriction_present */
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

/* HDR10 static metadata SEI (P1-6): mastering display colour volume
 * (payload 137) and content light level (payload 144), the two messages
 * H.264 streams carry for HDR10. Values are the raw SEI units. */
std::vector<uint8_t> write_sei(const ucodec_color_info& c) {
    BitWriter w;
    /* NAL unit header: forbidden(1)=0, nal_ref_idc(2)=0, type(5)=6 (SEI) */
    w.u1(0); w.u(0, 2); w.u(6, 5);
    if (c.mastering_display_present) {
        w.u(137, 8); /* payloadType */
        w.u(24, 8);  /* payloadSize */
        for (int i = 0; i < 3; ++i) {
            w.u(static_cast<uint32_t>(c.display_primaries_x[i]), 16);
            w.u(static_cast<uint32_t>(c.display_primaries_y[i]), 16);
        }
        w.u(static_cast<uint32_t>(c.white_point_x), 16);
        w.u(static_cast<uint32_t>(c.white_point_y), 16);
        w.u(static_cast<uint32_t>(c.max_luminance), 32);
        w.u(static_cast<uint32_t>(c.min_luminance), 32);
    }
    if (c.content_light_level_present) {
        w.u(144, 8); /* payloadType */
        w.u(4, 8);   /* payloadSize */
        w.u(static_cast<uint32_t>(c.max_content_light_level), 16);
        w.u(static_cast<uint32_t>(c.max_pic_average_light_level), 16);
    }
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

std::vector<uint8_t> write_pps() {
    BitWriter w;
    /* NAL unit header: forbidden(1)=0, nal_ref_idc(2)=3, type(5)=8 */
    w.u1(0); w.u(3, 2); w.u(8, 5);
    w.ue(0); /* pic_parameter_set_id */
    w.ue(0); /* seq_parameter_set_id */
    w.u1(1); /* entropy_coding_mode_flag (CABAC) */
    w.u1(0); /* bottom_field_pic_order_in_frame_present */
    w.ue(0); /* num_slice_groups_minus1 */
    w.ue(0); /* num_ref_idx_l0_default_active_minus1 */
    w.ue(0); /* num_ref_idx_l1_default_active_minus1 */
    w.u1(0); /* weighted_pred_flag */
    w.u(0, 2); /* weighted_bipred_idc */
    w.se(-26 + 26); /* pic_init_qp_minus26 = 0 → qp 26 */
    w.se(0); /* pic_init_qs_minus26 */
    w.se(0); /* chroma_qp_index_offset */
    w.u1(1); /* deblocking_filter_control_present */
    w.u1(0); /* constrained_intra_pred */
    w.u1(0); /* redundant_pic_cnt_present */
    /* High profile: more_rbsp_data, spec 7.3.2.2 order - second_chroma
     * comes AFTER transform_8x8/scaling, at the very end. The parked
     * version wrote it before deblocking: every following field was
     * then read one position off by the decoder (8x8 as 0,
     * scaling_matrix as 1), which made the driver's I_8x8-coded slice
     * data invalid under our own PPS - the E4 卡点, now resolved. */
    w.u1(1); /* transform_8x8_mode_flag */
    w.u1(0); /* scaling matrix present */
    w.se(0); /* second_chroma_qp_index_offset (High profile: present) */
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

std::vector<uint8_t> write_slice_header(bool idr, bool reference,
                                        int frame_num, int idr_pic_id) {
    BitWriter w;
    /* NAL unit header: forbidden(1)=0, nal_ref_idc(2)=3, type(5) */
    w.u1(0); w.u(3, 2);
    w.u(static_cast<uint32_t>(idr ? 5 : 1), 5); /* nal type */
    w.ue(0); /* first_mb_in_slice */
    w.ue(static_cast<uint32_t>(idr ? 7 : 5)); /* slice_type I=7 P=5 */
    w.ue(0); /* pic_parameter_set_id */
    w.u(static_cast<uint32_t>(frame_num), 12); /* log2_max_frame_num 12 */
    if (idr) w.ue(static_cast<uint32_t>(idr_pic_id));
    /* POC type 2: no pic order fields */
    if (idr) {
        w.u1(0); /* no_output_of_prior_pics_flag */
        w.u1(0); /* long_term_reference_flag */
    } else {
        w.u1(0); /* num_ref_idx_active_override_flag */
        w.u1(0); /* ref_pic_list_modification_flag_l0 */
    }
    /* dec_ref_pic_marking: non-IDR reference frames carry the flag
     * (sliding window: adaptive = 0, max_num_ref_frames=1 slides). */
    if (!idr && reference) w.u1(0);
    /* spec 7.3.3 order: ... rplm, dec_ref_pic_marking, cabac_init_idc
     * (non-I slices under CABAC), slice_qp_delta. */
    if (!idr) w.ue(0); /* cabac_init_idc = 0 */
    w.se(0); /* slice_qp_delta = 0 (qp 26) */
    w.ue(0); /* disable_deblocking_filter_idc */
    w.se(0); /* slice_alpha_c0_offset_div2 */
    w.se(0); /* slice_beta_offset_div2 */
    /* NOT a complete RBSP: the driver appends slice_data() to these
     * bits. CABAC pads the header with cabac_alignment_one_bit (1s) up
     * to the next byte; when the last field already lands on a byte
     * boundary nothing is added. rbsp_trailing_bits() here inserts a
     * full 0x80 byte on those pictures and shifts slice data by one
     * byte - the idr_pic_id=3 (ue = 5 bits, 40-bit header) case that
     * broke every 4th IDR of a long run. */
    while (w.bit_count() % 8) w.u1(1);
    return rbsp_to_ebsp(w.bits());
}

/* ---- the encoder session ---- */

class VaH264Encoder final : public IEncoderImpl {
public:
    explicit VaH264Encoder(const EncConfig& cfg, const char* render_node)
        : cfg_(cfg), bitrate_(cfg.bitrate),
          node_(render_node ? render_node : "") {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        /* Coded buffer per frame: 4x the per-frame rate budget,
         * clamped - the driver reports BITSTREAM_OVERFLOW through the
         * segment status if a frame ever exceeds this. */
        coded_size_ = coded_size_for(bitrate_);
        if (cfg_.codec != "h264") {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "direct va encoder serves h264 only");
        }
        if (cfg_.bit_depth != 8) {
            /* P1-5: H.264 10-bit is outside the public contract; the
             * VA surface/csc pipeline here is NV12-only. */
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "direct va encoder encodes 8-bit h264 only");
        }

        fd_ = open(node_.empty() ? "/dev/dri/renderD128" : node_.c_str(),
                   O_RDWR | O_CLOEXEC);
        if (fd_ < 0) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "open render node failed");
        }
        dpy_ = vaGetDisplayDRM(fd_);
        if (!dpy_) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "vaGetDisplayDRM failed");
        }
        int maj = 0, min = 0;
        if (vaInitialize(dpy_, &maj, &min) != VA_STATUS_SUCCESS) {
            return fail(reason, UCODEC_ERR_HW_FAILED, "vaInitialize failed");
        }

        profile_ = VAProfileH264High;
        /* P1-6: HDR10 SEI rides a raw packed header. The packed-header
         * mask is fixed at vaCreateConfig time, while set_color_info()
         * arrives after create; declare RAW_DATA whenever the driver
         * supports it so a later HDR call can submit the SEI. Drivers
         * without it keep the historic mask and refuse HDR at set time
         * (no half-written description). */
        const bool want_hdr_sei =
            cfg_.has_color &&
            (cfg_.color.mastering_display_present ||
             cfg_.color.content_light_level_present);
        uint32_t wanted_packed =
            VA_ENC_PACKED_HEADER_SEQUENCE |
            VA_ENC_PACKED_HEADER_PICTURE | VA_ENC_PACKED_HEADER_SLICE;
        VAConfigAttrib attrs[3]{};
        attrs[0].type = VAConfigAttribRateControl;
        attrs[0].value = VA_RC_VBR | VA_RC_CBR;
        attrs[1].type = VAConfigAttribEncPackedHeaders;
        attrs[1].value = wanted_packed | VA_ENC_PACKED_HEADER_RAW_DATA;
        attrs[2].type = VAConfigAttribEncMaxRefFrames;
        attrs[2].value = 1; /* L0=1, L1=0 (bf=0) */
        if (vaGetConfigAttributes(dpy_, profile_, VAEntrypointEncSlice,
                                  attrs, 3) != VA_STATUS_SUCCESS) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "vaGetConfigAttributes failed");
        }
        raw_packed_supported_ =
            (attrs[1].value & VA_ENC_PACKED_HEADER_RAW_DATA) != 0;
        if (raw_packed_supported_) wanted_packed |= VA_ENC_PACKED_HEADER_RAW_DATA;
        if (want_hdr_sei && !raw_packed_supported_) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "driver has no raw packed header for HDR10 SEI");
        }
        /* The query refilled the mask with the SUPPORTED headers; pass
         * the set this session will actually submit. */
        attrs[1].value = wanted_packed;
        /* The query refills value with the SUPPORTED rc-mode mask;
         * pick one mode for the config (a combined mask is not a
         * valid config value - iHD rejects it). */
        const uint32_t supported = attrs[0].value;
        if (supported == VA_ATTRIB_NOT_SUPPORTED)
            attrs[0].value = VA_RC_VBR;
        else if (supported & VA_RC_VBR)
            attrs[0].value = VA_RC_VBR;
        else if (supported & VA_RC_CBR)
            attrs[0].value = VA_RC_CBR;
        else {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "driver reports no VBR/CBR encode rc");
        }
        VAConfigAttrib config_attrs[2] = {attrs[0], attrs[1]};
        if (vaCreateConfig(dpy_, profile_, VAEntrypointEncSlice,
                           config_attrs, 2, &config_) != VA_STATUS_SUCCESS) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "vaCreateConfig failed");
        }

        /* Surface pools: input (sysmem uploads) + recon (references).
         * Attrs must carry VA_SURFACE_ATTRIB_SETTABLE or the driver
         * ignores them entirely (the E3 prime2-import trap, hit again
         * here: with flags=0 the encoder usage hint never reached the
         * allocation). */
        VASurfaceAttrib sattr[2]{};
        sattr[0].type = VASurfaceAttribPixelFormat;
        sattr[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[0].value.type = VAGenericValueTypeInteger;
        sattr[0].value.value.i = VA_FOURCC_NV12;
        sattr[1].type = VASurfaceAttribUsageHint;
        sattr[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[1].value.type = VAGenericValueTypeInteger;
        sattr[1].value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER;
        for (int pool : {0, 1}) {
            VASurfaceID* ids = pools_[pool];
            if (vaCreateSurfaces(dpy_, VA_RT_FORMAT_YUV420, cfg_.width,
                                 cfg_.height, ids, kPoolSize, sattr, 2) !=
                VA_STATUS_SUCCESS) {
                return fail(reason, UCODEC_ERR_HW_FAILED,
                            "vaCreateSurfaces failed");
            }
        }
        /* No context render targets (the wrapper's shape): recon
         * surfaces are registered through the picture params. */
        if (vaCreateContext(dpy_, config_, cfg_.width, cfg_.height,
                            VA_PROGRESSIVE, nullptr, 0, &context_) !=
            VA_STATUS_SUCCESS) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "vaCreateContext failed");
        }
        return UCODEC_OK;
    }

    ~VaH264Encoder() override {
        if (context_ != VA_INVALID_ID)
            vaDestroyContext(dpy_, context_);
        for (int pool = 0; pool < 2; ++pool) {
            bool created = false;
            for (int i = 0; i < kPoolSize; ++i)
                if (pools_[pool][i] != VA_INVALID_ID) created = true;
            if (created) vaDestroySurfaces(dpy_, pools_[pool], kPoolSize);
        }
        if (config_ != VA_INVALID_ID) vaDestroyConfig(dpy_, config_);
        if (dpy_) {
            vaTerminate(dpy_);
            dpy_ = nullptr;
        }
        if (fd_ >= 0) ::close(fd_);
    }

    bool accepts_format(int fmt) const override {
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
            err_ = "direct va encoder does not accept input format";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width % 2 || cfg_.height % 2) {
            err_ = "va encoder requires even dimensions (nv12)";
            return UCODEC_ERR_INVALID_ARG;
        }

        const VASurfaceID input = pools_[0][input_idx_];
        if (upload_frame(frame, input) != UCODEC_OK)
            return UCODEC_ERR_HW_FAILED;
        return submit_and_collect(frame->pts, input, cb, user);
    }

    /* S4 zero-copy input (E5a parity with the wrapper): the dmabuf is
     * imported as a VA surface through the E3 prime2/legacy shapes and
     * fed into the pipeline directly - no upload, no download. */
    ucodec_status encode_dmabuf(const ucodec_dmabuf_frame* in, PacketCb cb,
                                void* user) override {
        if (!in) return UCODEC_ERR_INVALID_ARG;
        /* S4 contract: single-object NV12 2-plane only; structurally
         * wrong descriptors refuse before any driver call. */
        if (in->drm_format != 0x3231564e /* DRM_FORMAT_NV12 */ ||
            in->plane_count != 2)
            return UCODEC_ERR_UNSUPPORTED;
        if (in->fd[0] < 0 || in->fd[1] < 0)
            return UCODEC_ERR_INVALID_ARG;
        if (in->fd[0] != in->fd[1])
            return UCODEC_ERR_UNSUPPORTED;
        if (in->stride[0] == 0 || in->stride[1] == 0 || in->width <= 0 ||
            in->height <= 0 || in->width % 2 || in->height % 2)
            return UCODEC_ERR_INVALID_ARG;
        if (in->width != cfg_.width || in->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width % 2 || cfg_.height % 2) {
            err_ = "va encoder requires even dimensions (nv12)";
            return UCODEC_ERR_INVALID_ARG;
        }

        /* Import: prime2 first (per-object modifiers live in the
         * VADRMPRIMESurfaceDescriptor form), legacy linear fallback -
         * the E3 va_drmio shapes (SETTABLE attrs are load-bearing). */
        VASurfaceAttrib attrs[3]{};
        for (int i = 0; i < 3; ++i) attrs[i].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[0].type = VASurfaceAttribPixelFormat;
        attrs[0].value.type = VAGenericValueTypeInteger;
        attrs[0].value.value.i = VA_FOURCC_NV12;
        attrs[1].type = VASurfaceAttribMemoryType;
        attrs[1].value.type = VAGenericValueTypeInteger;
        attrs[2].type = VASurfaceAttribExternalBufferDescriptor;
        attrs[2].value.type = VAGenericValueTypePointer;

        VASurfaceID surface = VA_INVALID_SURFACE;
        VAStatus st = VA_STATUS_SUCCESS;
        if (in->modifier != 0) { /* DRM_FORMAT_MOD_INVALID = (1ULL<<56)-1
                                    handled by the legacy path below */
            VADRMPRIMESurfaceDescriptor prime{};
            prime.fourcc = VA_FOURCC_NV12;
            prime.width = static_cast<uint32_t>(in->width);
            prime.height = static_cast<uint32_t>(in->height);
            prime.num_objects = 1;
            prime.objects[0].fd = in->fd[0];
            prime.objects[0].size = static_cast<uint32_t>(
                in->offset[1] + in->stride[1] * (in->height / 2));
            prime.objects[0].drm_format_modifier = in->modifier;
            prime.num_layers = 1;
            prime.layers[0].drm_format = 0x3231564e;
            prime.layers[0].num_planes = 2;
            prime.layers[0].object_index[0] = 0;
            prime.layers[0].object_index[1] = 0;
            prime.layers[0].offset[0] = in->offset[0];
            prime.layers[0].offset[1] = in->offset[1];
            prime.layers[0].pitch[0] = in->stride[0];
            prime.layers[0].pitch[1] = in->stride[1];
            attrs[1].value.value.i = static_cast<int>(
                VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);
            attrs[2].value.value.p = &prime;
            st = vaCreateSurfaces(dpy_, VA_RT_FORMAT_YUV420, in->width,
                                  in->height, &surface, 1, attrs, 3);
        }
        if (st != VA_STATUS_SUCCESS) {
            const uintptr_t fd_up = static_cast<uintptr_t>(in->fd[0]);
            VASurfaceAttribExternalBuffers ext{};
            ext.pixel_format = VA_FOURCC_NV12;
            ext.width = static_cast<uint32_t>(in->width);
            ext.height = static_cast<uint32_t>(in->height);
            ext.num_planes = 2;
            ext.pitches[0] = in->stride[0];
            ext.pitches[1] = in->stride[1];
            ext.offsets[0] = in->offset[0];
            ext.offsets[1] = in->offset[1];
            ext.buffers = const_cast<uintptr_t*>(&fd_up);
            ext.num_buffers = 1;
            ext.data_size = static_cast<uint32_t>(
                in->offset[1] + in->stride[1] * (in->height / 2));
            attrs[1].value.value.i = static_cast<int>(
                VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME);
            attrs[2].value.value.p = &ext;
            st = vaCreateSurfaces(dpy_, VA_RT_FORMAT_YUV420, in->width,
                                  in->height, &surface, 1, attrs, 3);
            if (st != VA_STATUS_SUCCESS) {
                err_ = std::string("dmabuf import: ") + vaErrorStr(st);
                ULOG_WARN("va-direct: %s", err_.c_str());
                return UCODEC_ERR_DMABUF;
            }
        }
        const ucodec_status status =
            submit_and_collect(in->pts, surface, cb, user);
        vaDestroySurfaces(dpy_, &surface, 1);
        return status;
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        (void)cb;
        (void)user;
        /* bf=0 + no lookahead: every submitted frame completes inside
         * its own encode call - nothing drains at flush. */
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_VAAPI; }
    const char* engine_id() const override { return "va"; }
    const std::string& last_error() const override { return err_; }

    ucodec_status request_keyframe() override {
        ++pending_keyframes_;
        return UCODEC_OK;
    }

    /* P1-2: the misc rate-control/HRD buffers are rebuilt on every
     * submission, so the next frame carries the new target with no
     * session restart and no forced IDR. The packed SPS keeps its old
     * level until the next IDR rewrites it (the structured sequence
     * buffer carries the fresh level every frame). */
    ucodec_status set_bitrate(int64_t bps) override {
        if (bps == bitrate_) return UCODEC_OK;
        bitrate_ = bps;
        coded_size_ = coded_size_for(bitrate_);
        return UCODEC_OK;
    }

    /* P1-6: the packed SPS and the HDR10 SEI are generated at every IDR
     * from cfg_, so the first (IDR) picture carries the description; no
     * open driver state depends on it. A later description change would
     * only appear at the next IDR, which is why the public contract is
     * "before the first frame". */
    ucodec_status set_color_info(const ucodec_color_info& info) override {
        if ((info.mastering_display_present ||
             info.content_light_level_present) &&
            !raw_packed_supported_) {
            err_ = "driver has no raw packed header for HDR10 SEI";
            return UCODEC_ERR_UNSUPPORTED;
        }
        cfg_.has_color = true;
        cfg_.color = info;
        return UCODEC_OK;
    }

private:
    int coded_size_for(int64_t bps) const {
        /* Coded buffer per frame: 4x the per-frame rate budget,
         * clamped - the driver reports BITSTREAM_OVERFLOW through the
         * segment status if a frame ever exceeds this. */
        const int64_t fps = cfg_.fps ? cfg_.fps : 30;
        const int64_t per_frame = std::max<int64_t>(bps / fps, 1);
        return static_cast<int>(std::min<int64_t>(
            std::max<int64_t>(per_frame * 4, 512 * 1024), 8 * 1024 * 1024));
    }
    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("va-direct: %s", msg.c_str());
        return st;
    }

    ucodec_status upload_frame(const ucodec_frame* frame, VASurfaceID dst) {
        VAImageFormat fmt{};
        fmt.fourcc = VA_FOURCC_NV12;
        fmt.byte_order = VA_LSB_FIRST;
        fmt.bits_per_pixel = 12;
        VAImage image{};
        image.image_id = VA_INVALID_ID;
        if (vaCreateImage(dpy_, &fmt, cfg_.width, cfg_.height, &image) !=
            VA_STATUS_SUCCESS) {
            err_ = "vaCreateImage failed";
            return UCODEC_ERR_HW_FAILED;
        }
        /* libva 2.22 has no vaMapImage: the image's own buffer maps
         * through the generic vaMapBuffer (FFmpeg n6.1 upload shape). */
        void* mapped = nullptr;
        if (vaMapBuffer(dpy_, image.buf, &mapped) != VA_STATUS_SUCCESS) {
            vaDestroyImage(dpy_, image.image_id);
            err_ = "vaMapBuffer(image) failed";
            return UCODEC_ERR_HW_FAILED;
        }
        /* The image layout: luma at data[0], interleaved chroma at
         * data[1] (pitches as the driver chose). */
        uint8_t* y = static_cast<uint8_t*>(mapped) + image.offsets[0];
        uint8_t* uv = static_cast<uint8_t*>(mapped) + image.offsets[1];
        if (frame->format == UCODEC_FMT_NV12) {
            for (int yrow = 0; yrow < cfg_.height; ++yrow)
                std::memcpy(y + yrow * image.pitches[0],
                            frame->data[0] + yrow * frame->linesize[0],
                            static_cast<size_t>(cfg_.width));
            for (int uvrow = 0; uvrow < cfg_.height / 2; ++uvrow)
                std::memcpy(uv + uvrow * image.pitches[1],
                            frame->data[1] + uvrow * frame->linesize[1],
                            static_cast<size_t>(cfg_.width));
        } else {
            /* yuv420p → interleave UV */
            for (int yrow = 0; yrow < cfg_.height; ++yrow)
                std::memcpy(y + yrow * image.pitches[0],
                            frame->data[0] + yrow * frame->linesize[0],
                            static_cast<size_t>(cfg_.width));
            for (int uvrow = 0; uvrow < cfg_.height / 2; ++uvrow) {
                uint8_t* d = uv + uvrow * image.pitches[1];
                const uint8_t* u =
                    frame->data[1] + uvrow * frame->linesize[1];
                const uint8_t* v =
                    frame->data[2] + uvrow * frame->linesize[2];
                for (int x = 0; x < cfg_.width / 2; ++x) {
                    d[2 * x] = u[x];
                    d[2 * x + 1] = v[x];
                }
            }
        }
        vaUnmapBuffer(dpy_, image.buf);
        const VAStatus st = vaPutImage(dpy_, dst, image.image_id, 0, 0,
                                       cfg_.width, cfg_.height, 0, 0,
                                       cfg_.width, cfg_.height);
        vaDestroyImage(dpy_, image.image_id);
        if (st != VA_STATUS_SUCCESS) {
            err_ = std::string("vaPutImage: ") + vaErrorStr(st);
            return UCODEC_ERR_HW_FAILED;
        }
        return UCODEC_OK;
    }

    ucodec_status submit_and_collect(int64_t pts, VASurfaceID input,
                                     PacketCb cb, void* user) {
        const bool force_idr = pending_keyframes_ != 0;
        const bool idr = force_idr || ::getenv("UCODEC_VA_ALLIDR") != nullptr ||
                         frame_num_ == 0 || frames_since_idr_ >= gop();
        /* H.264 7.4.3: the frame_num of an IDR picture shall be 0. The
         * session counter is rebased on every IDR so the stream follows
         * that rule (a monotonically growing counter across IDRs puts
         * frame_num gaps into the reference marking - long 1080p runs
         * then failed to decode around the second/third GOP). */
        const int cur_frame_num = idr ? 0 : frame_num_;
        std::vector<VABufferID> bufs;
        auto cleanup = [&]() {
            for (VABufferID id : bufs)
                if (id != VA_INVALID_ID) vaDestroyBuffer(dpy_, id);
        };

        /* Misc RC/HRD/FrameRate first (FFmpeg renders global params
         * ahead of the packed headers, picture params last). */
        {
            VAEncMiscParameterRateControl rc{};
            rc.bits_per_second = static_cast<uint32_t>(bitrate_);
            rc.target_percentage = 100;
            rc.window_size = 1000;
            rc.min_qp = 0;
            rc.basic_unit_size = 0;
            bufs.push_back(make_misc_buffer(
                dpy_, context_, VAEncMiscParameterTypeRateControl, &rc,
                sizeof(rc)));
            {
                VAEncMiscParameterHRD hrd{};
                hrd.buffer_size = static_cast<uint32_t>(
                    cfg_.low_latency
                        ? std::max<int64_t>(bitrate_ / cfg_.fps, 1)
                        : bitrate_);
                hrd.initial_buffer_fullness = hrd.buffer_size;
                bufs.push_back(make_misc_buffer(dpy_, context_,
                                                VAEncMiscParameterTypeHRD,
                                                &hrd, sizeof(hrd)));
            }
            VAEncMiscParameterFrameRate fr{};
            /* libva convention (iHD DDI divides low16*100 by high12):
             * (den << 16) | num - we always run integer fps with
             * den = 1 (iHD rejects other shapes per the wrapper). */
            fr.framerate = (1u << 16) | static_cast<unsigned>(cfg_.fps);
            bufs.push_back(make_misc_buffer(dpy_, context_,
                                            VAEncMiscParameterTypeFrameRate,
                                            &fr, sizeof(fr)));
        }

        /* VA-level sequence param buffer: the driver needs the
         * structured SPS alongside the packed bits (the wrapper
         * renders one ahead of everything else). */
        {
            VAEncSequenceParameterBufferH264 vseq{};
            vseq.seq_parameter_set_id = 0;
            vseq.level_idc = static_cast<uint8_t>(guess_level(
                cfg_.width, cfg_.height, cfg_.fps, bitrate_));
            vseq.intra_period = static_cast<uint32_t>(gop());
            vseq.intra_idr_period = static_cast<uint32_t>(gop());
            vseq.ip_period = 1; /* bf=0 */
            vseq.bits_per_second = static_cast<uint32_t>(bitrate_);
            vseq.max_num_ref_frames = 1;
            vseq.picture_width_in_mbs =
                static_cast<uint16_t>((cfg_.width + 15) / 16);
            vseq.picture_height_in_mbs =
                static_cast<uint16_t>((cfg_.height + 15) / 16);
            vseq.seq_fields.bits.chroma_format_idc = 1;
            vseq.seq_fields.bits.frame_mbs_only_flag = 1;
            vseq.seq_fields.bits.direct_8x8_inference_flag = 1;
            vseq.seq_fields.bits.log2_max_frame_num_minus4 = 8;
            vseq.seq_fields.bits.pic_order_cnt_type = 2;
            vseq.bit_depth_luma_minus8 = 0;
            vseq.bit_depth_chroma_minus8 = 0;
            vseq.vui_parameters_present_flag = 0;
            VABufferID seq_buf = VA_INVALID_ID;
            vaCreateBuffer(dpy_, context_, VAEncSequenceParameterBufferType,
                           sizeof(vseq), 1, &vseq, &seq_buf);
            bufs.push_back(seq_buf);
        }

        VAEncSliceParameterBufferH264 vslice{};
        vslice.macroblock_address = 0;
        vslice.num_macroblocks =
            static_cast<uint32_t>(((cfg_.width + 15) / 16) *
                                  ((cfg_.height + 15) / 16));
        vslice.macroblock_info = VA_INVALID_ID;
        vslice.slice_type = static_cast<uint8_t>(idr ? 2 : 0);
        vslice.direct_spatial_mv_pred_flag = 1;
        vslice.pic_parameter_set_id = 0;
        if (idr) vslice.idr_pic_id = static_cast<uint32_t>(idr_pic_id_);
        /* Void under POC type 2 (not in the slice header), but keep
         * the wrapper's effective value shape for the driver's
         * picture numbering. */
        vslice.pic_order_cnt_lsb = static_cast<uint16_t>(
            (idr ? 0 : pic_order_cnt_) & 0xffff);
        VAEncPictureParameterBufferH264 vpic{};
        /* POC type 2: picture order counts run at 2x frame_num (the
         * spec derivation a type-2 decoder applies - the wrapper's
         * CurrPic POCs are 0,2,4..; misderived POCs would not break
         * syntax but must not drift from what the decoder derives). */
        vpic.CurrPic.picture_id = pools_[1][recon_idx_];
        vpic.CurrPic.flags = 0;
        vpic.CurrPic.frame_idx = cur_frame_num;
        vpic.CurrPic.TopFieldOrderCnt = idr ? 0 : pic_order_cnt_;
        vpic.CurrPic.BottomFieldOrderCnt = idr ? 0 : pic_order_cnt_;
        vpic.pic_parameter_set_id = 0;
        vpic.seq_parameter_set_id = 0;
        vpic.pic_init_qp = 26;
        /* pic_fields is the driver's encoder state, not decode input:
         * iHD configures its entropy engine and residual transform
         * from these bits, NOT from the packed headers (E4 卡点, now
         * resolved). Copy every field from the PPS semantics the
         * packed writer emits - the wrapper's init_sequence_params
         * does the same pps->pic_fields copy (FFmpeg n6.1
         * vaapi_encode_h264.c). A zero pic_fields told the driver
         * CAVLC/4x4 while our PPS declares CABAC/8x8: the slice data
         * it produced did not parse under the declared header
         * ("illegal intra prediction mode" on the first IDR). */
        vpic.pic_fields.bits.entropy_coding_mode_flag = 1; /* CABAC */
        vpic.pic_fields.bits.transform_8x8_mode_flag = 1;
        vpic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
        /* weighted_pred/weighted_bipred/constrained_intra/
         * redundant_pic_cnt/pic_order_present/pic_scaling stay 0 -
         * the PPS carries the same zeros. */
        /* Frame-type bits are per picture (wrapper sets them in
         * init_picture_params): every frame here is a reference
         * (sliding-window with max_num_ref_frames=1). */
        vpic.pic_fields.bits.idr_pic_flag = idr ? 1 : 0;
        vpic.pic_fields.bits.reference_pic_flag = 1;
        vpic.frame_num = static_cast<uint16_t>(cur_frame_num);
        /* All 16 entries invalidated first (the wrapper's shape) - a
         * zero-initialized entry is NOT invalid: picture_id 0 is a
         * live surface id and the driver would register it as a
         * phantom DPB reference. The live reference is filled in after
         * the wipe: filling first left every P picture with an invalid
         * reference (ordering bug caught by the 1800-frame soak). */
        for (int i = 0; i < 16; ++i) {
            vpic.ReferenceFrames[i].picture_id = VA_INVALID_ID;
            vpic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
        }
        if (!idr && last_recon_ != VA_INVALID_ID) {
            vpic.ReferenceFrames[0].picture_id = last_recon_;
            vpic.ReferenceFrames[0].flags =
                VA_PICTURE_H264_SHORT_TERM_REFERENCE;
            vpic.ReferenceFrames[0].frame_idx = cur_frame_num - 1;
            vpic.ReferenceFrames[0].TopFieldOrderCnt = prev_poc_;
            vpic.ReferenceFrames[0].BottomFieldOrderCnt = prev_poc_;
        }
        for (int i = 0; i < 32; ++i) {
            vslice.RefPicList0[i].picture_id = VA_INVALID_ID;
            vslice.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
            vslice.RefPicList1[i].picture_id = VA_INVALID_ID;
            vslice.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
        }
        if (!idr && last_recon_ != VA_INVALID_ID) {
            vslice.RefPicList0[0] = vpic.ReferenceFrames[0];
        }
        VABufferID coded = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAEncCodedBufferType, coded_size_,
                       1, nullptr, &coded);
        vpic.coded_buf = coded;
        VABufferID pic_buf = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAEncPictureParameterBufferType,
                       sizeof(vpic), 1, &vpic, &pic_buf);
        bufs.push_back(pic_buf);

        if (idr) {
            /* Packed header data carries each NAL with its 4-byte
             * start code prefix (CBS shape) - muxers and the driver's
             * internal parse both expect it. */
            const uint8_t sc[4] = {0, 0, 0, 1};
            auto with_sc = [&](const std::vector<uint8_t>& nal) {
                std::vector<uint8_t> v(sc, sc + 4);
                v.insert(v.end(), nal.begin(), nal.end());
                return v;
            };
            auto sps = with_sc(write_sps(
                cfg_.width, cfg_.height, cfg_.fps, bitrate_,
                cfg_.has_color ? &cfg_.color : nullptr));
            auto pps = with_sc(write_pps());
            {
                std::string s;
                char b[3];
                for (auto c : sps) { snprintf(b, 3, "%02x", c); s += b; }
                ULOG_DEBUG("va-direct: SPS %zu: %s", sps.size(), s.c_str());
                s.clear();
                for (auto c : pps) { snprintf(b, 3, "%02x", c); s += b; }
                ULOG_DEBUG("va-direct: PPS %zu: %s", pps.size(), s.c_str());
            }
            VABufferID sps_param = VA_INVALID_ID, sps_data = VA_INVALID_ID;
            VABufferID pps_param = VA_INVALID_ID, pps_data = VA_INVALID_ID;
            {
                VAEncPackedHeaderParameterBuffer params{};
                params.type = VAEncPackedHeaderH264_SPS;
                params.bit_length = static_cast<uint32_t>(sps.size() * 8);
                params.has_emulation_bytes = 1;
                vaCreateBuffer(dpy_, context_,
                               VAEncPackedHeaderParameterBufferType,
                               sizeof(params), 1, &params, &sps_param);
                vaCreateBuffer(dpy_, context_,
                               VAEncPackedHeaderDataBufferType,
                               sps.size(), 1, sps.data(), &sps_data);
            }
            {
                VAEncPackedHeaderParameterBuffer params{};
                params.type = VAEncPackedHeaderH264_PPS;
                params.bit_length = static_cast<uint32_t>(pps.size() * 8);
                params.has_emulation_bytes = 1;
                vaCreateBuffer(dpy_, context_,
                               VAEncPackedHeaderParameterBufferType,
                               sizeof(params), 1, &params, &pps_param);
                vaCreateBuffer(dpy_, context_,
                               VAEncPackedHeaderDataBufferType,
                               pps.size(), 1, pps.data(), &pps_data);
            }
            bufs.push_back(sps_param);
            bufs.push_back(sps_data);
            bufs.push_back(pps_param);
            bufs.push_back(pps_data);
            /* P1-6: HDR10 static metadata travels as prefix SEI after the
             * parameter sets. Raw packed headers keep the NAL verbatim
             * (the driver inserts it before the slice). */
            if (cfg_.has_color &&
                (cfg_.color.mastering_display_present ||
                 cfg_.color.content_light_level_present)) {
                auto sei = with_sc(write_sei(cfg_.color));
                VABufferID sei_param = VA_INVALID_ID;
                VABufferID sei_data = VA_INVALID_ID;
                VAEncPackedHeaderParameterBuffer params{};
                params.type = VAEncPackedHeaderRawData;
                params.bit_length = static_cast<uint32_t>(sei.size() * 8);
                params.has_emulation_bytes = 1;
                vaCreateBuffer(dpy_, context_,
                               VAEncPackedHeaderParameterBufferType,
                               sizeof(params), 1, &params, &sei_param);
                vaCreateBuffer(dpy_, context_,
                               VAEncPackedHeaderDataBufferType, sei.size(), 1,
                               sei.data(), &sei_data);
                bufs.push_back(sei_param);
                bufs.push_back(sei_data);
            }
        }

        {
            const uint8_t sc[4] = {0, 0, 0, 1};
            std::vector<uint8_t> sh = write_slice_header(
                idr, /*reference=*/true, cur_frame_num, idr_pic_id_);
            sh.insert(sh.begin(), sc, sc + 4);
            slice_header_ = std::move(sh);
        }
        const std::vector<uint8_t>& slice_header = slice_header_;
        VABufferID sh_param = VA_INVALID_ID, sh_data = VA_INVALID_ID;
        {
            VAEncPackedHeaderParameterBuffer params{};
            params.type = VAEncPackedHeaderH264_Slice;
            params.bit_length =
                static_cast<uint32_t>(slice_header.size() * 8);
            params.has_emulation_bytes = 1;
            vaCreateBuffer(dpy_, context_,
                           VAEncPackedHeaderParameterBufferType,
                           sizeof(params), 1, &params, &sh_param);
            vaCreateBuffer(dpy_, context_, VAEncPackedHeaderDataBufferType,
                           slice_header.size(), 1,
                           const_cast<uint8_t*>(slice_header.data()),
                           &sh_data);
        }
        bufs.push_back(sh_param);
        bufs.push_back(sh_data);
        {
            std::string s;
            char b[3];
            for (auto c : slice_header) {
                snprintf(b, 3, "%02x", c);
                s += b;
            }
            ULOG_DEBUG("va-direct: SLICEHDR f%d idr=%d %zu: %s", frame_num_,
                       idr ? 1 : 0, slice_header.size(), s.c_str());
        }

        VABufferID slice_buf = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAEncSliceParameterBufferType,
                       sizeof(vslice), 1, &vslice, &slice_buf);
        bufs.push_back(slice_buf);


        VAStatus bp = vaBeginPicture(dpy_, context_, input);
        if (bp != VA_STATUS_SUCCESS) {
            cleanup();
            err_ = std::string("vaBeginPicture: ") + vaErrorStr(bp) +
                   " frame " + std::to_string(frame_num_);
            ULOG_WARN("va-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        const VAStatus rst = vaRenderPicture(dpy_, context_, bufs.data(),
                                             static_cast<int>(bufs.size()));
        const VAStatus est = vaEndPicture(dpy_, context_);
        if (rst != VA_STATUS_SUCCESS || est != VA_STATUS_SUCCESS) {
            cleanup();
            err_ = "vaRenderPicture(" + std::to_string((int)rst) + ")/vaEnd(" +
                   std::to_string((int)est) + "=" +
                   vaErrorStr(est) + ") failed frame " +
                   std::to_string(frame_num_);
            ULOG_WARN("va-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        /* The driver accepted the picture as an IDR: consume the queued
         * request here (a failure after this point still submitted an
         * IDR; not consuming would only force the next frame too). */
        if (force_idr) --pending_keyframes_;
        /* Sync on the coded buffer = full encode completion (the
         * recon surfaces become safe to reference / recycle). */
        VAStatus sync = vaSyncBuffer(dpy_, coded, VA_TIMEOUT_INFINITE);
        if (sync != VA_STATUS_SUCCESS)
            sync = vaSyncSurface(dpy_, input);
        if (sync != VA_STATUS_SUCCESS) {
            vaDestroyBuffer(dpy_, coded);
            err_ = std::string("vaSyncBuffer: ") + vaErrorStr(sync) +
                   " frame " + std::to_string(frame_num_);
            ULOG_WARN("va-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        cleanup();

        VACodedBufferSegment* mapped = nullptr;
        if (vaMapBuffer(dpy_, coded, reinterpret_cast<void**>(&mapped)) !=
            VA_STATUS_SUCCESS) {
            vaDestroyBuffer(dpy_, coded);
            err_ = "vaMapBuffer(coded) failed frame " +
                   std::to_string(frame_num_);
            ULOG_WARN("va-direct: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        VACodedBufferSegment* seg = mapped;
        while (seg) {
            auto* next_seg =
                static_cast<VACodedBufferSegment*>(seg->next);
            ULOG_DEBUG("va-direct: frame %d seg size=%u status=%#x",
                       frame_num_, seg->size, seg->status);
            if (seg->size && cb)
                cb(reinterpret_cast<const uint8_t*>(seg->buf),
                   static_cast<int>(seg->size), pts, pts,
                   idr ? 1 : 0, user);
            seg = next_seg;
        }
        vaUnmapBuffer(dpy_, coded);
        vaDestroyBuffer(dpy_, coded);

        last_recon_ = pools_[1][recon_idx_];
        recon_idx_ = (recon_idx_ + 1) % kPoolSize;
        input_idx_ = (input_idx_ + 1) % kPoolSize;
        prev_poc_ = idr ? 0 : pic_order_cnt_;
        /* Type-2 derivation: references run 0,2,4.. (2x frame_num);
         * the next picture after an IDR starts at POC 2. */
        pic_order_cnt_ = idr ? 2 : pic_order_cnt_ + 2;
        frame_num_ = idr ? 1 : frame_num_ + 1;
        if (idr) {
            frames_since_idr_ = 0;
            idr_pic_id_ = (idr_pic_id_ + 1) & 0xffff;
        } else {
            ++frames_since_idr_;
        }
        return UCODEC_OK;
    }

    int gop() const {
        return cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10;
    }

    EncConfig cfg_;
    int coded_size_ = 0;
    int64_t bitrate_ = 0; /* target the per-frame RC buffers carry */
    const CodecDesc* desc_ = nullptr;
    std::string node_;
    int fd_ = -1;
    VADisplay dpy_ = nullptr;
    VAProfile profile_ = VAProfileH264High;
    bool raw_packed_supported_ = false; /* HDR10 SEI gate (P1-6) */
    VAConfigID config_ = VA_INVALID_ID;
    VAContextID context_ = VA_INVALID_ID;
    VASurfaceID pools_[2][kPoolSize] = {};
    unsigned input_idx_ = 0;
    unsigned recon_idx_ = 0;
    VASurfaceID last_recon_ = VA_INVALID_ID;
    int frame_num_ = 0;
    int prev_poc_ = 0;
    int pic_order_cnt_ = 0;
    int frames_since_idr_ = 0;
    int idr_pic_id_ = 0;
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    std::vector<uint8_t> slice_header_;
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_vah264_encoder(const EncConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason,
                                                    ucodec_status* status) {
    auto enc = std::make_unique<VaH264Encoder>(cfg, render_node);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

} // namespace ucodec
