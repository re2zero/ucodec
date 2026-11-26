// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct VAAPI H.264 decoder (E5a, docs/DESIGN-ENGINES.md section
 * 5.10): the VLD host layer - Annex-B NAL split, SPS/PPS/slice header
 * parsing, POC derivation, DPB/reference-list management - lives in
 * src/parse/ (engine-neutral, unit-tested without a GPU); this adapter
 * maps the host state onto VA parameter buffers and drives the
 * vaBeginPicture/vaRenderPicture/vaEndPicture pipeline.
 *
 * ABI per the recorded evidence (FFmpeg n6.1 hwaccel + iHD DDI): the
 * slice data buffer carries the raw slice NAL (NAL header byte
 * included, emulation prevention bytes intact, no start code);
 * slice_data_bit_offset counts bits after EP removal from the NAL
 * header to the first slice-data bit (libva va.h contract); decode
 * slice_type uses the spec enumeration (P=0/B=1/I=2 - FFmpeg
 * get_slice_type and the iHD DDI agree).
 *
 * Contract notes: 8-bit 4:2:0 progressive streams only (anything else
 * fails the session honestly and the chain falls through); output in
 * presentation order with the wrapper's reorder semantics (SPS VUI
 * num_reorder, adaptive growth, key/mmco boundaries, recovery gate);
 * frame_num gaps fabricate short-ref filler entries aliasing the
 * previous reference's surface (FFmpeg hwaccel shares the buffer too)
 * and are not emitted as output. */
#include "../../decode/decoder_impl.h"

#include "../../common/dmabuf_export.h"
#include "../../common/uc_log.h"
#include "../../parse/h264_dpb.h"
#include "../../parse/h264_ps.h"
#include "../../parse/h264_slice.h"

#include <va/va.h>
#include <va/va_drm.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace ucodec {

namespace {

using parse::H264DpbPic;
using parse::H264Pps;
using parse::H264RefEntry;
using parse::H264SliceHeader;
using parse::H264Sps;

constexpr int kMaxSurfaces = 32;
constexpr int kMinSurfaces = 8;
/* consecutive undeliverable frames before the session reports
 * HW_FAILED (the fallback machine rebuilds on a working engine) */
constexpr int kDeliveryFailureLimit = 8;
constexpr int kPocMax = 0x7fffffff;

/* VA profile per H.264 profile_idc; -1 = unsupported family. Baseline
 * rides the Main config (libva 2.22 deprecates the Baseline profile
 * and drivers accept baseline slices under it - the wrapper's generic
 * hwaccel runs through the same driver path). */
int va_profile_of(int profile_idc) {
    switch (profile_idc) {
        case 66: /* baseline */
        case 77: return VAProfileH264Main;
        case 100: return VAProfileH264High;
        default: return -1;
    }
}

class VaH264Decoder final : public IDecoderImpl {
public:
    VaH264Decoder(const DecConfig& cfg, const char* render_node)
        : cfg_(cfg), node_(render_node ? render_node : "") {}

    ucodec_status init(std::string* reason) {
        /* The VA session materializes lazily: the surface pool needs
         * the first SPS (coded size, profile, DPB depth). Probe-free
         * init means a broken device surfaces as first-packet
         * HW_FAILED and the chain state machine takes over - the same
         * honest shape the wrapper's get_format gate provides. */
        (void)reason;
        return UCODEC_OK;
    }

    ~VaH264Decoder() override { teardown_device(); }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        std::vector<parse::RawNal> nals;
        if (!parse::split_annexb(data, size, &nals))
            return hw_fail("no NAL units in packet");

        std::vector<uint8_t> scratch;
        bool packet_ok = true;
        std::string packet_err;

