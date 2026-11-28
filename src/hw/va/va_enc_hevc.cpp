// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct VAAPI HEVC encoder: vaCreateConfig/Context + self-generated
 * VPS/SPS/PPS (HEVC bit writer) + VAEnc*ParameterBuffer submission,
 * serving the "va" chain slot for hevc. Replaces the libavcodec
 * wrapper that used to back this slot.
 *
 * Session shape: Main profile, 8-bit 4:2:0, one slice per picture,
 * one short-term reference (low-delay P, no B), POC LSB 8 bits,
 * IDR every GOP. Low-latency sessions use CBR, recording sessions
 * VBR. Packed VPS/SPS/PPS are emitted at every IDR, the packed slice
 * header every picture.
 *
 * P1-5d 10-bit: a bit_depth=10 session selects VAProfileHEVCMain10,
 * P010 surfaces/VAImages (VA_RT_FORMAT_YUV420_10), profile_idc 2 in
 * the packed VPS/SPS PTL (with the Main 10 constraint-flag branch) and
 * bit_depth_minus8 = 2 in the SPS + VA sequence buffer. RAM input is
 * P010 (pass-through) or YUV420P10 (shifted left 6 + interleaved);
 * dmabuf input is DRM_FORMAT_P010. A driver without the Main 10 encode
 * entrypoint refuses at create with UCODEC_ERR_UNSUPPORTED.
 *
 * Flow per frame mirrors va_enc_h264.cpp (libavutil/vaapi_encode.c
 * shape): upload or import the input surface -> render misc/seq
 * params, picture params, packed headers (VPS/SPS/PPS at IDR) + slice
 * header + slice params -> vaEndPicture -> vaSyncBuffer(coded) ->
 * vaMapBuffer(coded) -> deliver segments.
 *
 * P1-2 bitrate retarget: the misc rate-control/HRD and sequence buffers
 * are rebuilt per submission, so a new target applies from the next
 * frame with no session restart. */
#include "../../encode/encoder_impl.h"

#include "../../common/codec_table.h"
#include "../../common/uc_log.h"

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_hevc.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "bitwriter.h"
#include "va_stage.h"

#include <fcntl.h>
#include <unistd.h>

