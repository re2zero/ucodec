// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct VAAPI HEVC decoder (E5b, docs/DESIGN-ENGINES.md section
 * 5.11): the VLD host layer - Annex-B NAL split, VPS/SPS/PPS parsing,
 * slice segment headers, POC derivation, DPB/RPS management, reference
 * lists and the output policy - lives in src/parse/ (engine-neutral,
 * unit-tested without a GPU); this adapter maps the host state onto
 * the VA hevc parameter buffers and drives the
 * vaBeginPicture/vaRenderPicture/vaEndPicture pipeline.
 *
 * ABI per the recorded evidence (FFmpeg n6.1 vaapi_hevc.c): the slice
 * data buffer carries the raw slice NAL (2-byte NAL header included,
 * emulation prevention bytes intact, no start code);
 * slice_data_byte_offset counts bytes from the NAL header over the
 * EP-removed stream, +1 for the byte_alignment bit (the
 * (get_bits_count + 1 + 7) / 8 shape); ReferenceFrames holds 15
 * entries in DPB order annotated with the RPS-kind bits, and the
 * slice RefPicList stores indices into it (surface+POC match);
 * prediction weights arrive as deltas against 1 << denom; entry
 * points are parsed by the host but not passed (the wrapper's
 * recorded shape).
 *
 * Contract notes: Main/Main-Still 8-bit 4:2:0 progressive streams
 * including temporal sub-layers (anything else fails the session
 * honestly with UNSUPPORTED and the caller sees it - the create-time
 * dispatch already fell through to the wrapper once); output in
 * presentation order under the FFmpeg output policy (num_reorder_pics
 * window, bumping, sequence counters); missing RPS references alias
 * the previous reference's surface (section 5.10 concealment policy);
 * RASL frames at a CRA join are skipped like the wrapper does. */
#include "../../decode/decoder_impl.h"

#include "../../common/ffmpeg_util.h"
#include "../../common/uc_log.h"
#include "../../parse/hevc_dpb.h"
#include "../../parse/hevc_ps.h"
#include "../../parse/hevc_slice.h"
#include "va_stage.h"

#include <va/va.h>
#include <va/va_dec_hevc.h>
#include <va/va_drm.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace ucodec {

namespace {

using parse::HevcDpbPic;
using parse::HevcPps;
using parse::HevcRefEntry;
using parse::HevcSliceHeader;
using parse::HevcSliceView;
using parse::HevcSps;

constexpr int kMaxSurfaces = 32;
constexpr int kMinSurfaces = 8;
/* consecutive undeliverable frames before the session reports
 * HW_FAILED (the fallback machine rebuilds on a working engine) */
constexpr int kDeliveryFailureLimit = 8;
/* FFmpeg INT_MAX marker for the RASL random-access window */
constexpr int kMaxRaInitial = 0x7fffffff;

/* Probe the slice header prefix (first-slice flag, IRAP
 * no-output flag, pps id) to resolve the parameter sets before the
 * full parse - the full parse needs the resolved SPS bounds. */
struct SlicePrefixProbe {
    int first_slice = 1;
    int pps_id = 0;
};

bool probe_slice_prefix(const uint8_t* rbsp, int size, bool irap,
                        SlicePrefixProbe* out) {
    parse::BitReader rb(rbsp, size);
    if (rb.overread()) return false;
    out->first_slice = static_cast<int>(rb.u1());
    if (irap) rb.u1(); /* no_output_of_prior_pics_flag */
    out->pps_id = static_cast<int>(rb.ue());
    return !rb.overread();
}

class VaHevcDecoder final : public IDecoderImpl {
public:
    VaHevcDecoder(const DecConfig& cfg, const char* render_node)
        : cfg_(cfg), node_(render_node ? render_node : "") {}

    ucodec_status init(std::string* reason) {
        /* The VA session materializes lazily: the surface pool needs
         * the first SPS (coded size, DPB depth). Probe-free init
         * means a broken device surfaces as first-packet HW_FAILED
         * and the chain state machine takes over. */
        (void)reason;
        return UCODEC_OK;
    }

    ~VaHevcDecoder() override { teardown_device(); }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        std::vector<parse::RawNal> nals;
        if (!parse::split_annexb(data, size, &nals))
            return hw_fail("no NAL units in packet");

        /* split_annexb reports the h264 5-bit type field; HEVC uses
         * (byte0 >> 1) & 0x3f - derive it here, NAL by NAL. */
        auto nal_type_of = [](const parse::RawNal& nal) {
            return nal.size >= 1
                       ? static_cast<int>((nal.data[0] >> 1) & 0x3f)
                       : -1;
        };

        /* FFmpeg decode_nal_units: last_eos carries from the
         * previous packet's trailing EOS; the pre-scan then marks
         * leading EOS/EOB for this packet and arms trailing ones for
         * the next (s->eos). */
        last_eos_ = eos_pending_;
        eos_pending_ = false;
        {
            bool at_start = true;
            for (const parse::RawNal& nal : nals) {
                const int t = nal_type_of(nal);
                if (t == parse::HEVC_NAL_EOS_NUT ||
                    t == parse::HEVC_NAL_EOB_NUT) {
                    if (at_start) last_eos_ = true;
                    else eos_pending_ = true;
                } else {
                    at_start = false;
                }
            }
        }

        std::vector<uint8_t> scratch;
        bool packet_ok = true;
        std::string packet_err;

