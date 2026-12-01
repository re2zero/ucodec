// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Internal encoder interfaces. Public API lives in encode/encoder.cpp. */
#ifndef UCODEC_SRC_ENCODE_ENCODER_IMPL_H
#define UCODEC_SRC_ENCODE_ENCODER_IMPL_H

#include "ucodec/ucodec.h"

#include <memory>
#include <string>

namespace ucodec {

/* Mirrors the public ucodec_packet_cb (S7: pts + dts + key). Implementations
 * emit in decode order; low_latency sessions guarantee dts == pts. */
using PacketCb = void (*)(const uint8_t* data, int size, int64_t pts,
                          int64_t dts, int key, void* user);

/* Software-encoder tuning (P1-7/P1-8) in library-owned form: the public
 * ucodec_sw_tuning carries a caller-owned preset string, this copy
 * survives the call so a P1-3 rebuild opens the same shape. Sentinel
 * values keep the profile default (threads 0, lookahead -1, bframes -1,
 * vbv_ms -1, empty preset). */
struct SwTuning {
    bool has = false;
    std::string preset;
    int threads = 0;
    int lookahead = -1;
    int bframes = -1;
    int vbv_ms = -1;
};

struct EncConfig {
    std::string codec; /* canonical "h264"/"hevc" */
    int width = 0, height = 0, fps = 0;
    int64_t bitrate = 0;
    bool low_latency = false;
    bool prefer_hw = true;
    bool allow_sw_fallback = true;
    /* Session bit depth (P1-5): 8 or 10. Engines that cannot serve the
     * requested depth refuse at create with UCODEC_ERR_UNSUPPORTED; the
     * create chain keeps the status of the software slot so the caller
     * sees "nothing can serve this shape" instead of a path failure. */
    int bit_depth = 8;
    /* Per-session VAAPI render node (P1-10): empty = automatic choice.
     * create resolves the request once and stores the chosen path here,
     * so diagnostics and any later rebuild keep the same node. */
    std::string render_node;
    /* Colour description (P1-6). The create API has no colour field
     * (ABI), so ucodec_encoder_set_color_info() fills this through the
     * engine's set_color_info() before the first picture. A P1-3
     * software rebuild carries it into the fresh session so the resumed
     * stream keeps the same VUI/sequence-header description. */
    bool has_color = false;
    ucodec_color_info color{};
    /* Software tuning (P1-7). Filled by
     * ucodec_encoder_set_sw_tuning() before the first picture and
     * carried into a P1-3 software rebuild so the resumed session keeps
     * the requested preset / lookahead / thread shape. */
    SwTuning sw_tuning{};
    /* Codec-row preset/tune option lists (flat key/value, nullptr-
     * terminated). Filled by the public create path from the codec table
     * so the optional GPL plugin (x264/x265) does not need the core's
     * table. Non-owning pointers to static arrays. */
    const char* const* sw_ll_opts = nullptr;
    const char* const* sw_rec_opts = nullptr;
};

class IEncoderImpl {
public:
    virtual ~IEncoderImpl() = default;
    /* Encode one RAM frame. Format support is queried via accepts_format. */
    virtual ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                                     void* user) = 0;
    /* DMA-BUF input (S4). Only implementations that import dmabufs
     * zero-copy override this; the base refuses honestly - the caller
     * decides whether to re-encode from RAM, we never download
     * implicitly (DESIGN section 2 invariant / section 5). */
    virtual ucodec_status encode_dmabuf(const ucodec_dmabuf_frame* frame,
                                        PacketCb cb, void* user) {
        (void)frame;
        (void)cb;
        (void)user;
        return UCODEC_ERR_UNSUPPORTED;
    }
    virtual ucodec_status flush(PacketCb cb, void* user) = 0;
    /* Queue one forced IDR (P1-1): the next accepted submission encodes
     * its picture as an IDR, and the request stays queued when the
     * submission is refused. Implementations count requests (two calls
     * => two IDRs). The default is the honest "no knob on this engine"
     * answer - never a silent no-op. */
    virtual ucodec_status request_keyframe() {
        return UCODEC_ERR_UNSUPPORTED;
    }
    /* Retarget the session bitrate (P1-2). Implementations that must
     * rebuild their library session (x264/x265/SVT-AV1: their reconfig
     * calls accept but ignore an ABR bitrate change) queue the value and
     * apply it at the next submission, where the packet callback can
     * drain the old session. The next encode then reports any restart
     * failure. The default is the honest "no knob on this engine"
     * answer - never a silent no-op. */
    virtual ucodec_status set_bitrate(int64_t bps) {
        (void)bps;
        return UCODEC_ERR_UNSUPPORTED;
    }
    /* Attach the colour description to the not-yet-started session
     * (P1-6). The public layer guarantees no picture was submitted, so
     * engines may reopen their library session here; a queued keyframe
     * request / bitrate target must survive the reopen. UNSUPPORTED
     * means the engine cannot carry the requested description in-band
     * (nothing is changed). A library failure while reopening is
     * reported as-is and leaves that session closed: the next encode
     * reports the failure and the public P1-3 machine decides whether
     * to rebuild on the software slot (with the previously accepted
     * description). The default is the honest "no knob on this engine"
     * answer. */
    virtual ucodec_status set_color_info(const ucodec_color_info& info) {
        (void)info;
        return UCODEC_ERR_UNSUPPORTED;
    }
    /* Apply a software tuning request (P1-7). Only the direct software
     * engines implement the knobs; everything else keeps the honest
     * "no knob on this engine" answer. The public layer guarantees no
     * picture was submitted, so an implementation may rebuild its
     * library session; queued keyframe requests and a pending bitrate
     * target survive the rebuild. A refused value (unknown preset,
     * range already validated by the public layer) answers
     * UCODEC_ERR_INVALID_ARG and leaves the previous shape in place. */
    virtual ucodec_status set_sw_tuning(const SwTuning& tuning) {
        (void)tuning;
        return UCODEC_ERR_UNSUPPORTED;
    }
    /* Does this implementation accept UCODEC_FMT_* as RAM input? */
    virtual bool accepts_format(int ucodec_fmt) const = 0;
    virtual ucodec_path path() const = 0;
    /* Engine identity (E0, docs/DESIGN-ENGINES.md): the registry slot
     * this session fills. The chain cross-checks it at create as a
     * table/registry drift guard; software impls serve per-codec slots
     * and report the injected id. */
    virtual const char* engine_id() const = 0;
    /* Last internal failure detail, for path_reason / logging. */
    virtual const std::string& last_error() const = 0;
};