namespace ucodec {

using va::BitWriter;
using va::rbsp_to_ebsp;

namespace {

constexpr int kPoolSize = 4; /* input/recon surfaces */

/* Conservative HEVC level pick. Levels are 30 * level_number; the
 * sample-rate ceilings used here cover the fleet's 240p..4K shapes. */
int guess_level(int width, int height, int fps) {
    const int64_t samples = static_cast<int64_t>(width) * height *
                            (fps > 0 ? fps : 30);
    if (samples <= 1920LL * 1080 * 30) return 120; /* 4.0 */
    if (samples <= 1920LL * 1080 * 60) return 150; /* 5.0 */
    if (samples <= 3840LL * 2160 * 30) return 150; /* 5.0 */
    if (samples <= 3840LL * 2160 * 60) return 153; /* 5.1 */
    return 156;                                    /* 5.2 */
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

/* ---- VPS/SPS/PPS/slice-header writers ---- */

void nal_header(BitWriter& w, int type) {
    w.u1(0);            /* forbidden_zero_bit */
    w.u(static_cast<uint32_t>(type), 6);
    w.u(0, 6);          /* nuh_layer_id */
    w.u(1, 3);          /* nuh_temporal_id_plus1 */
}

/* profile_tier_level(profile_present=1, level_present=1), single
 * sub-layer (max_sub_layers_minus1 == 0). profile_idc 1 = Main,
 * 2 = Main 10 (P1-5d). */
void profile_tier_level(BitWriter& w, int level_idc, int profile_idc) {
    w.u(0, 2); /* general_profile_space */
    w.u1(0);   /* general_tier_flag */
    w.u(static_cast<uint32_t>(profile_idc), 5); /* general_profile_idc */
    /* general_profile_compatibility_flag[1] (Main) and [2] (Main 10). */
    w.u(0x60000000u, 32);
    w.u1(1); /* general_progressive_source_flag */
    w.u1(0); /* general_interlaced_source_flag */
    w.u1(1); /* general_non_packed_constraint_flag */
    w.u1(1); /* general_frame_only_constraint_flag */
    if (profile_idc == 2) {
        /* Main 10 takes the 9-constraint-flag branch (43 bits total:
         * 9 flags + reserved_zero_34bits), then the inbld bit. The
         * values are the profile's own limits: <=12/<=10-bit,
         * 4:2:0, not monochrome, not intra-only. */
        w.u1(1); /* general_max_12bit_constraint_flag */
        w.u1(1); /* general_max_10bit_constraint_flag */
        w.u1(0); /* general_max_8bit_constraint_flag */
        w.u1(0); /* general_max_422chroma_constraint_flag */
        w.u1(1); /* general_max_420chroma_constraint_flag */
        w.u1(0); /* general_max_monochrome_constraint_flag */
        w.u1(0); /* general_intra_constraint_flag */
        w.u1(0); /* general_one_picture_only_constraint_flag */
        w.u1(0); /* general_lower_bit_rate_constraint_flag */
        w.u(0, 32); /* reserved_zero_34bits */
        w.u(0, 2);
    } else {
        /* Main profile takes the reserved_zero_43bits branch, then the
         * single general_inbld_flag/reserved bit. */
        w.u(0, 32);
        w.u(0, 11);
    }
    w.u1(0); /* general_inbld_flag */
    w.u(static_cast<uint32_t>(level_idc), 8); /* general_level_idc */
}

std::vector<uint8_t> write_vps(int level_idc, int profile_idc) {
    BitWriter w;
    nal_header(w, 32); /* VPS */
    w.u(0, 4);         /* vps_video_parameter_set_id */
    w.u1(1);           /* vps_base_layer_internal_flag */
    w.u1(1);           /* vps_base_layer_available_flag */
    w.u(0, 6);         /* vps_max_layers_minus1 */
    w.u(0, 3);         /* vps_max_sub_layers_minus1 */
    w.u1(1);           /* vps_temporal_id_nesting_flag */
    w.u(0xffff, 16);   /* vps_reserved_0xffff_16bits */
    profile_tier_level(w, level_idc, profile_idc);
    w.u1(0);           /* vps_sub_layer_ordering_info_present_flag */
    w.ue(1);           /* vps_max_dec_pic_buffering_minus1 (ref + cur) */
    w.ue(0);           /* vps_max_num_reorder_pics */
    w.ue(0);           /* vps_max_latency_increase_plus1 */
    w.u(0, 6);         /* vps_max_layer_id */
    w.ue(0);           /* vps_num_layer_sets_minus1 */
    w.u1(0);           /* vps_timing_info_present_flag */
    w.u1(0);           /* vps_extension_flag */
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

std::vector<uint8_t> write_sps(int width, int height, int disp_w,
                               int disp_h, int fps, int level_idc,
                               int profile_idc, int bit_depth,
                               const ucodec_color_info* color) {
    BitWriter w;
    nal_header(w, 33); /* SPS */
    w.u(0, 4);         /* sps_video_parameter_set_id */
    w.u(0, 3);         /* sps_max_sub_layers_minus1 */
    w.u1(1);           /* sps_temporal_id_nesting_flag */
    profile_tier_level(w, level_idc, profile_idc);
    w.ue(0);           /* sps_seq_parameter_set_id */
    w.ue(1);           /* chroma_format_idc = 4:2:0 */
    w.ue(static_cast<uint32_t>(width));
    w.ue(static_cast<uint32_t>(height));
    /* The coded surface is min-CB (16) aligned; the conformance window
     * crops back to the display size (4:2:0 -> chroma units, >>1). This
     * is the FFmpeg VAAPI shape and what iHD wants for heights such as
     * 360 (the driver rejects unaligned surface heights). */
    if (width != disp_w || height != disp_h) {
        w.u1(1);       /* conformance_window_flag */
        w.ue(0);       /* conf_win_left_offset */
        w.ue(static_cast<uint32_t>((width - disp_w) / 2));
        w.ue(0);       /* conf_win_top_offset */
        w.ue(static_cast<uint32_t>((height - disp_h) / 2));
    } else {
        w.u1(0);       /* conformance_window_flag */
    }
    w.ue(static_cast<uint32_t>(bit_depth - 8)); /* bit_depth_luma_minus8 */
    w.ue(static_cast<uint32_t>(bit_depth - 8)); /* bit_depth_chroma_minus8 */
    w.ue(4);           /* log2_max_pic_order_cnt_lsb_minus4 = 4 (8 bits) */
    w.u1(0);           /* sps_sub_layer_ordering_info_present_flag */
    w.ue(1);           /* sps_max_dec_pic_buffering_minus1 */
    w.ue(0);           /* sps_max_num_reorder_pics */
    w.ue(0);           /* sps_max_latency_increase_plus1 */
    w.ue(0);           /* log2_min_luma_coding_block_size_minus3 (8) */
    w.ue(2);           /* log2_diff_max_min_luma_coding_block_size (32) */
    w.ue(0);           /* log2_min_luma_transform_block_size_minus2 (4) */
    w.ue(3);           /* log2_diff_max_min_luma_transform_block_size (32) */
    w.ue(3);           /* max_transform_hierarchy_depth_inter */
    w.ue(3);           /* max_transform_hierarchy_depth_intra */
    w.u1(0);           /* scaling_list_enabled_flag */
    w.u1(1);           /* amp_enabled_flag */
    w.u1(0);           /* sample_adaptive_offset_enabled_flag */
    w.u1(0);           /* pcm_enabled_flag */
    w.ue(0);           /* num_short_term_ref_pic_sets (explicit in slice) */
    w.u1(0);           /* long_term_ref_pics_present_flag */
    w.u1(0);           /* sps_temporal_mvp_enabled_flag */
    w.u1(1);           /* strong_intra_smoothing_enabled_flag */
    /* VUI: timing + the requested colour description (P1-6). Without a
     * description the historic timing-only shape is kept bit-exact. */
    w.u1(1);           /* vui_parameters_present_flag */
    w.u1(0);           /* aspect_ratio_info_present_flag */
    w.u1(0);           /* overscan_info_present_flag */
    if (color) {
        w.u1(1);       /* video_signal_type_present_flag */
        w.u(5, 3);     /* video_format = unspecified */
        w.u1(color->range);
        w.u1(1);       /* colour_description_present_flag */
        w.u(color->primaries, 8);
        w.u(color->transfer, 8);
        w.u(color->matrix, 8);
    } else {
        w.u1(0);       /* video_signal_type_present_flag */
    }
    w.u1(0);           /* chroma_loc_info_present_flag */
    w.u1(0);           /* neutral_chroma_indication_flag */
    w.u1(0);           /* field_seq_flag */
    w.u1(0);           /* frame_field_info_present_flag */
    w.u1(0);           /* default_display_window_flag */
    w.u1(1);           /* vui_timing_info_present_flag */
    w.u(1, 32);        /* vui_num_units_in_tick */
    w.u(static_cast<uint32_t>(fps > 0 ? fps : 30), 32);
    w.u1(0);           /* vui_poc_proportional_to_timing_flag */
    w.u1(0);           /* vui_hrd_parameters_present_flag */
    w.u1(0);           /* bitstream_restriction_flag */
    w.u1(0);           /* sps_extension_present_flag */
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

/* HDR10 static metadata SEI (P1-6): prefix SEI carrying the mastering
 * display colour volume (payload 137) and content light level (144).
 * Values are the raw SEI units. */
std::vector<uint8_t> write_sei(const ucodec_color_info& c) {
    BitWriter w;
    nal_header(w, 39); /* PREFIX_SEI */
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
    nal_header(w, 34); /* PPS */
    w.ue(0);           /* pps_pic_parameter_set_id */
    w.ue(0);           /* pps_seq_parameter_set_id */
    w.u1(0);           /* dependent_slice_segments_enabled_flag */
    w.u1(0);           /* output_flag_present_flag */
    w.u(0, 3);         /* num_extra_slice_header_bits */
    w.u1(0);           /* sign_data_hiding_enabled_flag */
    w.u1(0);           /* cabac_init_present_flag */
    w.ue(0);           /* num_ref_idx_l0_default_active_minus1 */
    w.ue(0);           /* num_ref_idx_l1_default_active_minus1 */
    w.se(0);           /* init_qp_minus26 */
    w.u1(0);           /* constrained_intra_pred_flag */
    w.u1(0);           /* transform_skip_enabled_flag */
    w.u1(1);           /* cu_qp_delta_enabled_flag */
    w.ue(2);           /* diff_cu_qp_delta_depth */
    w.se(0);           /* pps_cb_qp_offset */
    w.se(0);           /* pps_cr_qp_offset */
    w.u1(0);           /* pps_slice_chroma_qp_offsets_present_flag */
    w.u1(0);           /* weighted_pred_flag */
    w.u1(0);           /* weighted_bipred_flag */
    w.u1(0);           /* transquant_bypass_enabled_flag */
    w.u1(0);           /* tiles_enabled_flag */
    w.u1(0);           /* entropy_coding_sync_enabled_flag */
    w.u1(1);           /* pps_loop_filter_across_slices_enabled_flag */
    w.u1(0);           /* deblocking_filter_control_present_flag */
    w.u1(0);           /* pps_scaling_list_data_present_flag */
    w.u1(0);           /* lists_modification_present_flag */
    w.ue(0);           /* log2_parallel_merge_level_minus2 */
    w.u1(0);           /* slice_segment_header_extension_present_flag */
    w.u1(0);           /* pps_extension_present_flag */
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

std::vector<uint8_t> write_slice_header(bool idr, int poc_lsb) {
    BitWriter w;
    nal_header(w, idr ? 19 : 1); /* IDR_W_RADL / TRAIL_R */
    w.u1(1);                     /* first_slice_segment_in_pic_flag */
    if (idr) w.u1(0);            /* no_output_of_prior_pics_flag */
    w.ue(0);                     /* slice_pic_parameter_set_id */
    w.ue(static_cast<uint32_t>(idr ? 2 : 1)); /* slice_type I=2 P=1 */
    if (!idr) {
        w.u(static_cast<uint32_t>(poc_lsb & 0xff), 8);
        w.u1(0);        /* short_term_ref_pic_set_sps_flag (explicit) */
        w.ue(1);        /* num_negative_pics */
        w.ue(0);        /* num_positive_pics */
        w.ue(0);        /* delta_poc_s0_minus1 = 0 -> delta -1 */
        w.u1(1);        /* used_by_curr_pic_s0_flag */
    }
    if (!idr) {
        w.u1(0);        /* num_ref_idx_active_override_flag */
        w.ue(0);        /* five_minus_max_num_merge_cand */
    }
    w.se(0);            /* slice_qp_delta */
    w.u1(1);            /* slice_loop_filter_across_slices_enabled_flag */
    w.rbsp_trailing();  /* byte_alignment() */
    return rbsp_to_ebsp(w.bits());
}

/* ---- the encoder session ---- */

class VaHevcEncoder final : public IEncoderImpl {
public:
    explicit VaHevcEncoder(const EncConfig& cfg, const char* render_node)
        : cfg_(cfg), bitrate_(cfg.bitrate),
          node_(render_node ? render_node : "") {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "hevc" || !desc_) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "direct va encoder serves hevc only");
        }
        if (cfg_.bit_depth != 8 && cfg_.bit_depth != 10) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "direct va encoder serves 8/10-bit hevc only");
        }
        if (cfg_.width <= 0 || cfg_.height <= 0 || cfg_.fps <= 0 ||
            cfg_.bitrate <= 0) {
            return fail(reason, UCODEC_ERR_INVALID_ARG,
                        "invalid hevc encoder configuration");
        }
        coded_size_ = coded_size_for(bitrate_);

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

        level_ = guess_level(cfg_.width, cfg_.height, cfg_.fps);
        /* P1-5d: 10-bit 4:2:0 sessions ride HEVC Main 10. The profile
         * picks the config attributes, the surface format and the
         * packed VPS/SPS profile/bit-depth fields. */
        profile_ = cfg_.bit_depth == 10 ? VAProfileHEVCMain10
                                        : VAProfileHEVCMain;
        /* Capability absence is UNSUPPORTED, not a path failure: a
         * driver without the profile's encode entrypoint (e.g. an old
         * VA stack without Main 10 encode) makes the create chain move
         * on with an honest status. */
        {
            VAEntrypoint entries[16]{};
            int n_entries = 0;
            if (vaQueryConfigEntrypoints(dpy_, profile_, entries,
                                         &n_entries) != VA_STATUS_SUCCESS) {
                return fail(reason, UCODEC_ERR_HW_FAILED,
                            "vaQueryConfigEntrypoints failed");
            }
            bool has_slice = false;
            for (int i = 0; i < n_entries; ++i)
                if (entries[i] == VAEntrypointEncSlice) has_slice = true;
            if (!has_slice) {
                return fail(reason, UCODEC_ERR_UNSUPPORTED,
                            cfg_.bit_depth == 10
                                ? "driver has no HEVC Main 10 encode "
                                  "entrypoint"
                                : "driver has no HEVC encode entrypoint");
            }
        }
        const VAEntrypoint entry = VAEntrypointEncSlice;
        /* P1-6: HDR10 SEI rides a raw packed header. The packed-header
         * mask is fixed at vaCreateConfig time, while set_color_info()
         * arrives after create; declare RAW_DATA whenever the driver
         * supports it so a later HDR call can submit the SEI. Drivers
         * without it keep the historic mask and refuse HDR at set time. */
        const bool want_hdr_sei =
            cfg_.has_color &&
            (cfg_.color.mastering_display_present ||
             cfg_.color.content_light_level_present);
        uint32_t wanted_packed =
            VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE;
        VAConfigAttrib attrs[3]{};
        attrs[0].type = VAConfigAttribRateControl;
        attrs[0].value = VA_RC_CBR | VA_RC_VBR;
        attrs[1].type = VAConfigAttribEncPackedHeaders;
        attrs[1].value = wanted_packed | VA_ENC_PACKED_HEADER_RAW_DATA;
        attrs[2].type = VAConfigAttribEncMaxRefFrames;
        attrs[2].value = 1; /* L0=1, L1=0 */
        if (vaGetConfigAttributes(dpy_, profile_, entry,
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
        attrs[1].value = wanted_packed;
        const uint32_t supported = attrs[0].value;
        if (supported == VA_ATTRIB_NOT_SUPPORTED) {
            rc_mode_ = VA_RC_VBR;
        } else if (cfg_.low_latency && (supported & VA_RC_CBR)) {
            rc_mode_ = VA_RC_CBR;
        } else if (supported & VA_RC_VBR) {
            rc_mode_ = VA_RC_VBR;
        } else if (supported & VA_RC_CBR) {
            rc_mode_ = VA_RC_CBR;
        } else {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "driver reports no VBR/CBR encode rc");
        }
        attrs[0].value = rc_mode_;
        VAConfigAttrib config_attrs[2] = {attrs[0], attrs[1]};
        if (vaCreateConfig(dpy_, profile_, entry,
                           config_attrs, 2, &config_) != VA_STATUS_SUCCESS) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "vaCreateConfig failed");
        }