        for (const parse::RawNal& nal : nals) {
            const int ntype = nal_type_of(nal);
            if (ntype == parse::HEVC_NAL_EOS_NUT ||
                ntype == parse::HEVC_NAL_EOB_NUT) {
                /* sequence bump + RASL window reset (FFmpeg case) */
                dpb_.bump_seq_decode();
                max_ra_ = kMaxRaInitial;
                continue;
            }
            parse::HevcNalHeader nh;
            {
                parse::BitReader hb(nal.data, nal.size >= 2 ? 2 : nal.size);
                if (!parse::parse_hevc_nal_header(&hb, &nh))
                    continue; /* malformed header: skip (FFmpeg shape) */
            }
            if (nh.layer_id != 0) continue; /* multi-layer: out of contract */
            int rbsp_size = 0;
            const uint8_t* rbsp = rbsp_of(nal, scratch, &rbsp_size);
            parse::BitReader rb(rbsp, rbsp_size);

            switch (ntype) {
            case parse::HEVC_NAL_VPS:
            case parse::HEVC_NAL_SPS:
            case parse::HEVC_NAL_PPS: {
                const bool ok =
                    ntype == parse::HEVC_NAL_VPS
                        ? ps_.put_vps(&rb)
                        : ntype == parse::HEVC_NAL_SPS
                              ? ps_.put_sps(&rb)
                              : ps_.put_pps(&rb);
                if (!ok) {
                    /* FFmpeg shape: a rejected parameter set is a
                     * per-NAL error - log and go on. The robustness
                     * vectors re-send corrected sets mid-stream
                     * (RPS_C_ericsson_5 ships a PPS before its SPS);
                     * treating it as a packet error would surface a
                     * false HW_FAILED. Slices referencing the missing
                     * set still fail their own path ("missing PS"). */
                    ULOG_WARN(
                        "va-direct-dec: %s rejected, NAL skipped",
                        ntype == parse::HEVC_NAL_VPS
                            ? "VPS"
                            : ntype == parse::HEVC_NAL_SPS
                                  ? "SPS"
                                  : "PPS");
                }
                continue;
            }
            case parse::HEVC_NAL_AUD:
            case parse::HEVC_NAL_FD_NUT:
            case parse::HEVC_NAL_SEI_PREFIX:
            case parse::HEVC_NAL_SEI_SUFFIX:
                continue;
            default:
                break;
            }

            if (!((ntype >= parse::HEVC_NAL_TRAIL_N &&
                   ntype <= parse::HEVC_NAL_RASL_R) ||
                  (ntype >= parse::HEVC_NAL_BLA_W_LP &&
                   ntype <= parse::HEVC_NAL_RSV_IRAP_VCL23)))
                continue; /* reserved NAL types: skip */

            /* ---- VCL NAL ------------------------------------------------ */
            if (!probe_slice_prefix(rbsp, rbsp_size,
                                    parse::hevc_is_irap(ntype),
                                    &probe_)) {
                packet_ok = false;
                packet_err = "slice header unreadable";
                break;
            }
            const parse::HevcPps* pps = ps_.pps(probe_.pps_id);
            const parse::HevcSps* sps =
                pps ? ps_.sps(pps->sps_id) : nullptr;
            if (!pps || !sps) {
                packet_ok = false;
                packet_err = "slice references missing parameter set";
                break;
            }
            if (cur_pic_ && probe_.first_slice) {
                /* FFmpeg: two slices reporting first in one frame */
                packet_ok = false;
                packet_err = "two first-slice markers in one picture";
                break;
            }

            /* SPS switch (FFmpeg: pointer identity of the active SPS
             * - a different store id or different content switches) */
            if (!have_sps_ || active_sps_id_ != pps->sps_id ||
                std::memcmp(&active_sps_, sps, sizeof(HevcSps)) != 0) {
                if (cur_pic_) {
                    /* mid-picture switch: the wrapper tolerates it at
                     * slice boundaries only - honest packet error */
                    packet_ok = false;
                    packet_err = "SPS switch inside a picture";
                    break;
                }
                dpb_.clear_refs();
                if (have_sps_ &&
                    (active_sps_.width != sps->width ||
                     active_sps_.height != sps->height ||
                     active_sps_.bit_depth != sps->bit_depth ||
                     active_sps_.ptl.profile_idc != sps->ptl.profile_idc)) {
                    /* geometry or the VA session shape (depth picks
                     * NV12/P010, profile picks the VA config) changed:
                     * surfaces and config must follow (E5d). */
                    ULOG_WARN("va-direct-dec: SPS shape change "
                              "(size/depth/profile), pool rebuilt");
                    const ucodec_status st = rebuild_for_sps(*sps);
                    if (st != UCODEC_OK) {
                        deliver_ready(cb);
                        return st;
                    }
                }
                active_sps_ = *sps;
                active_sps_id_ = pps->sps_id;
                have_sps_ = true;
                dpb_.bump_seq_decode();
                /* FFmpeg set_sps: max_ra re-arms on the SPS switch
                 * (hls_slice_header, line 641 shape). */
                max_ra_ = kMaxRaInitial;
            }
            if ((parse::hevc_is_idr(ntype) ||
                 parse::hevc_is_bla(ntype)) &&
                probe_.first_slice) {
                dpb_.bump_seq_decode(); /* FFmpeg hls_slice_header */
                /* FFmpeg hls_slice_header re-arms the RASL window at
                 * every IDR/BLA first slice (max_ra = INT_MAX), so the
                 * pin block below re-pins per random access - the
                 * temporal-sublayer robustness vectors chain multiple
                 * CRA/BLA joins (NUT_A_ericsson, section 5.13). */
                max_ra_ = kMaxRaInitial;
            }

            HevcSliceView view;
            view.nal_type = ntype;
            view.temporal_id = nh.temporal_id();
            view.last_eos = last_eos_;
            view.poc = cur_poc_;
            view.poc_tid0 = poc_tid0_;
            view.slice_idx = slice_idx_;
            HevcSliceHeader sh;
            if (parse::parse_slice_header(&rb, *pps, *sps, &view, &sh) !=
                parse::HevcSliceResult::Ok) {
                packet_ok = false;
                packet_err = "slice header rejected";
                break;
            }
            cur_poc_ = view.poc;
            poc_tid0_ = view.poc_tid0;
            slice_idx_ = view.slice_idx;
            if (!sh.dependent_slice_segment_flag) last_indep_ = sh;

            /* RASL random-access skip (FFmpeg max_ra machinery) */
            if (sh.first_slice_in_pic_flag) {
                if (max_ra_ == kMaxRaInitial) {
                    if (ntype == parse::HEVC_NAL_CRA_NUT ||
                        parse::hevc_is_bla(ntype))
                        max_ra_ = view.poc;
                    else if (parse::hevc_is_idr(ntype))
                        max_ra_ = -0x7fffffff;
                }
                if ((ntype == parse::HEVC_NAL_RASL_R ||
                     ntype == parse::HEVC_NAL_RASL_N) &&
                    view.poc <= max_ra_) {
                    /* skipped: no picture starts for this AU */
                    rasl_skipped_ = true;
                    continue;
                }
                if (ntype == parse::HEVC_NAL_RASL_R &&
                    view.poc > max_ra_)
                    max_ra_ = -0x7fffffff;
            } else if (rasl_skipped_) {
                continue; /* the rest of a skipped RASL picture */
            }

            if (sh.first_slice_in_pic_flag) {
                /* New picture; finish the pending one (multi-AU
                 * packets ride the packet-end shape) and deliver
                 * whatever became ready. */
                if (cur_pic_) {
                    finish_pending();
                    deliver_ready(cb);
                }
                rasl_skipped_ = false;
                first_nal_type_ = ntype;
                if (!pps_in_contract(*pps)) {
                    err_ = "stream shape outside the direct decode "
                           "contract (PPS extension payload)";
                    ULOG_WARN("va-direct-dec: %s", err_.c_str());
                    deliver_ready(cb);
                    return UCODEC_ERR_UNSUPPORTED;
                }
                ucodec_status st = start_picture(*sps, sh, view, pts);
                if (st != UCODEC_OK) {
                    deliver_ready(cb);
                    return st;
                }
                last_indep_ = sh;
            } else if (!cur_pic_) {
                packet_ok = false;
                packet_err = "first slice in picture missing";
                break;
            }

            if (ntype != first_nal_type_) {
                packet_ok = false;
                packet_err = "non-matching NAL types in one picture";
                break;
            }

            if (!submit_slice(*pps, sh, nal)) {
                decode_ok_ = false;
                packet_ok = false;
                packet_err = err_;
                break;
            }
        }