/* Factories return nullptr with `reason` filled on failure and `status`
 * carrying the refusal kind: UCODEC_ERR_UNSUPPORTED means the requested
 * shape (codec/bit depth) can never be served - the create chain answers
 * UNSUPPORTED instead of SW_FAILED; every other value keeps the historic
 * session-create-failure shape. Every chain slot is a direct engine; no
 * libavcodec adapter exists. */
std::unique_ptr<IEncoderImpl> create_nvenc_encoder(const EncConfig& cfg,
                                                   std::string* reason,
                                                   ucodec_status* status);
std::unique_ptr<IEncoderImpl> create_vah264_encoder(const EncConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason,
                                                    ucodec_status* status);
std::unique_ptr<IEncoderImpl> create_vahevc_encoder(const EncConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason,
                                                    ucodec_status* status);
std::unique_ptr<IEncoderImpl> create_x264_encoder(const EncConfig& cfg,
                                                  std::string* reason,
                                                  ucodec_status* status);
std::unique_ptr<IEncoderImpl> create_x265_encoder(const EncConfig& cfg,
                                                  std::string* reason,
                                                  ucodec_status* status);
std::unique_ptr<IEncoderImpl> create_vpxvp9_encoder(const EncConfig& cfg,
                                                    std::string* reason,
                                                    ucodec_status* status);
std::unique_ptr<IEncoderImpl> create_vpxvp8_encoder(const EncConfig& cfg,
                                                    std::string* reason,
                                                    ucodec_status* status);
std::unique_ptr<IEncoderImpl> create_svtav1_encoder(const EncConfig& cfg,
                                                    std::string* reason,
                                                    ucodec_status* status);

} // namespace ucodec

#endif