        for (const parse::RawNal& nal : nals) {
            if (nal.type == 7 || nal.type == 8) { /* SPS / PPS */
                int rbsp_size = 0;
                const uint8_t* rbsp =
                    rbsp_of(nal, scratch, &rbsp_size);
                parse::BitReader rb(rbsp, rbsp_size);
                const bool ok =
                    nal.type == 7 ? ps_.put_sps(&rb) : ps_.put_pps(&rb);
                if (!ok) {
                    /* FFmpeg discards a bad parameter set and keeps
                     * going; record but continue this packet. */
                    packet_ok = false;
                    packet_err =
                        nal.type == 7 ? "SPS rejected" : "PPS rejected";
                }
                continue;
            }
            if (nal.type != 1 && nal.type != 5) continue; /* slices only */

            int rbsp_size = 0;
            const uint8_t* rbsp = rbsp_of(nal, scratch, &rbsp_size);
            H264SliceHeader sh;
            if (!probe_pps_id(rbsp, rbsp_size, &sh)) {
                packet_ok = false;
                packet_err = "slice header unreadable";
                break;
            }
            const parse::H264Pps* pps = ps_.pps(sh.pps_id);
            const parse::H264Sps* sps = pps ? ps_.sps(pps->sps_id) : nullptr;
            if (!pps || !sps) {
                /* Dirty join or lost parameter sets: honest packet
                 * error - the fallback machine owns recovery. */
                packet_ok = false;
                packet_err = "slice references missing parameter set";
                break;
            }
            parse::BitReader rb(rbsp, rbsp_size);
            if (!parse::parse_slice_header(&rb, nal.type, nal.ref_idc, *pps,
                                           *sps, &sh)) {
                packet_ok = false;
                packet_err = "slice header rejected";
                break;
            }
            if (sh.picture_structure != 3) {
                err_ = "field-coded stream (progressive only)";
                ULOG_WARN("va-direct-dec: %s", err_.c_str());
                return UCODEC_ERR_HW_FAILED;
            }

            if (sh.first_mb_in_slice == 0) {
                /* New picture; finish the pending one (multi-AU
                 * packets ride the FFmpeg field_end shape) and deliver
                 * whatever became ready - held entries must not pile
                 * up across a multi-picture packet (the pool holds
                 * only the reorder window's worth). */
                if (cur_pic_) {
                    finish_pending(*cur_sps_);
                    deliver_ready(cb);
                }
                ucodec_status st = start_picture(*sps, sh, pts, cb);
                if (st != UCODEC_OK) {
                    deliver_ready(cb);
                    return st;
                }
                cur_sh_ = sh;
            } else if (!cur_pic_) {
                packet_ok = false;
                packet_err = "slice without picture start";
                break;
            }

            if (!submit_slice(*pps, sh, nal)) {
                decode_ok_ = false;
                packet_ok = false;
                packet_err = err_;
                break;
            }
        }

        if (cur_pic_ && cur_sps_) finish_pending(*cur_sps_);
        deliver_ready(cb);