        if (cur_pic_) finish_pending();
        deliver_ready(cb);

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
        if (cur_pic_) finish_pending();
        dpb_.drain();
        deliver_ready(cb);
        return UCODEC_OK;
    }

    ucodec_path path() const override { return UCODEC_PATH_VAAPI; }
    const char* engine_id() const override { return "va"; }
    const std::string& last_error() const override { return err_; }

private:
    /* ---- helpers ---------------------------------------------------- */

    /* RBSP view of a NAL: the 2-byte NAL header is skipped (it is
     * parsed separately over the raw bytes; the first two bytes can
     * never contain a complete emulation-prevention pattern), then
     * EP bytes are removed for the payload (the scratch vector owns
     * the unescaped copy). */
    static const uint8_t* rbsp_of(const parse::RawNal& nal,
                                  std::vector<uint8_t>& scratch,
                                  int* size) {
        if (nal.size < 2) {
            *size = 0;
            return nal.data;
        }
        const uint8_t* rbsp =
            parse::unescape_rbsp(nal.data + 2, nal.size - 2, &scratch);
        *size = rbsp == scratch.data()
                    ? static_cast<int>(scratch.size())
                    : nal.size - 2;
        return rbsp;
    }

    ucodec_status hw_fail(const std::string& msg) {
        err_ = msg;
        ULOG_WARN("va-direct-dec: %s", msg.c_str());
        return UCODEC_ERR_HW_FAILED;
    }

    /* ---- surface pool + DPB hooks ----------------------------------- */

    static int alloc_slot(void* user) {
        auto* self = static_cast<VaHevcDecoder*>(user);
        for (int i = 0; i < self->nsurfaces_; ++i)
            if (self->slot_refs_[i] == 0) {
                self->slot_refs_[i] = 1;
                return i;
            }
        return -1;
    }

    static void retain_slot(void* user, int slot) {
        auto* self = static_cast<VaHevcDecoder*>(user);
        if (slot >= 0 && slot < self->nsurfaces_) ++self->slot_refs_[slot];
    }

    static void release_slot(void* user, int slot) {
        auto* self = static_cast<VaHevcDecoder*>(user);
        if (slot >= 0 && slot < self->nsurfaces_ &&
            self->slot_refs_[slot] > 0)
            --self->slot_refs_[slot];
    }

    /* ---- session materialization ------------------------------------ */

    /* The direct decode contract: Main/Main-Still 8-bit and Main10
     * 8/10-bit, 4:2:0 progressive. Temporal sub-layers (max_sub_layers
     * > 1) ride the same VA params and were proven pixel-exact against
     * the wrapper on the fleet (section 5.13 conformance flip). The
     * Main 10 profile admits 8-bit streams too (E5d: four conformance
     * vectors declare it with 8-bit content) - the bit depth, not the
     * declared profile, picks the surface format. Everything else
     * fails the session honestly - UNSUPPORTED surfaces to the
     * caller. */
    static bool in_contract(const HevcSps& sps) {
        const auto& ptl = sps.ptl;
        const bool main_8 = (ptl.profile_idc == 1 || ptl.profile_idc == 3) &&
                            sps.bit_depth == 8;
        const bool main10 = ptl.profile_idc == 2 &&
                            (sps.bit_depth == 8 || sps.bit_depth == 10);
        return (main_8 || main10) &&
               sps.bit_depth_chroma == sps.bit_depth &&
               sps.chroma_format_idc == 1 &&
               sps.separate_colour_plane_flag == 0 &&
               /* scan hints: the Main10 conformance set leaves
                * progressive_source_flag at 0 (unspecified) - only an
                * explicitly interlaced source is out of contract.
                * HEVC pictures are frames; the VA context is
                * VA_PROGRESSIVE like the wrapper's. */
               !ptl.interlaced_source_flag &&
               !sps.sps_range_extension_flag &&
               !sps.sps_multilayer_extension_flag &&
               !sps.sps_3d_extension_flag && !sps.sps_scc_extension_flag;
    }

    /* PPS-extension shapes with no fleet proof (SCC reference
     * semantics, layer scaling, colour reshaping, depth LUTs): the
     * wrapper owns them. Recorded payloads, not the presence flags -
     * a flag with a no-op payload decodes like the base stream. */
    static bool pps_in_contract(const HevcPps& pps) {
        return !pps.pps_curr_pic_ref_enabled_flag &&
               !pps.pps_infer_scaling_list_flag &&
               pps.num_ref_loc_offsets == 0 &&
               !pps.colour_mapping_enabled_flag &&
               !pps.pps_3d_dlts_present_flag;
    }

