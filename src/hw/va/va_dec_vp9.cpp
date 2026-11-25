// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct VAAPI VP9 decoder (E5c, docs/DESIGN-ENGINES.md section
 * 5.12): the no-parameter-set family - every frame carries its full
 * syntax inline, so the host layer is an uncompressed-header parser
 * plus the 8-slot refresh ring (src/parse/vp9_frame.h,
 * vp9_refs.h). The compressed header (partition 0) and the tile data
 * stay driver-owned: VADecPictureParameterBufferVP9 conveys only the
 * sizes, and the whole frame rides one slice data buffer.
 *
 * ABI per the recorded evidence (FFmpeg n6.1 vaapi_vp9.c + the iHD
 * media_ddi_decode_vp9.cpp): the slice data buffer carries the WHOLE
 * frame from its first byte (uncompressed header included -
 * BSBytesInBuffer = slice_data_size, and the hardware BSD object
 * starts reading at UncompressedHeaderLengthInBytes); exactly one
 * slice data + one slice param buffer per frame (the iHD DDI ignores
 * extra ones); mcomp_filter_type maps the header filtermode through
 * the wrapper's XOR shape (VA numbers are the libvpx INTERP_FILTER
 * values); unused reference slots carry VA_INVALID_ID.
 *
 * Contract notes: Profile0 8-bit 4:2:0 only (anything else fails the
 * session honestly with UNSUPPORTED, like the h264/hevc shapes).
 * Visible frames deliver immediately in decode order; show_frame=0
 * frames hold in their refresh slots and surface only through a
 * later show_existing_frame (the wrapper's observable shape - FFmpeg
 * never outputs invisible frames). Frame geometry changes rebuild the
 * session; references lost with the pool surface as packet errors
 * (the fallback machine's usual diet).
 *
 * PTS (TD-14/P0-3b): the delivered timestamp is the timestamp of the
 * packet that DISPLAYS the frame, plus the frame's display index
 * inside that packet - never the timestamp stored with the referenced
 * picture. The audit's "remember the slot's pts and reuse it for
 * show_existing" hypothesis was measured against the libvpx
 * conformance vector vp90-2-10-show-existing-frame.ivf: the slot rule
 * yields 0 1 1 3 3 3 6 6 7 9 10 9 10 (duplicates and a backwards
 * step at the tail - a player would drop frames), while the displaying
 * packet's timestamp yields 0..12, exactly the container's block
 * timestamps. The referenced SLOT still supplies the picture: that is
 * what the crossval pixel gate pins. Same rule in the libvpx software
 * adapter, see src/sw/vpx_vp9.cpp. */
#include "../../decode/decoder_impl.h"

#include "../../common/dmabuf_export.h"
#include "../../common/uc_log.h"
#include "../../parse/vp9_frame.h"
#include "../../parse/vp9_refs.h"
#include "va_stage.h"

#include <va/va.h>
#include <va/va_dec_vp9.h>
#include <va/va_drm.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace ucodec {

namespace {

constexpr int kMaxSurfaces = 32;
constexpr int kMinSurfaces = 8;
/* 8 refresh slots + current + delivery margin (vp9 promises no DPB
 * depth: 8 refs is the architecture) */
constexpr int kPoolSurfaces = 18;
/* consecutive undeliverable frames before the session reports
 * HW_FAILED (the fallback machine rebuilds on a working engine) */
constexpr int kDeliveryFailureLimit = 8;

class VaVp9Decoder final : public IDecoderImpl {
public:
    VaVp9Decoder(const DecConfig& cfg, const char* render_node)
        : cfg_(cfg), node_(render_node ? render_node : "") {}

    ucodec_status init(std::string* reason) {
        /* Probe-free lazy session: geometry arrives with the first
         * frame (no parameter sets to wait for). */
        (void)reason;
        return UCODEC_OK;
    }

    ~VaVp9Decoder() override { teardown_device(); }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;

        std::vector<parse::Vp9Subframe> frames;
        if (parse::split_vp9_frames(data, size, &frames) == 0)
            return hw_fail("malformed superframe index");

        bool packet_ok = true;
        std::string packet_err;
        /* Display-time PTS rule (TD-14/P0-3b): each displayable frame
         * carries the displaying packet's timestamp advanced by its
         * display index inside the packet (the caller's pts unit is one
         * frame tick, API.md). show_existing re-displays a held picture
         * but occupies this packet's display slot, so it takes this
         * packet's timestamp - the slot-PTS variant was measured wrong
         * on vp90-2-10 (file header). Invisible frames occupy no
         * display slot of their own. */
        int64_t display_ordinal = 0;

        for (const parse::Vp9Subframe& sf : frames) {
            parse::Vp9HeaderState st = hdr_;
            parse::BitReader rb(data + sf.offset, sf.size);
            const parse::Vp9RefView refs = ring_.view();
            if (parse::parse_uncompressed_header(&st, &rb, refs) !=
                parse::Vp9ParseResult::Ok) {
                packet_ok = false;
                packet_err = "uncompressed header rejected";
                break;
            }
            hdr_ = st;
            /* per-segment qmul/lflvl from the parsed quantizer +
             * loopfilter syntax (the VA seg_param rows; FFmpeg derives
             * these right after the header parse) */
            parse::derive_vp9_seg_params(&hdr_);

            const int64_t frame_pts = pts + display_ordinal;

            if (hdr_.show_existing) {
                if (!deliver_existing(cb, hdr_.show_existing_slot,
                                      frame_pts)) {
                    packet_ok = false;
                    packet_err = err_;
                    break;
                }
                ++display_ordinal;
                continue;
            }

            /* direct decode contract: Profile0 8-bit 4:2:0 or Profile2
             * 10-bit 4:2:0 (E5d). VP9 has no 4:2:2 profile; profile 0
             * forces 420, profile 2 carries the depth bit, so
             * profile/bpp are the whole gate. Profile2 12-bit stays
             * outside (no fleet content, no VAAPI 12-bit trial). */
            const bool shape_ok =
                (hdr_.profile == 0 && hdr_.bpp == 8) ||
                (hdr_.profile == 2 && hdr_.bpp == 10);
            if (!shape_ok) {
                err_ = "stream shape outside the direct decode contract "
                       "(Profile0 8-bit / Profile2 10-bit 4:2:0)";
                ULOG_WARN("va-direct-dec: %s (profile %d bpp %d)",
                          err_.c_str(), hdr_.profile, hdr_.bpp);
                return UCODEC_ERR_UNSUPPORTED;
            }

            /* geometry or session shape change (inter frames may take
             * a ref's size): rebuild, like the wrapper's hwaccel
             * re-init. Depth/profile pick the VA config and surface
             * format, so they ride the same check. */
            if (nsurfaces_ > 0 &&
                (hdr_.width != geom_w_ || hdr_.height != geom_h_ ||
                 hdr_.bpp != geom_bpp_ ||
                 hdr_.profile != geom_profile_)) {
                ULOG_WARN("va-direct-dec: frame shape change "
                          "%dx%d/%d-bit -> %dx%d/%d-bit, pool rebuilt",
                          geom_w_, geom_h_, geom_bpp_, hdr_.width,
                          hdr_.height, hdr_.bpp);
                teardown_surfaces();
            }

            if (nsurfaces_ == 0) {
                const ucodec_status stc = build_session();
                if (stc != UCODEC_OK) return stc;
            }

            if (!decode_one_frame(data + sf.offset, sf.size, frame_pts, cb))
                packet_ok = false, packet_err = err_;
            if (!hdr_.invisible) ++display_ordinal;
            if (delivery_failures_ >= kDeliveryFailureLimit) {
                err_ = "delivery pipeline failing (" +
                       std::to_string(delivery_failures_) +
                       " consecutive frames)";
                delivery_failures_ = 0;
                ULOG_WARN("va-direct-dec: %s", err_.c_str());
                return UCODEC_ERR_HW_FAILED;
            }
            if (!packet_ok) break;
        }

        if (!packet_ok) {
            err_ = packet_err;
            ULOG_DEBUG("va-direct-dec: packet error: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        return UCODEC_OK;
    }

    ucodec_status flush(const FrameCb& cb) override {
        /* VP9 output is decode-ordered and already delivered; flush
         * just drops state (FFmpeg vp9_decode_flush shape). */
        (void)cb;
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_VAAPI; }
    const char* engine_id() const override { return "va"; }
    const std::string& last_error() const override { return err_; }

private:
    /* ---- helpers ---------------------------------------------------- */

    ucodec_status hw_fail(const std::string& msg) {
        err_ = msg;
        ULOG_WARN("va-direct-dec: %s", msg.c_str());
        return UCODEC_ERR_HW_FAILED;
    }

    /* ---- surface pool + ref ring hooks ------------------------------ */

    /* Refcounted pool slots (the h264/hevc DPB shape): a keyframe
     * refresh puts one surface into several slots at once - the first
     * single-holder form released surfaces still referenced by other
     * slots and the decode ran into them (caught by the hw-vs-sw
     * crossval: golden/alt blocks reading a re-decoded surface) */
    static int alloc_slot(void* user) {
        auto* self = static_cast<VaVp9Decoder*>(user);
        for (int i = 0; i < self->nsurfaces_; ++i)
            if (self->slot_busy_[i] == 0) {
                self->slot_busy_[i] = 1;
                return i;
            }
        return -1;
    }

    static void retain_slot(void* user, int slot) {
        auto* self = static_cast<VaVp9Decoder*>(user);
        if (slot >= 0 && slot < self->nsurfaces_) ++self->slot_busy_[slot];
    }

    static void release_slot(void* user, int slot) {
        auto* self = static_cast<VaVp9Decoder*>(user);
        if (slot >= 0 && slot < self->nsurfaces_ &&
            self->slot_busy_[slot] > 0)
            --self->slot_busy_[slot];
    }

    /* ---- session materialization ------------------------------------ */

    ucodec_status build_session() {
        /* a previous attempt may have stopped after opening the
         * device (unsupported profile / surfaces): release it before
         * retrying so retries do not leak displays and fds */
        teardown_device();

        fd_ = ::open(node_.empty() ? "/dev/dri/renderD128" : node_.c_str(),
                     O_RDWR | O_CLOEXEC);
        if (fd_ < 0) return hw_fail("open render node failed");
        dpy_ = vaGetDisplayDRM(fd_);
        if (!dpy_) return hw_fail("vaGetDisplayDRM failed");
        int maj = 0, min = 0;
        if (vaInitialize(dpy_, &maj, &min) != VA_STATUS_SUCCESS)
            return hw_fail("vaInitialize failed");

        const VAProfile va_profile = hdr_.profile == 2
                                         ? VAProfileVP9Profile2
                                         : VAProfileVP9Profile0;
        {
            int nprof = vaMaxNumProfiles(dpy_);
            std::vector<VAProfile> profiles(
                static_cast<size_t>(nprof > 0 ? nprof : 0));
            bool have_profile = false;
            if (nprof > 0 &&
                vaQueryConfigProfiles(dpy_, profiles.data(), &nprof) ==
                    VA_STATUS_SUCCESS) {
                for (int i = 0; i < nprof; ++i)
                    if (profiles[static_cast<size_t>(i)] == va_profile)
                        have_profile = true;
            }
            if (!have_profile) {
                err_ = "driver has no VLD profile for this stream shape "
                       "(VA profile " +
                       std::to_string(static_cast<int>(va_profile)) + ")";
                ULOG_WARN("va-direct-dec: %s (bpp %d)", err_.c_str(),
                          hdr_.bpp);
                return UCODEC_ERR_UNSUPPORTED;
            }
        }
        const VAStatus st =
            vaCreateConfig(dpy_, va_profile, VAEntrypointVLD, nullptr, 0,
                           &config_);
        if (st != VA_STATUS_SUCCESS) {
            if (st == VA_STATUS_ERROR_UNSUPPORTED_PROFILE ||
                st == VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT) {
                err_ = "vaCreateConfig(VLD) profile unsupported";
                ULOG_WARN("va-direct-dec: %s", err_.c_str());
                return UCODEC_ERR_UNSUPPORTED;
            }
            return hw_fail("vaCreateConfig(VLD) failed");
        }

        nsurfaces_ = std::clamp(kPoolSurfaces, kMinSurfaces, kMaxSurfaces);
        VASurfaceAttrib sattr[2]{};
        sattr[0].type = VASurfaceAttribPixelFormat;
        sattr[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[0].value.type = VAGenericValueTypeInteger;
        sattr[0].value.value.i = va_stage::fourcc_for_bpp(hdr_.bpp);
        sattr[1].type = VASurfaceAttribUsageHint;
        sattr[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[1].value.type = VAGenericValueTypeInteger;
        sattr[1].value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_DECODER;
        if (vaCreateSurfaces(dpy_, va_stage::rt_format_for_bpp(hdr_.bpp),
                             hdr_.width, hdr_.height, surfaces_, nsurfaces_,
                             sattr, 2) != VA_STATUS_SUCCESS) {
            return hw_fail("vaCreateSurfaces failed");
        }
        slot_busy_.assign(static_cast<size_t>(nsurfaces_), 0);
        geom_w_ = hdr_.width;
        geom_h_ = hdr_.height;
        geom_bpp_ = hdr_.bpp;
        geom_profile_ = hdr_.profile;
        if (vaCreateContext(dpy_, config_, hdr_.width, hdr_.height,
                            VA_PROGRESSIVE, surfaces_, nsurfaces_,
                            &context_) != VA_STATUS_SUCCESS) {
            return hw_fail("vaCreateContext failed");
        }
        parse::Vp9RefHooks hooks;
        hooks.alloc = alloc_slot;
        hooks.retain = retain_slot;
        hooks.release = release_slot;
        hooks.user = this;
        ring_.reset(hooks);
        return UCODEC_OK;
    }

    void teardown_surfaces() {
        if (context_ != VA_INVALID_ID) {
            vaDestroyContext(dpy_, context_);
            context_ = VA_INVALID_ID;
        }
        if (image_ready_) {
            vaDestroyImage(dpy_, image_.image_id);
            image_ = VAImage{};
            image_ready_ = false;
        }
        if (nsurfaces_ > 0) {
            ring_.release_all(); /* slots own surfaces - drop first */
            vaDestroySurfaces(dpy_, surfaces_, nsurfaces_);
            nsurfaces_ = 0;
        }
        slot_busy_.clear();
        ram_buf_.clear();
        geom_w_ = geom_h_ = 0;
        geom_bpp_ = geom_profile_ = 0;
    }

    void teardown_device() {
        teardown_surfaces();
        if (config_ != VA_INVALID_ID) {
            vaDestroyConfig(dpy_, config_);
            config_ = VA_INVALID_ID;
        }
        if (dpy_) {
            vaTerminate(dpy_);
            dpy_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    /* ---- picture pipeline ------------------------------------------- */

    /* Decode one frame: VA submit + slot refresh + delivery. The
     * current frame's surface goes to the refresh slots on success
     * (the alt-ref mechanism: invisible frames live there until a
     * show_existing_frame displays them) or back to the pool when the
     * refresh mask passes it by. */
    bool decode_one_frame(const uint8_t* frame, int size, int64_t pts,
                          const FrameCb& cb) {
        const int surface = ring_.alloc_current();
        if (surface < 0) {
            err_ = "surface pool exhausted";
            ULOG_WARN("va-direct-dec: %s", err_.c_str());
            return false;
        }

        /* FFmpeg vaapi_vp9 start_frame + decode_slice + end_frame:
         * one pic param, one slice param, one slice data (whole
         * frame, header byte included - the iHD DDI ignores extras). */
        if (vaBeginPicture(dpy_, context_, surfaces_[surface]) !=
                VA_STATUS_SUCCESS ||
            !render_picture_params() ||
            !render_slice_data(frame, size)) {
            err_ = err_.empty() ? "VA pipeline submit failed" : err_;
            release_slot(this, surface);
            return false;
        }
        if (vaEndPicture(dpy_, context_) != VA_STATUS_SUCCESS) {
            err_ = "vaEndPicture failed";
            ULOG_WARN("va-direct-dec: %s", err_.c_str());
            release_slot(this, surface);
            return false;
        }

        ring_.refresh(hdr_.refreshrefmask, surface, hdr_.width,
                      hdr_.height, hdr_.keyframe);
        /* drop the allocation's own reference: the picture lives
         * through its refresh-slot retains now (a mask that misses -
         * shown-and-forgotten frames - returns the surface to the
         * pool once this synchronous delivery completes) */
        release_slot(this, surface);

        if (hdr_.invisible) return true; /* alt-ref: stays in slots */
        if (!deliver_surface(surface, pts, cb)) {
            /* delivery failure: escalate through the counter, the
             * decode itself stays healthy (section 5.10 policy) */
            return true;
        }
        return true;
    }

    bool render_picture_params() {
        VADecPictureParameterBufferVP9 pp{};

        pp.frame_width = static_cast<uint16_t>(hdr_.width);
        pp.frame_height = static_cast<uint16_t>(hdr_.height);

        pp.pic_fields.bits.subsampling_x = 1;
        pp.pic_fields.bits.subsampling_y = 1;
        pp.pic_fields.bits.frame_type = hdr_.keyframe ? 0u : 1u;
        pp.pic_fields.bits.show_frame = hdr_.invisible ? 0u : 1u;
        pp.pic_fields.bits.error_resilient_mode =
            hdr_.errorres ? 1u : 0u;
        pp.pic_fields.bits.intra_only = hdr_.intraonly ? 1u : 0u;
        pp.pic_fields.bits.allow_high_precision_mv =
            hdr_.keyframe ? 0u : (hdr_.highprecisionmvs ? 1u : 0u);
        /* the wrapper's mapping: VA values are the libvpx INTERP_
         * FILTER numbers, the header syntax the FFmpeg FilterMode */
        pp.pic_fields.bits.mcomp_filter_type = static_cast<uint32_t>(
            hdr_.filtermode ^ (hdr_.filtermode <= 1 ? 1 : 0));
        pp.pic_fields.bits.frame_parallel_decoding_mode =
            hdr_.parallelmode ? 1u : 0u;
        pp.pic_fields.bits.reset_frame_context =
            static_cast<uint32_t>(hdr_.resetctx);
        pp.pic_fields.bits.refresh_frame_context =
            hdr_.refreshctx ? 1u : 0u;
        pp.pic_fields.bits.frame_context_idx =
            static_cast<uint32_t>(hdr_.framectxid);
        pp.pic_fields.bits.segmentation_enabled =
            hdr_.seg_enabled ? 1u : 0u;
        pp.pic_fields.bits.segmentation_temporal_update =
            hdr_.seg_temporal ? 1u : 0u;
        pp.pic_fields.bits.segmentation_update_map =
            hdr_.seg_update_map ? 1u : 0u;
        pp.pic_fields.bits.last_ref_frame =
            static_cast<uint32_t>(hdr_.refidx[0]);
        pp.pic_fields.bits.last_ref_frame_sign_bias =
            hdr_.signbias[0] ? 1u : 0u;
        pp.pic_fields.bits.golden_ref_frame =
            static_cast<uint32_t>(hdr_.refidx[1]);
        pp.pic_fields.bits.golden_ref_frame_sign_bias =
            hdr_.signbias[1] ? 1u : 0u;
        pp.pic_fields.bits.alt_ref_frame =
            static_cast<uint32_t>(hdr_.refidx[2]);
        pp.pic_fields.bits.alt_ref_frame_sign_bias =
            hdr_.signbias[2] ? 1u : 0u;
        pp.pic_fields.bits.lossless_flag = hdr_.lossless ? 1u : 0u;

        pp.filter_level = static_cast<uint8_t>(hdr_.filter_level);
        pp.sharpness_level = static_cast<uint8_t>(hdr_.sharpness);
        pp.log2_tile_rows = static_cast<uint8_t>(hdr_.log2_tile_rows);
        pp.log2_tile_columns =
            static_cast<uint8_t>(hdr_.log2_tile_cols);
        /* uint8 field: uncompressed headers never reach 255 bytes
         * (marker+sync+quant+seg+tile ~= 30 bytes at 8 segments) */
        if (hdr_.uncompressed_header_size > 255) {
            err_ = "uncompressed header too large for the VA field";
            return false;
        }
        pp.frame_header_length_in_bytes =
            static_cast<uint8_t>(hdr_.uncompressed_header_size);
        pp.first_partition_size =
            static_cast<uint16_t>(hdr_.compressed_header_size);
        pp.profile = static_cast<uint8_t>(hdr_.profile);
        pp.bit_depth = static_cast<uint8_t>(hdr_.bpp);

        for (int i = 0; i < 7; ++i)
            pp.mb_segment_tree_probs[i] = hdr_.seg_prob[i];
        if (hdr_.seg_temporal && hdr_.seg_update_map) {
            for (int i = 0; i < 3; ++i)
                pp.segment_pred_probs[i] = hdr_.seg_pred_prob[i];
        } else {
            std::memset(pp.segment_pred_probs, 255,
                        sizeof(pp.segment_pred_probs));
        }

        for (int i = 0; i < 8; ++i) {
            const parse::Vp9RefSlot& s = ring_.slot(i);
            pp.reference_frames[i] =
                s.valid ? surfaces_[s.surface] : VA_INVALID_ID;
        }

        if (::getenv("UCODEC_VP9_DBG")) {
            fprintf(stderr, "[vp9-dbg] picparam %zu bytes:", sizeof(pp));
            const unsigned char* b =
                reinterpret_cast<const unsigned char*>(&pp);
            for (size_t i = 0; i < sizeof(pp); ++i)
                fprintf(stderr, " %02x", b[i]);
            fprintf(stderr, "\n");
        }
        VABufferID pic_buf = VA_INVALID_ID;
        if (vaCreateBuffer(dpy_, context_, VAPictureParameterBufferType,
                           sizeof(pp), 1, &pp,
                           &pic_buf) != VA_STATUS_SUCCESS ||
            pic_buf == VA_INVALID_ID) {
            err_ = "vaCreateBuffer(pic) failed";
            return false;
        }
        const VAStatus rst = vaRenderPicture(dpy_, context_, &pic_buf, 1);
        vaDestroyBuffer(dpy_, pic_buf);
        if (rst != VA_STATUS_SUCCESS) {
            err_ = "vaRenderPicture(pic) failed";
            return false;
        }
        return true;
    }

    bool render_slice_data(const uint8_t* frame, int size) {
        VASliceParameterBufferVP9 sl{};

        /* FFmpeg vaapi_vp9 decode_slice: size = the whole frame
         * (starting at the uncompressed header), offset 0. */
        sl.slice_data_size = static_cast<uint32_t>(size);
        sl.slice_data_offset = 0;
        sl.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;

        for (int i = 0; i < 8; ++i) {
            const parse::Vp9SegFeat& f = hdr_.feat[i];
            sl.seg_param[i].segment_flags.fields.segment_reference_enabled =
                f.ref_enabled ? 1u : 0u;
            sl.seg_param[i].segment_flags.fields.segment_reference =
                static_cast<uint16_t>(f.ref_val);
            sl.seg_param[i].segment_flags.fields.segment_reference_skipped =
                f.skip_enabled ? 1u : 0u;
            std::memcpy(sl.seg_param[i].filter_level, f.lflvl,
                        sizeof(sl.seg_param[i].filter_level));
            sl.seg_param[i].luma_dc_quant_scale = f.qmul[0][0];
            sl.seg_param[i].luma_ac_quant_scale = f.qmul[0][1];
            sl.seg_param[i].chroma_dc_quant_scale = f.qmul[1][0];
            sl.seg_param[i].chroma_ac_quant_scale = f.qmul[1][1];
        }

        if (::getenv("UCODEC_VP9_DBG")) {
            fprintf(stderr, "[vp9-dbg] sliceparam %zu bytes:",
                    sizeof(sl));
            const unsigned char* b =
                reinterpret_cast<const unsigned char*>(&sl);
            for (size_t i = 0; i < sizeof(sl); ++i)
                fprintf(stderr, " %02x", b[i]);
            fprintf(stderr, "\n[vp9-dbg] slicedata %d bytes\n", size);
        }
        VABufferID param = VA_INVALID_ID, sdata = VA_INVALID_ID;
        if (vaCreateBuffer(dpy_, context_, VASliceParameterBufferType,
                           sizeof(sl), 1, &sl,
                           &param) != VA_STATUS_SUCCESS ||
            vaCreateBuffer(dpy_, context_, VASliceDataBufferType,
                           static_cast<uint32_t>(size), 1,
                           const_cast<uint8_t*>(frame),
                           &sdata) != VA_STATUS_SUCCESS ||
            param == VA_INVALID_ID || sdata == VA_INVALID_ID) {
            if (param != VA_INVALID_ID) vaDestroyBuffer(dpy_, param);
            if (sdata != VA_INVALID_ID) vaDestroyBuffer(dpy_, sdata);
            err_ = "vaCreateBuffer(slice) failed";
            return false;
        }
        VABufferID bufs[2] = {param, sdata};
        const VAStatus rst = vaRenderPicture(dpy_, context_, bufs, 2);
        vaDestroyBuffer(dpy_, param);
        vaDestroyBuffer(dpy_, sdata);
        if (rst != VA_STATUS_SUCCESS) {
            err_ = "vaRenderPicture(slice) failed";
            return false;
        }
        return true;
    }

    /* ---- output delivery -------------------------------------------- */

    /* show_existing_frame: re-display the picture held in the slot,
     * timestamped with the displayed frame's slot in the output
     * sequence (frame_pts, from decode() - the file header records why
     * the held picture's own pts is NOT the answer). */
    bool deliver_existing(const FrameCb& cb, int slot_index,
                          int64_t frame_pts) {
        const parse::Vp9RefSlot& s = ring_.slot(slot_index);
        if (!s.valid || s.surface < 0) {
            /* FFmpeg: "Requested reference %d not available" -> the
             * packet errors (AVERROR_INVALIDDATA shape) */
            err_ = "show_existing references an empty slot";
            ULOG_WARN("va-direct-dec: %s (%d)", err_.c_str(), slot_index);
            return false;
        }
        /* the referenced surface stays owned by its refresh slot */
        return deliver_surface(s.surface, frame_pts, cb);
    }

    /* Sync + output one decoded surface. false = delivery failure
     * (counted; the decode itself stays healthy). */
    bool deliver_surface(int surface, int64_t pts, const FrameCb& cb) {
        /* vaSyncSurface is the async pipeline's completion point; iHD
         * answers VA_STATUS_ERROR_HW_BUSY while the VP9 pipe (extra
         * HUC probability-update stage on CML) is still draining -
         * a transient status whose contract is "retry later", so
         * poll a bounded ~200ms window before reporting a delivery
         * failure. */
        VAStatus sync_st = VA_STATUS_SUCCESS;
        for (int i = 0; i < 100; ++i) {
            sync_st = vaSyncSurface(dpy_, surfaces_[surface]);
            if (sync_st != VA_STATUS_ERROR_HW_BUSY) break;
            ::usleep(2000);
        }
        if (sync_st != VA_STATUS_SUCCESS) {
            ULOG_WARN("va-direct-dec: vaSyncSurface(%#x) failed "
                      "(pts=%lld): %s",
                      surfaces_[surface], (long long)pts,
                      vaErrorStr(sync_st));
            if (::getenv("UCODEC_VP9_DBG")) {
                VASurfaceStatus status = (VASurfaceStatus)0;
                const VAStatus qst = vaQuerySurfaceStatus(
                    dpy_, surfaces_[surface], &status);
                fprintf(stderr,
                        "[vp9-dbg] surface status st=%d val=%#x "
                        "(displayed=0x1 out=0x2 complete=0x4 busy=0x8)\n",
                        (int)qst, (unsigned)status);
            }
            ++delivery_failures_;
            return false;
        }
        if (cfg_.output == UCODEC_OUTPUT_DMABUF) {
            if (!cb.dmabuf) return true;
            ucodec_dmabuf_frame out{};
            DmabufHoldPtr hold;
            std::string err;
            if (!export_dmabuf_surface(dpy_, surfaces_[surface],
                                       geom_w_, geom_h_, &out, &hold,
                                       &err)) {
                ULOG_WARN("va-direct-dec: dmabuf export failed: %s",
                          err.c_str());
                ++delivery_failures_;
                return false;
            }
            out.pts = pts;
            cb.dmabuf(&out, cb.user);
            delivery_failures_ = 0;
            return true;
        }
        if (!cb.ram) return true;
        ucodec_frame out{};
        if (!download_frame(surface, &out)) {
            ULOG_WARN("va-direct-dec: download failed (%s), frame "
                      "dropped",
                      err_.c_str());
            ++delivery_failures_;
            return false;
        }
        out.pts = pts;
        cb.ram(&out, cb.user);
        delivery_failures_ = 0;
        return true;
    }

    bool download_frame(int slot, ucodec_frame* out) {
        int stride = 0;
        /* NV12 at 8-bit, P010 at 10-bit (the public face follows) */
        return va_stage::download(dpy_, surfaces_[slot], geom_bpp_, geom_w_,
                                  geom_h_, &image_, &image_ready_,
                                  &ram_buf_, &stride, out, &err_);
    }

    DecConfig cfg_;
    std::string node_;
    std::string err_;

    int fd_ = -1;
    VADisplay dpy_ = nullptr;
    VAConfigID config_ = VA_INVALID_ID;
    VAContextID context_ = VA_INVALID_ID;
    VASurfaceID surfaces_[kMaxSurfaces] = {};
    int nsurfaces_ = 0;
    std::vector<int> slot_busy_;
    int geom_w_ = 0;
    int geom_h_ = 0;
    int geom_bpp_ = 0;
    int geom_profile_ = 0;

    parse::Vp9HeaderState hdr_;
    parse::Vp9RefRing ring_;

    int delivery_failures_ = 0;
    VAImage image_ = {};
    bool image_ready_ = false;
    std::vector<uint8_t> ram_buf_;
    int ram_stride_ = 0;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_vavp9_decoder(const DecConfig& cfg,
                                                   const char* render_node,
                                                   std::string* reason) {
    auto dec = std::make_unique<VaVp9Decoder>(cfg, render_node);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