        /* HEVC encode surfaces: min CB size (16) alignment, display size
         * carried in the packed SPS conformance window. */
        surface_w_ = (cfg_.width + 15) & ~15;
        surface_h_ = (cfg_.height + 15) & ~15;

        VASurfaceAttrib sattr[2]{};
        sattr[0].type = VASurfaceAttribPixelFormat;
        sattr[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[0].value.type = VAGenericValueTypeInteger;
        sattr[0].value.value.i =
            cfg_.bit_depth == 10 ? VA_FOURCC_P010 : VA_FOURCC_NV12;
        sattr[1].type = VASurfaceAttribUsageHint;
        sattr[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[1].value.type = VAGenericValueTypeInteger;
        sattr[1].value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER;
        const unsigned rt_format =
            cfg_.bit_depth == 10 ? VA_RT_FORMAT_YUV420_10
                                 : VA_RT_FORMAT_YUV420;
        for (int pool : {0, 1}) {
            VASurfaceID* ids = pools_[pool];
            if (vaCreateSurfaces(dpy_, rt_format, surface_w_,
                                 surface_h_, ids, kPoolSize, sattr, 2) !=
                VA_STATUS_SUCCESS) {
                return fail(reason, UCODEC_ERR_HW_FAILED,
                            "vaCreateSurfaces failed");
            }
        }
        if (vaCreateContext(dpy_, config_, surface_w_, surface_h_,
                            VA_PROGRESSIVE, nullptr, 0, &context_) !=
            VA_STATUS_SUCCESS) {
            return fail(reason, UCODEC_ERR_HW_FAILED,
                        "vaCreateContext failed");
        }
        ULOG_INFO("va-hevc: direct session up on %s (%dx%d, level %d)",
                  node_.c_str(), cfg_.width, cfg_.height, level_);
        return UCODEC_OK;
    }

    ~VaHevcEncoder() override {
        if (context_ != VA_INVALID_ID)
            vaDestroyContext(dpy_, context_);
        for (int pool = 0; pool < 2; ++pool) {
            bool created = false;
            for (int i = 0; i < kPoolSize; ++i)
                if (pools_[pool][i] != VA_INVALID_SURFACE) created = true;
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
        if (cfg_.bit_depth == 10) /* P1-5d: P010/planar 16-bit input */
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
            err_ = "direct va encoder does not accept input format";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width % 2 || cfg_.height % 2) {
            err_ = "va encoder requires even dimensions (4:2:0)";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.bit_depth == 10 &&
            (!frame->data[1] ||
             (frame->format == UCODEC_FMT_YUV420P10 && !frame->data[2]))) {
            err_ = "10-bit va input needs all planes";
            return UCODEC_ERR_INVALID_ARG;
        }

        const VASurfaceID input = pools_[0][input_idx_];
        if (upload_frame(frame, input) != UCODEC_OK)
            return UCODEC_ERR_HW_FAILED;
        return submit_and_collect(frame->pts, input, cb, user);
    }

    /* Zero-copy input: the dmabuf is imported as a VA surface through
     * the prime2/legacy shapes and fed into the pipeline directly.
     * P1-5d: a 10-bit session imports DRM_FORMAT_P010 (the same
     * semi-planar layout its RAM face takes); any other depth/format
     * pairing is refused, never converted behind the caller's back. */
    ucodec_status encode_dmabuf(const ucodec_dmabuf_frame* in, PacketCb cb,
                                void* user) override {
        if (!in) return UCODEC_ERR_INVALID_ARG;
        const bool ten_bit = cfg_.bit_depth == 10;
        const uint32_t want_fmt = ten_bit ? 0x30313050u /* DRM_FORMAT_P010 */
                                          : 0x3231564eu /* DRM_FORMAT_NV12 */;
        if (in->drm_format != want_fmt || in->plane_count != 2)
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
        const unsigned fourcc = ten_bit ? VA_FOURCC_P010 : VA_FOURCC_NV12;
        const unsigned rt_format =
            ten_bit ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;

        VASurfaceAttrib attrs[3]{};
        for (int i = 0; i < 3; ++i) attrs[i].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[0].type = VASurfaceAttribPixelFormat;
        attrs[0].value.type = VAGenericValueTypeInteger;
        attrs[0].value.value.i = static_cast<int>(fourcc);
        attrs[1].type = VASurfaceAttribMemoryType;
        attrs[1].value.type = VAGenericValueTypeInteger;
        attrs[2].type = VASurfaceAttribExternalBufferDescriptor;
        attrs[2].value.type = VAGenericValueTypePointer;

        VASurfaceID surface = VA_INVALID_SURFACE;
        VAStatus st = VA_STATUS_SUCCESS;
        if (in->modifier != 0) {
            VADRMPRIMESurfaceDescriptor prime{};
            prime.fourcc = fourcc;
            prime.width = static_cast<uint32_t>(surface_w_);
            prime.height = static_cast<uint32_t>(surface_h_);
            prime.num_objects = 1;
            prime.objects[0].fd = in->fd[0];
            prime.objects[0].size = static_cast<uint32_t>(
                in->offset[1] + in->stride[1] * (surface_h_ / 2));
            prime.objects[0].drm_format_modifier = in->modifier;
            prime.num_layers = 1;
            prime.layers[0].drm_format = in->drm_format;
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
            st = vaCreateSurfaces(dpy_, rt_format, surface_w_, surface_h_,
                                  &surface, 1, attrs, 3);
        }
        if (st != VA_STATUS_SUCCESS) {
            const uintptr_t fd_up = static_cast<uintptr_t>(in->fd[0]);
            VASurfaceAttribExternalBuffers ext{};
            ext.pixel_format = fourcc;
            ext.width = static_cast<uint32_t>(surface_w_);
            ext.height = static_cast<uint32_t>(surface_h_);
            ext.num_planes = 2;
            ext.pitches[0] = in->stride[0];
            ext.pitches[1] = in->stride[1];
            ext.offsets[0] = in->offset[0];
            ext.offsets[1] = in->offset[1];
            ext.buffers = const_cast<uintptr_t*>(&fd_up);
            ext.num_buffers = 1;
            ext.data_size = static_cast<uint32_t>(
                in->offset[1] + in->stride[1] * (surface_h_ / 2));
            attrs[1].value.value.i = static_cast<int>(
                VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME);
            attrs[2].value.value.p = &ext;
            st = vaCreateSurfaces(dpy_, rt_format, surface_w_, surface_h_,
                                  &surface, 1, attrs, 3);
            if (st != VA_STATUS_SUCCESS) {
                err_ = std::string("dmabuf import: ") + vaErrorStr(st);
                ULOG_WARN("va-hevc: %s", err_.c_str());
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
        /* No lookahead/B frames: every frame completes in its call. */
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
     * session restart and no forced IDR. */
    ucodec_status set_bitrate(int64_t bps) override {
        if (bps == bitrate_) return UCODEC_OK;
        bitrate_ = bps;
        coded_size_ = coded_size_for(bitrate_);
        return UCODEC_OK;
    }

    /* P1-6: the packed SPS and HDR10 SEI are generated at every IDR from
     * cfg_; no open driver state depends on the description. */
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
        ULOG_WARN("va-hevc: %s", msg.c_str());
        return st;
    }

    ucodec_status upload_frame(const ucodec_frame* frame, VASurfaceID dst) {
        const bool ten_bit = cfg_.bit_depth == 10;
        VAImageFormat fmt{};
        if (ten_bit) {
            /* P1-5d: iHD's P010 encode-image shape (2 bytes/sample,
             * 10 bits in the high bits, interleaved UV), queried from
             * the driver like the decode staging does. */
            fmt = va_stage::image_format_for(dpy_, 10);
        } else {
            fmt.fourcc = VA_FOURCC_NV12;
            fmt.byte_order = VA_LSB_FIRST;
            fmt.bits_per_pixel = 12;
        }
        VAImage image{};
        image.image_id = VA_INVALID_ID;
        if (vaCreateImage(dpy_, &fmt, cfg_.width, cfg_.height, &image) !=
            VA_STATUS_SUCCESS) {
            err_ = "vaCreateImage failed";
            return UCODEC_ERR_HW_FAILED;
        }
        void* mapped = nullptr;
        if (vaMapBuffer(dpy_, image.buf, &mapped) != VA_STATUS_SUCCESS) {
            vaDestroyImage(dpy_, image.image_id);
            err_ = "vaMapBuffer(image) failed";
            return UCODEC_ERR_HW_FAILED;
        }
        uint8_t* y = static_cast<uint8_t*>(mapped) + image.offsets[0];
        uint8_t* uv = static_cast<uint8_t*>(mapped) + image.offsets[1];
        if (!ten_bit) {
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
        } else if (frame->format == UCODEC_FMT_P010) {
            /* P010 is the image layout already: 2 bytes/sample with the
             * 10 significant bits in the high bits, UV interleaved. */
            const size_t row_bytes = static_cast<size_t>(cfg_.width) * 2;
            for (int yrow = 0; yrow < cfg_.height; ++yrow)
                std::memcpy(y + yrow * image.pitches[0],
                            frame->data[0] + yrow * frame->linesize[0],
                            row_bytes);
            for (int uvrow = 0; uvrow < cfg_.height / 2; ++uvrow)
                std::memcpy(uv + uvrow * image.pitches[1],
                            frame->data[1] + uvrow * frame->linesize[1],
                            row_bytes);
        } else {
            /* UCODEC_FMT_YUV420P10 (10 bits in the LOW bits, planar) ->
             * P010 staging: shift left by 6, interleave U/V. */
            for (int yrow = 0; yrow < cfg_.height; ++yrow) {
                uint8_t* d = y + yrow * image.pitches[0];
                const uint8_t* s =
                    frame->data[0] + yrow * frame->linesize[0];
                for (int x = 0; x < cfg_.width; ++x) {
                    uint16_t v = 0;
                    std::memcpy(&v, s + 2 * x, sizeof(v));
                    v = static_cast<uint16_t>(v << 6);
                    std::memcpy(d + 2 * x, &v, sizeof(v));
                }
            }
            for (int uvrow = 0; uvrow < cfg_.height / 2; ++uvrow) {
                uint8_t* d = uv + uvrow * image.pitches[1];
                const uint8_t* u =
                    frame->data[1] + uvrow * frame->linesize[1];
                const uint8_t* v =
                    frame->data[2] + uvrow * frame->linesize[2];
                for (int x = 0; x < cfg_.width / 2; ++x) {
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
        const int poc = idr ? 0 : (prev_poc_ + 1) & 0xff;
        const int profile_idc = cfg_.bit_depth == 10 ? 2 : 1; /* Main/Main10 */
        const uint8_t depth_minus8 =
            static_cast<uint8_t>(cfg_.bit_depth - 8);
        std::vector<VABufferID> bufs;
        auto cleanup = [&]() {
            for (VABufferID id : bufs)
                if (id != VA_INVALID_ID) vaDestroyBuffer(dpy_, id);
        };

        {
            VAEncMiscParameterRateControl rc{};
            rc.bits_per_second = static_cast<uint32_t>(bitrate_);
            rc.target_percentage = 100;
            rc.window_size = 1000;
            rc.min_qp = 0;
            bufs.push_back(make_misc_buffer(
                dpy_, context_, VAEncMiscParameterTypeRateControl, &rc,
                sizeof(rc)));
            VAEncMiscParameterHRD hrd{};
            hrd.buffer_size = static_cast<uint32_t>(
                cfg_.low_latency
                    ? std::max<int64_t>(bitrate_ / cfg_.fps, 1)
                    : bitrate_);
            hrd.initial_buffer_fullness = hrd.buffer_size;
            bufs.push_back(make_misc_buffer(dpy_, context_,
                                            VAEncMiscParameterTypeHRD, &hrd,
                                            sizeof(hrd)));
            VAEncMiscParameterFrameRate fr{};
            fr.framerate = (1u << 16) | static_cast<unsigned>(cfg_.fps);
            bufs.push_back(make_misc_buffer(
                dpy_, context_, VAEncMiscParameterTypeFrameRate, &fr,
                sizeof(fr)));
        }

        {
            VAEncSequenceParameterBufferHEVC vseq{};
            vseq.general_profile_idc =
                static_cast<uint8_t>(profile_idc); /* Main / Main 10 */
            vseq.general_level_idc = static_cast<uint8_t>(level_);
            vseq.general_tier_flag = 0; /* Main tier */
            vseq.intra_period = static_cast<uint32_t>(gop());
            vseq.intra_idr_period = static_cast<uint32_t>(gop());
            vseq.ip_period = 1;
            vseq.bits_per_second = static_cast<uint32_t>(bitrate_);
            vseq.pic_width_in_luma_samples =
                static_cast<uint16_t>(surface_w_);
            vseq.pic_height_in_luma_samples =
                static_cast<uint16_t>(surface_h_);
            vseq.seq_fields.bits.chroma_format_idc = 1;
            vseq.seq_fields.bits.bit_depth_luma_minus8 = depth_minus8;
            vseq.seq_fields.bits.bit_depth_chroma_minus8 = depth_minus8;
            vseq.seq_fields.bits.strong_intra_smoothing_enabled_flag = 1;
            vseq.seq_fields.bits.amp_enabled_flag = 1;
            vseq.seq_fields.bits.sample_adaptive_offset_enabled_flag = 0;
            vseq.seq_fields.bits.sps_temporal_mvp_enabled_flag = 0;
            vseq.log2_min_luma_coding_block_size_minus3 = 0;
            vseq.log2_diff_max_min_luma_coding_block_size = 2;
            vseq.log2_min_transform_block_size_minus2 = 0;
            vseq.log2_diff_max_min_transform_block_size = 3;
            vseq.max_transform_hierarchy_depth_inter = 3;
            vseq.max_transform_hierarchy_depth_intra = 3;
            /* VUI lives in the packed SPS; the VA sequence buffer keeps
             * it off (the FFmpeg VAAPI shape - iHD rejected the
             * duplicated VUI). */
            vseq.vui_parameters_present_flag = 0;
            VABufferID seq_buf = VA_INVALID_ID;
            vaCreateBuffer(dpy_, context_, VAEncSequenceParameterBufferType,
                           sizeof(vseq), 1, &vseq, &seq_buf);
            bufs.push_back(seq_buf);
        }

        VAEncSliceParameterBufferHEVC vslice{};
        vslice.slice_segment_address = 0;
        vslice.num_ctu_in_slice = static_cast<uint32_t>(
            ((cfg_.width + 31) / 32) * ((cfg_.height + 31) / 32));
        vslice.slice_type = static_cast<uint8_t>(idr ? 2 : 1);
        vslice.slice_pic_parameter_set_id = 0;
        vslice.num_ref_idx_l0_active_minus1 = 0;
        vslice.num_ref_idx_l1_active_minus1 = 0;
        vslice.max_num_merge_cand = 5;
        vslice.slice_qp_delta = 0;
        vslice.slice_fields.bits.last_slice_of_pic_flag = 1;
        vslice.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag =
            1;
        for (int i = 0; i < 15; ++i) {
            vslice.ref_pic_list0[i].picture_id = VA_INVALID_SURFACE;
            vslice.ref_pic_list0[i].flags = VA_PICTURE_HEVC_INVALID;
            vslice.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
            vslice.ref_pic_list1[i].flags = VA_PICTURE_HEVC_INVALID;
        }

        VAEncPictureParameterBufferHEVC vpic{};
        vpic.decoded_curr_pic.picture_id = pools_[1][recon_idx_];
        vpic.decoded_curr_pic.pic_order_cnt = poc;
        vpic.decoded_curr_pic.flags = 0;
        for (int i = 0; i < 15; ++i) {
            vpic.reference_frames[i].picture_id = VA_INVALID_SURFACE;
            vpic.reference_frames[i].flags = VA_PICTURE_HEVC_INVALID;
        }
        if (!idr && last_recon_ != VA_INVALID_SURFACE) {
            vpic.reference_frames[0].picture_id = last_recon_;
            vpic.reference_frames[0].pic_order_cnt = prev_poc_;
            vpic.reference_frames[0].flags =
                VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
            vslice.ref_pic_list0[0] = vpic.reference_frames[0];
        }
        vpic.collocated_ref_pic_index = 0xff;
        vpic.pic_init_qp = 26;
        vpic.diff_cu_qp_delta_depth = 2;
        vpic.num_ref_idx_l0_default_active_minus1 = 0;
        vpic.num_ref_idx_l1_default_active_minus1 = 0;
        vpic.slice_pic_parameter_set_id = 0;
        vpic.nal_unit_type = static_cast<uint8_t>(idr ? 19 : 1);
        vpic.pic_fields.bits.idr_pic_flag = idr ? 1 : 0;
        vpic.pic_fields.bits.coding_type = idr ? 1 : 2; /* I / P */
        vpic.pic_fields.bits.reference_pic_flag = 1;
        vpic.pic_fields.bits.cu_qp_delta_enabled_flag = 1;
        vpic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1;
        vpic.pic_fields.bits.no_output_of_prior_pics_flag = 0;

        const uint8_t sc[4] = {0, 0, 0, 1};
        auto with_sc = [&](const std::vector<uint8_t>& nal) {
            std::vector<uint8_t> v(sc, sc + 4);
            v.insert(v.end(), nal.begin(), nal.end());
            return v;
        };
        auto add_packed = [&](uint32_t type,
                              const std::vector<uint8_t>& data) {
            VABufferID param = VA_INVALID_ID, payload = VA_INVALID_ID;
            VAEncPackedHeaderParameterBuffer p{};
            p.type = type;
            p.bit_length = static_cast<uint32_t>(data.size() * 8);
            p.has_emulation_bytes = 1;
            vaCreateBuffer(dpy_, context_,
                           VAEncPackedHeaderParameterBufferType,
                           sizeof(p), 1, &p, &param);
            vaCreateBuffer(dpy_, context_,
                           VAEncPackedHeaderDataBufferType, data.size(), 1,
                           const_cast<uint8_t*>(data.data()), &payload);
            bufs.push_back(param);
            bufs.push_back(payload);
        };
        if (idr) {
            /* VAEncPackedHeaderSequence carries the complete parameter
             * set: VPS + SPS + PPS concatenated (the FFmpeg VAAPI shape,
             * and what iHD expects). */
            std::vector<uint8_t> seq =
                with_sc(write_vps(level_, profile_idc));
            const std::vector<uint8_t> sps =
                with_sc(write_sps(surface_w_, surface_h_, cfg_.width,
                                  cfg_.height, cfg_.fps, level_, profile_idc,
                                  cfg_.bit_depth,
                                  cfg_.has_color ? &cfg_.color : nullptr));
            const std::vector<uint8_t> pps = with_sc(write_pps());
            seq.insert(seq.end(), sps.begin(), sps.end());
            seq.insert(seq.end(), pps.begin(), pps.end());
            add_packed(VAEncPackedHeaderHEVC_VPS, seq);
            /* P1-6: HDR10 static metadata as a raw packed prefix SEI
             * (after the parameter sets, before the slice). */
            if (cfg_.has_color &&
                (cfg_.color.mastering_display_present ||
                 cfg_.color.content_light_level_present)) {
                add_packed(VAEncPackedHeaderRawData,
                           with_sc(write_sei(cfg_.color)));
            }
        }
        const std::vector<uint8_t> slice_hdr =
            with_sc(write_slice_header(idr, poc));
        add_packed(VAEncPackedHeaderHEVC_Slice, slice_hdr);

        VABufferID coded = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAEncCodedBufferType, coded_size_, 1,
                       nullptr, &coded);
        vpic.coded_buf = coded;
        VABufferID pic_buf = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAEncPictureParameterBufferType,
                       sizeof(vpic), 1, &vpic, &pic_buf);
        bufs.push_back(pic_buf);

        VABufferID slice_buf = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAEncSliceParameterBufferType,
                       sizeof(vslice), 1, &vslice, &slice_buf);
        bufs.push_back(slice_buf);

        VAStatus bp = vaBeginPicture(dpy_, context_, input);
        if (bp != VA_STATUS_SUCCESS) {
            cleanup();
            err_ = std::string("vaBeginPicture: ") + vaErrorStr(bp) +
                   " frame " + std::to_string(frame_num_);
            ULOG_WARN("va-hevc: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        const VAStatus rst = vaRenderPicture(dpy_, context_, bufs.data(),
                                             static_cast<int>(bufs.size()));
        const VAStatus est = vaEndPicture(dpy_, context_);
        if (rst != VA_STATUS_SUCCESS || est != VA_STATUS_SUCCESS) {
            cleanup();
            err_ = "vaRenderPicture(" + std::to_string((int)rst) + ")/vaEnd(" +
                   std::to_string((int)est) + "=" + vaErrorStr(est) +
                   ") failed frame " + std::to_string(frame_num_);
            ULOG_WARN("va-hevc: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        /* Driver accepted the picture as an IDR: consume the queued
         * request (the IDR reset below is authoritative). */
        if (force_idr) --pending_keyframes_;
        VAStatus sync = vaSyncBuffer(dpy_, coded, VA_TIMEOUT_INFINITE);
        if (sync != VA_STATUS_SUCCESS)
            sync = vaSyncSurface(dpy_, input);
        if (sync != VA_STATUS_SUCCESS) {
            vaDestroyBuffer(dpy_, coded);
            err_ = std::string("vaSyncBuffer: ") + vaErrorStr(sync) +
                   " frame " + std::to_string(frame_num_);
            ULOG_WARN("va-hevc: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        cleanup();

        VACodedBufferSegment* mapped = nullptr;
        if (vaMapBuffer(dpy_, coded, reinterpret_cast<void**>(&mapped)) !=
            VA_STATUS_SUCCESS) {
            vaDestroyBuffer(dpy_, coded);
            err_ = "vaMapBuffer(coded) failed frame " +
                   std::to_string(frame_num_);
            ULOG_WARN("va-hevc: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        VACodedBufferSegment* seg = mapped;
        while (seg) {
            auto* next_seg = static_cast<VACodedBufferSegment*>(seg->next);
            if (seg->size && cb)
                cb(reinterpret_cast<const uint8_t*>(seg->buf),
                   static_cast<int>(seg->size), pts, pts, idr ? 1 : 0,
                   user);
            seg = next_seg;
        }
        vaUnmapBuffer(dpy_, coded);
        vaDestroyBuffer(dpy_, coded);

        last_recon_ = pools_[1][recon_idx_];
        recon_idx_ = (recon_idx_ + 1) % kPoolSize;
        input_idx_ = (input_idx_ + 1) % kPoolSize;
        prev_poc_ = poc;
        ++frame_num_;
        if (idr) {
            frames_since_idr_ = 0;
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
    int surface_w_ = 0, surface_h_ = 0; /* min-CB aligned coded surface */
    const CodecDesc* desc_ = nullptr;
    std::string node_;
    int fd_ = -1;
    VADisplay dpy_ = nullptr;
    VAProfile profile_ = VAProfileHEVCMain;
    bool raw_packed_supported_ = false; /* HDR10 SEI gate (P1-6) */
    VAConfigID config_ = VA_INVALID_ID;
    VAContextID context_ = VA_INVALID_ID;
    VASurfaceID pools_[2][kPoolSize] = {};
    unsigned input_idx_ = 0;
    unsigned recon_idx_ = 0;
    VASurfaceID last_recon_ = VA_INVALID_SURFACE;
    int frame_num_ = 0;
    int prev_poc_ = 0;
    int frames_since_idr_ = 0;
    int level_ = 120;
    uint32_t rc_mode_ = VA_RC_VBR;
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_vahevc_encoder(const EncConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason,
                                                    ucodec_status* status) {
    auto enc = std::make_unique<VaHevcEncoder>(cfg, render_node);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

} // namespace ucodec