    ucodec_status build_session(const HevcSps& sps) {
        if (!in_contract(sps)) {
            err_ = "stream shape outside the direct decode contract "
                   "(Main/Main10 8-10-bit 4:2:0 progressive)";
            ULOG_WARN("va-direct-dec: %s (profile %d depth %d)",
                      err_.c_str(), sps.ptl.profile_idc, sps.bit_depth);
            return UCODEC_ERR_UNSUPPORTED;
        }
        /* Main 10 (declared profile) keys the VA config even for its
         * 8-bit streams - the FFmpeg avctx->profile mapping. The bit
         * depth picks the surface format (NV12 vs P010). */
        const VAProfile va_profile =
            sps.ptl.profile_idc == 2 ? VAProfileHEVCMain10
                                      : VAProfileHEVCMain;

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
                ULOG_WARN("va-direct-dec: %s (depth %d)", err_.c_str(),
                          sps.bit_depth);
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

        /* Surface pool: the stream-promised DPB depth + margin, at
         * the wrapper scale. The SETTABLE flags are load-bearing
         * (the E3/E4 trap twice over). */
        nsurfaces_ = std::clamp(
            sps.max_dec_pic_buffering[sps.max_sub_layers - 1] + 10,
            kMinSurfaces, kMaxSurfaces);
        VASurfaceAttrib sattr[2]{};
        sattr[0].type = VASurfaceAttribPixelFormat;
        sattr[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[0].value.type = VAGenericValueTypeInteger;
        sattr[0].value.value.i = va_stage::fourcc_for_bpp(sps.bit_depth);
        sattr[1].type = VASurfaceAttribUsageHint;
        sattr[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        sattr[1].value.type = VAGenericValueTypeInteger;
        sattr[1].value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_DECODER;
        if (vaCreateSurfaces(dpy_, va_stage::rt_format_for_bpp(sps.bit_depth),
                             sps.width, sps.height, surfaces_, nsurfaces_,
                             sattr, 2) != VA_STATUS_SUCCESS) {
            return hw_fail("vaCreateSurfaces failed");
        }
        slot_refs_.assign(static_cast<size_t>(nsurfaces_), 0);
        if (vaCreateContext(dpy_, config_, sps.width, sps.height,
                            VA_PROGRESSIVE, surfaces_, nsurfaces_,
                            &context_) != VA_STATUS_SUCCESS) {
            return hw_fail("vaCreateContext failed");
        }
        parse::HevcDpbHooks hooks;
        hooks.alloc = alloc_slot;
        hooks.retain = retain_slot;
        hooks.release = release_slot;
        hooks.user = this;
        dpb_.reset(hooks);
        return UCODEC_OK;
    }

    ucodec_status rebuild_for_sps(const HevcSps& sps) {
        if (cur_pic_) finish_pending();
        dpb_.flush_dpb();
        cur_pic_ = nullptr;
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

    ucodec_status start_picture(const HevcSps& sps, const HevcSliceHeader& sh,
                                const HevcSliceView& view, int64_t pts) {
        const bool session_needed = nsurfaces_ == 0;
        if (session_needed) {
            const ucodec_status st = build_session(sps);
            if (st != UCODEC_OK) return st;
        }

        decode_ok_ = true;
        cur_rpl0_.assign(15, 0xff);
        cur_rpl1_.assign(15, 0xff);
        cur_pic_ = dpb_.start_frame(sps, sh, view, pts,
                                    sh.no_output_of_prior_pics_flag == 1);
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
        return UCODEC_OK;
    }

    void finish_pending() {
        if (begun_) {
            if (!slice_params_.empty()) {
                slice_params_.back().LongSliceFlags.fields.LastSliceOfPic =
                    1;
                if (!create_slice_buffers()) {
                    decode_ok_ = false;
                    err_ = "vaCreateBuffer(slice) failed";
                    ULOG_WARN("va-direct-dec: %s", err_.c_str());
                } else {
                    const VAStatus rst = vaRenderPicture(
                        dpy_, context_, slice_bufs_.data(),
                        static_cast<int>(slice_bufs_.size()));
                    if (rst != VA_STATUS_SUCCESS) {
                        err_ = "vaRenderPicture(slices) failed";
                        decode_ok_ = false;
                        ULOG_WARN("va-direct-dec: %s", err_.c_str());
                    }
                }
            }
            if (vaEndPicture(dpy_, context_) != VA_STATUS_SUCCESS) {
                err_ = "vaEndPicture failed";
                decode_ok_ = false;
                ULOG_WARN("va-direct-dec: %s", err_.c_str());
            }
            begun_ = false;
        }
        for (VABufferID id : slice_bufs_)
            vaDestroyBuffer(dpy_, id);
        slice_bufs_.clear();
        slice_params_.clear();
        slice_data_.clear();
        dpb_.finish_frame(decode_ok_);
        cur_pic_ = nullptr;
    }

    bool create_slice_buffers() {
        for (size_t i = 0; i < slice_params_.size(); ++i) {
            VABufferID param = VA_INVALID_ID, sdata = VA_INVALID_ID;
            vaCreateBuffer(dpy_, context_, VASliceParameterBufferType,
                           sizeof(VASliceParameterBufferHEVC), 1,
                           &slice_params_[i], &param);
            vaCreateBuffer(dpy_, context_, VASliceDataBufferType,
                           static_cast<uint32_t>(slice_data_[i].size), 1,
                           const_cast<uint8_t*>(slice_data_[i].data),
                           &sdata);
            if (param == VA_INVALID_ID || sdata == VA_INVALID_ID) {
                if (param != VA_INVALID_ID) vaDestroyBuffer(dpy_, param);
                if (sdata != VA_INVALID_ID) vaDestroyBuffer(dpy_, sdata);
                return false;
            }
            slice_bufs_.push_back(param);
            slice_bufs_.push_back(sdata);
        }
        return true;
    }

    bool submit_slice(const HevcPps& pps, const HevcSliceHeader& sh,
                      const parse::RawNal& nal) {
        if (!begun_) {
            if (vaBeginPicture(dpy_, context_,
                               surfaces_[cur_pic_->slot]) !=
                VA_STATUS_SUCCESS) {
                err_ = "vaBeginPicture failed";
                return false;
            }
            begun_ = true;
            if (!render_picture_params(pps, sh)) return false;
        }

        /* Dependent slice segments parse only the prefix; their VA
         * parameters inherit the last independent segment's decoded
         * values (FFmpeg persists SliceHeader across segments). */
        const HevcSliceHeader& eff =
            sh.dependent_slice_segment_flag ? last_indep_ : sh;

        /* FFmpeg: reference lists are built per independent inter
         * slice; dependent segments reuse the previous slice's. */
        if (!sh.dependent_slice_segment_flag && !eff.is_i()) {
            HevcRefEntry rpl[2][parse::HevcDpb::kMaxRpl];
            if (!dpb_.build_slice_rpl(eff, rpl)) {
                err_ = "reference list build failed";
                return false;
            }
            cur_rpl0_.assign(15, 0xff);
            cur_rpl1_.assign(15, 0xff);
            const int nb_list = eff.is_b() ? 2 : 1;
            for (int list = 0; list < nb_list; ++list) {
                for (int i = 0; i < eff.nb_refs[list] && i < 15; ++i) {
                    const HevcDpbPic* pic = rpl[list][i].pic;
                    if (!pic) continue;
                    const int idx = ref_index_of(pic->slot, pic->poc);
                    if (idx < 0) continue;
                    if (list == 0)
                        cur_rpl0_[static_cast<size_t>(i)] =
                            static_cast<uint8_t>(idx);
                    else
                        cur_rpl1_[static_cast<size_t>(i)] =
                            static_cast<uint8_t>(idx);
                }
            }
        }

        VASliceParameterBufferHEVC sp{};
        sp.slice_data_size = static_cast<uint32_t>(nal.size);
        sp.slice_data_offset = 0;
        sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sp.slice_data_byte_offset =
            static_cast<uint32_t>(sh.slice_data_byte_offset);
        sp.slice_segment_address =
            static_cast<uint32_t>(sh.slice_segment_addr);
        std::memcpy(sp.RefPicList[0], cur_rpl0_.data(), 15);
        std::memcpy(sp.RefPicList[1], cur_rpl1_.data(), 15);
        sp.LongSliceFlags.fields.dependent_slice_segment_flag =
            static_cast<uint32_t>(sh.dependent_slice_segment_flag);
        sp.LongSliceFlags.fields.slice_type =
            static_cast<uint32_t>(eff.slice_type);
        sp.LongSliceFlags.fields.color_plane_id =
            static_cast<uint32_t>(eff.colour_plane_id);
        sp.LongSliceFlags.fields.slice_sao_luma_flag =
            static_cast<uint32_t>(eff.slice_sample_adaptive_offset_flag[0]);
        sp.LongSliceFlags.fields.slice_sao_chroma_flag =
            static_cast<uint32_t>(eff.slice_sample_adaptive_offset_flag[1]);
        sp.LongSliceFlags.fields.mvd_l1_zero_flag =
            static_cast<uint32_t>(eff.mvd_l1_zero_flag);
        sp.LongSliceFlags.fields.cabac_init_flag =
            static_cast<uint32_t>(eff.cabac_init_flag);
        sp.LongSliceFlags.fields.slice_temporal_mvp_enabled_flag =
            static_cast<uint32_t>(eff.slice_temporal_mvp_enabled_flag);
        sp.LongSliceFlags.fields.slice_deblocking_filter_disabled_flag =
            static_cast<uint32_t>(eff.disable_deblocking_filter_flag);
        sp.LongSliceFlags.fields.collocated_from_l0_flag =
            static_cast<uint32_t>(eff.collocated_list == 0 ? 1 : 0);
        sp.LongSliceFlags.fields
            .slice_loop_filter_across_slices_enabled_flag =
            static_cast<uint32_t>(
                eff.slice_loop_filter_across_slices_enabled_flag);
        sp.collocated_ref_idx =
            eff.slice_temporal_mvp_enabled_flag
                ? static_cast<uint8_t>(eff.collocated_ref_idx)
                : 0xff;
        sp.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(
            eff.nb_refs[0] ? eff.nb_refs[0] - 1 : 0);
        sp.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(
            eff.nb_refs[1] ? eff.nb_refs[1] - 1 : 0);
        sp.slice_qp_delta = static_cast<int8_t>(eff.slice_qp_delta);
        sp.slice_cb_qp_offset =
            static_cast<int8_t>(eff.slice_cb_qp_offset);
        sp.slice_cr_qp_offset =
            static_cast<int8_t>(eff.slice_cr_qp_offset);
        sp.slice_beta_offset_div2 =
            static_cast<int8_t>(eff.beta_offset / 2);
        sp.slice_tc_offset_div2 = static_cast<int8_t>(eff.tc_offset / 2);
        sp.five_minus_max_num_merge_cand =
            eff.slice_type == parse::HEVC_SLICE_I
                ? 0
                : static_cast<uint8_t>(5 - eff.max_num_merge_cand);
        fill_pred_weight_table(eff, &sp);

        slice_params_.push_back(sp);
        slice_data_.push_back(
            SliceData{nal.data, static_cast<int>(nal.size)});
        return true;
    }

    /* ReferenceFrames index for a picture (surface + POC match, the
     * FFmpeg get_ref_pic_index shape); -1 when absent. */
    int ref_index_of(int slot, int poc) const {
        for (int i = 0; i < 15; ++i) {
            if (ref_index_slot_[i] == slot && ref_index_poc_[i] == poc)
                return i;
        }
        return -1;
    }

    bool render_picture_params(const HevcPps& pps, const HevcSliceHeader& sh) {
        const HevcSps& sps = active_sps_;
        VAPictureParameterBufferHEVC pp{};

        auto init_pic = [](VAPictureHEVC* p) {
            p->picture_id = VA_INVALID_ID;
            p->pic_order_cnt = 0;
            p->flags = VA_PICTURE_HEVC_INVALID;
        };
        auto fill_pic = [](VAPictureHEVC* p, const HevcDpbPic* pic,
                           int rps_bits) {
            p->picture_id = static_cast<VASurfaceID>(pic->slot);
            p->pic_order_cnt = pic->poc;
            p->flags = static_cast<unsigned int>(rps_bits);
        };

        /* ReferenceFrames: DPB order, refs only, current excluded
         * (SCC is out of contract); invalid entries zeroed. */
        for (int i = 0; i < 15; ++i) init_pic(&pp.ReferenceFrames[i]);
        ref_index_slot_.assign(15, -1);
        ref_index_poc_.assign(15, -0x7fffffff);
        int n = 0;
        for (int i = 0; i < parse::HevcDpb::kMaxDpb && n < 15; ++i) {
            const HevcDpbPic* pic = dpb_.dpb_at(i);
            if (pic->slot < 0) continue;
            if (!(pic->flags &
                  (parse::HEVC_FRAME_FLAG_SHORT_REF |
                   parse::HEVC_FRAME_FLAG_LONG_REF)))
                continue;
            if (pic == cur_pic_) continue;
            fill_pic(&pp.ReferenceFrames[n], pic,
                     dpb_.rps_type_of(pic));
            ref_index_slot_[static_cast<size_t>(n)] = pic->slot;
            ref_index_poc_[static_cast<size_t>(n)] = pic->poc;
            ++n;
        }
        fill_pic(&pp.CurrPic, cur_pic_, 0);

        pp.pic_width_in_luma_samples =
            static_cast<uint16_t>(sps.width);
        pp.pic_height_in_luma_samples =
            static_cast<uint16_t>(sps.height);
        pp.pic_fields.bits.chroma_format_idc =
            static_cast<uint32_t>(sps.chroma_format_idc);
        pp.pic_fields.bits.separate_colour_plane_flag =
            static_cast<uint32_t>(sps.separate_colour_plane_flag);
        pp.pic_fields.bits.pcm_enabled_flag =
            static_cast<uint32_t>(sps.pcm_enabled_flag);
        pp.pic_fields.bits.scaling_list_enabled_flag =
            static_cast<uint32_t>(sps.scaling_list_enable_flag);
        pp.pic_fields.bits.transform_skip_enabled_flag =
            static_cast<uint32_t>(pps.transform_skip_enabled_flag);
        pp.pic_fields.bits.amp_enabled_flag =
            static_cast<uint32_t>(sps.amp_enabled_flag);
        pp.pic_fields.bits.strong_intra_smoothing_enabled_flag =
            static_cast<uint32_t>(sps.sps_strong_intra_smoothing_enable_flag);
        pp.pic_fields.bits.sign_data_hiding_enabled_flag =
            static_cast<uint32_t>(pps.sign_data_hiding_flag);
        pp.pic_fields.bits.constrained_intra_pred_flag =
            static_cast<uint32_t>(pps.constrained_intra_pred_flag);
        pp.pic_fields.bits.cu_qp_delta_enabled_flag =
            static_cast<uint32_t>(pps.cu_qp_delta_enabled_flag);
        pp.pic_fields.bits.weighted_pred_flag =
            static_cast<uint32_t>(pps.weighted_pred_flag);
        pp.pic_fields.bits.weighted_bipred_flag =
            static_cast<uint32_t>(pps.weighted_bipred_flag);
        pp.pic_fields.bits.transquant_bypass_enabled_flag =
            static_cast<uint32_t>(pps.transquant_bypass_enable_flag);
        pp.pic_fields.bits.tiles_enabled_flag =
            static_cast<uint32_t>(pps.tiles_enabled_flag);
        pp.pic_fields.bits.entropy_coding_sync_enabled_flag =
            static_cast<uint32_t>(pps.entropy_coding_sync_enabled_flag);
        pp.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag =
            static_cast<uint32_t>(
                pps.seq_loop_filter_across_slices_enabled_flag);
        pp.pic_fields.bits.loop_filter_across_tiles_enabled_flag =
            static_cast<uint32_t>(pps.loop_filter_across_tiles_enabled_flag);
        pp.pic_fields.bits.pcm_loop_filter_disabled_flag =
            static_cast<uint32_t>(sps.pcm_loop_filter_disable_flag);
        pp.slice_parsing_fields.bits.lists_modification_present_flag =
            static_cast<uint32_t>(pps.lists_modification_present_flag);
        pp.slice_parsing_fields.bits.long_term_ref_pics_present_flag =
            static_cast<uint32_t>(sps.long_term_ref_pics_present_flag);
        pp.slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag =
            static_cast<uint32_t>(sps.sps_temporal_mvp_enabled_flag);
        pp.slice_parsing_fields.bits.cabac_init_present_flag =
            static_cast<uint32_t>(pps.cabac_init_present_flag);
        pp.slice_parsing_fields.bits.output_flag_present_flag =
            static_cast<uint32_t>(pps.output_flag_present_flag);
        pp.slice_parsing_fields.bits
            .dependent_slice_segments_enabled_flag =
            static_cast<uint32_t>(
                pps.dependent_slice_segments_enabled_flag);
        pp.slice_parsing_fields.bits
            .pps_slice_chroma_qp_offsets_present_flag =
            static_cast<uint32_t>(
                pps.pic_slice_level_chroma_qp_offsets_present_flag);
        pp.slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag =
            static_cast<uint32_t>(sps.sao_enabled);
        pp.slice_parsing_fields.bits
            .deblocking_filter_override_enabled_flag =
            static_cast<uint32_t>(
                pps.deblocking_filter_override_enabled_flag);
        pp.slice_parsing_fields.bits.pps_disable_deblocking_filter_flag =
            static_cast<uint32_t>(pps.disable_dbf);
        pp.slice_parsing_fields.bits
            .slice_segment_header_extension_present_flag =
            static_cast<uint32_t>(pps.slice_header_extension_present_flag);
        pp.slice_parsing_fields.bits.RapPicFlag =
            parse::hevc_is_irap(first_nal_type_) ? 1u : 0u;
        pp.slice_parsing_fields.bits.IdrPicFlag =
            parse::hevc_is_idr(first_nal_type_) ? 1u : 0u;
        pp.slice_parsing_fields.bits.IntraPicFlag =
            parse::hevc_is_irap(first_nal_type_) ? 1u : 0u;
        pp.sps_max_dec_pic_buffering_minus1 = static_cast<uint8_t>(
            sps.max_dec_pic_buffering[sps.max_sub_layers - 1] - 1);
        pp.bit_depth_luma_minus8 =
            static_cast<uint8_t>(sps.bit_depth - 8);
        pp.bit_depth_chroma_minus8 =
            static_cast<uint8_t>(sps.bit_depth_chroma - 8);
        pp.pcm_sample_bit_depth_luma_minus1 =
            static_cast<uint8_t>(sps.pcm_bit_depth - 1);
        pp.pcm_sample_bit_depth_chroma_minus1 =
            static_cast<uint8_t>(sps.pcm_bit_depth_chroma - 1);
        pp.log2_min_luma_coding_block_size_minus3 =
            static_cast<uint8_t>(sps.log2_min_cb_size - 3);
        pp.log2_diff_max_min_luma_coding_block_size =
            static_cast<uint8_t>(sps.log2_diff_max_min_coding_block_size);
        pp.log2_min_transform_block_size_minus2 =
            static_cast<uint8_t>(sps.log2_min_tb_size - 2);
        pp.log2_diff_max_min_transform_block_size = static_cast<uint8_t>(
            sps.log2_diff_max_min_transform_block_size);
        pp.log2_min_pcm_luma_coding_block_size_minus3 =
            static_cast<uint8_t>(sps.pcm_log2_min_cb_size - 3);
        pp.log2_diff_max_min_pcm_luma_coding_block_size =
            static_cast<uint8_t>(sps.pcm_log2_diff_max_min);
        pp.max_transform_hierarchy_depth_intra = static_cast<uint8_t>(
            sps.max_transform_hierarchy_depth_intra);
        pp.max_transform_hierarchy_depth_inter = static_cast<uint8_t>(
            sps.max_transform_hierarchy_depth_inter);
        pp.init_qp_minus26 =
            static_cast<int8_t>(pps.pic_init_qp_minus26);
        pp.diff_cu_qp_delta_depth =
            static_cast<uint8_t>(pps.diff_cu_qp_delta_depth);
        pp.pps_cb_qp_offset = static_cast<int8_t>(pps.cb_qp_offset);
        pp.pps_cr_qp_offset = static_cast<int8_t>(pps.cr_qp_offset);
        pp.log2_parallel_merge_level_minus2 = static_cast<uint8_t>(
            pps.log2_parallel_merge_level - 2);
        pp.num_tile_columns_minus1 =
            static_cast<uint8_t>(pps.num_tile_columns - 1);
        pp.num_tile_rows_minus1 =
            static_cast<uint8_t>(pps.num_tile_rows - 1);
        for (int i = 0; i < pps.num_tile_columns; ++i)
            pp.column_width_minus1[i] =
                static_cast<uint16_t>(pps.column_width[i] - 1);
        for (int i = 0; i < pps.num_tile_rows; ++i)
            pp.row_height_minus1[i] =
                static_cast<uint16_t>(pps.row_height[i] - 1);
        pp.log2_max_pic_order_cnt_lsb_minus4 =
            static_cast<uint8_t>(sps.log2_max_poc_lsb - 4);
        pp.num_short_term_ref_pic_sets =
            static_cast<uint8_t>(sps.nb_st_rps);
        pp.num_long_term_ref_pic_sps =
            static_cast<uint8_t>(sps.num_long_term_ref_pics_sps);
        pp.num_ref_idx_l0_default_active_minus1 = static_cast<uint8_t>(
            pps.num_ref_idx_l0_default_active - 1);
        pp.num_ref_idx_l1_default_active_minus1 = static_cast<uint8_t>(
            pps.num_ref_idx_l1_default_active - 1);
        pp.pps_beta_offset_div2 =
            static_cast<int8_t>(pps.beta_offset / 2);
        pp.pps_tc_offset_div2 = static_cast<int8_t>(pps.tc_offset / 2);
        pp.num_extra_slice_header_bits =
            static_cast<uint8_t>(pps.num_extra_slice_header_bits);
        /* the driver skips the in-SS short-term RPS when re-parsing
         * (the recorded vaapi_hevc shape) */
        pp.st_rps_bits = sh.short_term_ref_pic_set_sps_flag
                             ? 0u
                             : static_cast<uint32_t>(
                                   sh.short_term_ref_pic_set_size);

        VABufferID pic_buf = VA_INVALID_ID;
        vaCreateBuffer(dpy_, context_, VAPictureParameterBufferType,
                       sizeof(pp), 1, &pp, &pic_buf);

        VABufferID bufs[2];
        int nb_bufs = 1;
        bufs[0] = pic_buf;

        /* IQ matrix when scaling lists are on (PPS data or the SPS's,
         * already defaulted; the FFmpeg send shape) */
        const parse::HevcScalingList* sl =
            pps.scaling_list_data_present_flag ? &pps.scaling_list
            : sps.scaling_list_enable_flag     ? &sps.scaling_list
                                               : nullptr;
        VABufferID iq_buf = VA_INVALID_ID;
        if (sl) {
            VAIQMatrixBufferHEVC iq{};
            for (int i = 0; i < 6; ++i) {
                std::memcpy(iq.ScalingList4x4[i], sl->sl[0][i], 16);
                std::memcpy(iq.ScalingList8x8[i], sl->sl[1][i], 64);
                std::memcpy(iq.ScalingList16x16[i], sl->sl[2][i], 64);
                if (i < 2)
                    std::memcpy(iq.ScalingList32x32[i], sl->sl[3][i * 3],
                                64);
                iq.ScalingListDC16x16[i] = sl->sl_dc[0][i];
                if (i < 2) iq.ScalingListDC32x32[i] = sl->sl_dc[1][i * 3];
            }
            vaCreateBuffer(dpy_, context_, VAIQMatrixBufferType,
                           sizeof(iq), 1, &iq, &iq_buf);
            bufs[nb_bufs++] = iq_buf;
        }

        const VAStatus rst =
            vaRenderPicture(dpy_, context_, bufs, nb_bufs);
        vaDestroyBuffer(dpy_, pic_buf);
        if (iq_buf != VA_INVALID_ID) vaDestroyBuffer(dpy_, iq_buf);
        if (rst != VA_STATUS_SUCCESS) {
            err_ = "vaRenderPicture(pic) failed";
            return false;
        }
        return true;
    }

    /* FFmpeg fill_pred_weight_table: deltas against 1 << denom, or a
     * zeroed table when weighting is off for this slice type. */
    static void fill_pred_weight_table(const HevcSliceHeader& sh,
                                       VASliceParameterBufferHEVC* sp) {
        std::memset(sp->delta_luma_weight_l0, 0,
                    sizeof(sp->delta_luma_weight_l0));
        std::memset(sp->delta_luma_weight_l1, 0,
                    sizeof(sp->delta_luma_weight_l1));
        std::memset(sp->luma_offset_l0, 0, sizeof(sp->luma_offset_l0));
        std::memset(sp->luma_offset_l1, 0, sizeof(sp->luma_offset_l1));
        std::memset(sp->delta_chroma_weight_l0, 0,
                    sizeof(sp->delta_chroma_weight_l0));
        std::memset(sp->delta_chroma_weight_l1, 0,
                    sizeof(sp->delta_chroma_weight_l1));
        std::memset(sp->ChromaOffsetL0, 0, sizeof(sp->ChromaOffsetL0));
        std::memset(sp->ChromaOffsetL1, 0, sizeof(sp->ChromaOffsetL1));
        sp->delta_chroma_log2_weight_denom = 0;
        sp->luma_log2_weight_denom = 0;

        if (sh.slice_type == parse::HEVC_SLICE_I)
            return;

        sp->luma_log2_weight_denom =
            static_cast<uint8_t>(sh.luma_log2_weight_denom);
        sp->delta_chroma_log2_weight_denom = static_cast<int8_t>(
            sh.chroma_log2_weight_denom - sh.luma_log2_weight_denom);
        for (int i = 0; i < 15 && i < sh.nb_refs[0]; ++i) {
            sp->delta_luma_weight_l0[i] = static_cast<int8_t>(
                sh.luma_weight_l0[i] - (1 << sh.luma_log2_weight_denom));
            sp->delta_chroma_weight_l0[i][0] = static_cast<int8_t>(
                sh.chroma_weight_l0[i][0] -
                (1 << sh.chroma_log2_weight_denom));
            sp->delta_chroma_weight_l0[i][1] = static_cast<int8_t>(
                sh.chroma_weight_l0[i][1] -
                (1 << sh.chroma_log2_weight_denom));
            sp->luma_offset_l0[i] =
                static_cast<int8_t>(sh.luma_offset_l0[i]);
            sp->ChromaOffsetL0[i][0] =
                static_cast<int8_t>(sh.chroma_offset_l0[i][0]);
            sp->ChromaOffsetL0[i][1] =
                static_cast<int8_t>(sh.chroma_offset_l0[i][1]);
        }
        if (sh.slice_type != parse::HEVC_SLICE_B) return;
        for (int i = 0; i < 15 && i < sh.nb_refs[1]; ++i) {
            sp->delta_luma_weight_l1[i] = static_cast<int8_t>(
                sh.luma_weight_l1[i] - (1 << sh.luma_log2_weight_denom));
            sp->delta_chroma_weight_l1[i][0] = static_cast<int8_t>(
                sh.chroma_weight_l1[i][0] -
                (1 << sh.chroma_log2_weight_denom));
            sp->delta_chroma_weight_l1[i][1] = static_cast<int8_t>(
                sh.chroma_weight_l1[i][1] -
                (1 << sh.chroma_log2_weight_denom));
            sp->luma_offset_l1[i] =
                static_cast<int8_t>(sh.luma_offset_l1[i]);
            sp->ChromaOffsetL1[i][0] =
                static_cast<int8_t>(sh.chroma_offset_l1[i][0]);
            sp->ChromaOffsetL1[i][1] =
                static_cast<int8_t>(sh.chroma_offset_l1[i][1]);
        }
    }

    /* ---- output delivery -------------------------------------------- */

    void deliver_ready(const FrameCb& cb) {
        while (parse::HevcDpbPic* pic = dpb_.pop_output()) {
            if (pic->slot < 0) continue;
            {
                const VAStatus st =
                    vaSyncSurface(dpy_, surfaces_[pic->slot]);
                if (st != VA_STATUS_SUCCESS) {
                    ULOG_WARN("va-direct-dec: vaSyncSurface(%#x) failed "
                              "(poc=%d pts=%lld): %s",
                              surfaces_[pic->slot], pic->poc,
                              (long long)pic->pts, vaErrorStr(st));
                    continue;
                }
            }
            if (::getenv("UCODEC_HEVC_DBG"))
                fprintf(stderr, "[hevc-out] poc=%d pts=%lld slot=%d\n",
                        pic->poc, (long long)pic->pts, pic->slot);
            if (cfg_.output == UCODEC_OUTPUT_DMABUF) {
                if (!cb.dmabuf) continue;
                ucodec_dmabuf_frame out{};
                ff::DmabufHoldPtr hold;
                std::string err;
                if (!export_dmabuf_surface(dpy_, surfaces_[pic->slot],
                                           active_sps_.display_width(),
                                           active_sps_.display_height(),
                                           &out, &hold, &err)) {
                    ULOG_WARN("va-direct-dec: dmabuf export failed: %s",
                              err.c_str());
                    ++delivery_failures_;
                    continue;
                }
                out.pts = pic->pts;
                ff::hwdownload_forbidden() = true;
                cb.dmabuf(&out, cb.user);
                ff::hwdownload_forbidden() = false;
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
        const int w = active_sps_.display_width();
        const int h = active_sps_.display_height();
        int stride = 0;
        /* NV12 at 8-bit, P010 at 10-bit (the public face follows) */
        return va_stage::download(dpy_, surfaces_[slot],
                                  active_sps_.bit_depth, w, h, &image_,
                                  &image_ready_, &ram_buf_, &stride, out,
                                  &err_);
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
    std::vector<VABufferID> slice_bufs_; /* one picture's buffers, the
                                            FFmpeg issue shape */

    parse::HevcParamSets ps_;
    parse::HevcDpb dpb_;
    HevcSps active_sps_{};
    int active_sps_id_ = -1;
    bool have_sps_ = false;
    HevcDpbPic* cur_pic_ = nullptr;
    SlicePrefixProbe probe_{};
    int cur_poc_ = 0;
    int poc_tid0_ = 0;
    int slice_idx_ = 0;
    int first_nal_type_ = 0;
    int max_ra_ = kMaxRaInitial;
    bool rasl_skipped_ = false;
    bool last_eos_ = false;
    bool eos_pending_ = false;
    HevcSliceHeader last_indep_{}; /* dependent segments inherit it */
    std::vector<uint8_t> cur_rpl0_, cur_rpl1_;
    std::vector<int> ref_index_slot_;
    std::vector<int> ref_index_poc_;

    struct SliceData {
        const uint8_t* data;
        int size;
    };
    std::vector<VASliceParameterBufferHEVC> slice_params_;
    std::vector<SliceData> slice_data_;

    bool decode_ok_ = true;
    int delivery_failures_ = 0;
    VAImage image_ = {};
    bool image_ready_ = false;
    std::vector<uint8_t> ram_buf_;
};

} // namespace

std::unique_ptr<IDecoderImpl> create_vahevc_decoder(const DecConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason) {
    auto dec = std::make_unique<VaHevcDecoder>(cfg, render_node);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