        /* Honest escalation: decoded-but-undeliverable frames must not
         * silently vanish (spec section 2 invariant). A burst of
         * delivery failures = a broken pipeline; surface HW_FAILED so
         * the chain's error machine rebuilds on a working engine. */
        if (delivery_failures_ >= kDeliveryFailureLimit) {
            err_ = "delivery pipeline failing (" +
                   std::to_string(delivery_failures_) +
                   " consecutive frames)";
            delivery_failures_ = 0;
            ULOG_WARN("va-direct-dec: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }

        if (!packet_ok) {
            err_ = packet_err;
            ULOG_DEBUG("va-direct-dec: packet error: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        return UCODEC_OK;
    }

    ucodec_status flush(const FrameCb& cb) override {
        if (cur_pic_ && cur_sps_) finish_pending(*cur_sps_);
        dpb_.drain();
        deliver_ready(cb);
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_VAAPI; }
    const char* engine_id() const override { return "va"; }
    const std::string& last_error() const override { return err_; }

private:
    /* ---- helpers ---------------------------------------------------- */

    /* RBSP view of a NAL (header byte skipped, EP removed when
     * present - the scratch vector owns the unescaped copy). */
    static const uint8_t* rbsp_of(const parse::RawNal& nal,
                                  std::vector<uint8_t>& scratch,
                                  int* size) {
        const uint8_t* rbsp =
            parse::unescape_rbsp(nal.data + 1, nal.size - 1, &scratch);
        *size = rbsp == scratch.data()
                    ? static_cast<int>(scratch.size())
                    : nal.size - 1;
        return rbsp;
    }

    ucodec_status hw_fail(const std::string& msg) {
        err_ = msg;
        ULOG_WARN("va-direct-dec: %s", msg.c_str());
        return UCODEC_ERR_HW_FAILED;
    }

    /* ---- surface pool + DPB hooks ----------------------------------- */

    static int alloc_slot(void* user) {
        auto* self = static_cast<VaH264Decoder*>(user);
        for (int i = 0; i < self->nsurfaces_; ++i)
            if (self->slot_refs_[i] == 0) {
                self->slot_refs_[i] = 1;
                return i;
            }
        return -1;
    }

    static void retain_slot(void* user, int slot) {
        auto* self = static_cast<VaH264Decoder*>(user);
        if (slot >= 0 && slot < self->nsurfaces_) ++self->slot_refs_[slot];
    }

    static void release_slot(void* user, int slot) {
        auto* self = static_cast<VaH264Decoder*>(user);
        if (slot >= 0 && slot < self->nsurfaces_ &&
            self->slot_refs_[slot] > 0)
            --self->slot_refs_[slot];
    }

    /* ---- session materialization ------------------------------------ */

    ucodec_status build_session(const parse::H264Sps& sps) {
        const int profile = va_profile_of(sps.profile_idc);
        if (profile < 0 || sps.chroma_format_idc != 1 || sps.mb_aff ||
            !sps.frame_mbs_only_flag) {
            err_ = "stream shape outside the direct decode contract "
                   "(8-bit 4:2:0 progressive)";
            ULOG_WARN("va-direct-dec: %s (profile %d csc %d)", err_.c_str(),
                      sps.profile_idc, sps.chroma_format_idc);
            return UCODEC_ERR_UNSUPPORTED;
        }

        fd_ = ::open(node_.empty() ? "/dev/dri/renderD128" : node_.c_str(),
                     O_RDWR | O_CLOEXEC);
        if (fd_ < 0) return hw_fail("open render node failed");
        dpy_ = vaGetDisplayDRM(fd_);
        if (!dpy_) return hw_fail("vaGetDisplayDRM failed");
        int maj = 0, min = 0;
        if (vaInitialize(dpy_, &maj, &min) != VA_STATUS_SUCCESS)
            return hw_fail("vaInitialize failed");

        /* Baseline lacks a VLD entrypoint on some drivers - the Main
         * config accepts the same streams (the wrapper rides generic
         * hwaccel through the same driver path). */
        const VAStatus st = vaCreateConfig(
            dpy_, static_cast<VAProfile>(profile), VAEntrypointVLD,
            nullptr, 0, &config_);
        if (st != VA_STATUS_SUCCESS)
            return hw_fail("vaCreateConfig(VLD) failed");

        /* Surface pool: refs + reorder/gap-filler margin, wrapper
         * scale (libavcodec's hwaccel pool runs 25 surfaces). The
         * SETTABLE flags are load-bearing (the E3/E4 trap twice over:
         * flags=0 makes the driver ignore PixFmt/UsageHint). */
        nsurfaces_ = std::clamp(sps.ref_frame_count + 10, kMinSurfaces,
                                kMaxSurfaces);
        VASurfaceAttrib sattr[2]{};
        sattr[0].type = VASurfaceAttribPixelFormat;
        sattr[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[0].value.type = VAGenericValueTypeInteger;
        sattr[0].value.value.i = VA_FOURCC_NV12;
        sattr[1].type = VASurfaceAttribUsageHint;
        sattr[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[1].value.type = VAGenericValueTypeInteger;
        sattr[1].value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_DECODER;
        if (vaCreateSurfaces(dpy_, VA_RT_FORMAT_YUV420, sps.coded_width(),
                             sps.coded_height(), surfaces_, nsurfaces_,
                             sattr, 2) != VA_STATUS_SUCCESS) {
            return hw_fail("vaCreateSurfaces failed");
        }
        slot_refs_.assign(static_cast<size_t>(nsurfaces_), 0);
        if (vaCreateContext(dpy_, config_, sps.coded_width(),
                            sps.coded_height(), VA_PROGRESSIVE, surfaces_,
                            nsurfaces_,
                            &context_) != VA_STATUS_SUCCESS) {
            return hw_fail("vaCreateContext failed");
        }
        parse::H264DpbHooks hooks;
        hooks.alloc = alloc_slot;
        hooks.retain = retain_slot;
        hooks.release = release_slot;
        hooks.user = this;
        dpb_.reset(sps, hooks);
        return UCODEC_OK;
    }

    /* SPS change inside a live session: drain, rebuild the pool (a
     * resolution switch rides the same path as a fresh session).
     * DPB continuity: the old sequence's queue is delivered through the
     * callback before its surfaces die - the reorder tail of a segment
     * that ended without a flush (a cross-SPS join) would otherwise be
     * lost silently. The caller guarantees the rebuild sits on an IDR
     * boundary, so nothing still queued is needed as a reference. */
    ucodec_status rebuild_for_sps(const parse::H264Sps& sps,
                                  const FrameCb& cb) {
        if (cur_pic_) finish_pending(*cur_sps_);
        dpb_.drain();
        deliver_ready(cb);
        dpb_.destroy();
        cur_pic_ = nullptr;
        cur_sps_ = nullptr;
        teardown_surfaces();
        return build_session(sps);
    }

    void teardown_surfaces() {
        for (VABufferID id : slice_bufs_)
            if (id != VA_INVALID_ID) vaDestroyBuffer(dpy_, id);
        slice_bufs_.clear();
        begun_ = false;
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
            vaDestroySurfaces(dpy_, surfaces_, nsurfaces_);
            nsurfaces_ = 0;
        }
        slot_refs_.clear();
        ram_buf_.clear();
        ram_stride_ = 0;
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

    /* Minimal pre-read of the slice header to find the pps id (the
     * full parse needs the resolved SPS bounds). */
    static bool probe_pps_id(const uint8_t* rbsp, int size,
                             H264SliceHeader* sh) {
        parse::BitReader rb(rbsp, size);
        rb.ue(); /* first_mb_in_slice */
        rb.ue(); /* slice_type */
        sh->pps_id = static_cast<int>(rb.ue());
        return !rb.overread();
    }

    ucodec_status start_picture(const parse::H264Sps& sps,
                                const H264SliceHeader& sh, int64_t pts,
                                const FrameCb& cb) {
        const bool session_needed = nsurfaces_ == 0;
        const bool sps_changed =
            !session_needed && std::memcmp(&active_sps_, &sps,
                                           sizeof(H264Sps)) != 0;
        if (session_needed) {
            const ucodec_status st = build_session(sps);
            if (st != UCODEC_OK) return st;
            active_sps_ = sps;
            sps_rebuild_pending_ = false;
        } else if (sps_changed) {
            const bool size_changed =
                sps.coded_width() != active_sps_.coded_width() ||
                sps.coded_height() != active_sps_.coded_height();
            if (size_changed) {
                /* Pool geometry is part of the context: rebuild now. */
                ULOG_WARN("va-direct-dec: SPS size change, pool rebuilt");
                const ucodec_status st = rebuild_for_sps(sps, cb);
                if (st != UCODEC_OK) return st;
                sps_rebuild_pending_ = false;
            } else if (sh.idr_flag) {
                /* The driver context caches the SPS it was created from
                 * (POC/frame_num scaling, DPB depth, profile). Measured
                 * on iHD 2026-11-26: a session created from a va-encoder
                 * SPS decoded an x264 segment's P/B frames with wrong
                 * pixels until the context was rebuilt (TD-29). An IDR is
                 * the only safe anchor: its references are cleared by
                 * definition, so draining the DPB loses no picture the
                 * stream still needs. */
                ULOG_WARN("va-direct-dec: SPS content change (same size, "
                          "IDR anchored), session rebuilt");
                const ucodec_status st = rebuild_for_sps(sps, cb);
                if (st != UCODEC_OK) return st;
                sps_rebuild_pending_ = false;
            } else {
                /* Mid-GOP parameter set change: rebinding the context
                 * now would drop reference pictures the open GOP still
                 * needs. Keep decoding on the old context and rebuild at
                 * the next IDR (documented contract: a content change
                 * takes effect at the next IDR boundary). */
                ULOG_WARN("va-direct-dec: SPS content change (same size) "
                          "without an IDR anchor; rebuild deferred to the "
                          "next IDR");
                sps_rebuild_pending_ = true;
            }
            active_sps_ = sps;
        } else if (sps_rebuild_pending_ && sh.idr_flag) {
            ULOG_WARN("va-direct-dec: deferred SPS rebuild at IDR");
            const ucodec_status st = rebuild_for_sps(sps, cb);
            if (st != UCODEC_OK) return st;
            sps_rebuild_pending_ = false;
        }

        decode_ok_ = true;
        cur_pic_ = dpb_.start_frame(sps, sh);
        if (!cur_pic_) {
            int busy = 0;
            for (int r : slot_refs_)
                if (r > 0) ++busy;
            err_ = "DPB picture start failed (surfaces=" +
                   std::to_string(nsurfaces_) + " busy=" +
                   std::to_string(busy) + ")";
            ULOG_WARN("va-direct-dec: %s", err_.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        cur_pic_->pts = pts;
        cur_sps_ = &active_sps_; /* outlives the picture (member copy) */
        return UCODEC_OK;
    }

    void finish_pending(const parse::H264Sps& sps) {
        if (begun_) {
            if (!slice_bufs_.empty()) {
                const VAStatus rst = vaRenderPicture(
                    dpy_, context_, slice_bufs_.data(),
                    static_cast<int>(slice_bufs_.size()));
                for (VABufferID id : slice_bufs_)
                    vaDestroyBuffer(dpy_, id);
                slice_bufs_.clear();
                if (rst != VA_STATUS_SUCCESS) {
                    err_ = "vaRenderPicture(slices) failed";
                    decode_ok_ = false;
                    ULOG_WARN("va-direct-dec: %s", err_.c_str());
                }
            }
            if (vaEndPicture(dpy_, context_) != VA_STATUS_SUCCESS) {
                err_ = "vaEndPicture failed";
                decode_ok_ = false;
                ULOG_WARN("va-direct-dec: %s", err_.c_str());
            }
            begun_ = false;
        }
        dpb_.finish_frame(sps, cur_sh_, decode_ok_);
        cur_pic_ = nullptr;
        cur_sps_ = nullptr;
    }

    bool submit_slice(const parse::H264Pps& pps, const H264SliceHeader& sh,
                      const parse::RawNal& nal) {
        std::vector<VABufferID> bufs;
        auto cleanup = [&]() {
            for (VABufferID id : bufs)
                if (id != VA_INVALID_ID) vaDestroyBuffer(dpy_, id);
        };

        if (!begun_) {
            if (vaBeginPicture(dpy_, context_,
                               surfaces_[cur_pic_->slot]) !=
                VA_STATUS_SUCCESS) {
                err_ = "vaBeginPicture failed";
                return false;
            }
            begun_ = true;
            if (!render_picture_params(pps, sh)) {
                cleanup();
                return false;
            }
        }
        (void)cleanup;

        /* Slice parameter buffer (FFmpeg vaapi_h264.c fill shape). */
        VASliceParameterBufferH264 sp{};
        sp.slice_data_size = static_cast<uint32_t>(nal.size);
        sp.slice_data_offset = 0;
        sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sp.slice_data_bit_offset =
            static_cast<uint16_t>(sh.slice_data_bit_offset);
        sp.first_mb_in_slice =
            static_cast<uint16_t>(sh.first_mb_in_slice);
        sp.slice_type = static_cast<uint8_t>(sh.slice_type);
        sp.direct_spatial_mv_pred_flag = static_cast<uint8_t>(
            sh.is_b() ? sh.direct_spatial_mv_pred : 0);
        sp.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(
            sh.list_count > 0 ? sh.ref_count[0] - 1 : 0);
        sp.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(
            sh.list_count > 1 ? sh.ref_count[1] - 1 : 0);
        sp.cabac_init_idc = static_cast<uint8_t>(sh.cabac_init_idc);
        sp.slice_qp_delta = static_cast<int8_t>(sh.qp - pps.init_qp);
        sp.disable_deblocking_filter_idc =
            static_cast<uint8_t>(sh.disable_deblocking_filter_idc);
        sp.slice_alpha_c0_offset_div2 =
            static_cast<int8_t>(sh.slice_alpha_c0_offset_div2);
        sp.slice_beta_offset_div2 =
            static_cast<int8_t>(sh.slice_beta_offset_div2);
        sp.luma_log2_weight_denom =
            static_cast<uint8_t>(sh.luma_log2_weight_denom);
        sp.chroma_log2_weight_denom =
            static_cast<uint8_t>(sh.chroma_log2_weight_denom);

        parse::H264RefEntry lists[2][parse::H264Dpb::kMaxList];
        if (!dpb_.build_ref_lists(*cur_sps_, sh, lists)) {
            err_ = "reference list build failed";
            cleanup();
            return false;
        }
        fill_ref_pic_list(sp.RefPicList0, lists[0]);
        fill_ref_pic_list(sp.RefPicList1, lists[1]);
        fill_weight_table(sp, sh);

        VABufferID param = VA_INVALID_ID, sdata = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VASliceParameterBufferType,
                       sizeof(sp), 1, &sp, &param);
        /* The raw NAL (header byte included, EP bytes intact): the
         * driver removes EP bytes itself (va.h contract). */
        vaCreateBuffer(dpy_, context_, VASliceDataBufferType,
                       static_cast<uint32_t>(nal.size), 1,
                       const_cast<uint8_t*>(nal.data), &sdata);
        if (param == VA_INVALID_ID || sdata == VA_INVALID_ID) {
            if (param != VA_INVALID_ID) vaDestroyBuffer(dpy_, param);
            if (sdata != VA_INVALID_ID) vaDestroyBuffer(dpy_, sdata);
            err_ = "vaCreateBuffer(slice) failed";
            return false;
        }
        /* FFmpeg's issue shape: slice buffers accumulate and ALL of
         * them render in one vaRenderPicture call right before
         * vaEndPicture - iHD rejects the per-slice render form on
         * multi-slice pictures (r600 accepts both). */
        slice_bufs_.push_back(param);
        slice_bufs_.push_back(sdata);
        return true;
    }

    bool render_picture_params(const parse::H264Pps& pps,
                               const H264SliceHeader& sh) {
        const parse::H264Sps& sps = *cur_sps_;
        VAPictureParameterBufferH264 pp{};
        fill_pic(&pp.CurrPic, cur_pic_);

        /* ReferenceFrames: short refs then long refs (FFmpeg
         * fill_vaapi_ReferenceFrames order); everything else invalid -
         * a zero entry is a live surface id (the E4 ghost-DPB trap). */
        int n = 0;
        auto add = [&](const parse::H264DpbPic* pic) {
            if (n < 16 && pic && pic->is_ref)
                fill_pic(&pp.ReferenceFrames[n++], pic);
        };
        for (int i = 0; i < dpb_.short_count(); ++i)
            add(dpb_.short_at(i));
        for (int i = 0; i < 16; ++i) add(dpb_.long_at(i));
        for (int i = n; i < 16; ++i) {
            pp.ReferenceFrames[i].picture_id = VA_INVALID_ID;
            pp.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
        }

        pp.picture_width_in_mbs_minus1 =
            static_cast<uint16_t>(sps.mb_width - 1);
        pp.picture_height_in_mbs_minus1 =
            static_cast<uint16_t>(sps.mb_height - 1);
        pp.bit_depth_luma_minus8 = 0;
        pp.bit_depth_chroma_minus8 = 0;
        pp.num_ref_frames = static_cast<uint8_t>(sps.ref_frame_count);
        pp.seq_fields.bits.chroma_format_idc =
            static_cast<uint32_t>(sps.chroma_format_idc);
        pp.seq_fields.bits.residual_colour_transform_flag =
            static_cast<uint32_t>(sps.residual_color_transform_flag);
        pp.seq_fields.bits.gaps_in_frame_num_value_allowed_flag =
            static_cast<uint32_t>(sps.gaps_in_frame_num_allowed_flag);
        pp.seq_fields.bits.frame_mbs_only_flag =
            static_cast<uint32_t>(sps.frame_mbs_only_flag);
        pp.seq_fields.bits.mb_adaptive_frame_field_flag =
            static_cast<uint32_t>(sps.mb_aff);
        pp.seq_fields.bits.direct_8x8_inference_flag =
            static_cast<uint32_t>(sps.direct_8x8_inference_flag);
        pp.seq_fields.bits.MinLumaBiPredSize8x8 =
            sps.level_idc >= 31 ? 1u : 0u; /* A.3.3.2 */
        pp.seq_fields.bits.log2_max_frame_num_minus4 =
            static_cast<uint32_t>(sps.log2_max_frame_num - 4);
        pp.seq_fields.bits.pic_order_cnt_type =
            static_cast<uint32_t>(sps.poc_type);
        pp.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 =
            static_cast<uint32_t>(sps.log2_max_poc_lsb - 4);
        pp.seq_fields.bits.delta_pic_order_always_zero_flag =
            static_cast<uint32_t>(sps.delta_pic_order_always_zero_flag);
        pp.pic_init_qp_minus26 = static_cast<int8_t>(pps.init_qp - 26);
        pp.pic_init_qs_minus26 = static_cast<int8_t>(pps.init_qs - 26);
        pp.chroma_qp_index_offset =
            static_cast<int8_t>(pps.chroma_qp_index_offset[0]);
        pp.second_chroma_qp_index_offset =
            static_cast<int8_t>(pps.chroma_qp_index_offset[1]);
        pp.pic_fields.bits.entropy_coding_mode_flag =
            static_cast<uint32_t>(pps.cabac);
        pp.pic_fields.bits.weighted_pred_flag =
            static_cast<uint32_t>(pps.weighted_pred);
        pp.pic_fields.bits.weighted_bipred_idc =
            static_cast<uint32_t>(pps.weighted_bipred_idc);
        pp.pic_fields.bits.transform_8x8_mode_flag =
            static_cast<uint32_t>(pps.transform_8x8_mode);
        pp.pic_fields.bits.field_pic_flag = 0; /* progressive contract */
        pp.pic_fields.bits.constrained_intra_pred_flag =
            static_cast<uint32_t>(pps.constrained_intra_pred);
        pp.pic_fields.bits.pic_order_present_flag =
            static_cast<uint32_t>(pps.pic_order_present);
        pp.pic_fields.bits.deblocking_filter_control_present_flag =
            static_cast<uint32_t>(
                pps.deblocking_filter_parameters_present);
        pp.pic_fields.bits.redundant_pic_cnt_present_flag =
            static_cast<uint32_t>(pps.redundant_pic_cnt_present);
        pp.pic_fields.bits.reference_pic_flag = sh.nal_ref_idc ? 1u : 0u;
        pp.frame_num = static_cast<uint16_t>(sh.frame_num);

        VABufferID pic_buf = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAPictureParameterBufferType,
                       sizeof(pp), 1, &pp, &pic_buf);

        /* IQ matrix: the PPS's final scaling lists (FFmpeg memcpy
         * shape: the six 4x4 lists + the two 8x8 luma lists). */
        VAIQMatrixBufferH264 iq{};
        std::memcpy(iq.ScalingList4x4, pps.scaling_list4x4,
                    sizeof(iq.ScalingList4x4));
        std::memcpy(iq.ScalingList8x8[0], pps.scaling_list8x8[0],
                    sizeof(iq.ScalingList8x8[0]));
        std::memcpy(iq.ScalingList8x8[1], pps.scaling_list8x8[1],
                    sizeof(iq.ScalingList8x8[1]));
        VABufferID iq_buf = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAIQMatrixBufferType, sizeof(iq), 1,
                       &iq, &iq_buf);

        VABufferID bufs[2] = {pic_buf, iq_buf};
        const VAStatus rst = vaRenderPicture(dpy_, context_, bufs, 2);
        vaDestroyBuffer(dpy_, pic_buf);
        vaDestroyBuffer(dpy_, iq_buf);
        if (rst != VA_STATUS_SUCCESS) {
            err_ = "vaRenderPicture(pic/iq) failed";
            return false;
        }
        return true;
    }

    static void fill_pic(VAPictureH264* dst, const parse::H264DpbPic* pic) {
        dst->picture_id = static_cast<VASurfaceID>(pic->slot);
        dst->frame_idx = pic->va_frame_idx();
        dst->flags = pic->va_flags();
        dst->TopFieldOrderCnt =
            pic->field_poc[0] == kPocMax ? 0 : pic->field_poc[0];
        dst->BottomFieldOrderCnt =
            pic->field_poc[1] == kPocMax ? 0 : pic->field_poc[1];
    }

    static void fill_ref_pic_list(VAPictureH264 dst[32],
                                  const parse::H264RefEntry* entries) {
        for (int i = 0; i < 32; ++i) {
            if (entries[i].slot >= 0) {
                dst[i].picture_id =
                    static_cast<VASurfaceID>(entries[i].slot);
                dst[i].frame_idx = entries[i].frame_idx;
                dst[i].flags = entries[i].flags;
                dst[i].TopFieldOrderCnt = entries[i].top_poc;
                dst[i].BottomFieldOrderCnt = entries[i].bottom_poc;
            } else {
                dst[i].picture_id = VA_INVALID_ID;
                dst[i].flags = VA_PICTURE_H264_INVALID;
                dst[i].frame_idx = 0;
                dst[i].TopFieldOrderCnt = 0;
                dst[i].BottomFieldOrderCnt = 0;
            }
        }
    }

    static void fill_weight_table(VASliceParameterBufferH264& sp,
                                  const H264SliceHeader& sh) {
        /* The parse layer pre-fills every entry with its effective
         * value (parsed or inferred per spec 7.4.3.2) - the VA plain
         * table copies verbatim. */
        sp.luma_weight_l0_flag =
            static_cast<uint8_t>(sh.luma_weight_flag[0]);
        sp.chroma_weight_l0_flag =
            static_cast<uint8_t>(sh.chroma_weight_flag[0]);
        sp.luma_weight_l1_flag =
            static_cast<uint8_t>(sh.luma_weight_flag[1]);
        sp.chroma_weight_l1_flag =
            static_cast<uint8_t>(sh.chroma_weight_flag[1]);
        for (int i = 0; i < 32; ++i) {
            sp.luma_weight_l0[i] = sh.luma_weight[0][i];
            sp.luma_offset_l0[i] = sh.luma_offset[0][i];
            sp.luma_weight_l1[i] = sh.luma_weight[1][i];
            sp.luma_offset_l1[i] = sh.luma_offset[1][i];
            for (int j = 0; j < 2; ++j) {
                sp.chroma_weight_l0[i][j] = sh.chroma_weight[0][i][j];
                sp.chroma_offset_l0[i][j] = sh.chroma_offset[0][i][j];
                sp.chroma_weight_l1[i][j] = sh.chroma_weight[1][i][j];
                sp.chroma_offset_l1[i][j] = sh.chroma_offset[1][i][j];
            }
        }
    }

    /* ---- output delivery -------------------------------------------- */

    void deliver_ready(const FrameCb& cb) {
        while (parse::H264DpbPic* pic = dpb_.pop_output()) {
            if (pic->slot < 0) continue;
            {
                const VAStatus st =
                    vaSyncSurface(dpy_, surfaces_[pic->slot]);
                if (st != VA_STATUS_SUCCESS) {
                    ULOG_WARN("va-direct-dec: vaSyncSurface(%#x) failed: "
                              "%s",
                              surfaces_[pic->slot], vaErrorStr(st));
                    continue;
                }
            }
            if (cfg_.output == UCODEC_OUTPUT_DMABUF) {
                if (!cb.dmabuf) continue;
                ucodec_dmabuf_frame out{};
                DmabufHoldPtr hold;
                std::string err;
                if (!export_dmabuf_surface(dpy_, surfaces_[pic->slot],
                                           active_sps_.width(),
                                           active_sps_.height(), &out,
                                           &hold, &err)) {
                    ULOG_WARN("va-direct-dec: dmabuf export failed: %s",
                              err.c_str());
                    ++delivery_failures_;
                    continue;
                }
                out.pts = pic->pts;
                cb.dmabuf(&out, cb.user);
                delivery_failures_ = 0;
                continue;
            }
            if (!cb.ram) continue;
            ucodec_frame out{};
            if (!download_frame(pic->slot, &out)) {
                ULOG_WARN("va-direct-dec: download failed (%s), "
                          "frame dropped",
                          err_.c_str());
                ++delivery_failures_;
                continue;
            }
            out.pts = pic->pts;
            cb.ram(&out, cb.user);
        }
    }

    bool download_frame(int slot, ucodec_frame* out) {
        const int w = active_sps_.width();
        const int h = active_sps_.height();
        if (w <= 0 || h <= 0) return false;
        if (!image_ready_) {
            VAImageFormat fmt{};
            fmt.fourcc = VA_FOURCC_NV12;
            fmt.byte_order = VA_LSB_FIRST;
            fmt.bits_per_pixel = 12;
            if (vaCreateImage(dpy_, &fmt, w, h, &image_) !=
                    VA_STATUS_SUCCESS ||
                image_.image_id == VA_INVALID_ID) {
                err_ = "vaCreateImage failed";
                return false;
            }
            image_ready_ = true;
        }
        if (vaGetImage(dpy_, surfaces_[slot], 0, 0, w, h, image_.image_id) !=
            VA_STATUS_SUCCESS) {
            err_ = "vaGetImage failed";
            return false;
        }
        void* mapped = nullptr;
        if (vaMapBuffer(dpy_, image_.buf, &mapped) != VA_STATUS_SUCCESS) {
            err_ = "vaMapBuffer(image) failed";
            return false;
        }
        /* Stage into our NV12 layout: the callback pointers stay valid
         * for the callback scope. */
        ram_stride_ = (w + 63) & ~63;
        const size_t need = static_cast<size_t>(ram_stride_) * h * 3 / 2;
        if (ram_buf_.size() < need) ram_buf_.resize(need);
        const uint8_t* src_y =
            static_cast<const uint8_t*>(mapped) + image_.offsets[0];
        const uint8_t* src_uv =
            static_cast<const uint8_t*>(mapped) + image_.offsets[1];
        uint8_t* dst_y = ram_buf_.data();
        uint8_t* dst_uv = dst_y + static_cast<size_t>(ram_stride_) * h;
        for (int row = 0; row < h; ++row)
            std::memcpy(dst_y + static_cast<size_t>(row) * ram_stride_,
                        src_y + static_cast<size_t>(row) * image_.pitches[0],
                        static_cast<size_t>(w));
        for (int row = 0; row < h / 2; ++row)
            std::memcpy(dst_uv + static_cast<size_t>(row) * ram_stride_,
                        src_uv + static_cast<size_t>(row) * image_.pitches[1],
                        static_cast<size_t>(w));
        vaUnmapBuffer(dpy_, image_.buf);
        out->data[0] = dst_y;
        out->data[1] = dst_uv;
        out->linesize[0] = ram_stride_;
        out->linesize[1] = ram_stride_;
        out->format = UCODEC_FMT_NV12;
        out->width = w;
        out->height = h;
        return true;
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
    std::vector<int> slot_refs_;
    bool begun_ = false;
    std::vector<VABufferID> slice_bufs_; /* one picture's slices, FFmpeg
                                            issue shape */

    parse::H264ParamSets ps_;
    parse::H264Dpb dpb_;
    parse::H264Sps active_sps_{};
    /* Same-size SPS content change seen without an IDR anchor: the
     * context rebuild waits for the next IDR (start_picture). */
    bool sps_rebuild_pending_ = false;
    const parse::H264Sps* cur_sps_ = nullptr;
    H264DpbPic* cur_pic_ = nullptr;
    H264SliceHeader cur_sh_{};
    bool decode_ok_ = true;

    int delivery_failures_ = 0;
    VAImage image_ = {};
    bool image_ready_ = false;
    std::vector<uint8_t> ram_buf_;
    int ram_stride_ = 0;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_vah264_decoder(const DecConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason) {
    auto dec = std::make_unique<VaH264Decoder>(cfg, render_node);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
