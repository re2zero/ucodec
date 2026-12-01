// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public encoder API + hardware-first/software-fallback state machine.
 *
 * Decision order at create time (spec §2.1): the codec row's ordered
 * engine chain (codec_table enc_engines, resolved through the engine
 * registry) is tried engine by engine under prefer_hw; probe gates each
 * engine (skipped engines explain themselves in path_reason, never
 * silently), allow_sw_fallback denies the software leg by engine kind.
 *
 * Runtime fallback (P1-3, docs/API.md): a hardware session that answers
 * HW_FAILED/SW_FAILED is rebuilt on the codec row's software engine,
 * exactly once, when allow_sw_fallback is set. A picture the failing
 * engine never delivered is encoded by the fresh software session (its
 * first picture is a key picture by construction); a picture that was
 * already delivered is not submitted twice - the next picture carries
 * the forced IDR instead. Frames still buffered inside the failed
 * hardware session are lost (there is no way to drain a broken encoder),
 * so the switch is a stream discontinuity and path_reason says why.
 */
#include "encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/handle_registry.h"
#include "../common/probe.h"
#include "../common/uc_log.h"
#include "../engine/engine_registry.h"
#include "../sw/sw_profile.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <new>

struct ucodec_encoder {
    ucodec::EncConfig cfg; /* cfg.bitrate tracks the live target (P1-2) */
    std::unique_ptr<ucodec::IEncoderImpl> impl;
    ucodec_path path = UCODEC_PATH_SW;
    std::string path_reason;
    /* ---- P1-3 runtime fallback state ---- */
    bool switched_to_sw = false;   /* one rebuild per session, like decode */
    int injected_failures = 0;     /* UCODEC_INJECT_ENCODE_HW_FAIL window */
    int injected_after_output = 0; /* ..._FAIL_AFTER_OUTPUT window */
    /* dts continuity across the switch: a fresh software session derives
     * dts from the pictures it sees, which can land below the last dts
     * the failed session delivered (VA delivers dts==pts, x264 recording
     * delivers pts-2). The resumed segment carries one constant shift so
     * decode order stays strictly increasing for the muxer; the shift is
     * zero whenever the new dts already continues the old ones (always
     * the case for low_latency sessions, keeping dts == pts). */
    bool bias_pending = false;
    int64_t dts_bias = 0;
    bool has_last_dts = false;
    int64_t last_dts = 0;
    /* P1-6: a picture was accepted by the live session. The colour
     * description is a sequence-header property, so the setter refuses
     * after this point (the session's stream already carries headers). */
    bool submitted = false;
};

namespace ucodec {

namespace {

bool validate_enc_config(const ucodec_enc_config* c, EncConfig* out,
                         std::string* reason) {
    if (!c || !out) return false;
    std::string codec = canonical_codec(c->codec);
    if (codec.empty()) {
        *reason = "codec must be one of " + codec_name_list();
        return false;
    }
    if (c->width <= 0 || c->height <= 0) {
        *reason = "width/height must be > 0";
        return false;
    }
    if (c->width > UCODEC_MAX_DIMENSION ||
        c->height > UCODEC_MAX_DIMENSION) {
        *reason = "width/height over the " +
                  std::to_string(UCODEC_MAX_DIMENSION) +
                  "-sample frame limit unsupported";
        return false;
    }
    if (c->fps <= 0 || c->fps > 240) {
        *reason = "fps must be in 1..240";
        return false;
    }
    if (c->bitrate <= 0) {
        *reason = "bitrate must be > 0";
        return false;
    }
    /* Session bit depth (P1-5): 0 and 8 are the historic 8-bit session,
     * 10 selects the 10-bit input face. 12-bit and other depths are
     * outside the contract (no engine serves them). */
    if (c->bit_depth != 0 && c->bit_depth != 8 && c->bit_depth != 10) {
        *reason = "bit_depth must be 0 (8-bit), 8 or 10";
        return false;
    }
    out->codec = codec;
    out->width = c->width;
    out->height = c->height;
    out->fps = c->fps;
    out->bitrate = c->bitrate;
    out->low_latency = c->low_latency != 0;
    out->prefer_hw = c->prefer_hw != 0;
    out->allow_sw_fallback = c->allow_sw_fallback != 0;
    out->bit_depth = c->bit_depth == 10 ? 10 : 8;
    if (c->render_node) out->render_node = c->render_node;
    return true;
}

/* P1-6: field validation. The ranges are the bitstream field widths, so
 * an accepted description can be written verbatim by every engine that
 * carries it. HDR groups that are not flagged present are ignored (a
 * caller may fill all fields and clear the flag). */
bool validate_color_info(const ucodec_color_info& c, std::string* why) {
    auto triple_ok = [](int v) { return v >= 1 && v <= 255; };
    if (!triple_ok(c.primaries) || !triple_ok(c.transfer) ||
        !triple_ok(c.matrix)) {
        *why = "color primaries/transfer/matrix must be in 1..255";
        return false;
    }
    if (c.range != 0 && c.range != 1) {
        *why = "color range must be 0 (limited) or 1 (full)";
        return false;
    }
    if (c.mastering_display_present) {
        for (int i = 0; i < 3; ++i) {
            if (c.display_primaries_x[i] < 0 ||
                c.display_primaries_x[i] > 65535 ||
                c.display_primaries_y[i] < 0 ||
                c.display_primaries_y[i] > 65535) {
                *why = "mastering display primaries must be in 0..65535";
                return false;
            }
        }
        if (c.white_point_x < 0 || c.white_point_x > 65535 ||
            c.white_point_y < 0 || c.white_point_y > 65535) {
            *why = "mastering white point must be in 0..65535";
            return false;
        }
        if (c.max_luminance < 0 || c.min_luminance < 0) {
            *why = "mastering luminance must be non-negative";
            return false;
        }
    }
    if (c.content_light_level_present) {
        if (c.max_content_light_level < 0 ||
            c.max_content_light_level > 65535 ||
            c.max_pic_average_light_level < 0 ||
            c.max_pic_average_light_level > 65535) {
            *why = "content light levels must be in 0..65535";
            return false;
        }
    }
    return true;
}

/* Per-call packet wrapper (P1-3). It counts how many packets the impl
 * delivered for *this* picture (the caller's frame pts), so the fallback
 * machine can tell "the engine failed before delivering this frame"
 * (re-submit it on software) from "it failed after delivering it"
 * (re-submitting would duplicate - the next picture carries the IDR).
 * It also applies the post-switch dts bias below. */
struct EncCbCtx {
    ucodec_encoder* enc = nullptr;
    ucodec_packet_cb user_cb = nullptr;
    void* user = nullptr;
    int64_t frame_pts = INT64_MIN; /* flush: no per-picture counting */
    int packets_for_frame = 0;
};

void enc_cb_trampoline(const uint8_t* data, int size, int64_t pts,
                       int64_t dts, int key, void* user) {
    auto* c = static_cast<EncCbCtx*>(user);
    ucodec_encoder* enc = c->enc;
    if (c->frame_pts != INT64_MIN && pts == c->frame_pts)
        ++c->packets_for_frame;
    if (enc->bias_pending) {
        enc->bias_pending = false;
        enc->dts_bias = 0;
        if (enc->has_last_dts && enc->last_dts + 1 > dts) {
            enc->dts_bias = enc->last_dts + 1 - dts;
            ULOG_INFO("encoder: dts bias +%lld across the path switch",
                      static_cast<long long>(enc->dts_bias));
        }
    }
    const int64_t out_dts = dts + enc->dts_bias;
    enc->last_dts = out_dts;
    enc->has_last_dts = true;
    if (c->user_cb) c->user_cb(data, size, pts, out_dts, key, c->user);
}

/* P1-3: rebuild the session on the codec row's software engine slot
 * (same row lookup the create chain and the decoder's error machine
 * use). Called only after the caller decided the hardware path is
 * unhealthy. The failed impl is replaced only when the rebuild actually
 * succeeded; a denied or failed rebuild leaves the session exactly as
 * it was and appends the reason once. Returns true on success. */
bool maybe_fallback_to_sw(ucodec_encoder* enc, const std::string& why) {
    if (enc->switched_to_sw) return false;
    if (enc->path != UCODEC_PATH_VAAPI && enc->path != UCODEC_PATH_NVENC)
        return false;
    /* One note per failure class: the why string carries the frame pts,
     * so matching it would append a note for every failed frame. */
    const bool denied_note =
        enc->path_reason.find("(sw fallback denied)") != std::string::npos;
    if (!enc->cfg.allow_sw_fallback) {
        if (!denied_note)
            enc->path_reason += "; " + why + " (sw fallback denied)";
        ULOG_WARN("encoder: %s (sw fallback denied)", why.c_str());
        return false;
    }

    const CodecDesc* row = find_codec(enc->cfg.codec);
    const EngineDesc* swd = row ? sw_chain_engine(*row, true) : nullptr;
    std::string reason;
    std::unique_ptr<IEncoderImpl> sw;
    if (swd && swd->create_encoder) {
        /* cfg.bitrate carries the live target: a P1-2 retarget that the
         * failed session had not applied yet is honored by the rebuilt
         * session (the target applies from the next submission). The
         * depth (P1-5) rides along so the rebuilt session keeps the
         * input face the caller configured. */
        ucodec_status create_status = UCODEC_ERR_SW_FAILED;
        sw = swd->create_encoder(swd->id, enc->cfg, probe_cached(), &reason,
                                 &create_status);
    } else {
        reason = "no software encoder in the codec chain";
    }
    if (!sw) {
        if (enc->path_reason.find("(sw fallback failed") == std::string::npos)
            enc->path_reason +=
                "; " + why + " (sw fallback failed: " + reason + ")";
        ULOG_ERROR("encoder: %s (sw fallback failed: %s)", why.c_str(),
                   reason.c_str());
        return false;
    }

    enc->impl = std::move(sw);
    enc->path = UCODEC_PATH_SW;
    enc->switched_to_sw = true;
    enc->bias_pending = true;
    enc->path_reason = why + " -> sw fallback";
    ULOG_WARN("encoder: %s; pictures buffered in the failed session are "
              "lost, the stream resumes at a key picture",
              enc->path_reason.c_str());
    return true;
}

} // namespace
} // namespace ucodec

extern "C" ucodec_status ucodec_encoder_create(const ucodec_enc_config* config,
                                               ucodec_encoder** out) {
    if (!config || !out) return UCODEC_ERR_INVALID_ARG;

    ucodec::EncConfig cfg;
    std::string reason;
    if (!ucodec::validate_enc_config(config, &cfg, &reason)) {
        ULOG_WARN("encoder config rejected: %s", reason.c_str());
        return UCODEC_ERR_INVALID_ARG;
    }

    auto* enc = new (std::nothrow) ucodec_encoder();
    if (!enc) return UCODEC_ERR_INTERNAL;

    /* P1-10: explicit render_node pins the VAAPI node; empty asks for
     * the best node for this codec. The resolved path is stored in the
     * session config so rebuilds keep it; refusals keep the requested
     * path for the reason trail. */
    ucodec::ProbeDetail probe =
        ucodec::probe_for_session(cfg.render_node.c_str(), cfg.codec, true);
    if (!probe.session_node_rejected && probe.pub.render_node[0])
        cfg.render_node = probe.pub.render_node;

    const ucodec_codec_caps* caps = ucodec::find_caps(probe.pub, cfg.codec);
    if (!caps) {
        /* Unreachable for a validated canonical name (the matrix always
         * enumerates the whole codec table); guards table/matrix drift. */
        reason = "codec " + cfg.codec + " missing from probe matrix";
        ULOG_WARN("encoder: %s", reason.c_str());
        delete enc;
        return UCODEC_ERR_INTERNAL;
    }
    const ucodec::CodecDesc* desc = ucodec::find_codec(cfg.codec);
    if (!desc || !desc->enc_engines) {
        /* Same drift class as the matrix guard above. */
        reason = "codec " + cfg.codec + " missing from codec table";
        ULOG_WARN("encoder: %s", reason.c_str());
        delete enc;
        return UCODEC_ERR_INTERNAL;
    }
    if (!desc->enc_engines[0]) {
        /* A row with no encoder engine is decode-only: a permanent
         * capability answer, not a broken path. */
        reason = "codec " + cfg.codec + " is decode-only";
        ULOG_WARN("encoder: %s", reason.c_str());
        delete enc;
        return UCODEC_ERR_UNSUPPORTED;
    }
    /* The GPL plugin (x264/x265) receives these through the plugin config;
     * the core wrappers no longer consult the codec table themselves. */
    cfg.sw_ll_opts = desc->sw_ll_opts;
    cfg.sw_rec_opts = desc->sw_rec_opts;
    enc->cfg = cfg;

    if (!cfg.prefer_hw) enc->path_reason = "forced-sw (prefer_hw=0)";

    /* Table-driven engine chain (E0, docs/DESIGN-ENGINES.md): one loop
     * replaces the per-hop blocks; try order == the codec row's chain,
     * probe gating lives in each engine's gate, and allow_sw_fallback
     * gates by engine kind instead of chain position (S2 semantics:
     * hw->hw failover stays inside prefer_hw, denial only blocks the
     * software leg). Reason strings keep their recorded shapes - unit
     * tests and harnesses parse path_reason. */
    std::string sw_create_reason; /* software-slot failure detail */
    ucodec_status sw_create_status = UCODEC_ERR_SW_FAILED;
    for (const char* const* e = desc->enc_engines; e && *e; ++e) {
        const ucodec::EngineDesc* ed = ucodec::find_engine(*e);
        if (!ed || !ed->create_encoder) {
            reason = std::string("engine ") + *e +
                     " missing from engine registry (table drift)";
            ULOG_WARN("encoder: %s", reason.c_str());
            delete enc;
            return UCODEC_ERR_INTERNAL;
        }
        if (ed->kind == ucodec::EngineKind::Software) {
            if (cfg.prefer_hw && !cfg.allow_sw_fallback) break;
        } else if (!cfg.prefer_hw) {
            continue; /* forced-sw: hardware engines are not candidates */
        }

        if (ed->enc_gate) {
            const ucodec::EngineVerdict v =
                ed->enc_gate(probe, *caps, cfg.codec);
            if (v.verdict == ucodec::EngineGate::Skip) continue;
            if (v.verdict == ucodec::EngineGate::NotSupported) {
                ULOG_INFO("encoder: %s", v.reason.c_str());
                enc->path_reason += v.reason + ";";
                continue;
            }
        }

        std::string create_reason;
        ucodec_status create_status = UCODEC_ERR_SW_FAILED;
        enc->impl = ed->create_encoder(ed->id, cfg, probe, &create_reason,
                                       &create_status);
        if (enc->impl) {
            if (std::strcmp(enc->impl->engine_id(), ed->id) != 0)
                ULOG_WARN("encoder: impl reports engine '%s', chain slot '%s'",
                          enc->impl->engine_id(), ed->id);
            enc->path = ed->path;
            if (ed->kind == ucodec::EngineKind::Software) {
                if (enc->path_reason.empty()) enc->path_reason = "sw";
                else enc->path_reason += " -> sw";
            } else if (ed->path == UCODEC_PATH_VAAPI) {
                enc->path_reason =
                    "hw-ok(" + std::string(probe.pub.render_node) + ")";
                ULOG_INFO("encoder: VAAPI %s %dx%d on %s", cfg.codec.c_str(),
                          cfg.width, cfg.height, probe.pub.render_node);
            } else { /* UCODEC_PATH_NVENC */
                enc->path_reason += "nvenc-ok";
                ULOG_INFO("encoder: NVENC %s %dx%d", cfg.codec.c_str(),
                          cfg.width, cfg.height);
            }
            break;
        }
        /* Create failure: hardware hops record the reason and the chain
         * moves on; the software slot surfaces through the block below
         * (exactly one sw attempt per create - the chain owns it). */
        if (ed->kind == ucodec::EngineKind::Software) {
            sw_create_reason = create_reason;
            sw_create_status = create_status;
            break;
        }
        reason = std::string(ed->enc_fail_prefix) + ": " + create_reason;
        ULOG_INFO("encoder: %s", reason.c_str());
        enc->path_reason += reason + ";";
    }

    /* ---- hw chain exhausted: SW per allow_sw_fallback, else fail ---- */
    if (cfg.prefer_hw && !enc->impl && !cfg.allow_sw_fallback) {
        const std::string trail = enc->path_reason;
        delete enc;
        if (probe.pub.has_vaapi || probe.pub.has_nvenc) {
            ULOG_WARN("encoder: hw chain failed (fallback denied): %s",
                      trail.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        ULOG_WARN("encoder: no usable hardware (fallback denied)");
        return UCODEC_ERR_NO_DEVICE;
    }

    if (!enc->impl) {
        /* The software slot failed its single attempt (forced-sw, or the
         * chain tail after hardware hops). A permanent shape refusal
         * (codec/bit depth no engine serves) keeps its own status: the
         * caller must be able to tell "this shape can never be encoded"
         * from "the path broke". */
        reason = "software encoder unavailable: " + sw_create_reason;
        ULOG_ERROR("encoder: %s", reason.c_str());
        delete enc;
        return sw_create_status == UCODEC_ERR_UNSUPPORTED
                   ? UCODEC_ERR_UNSUPPORTED
                   : UCODEC_ERR_SW_FAILED;
    }

    ucodec::handle_registry_add(enc);
    *out = enc;
    return UCODEC_OK;
}

namespace ucodec {

/* RAM submission body (P1-3): the fallback machine lives here; the
 * DMA-BUF entry point has its own wrapper because that input kind never
 * falls back. */
static ucodec_status encode_ram_common(ucodec_encoder* enc,
                                       const ucodec_frame* frame,
                                       ucodec_packet_cb cb, void* user) {
    EncCbCtx ctx{enc, cb, user, frame->pts};
    const bool on_hw = enc->path != UCODEC_PATH_SW;

    /* Internal test hook (docs/TESTING.md): the next N submissions fail
     * the way a broken hw session would - before the impl sees the
     * frame. Read per call so a test can arm it at a chosen frame. */
    const char* inject_env = ::getenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    const int inject = inject_env ? std::atoi(inject_env) : 0;
    const bool injected = inject > 0 && enc->injected_failures < inject;
    ucodec_status st;
    if (injected) {
        ++enc->injected_failures;
        st = UCODEC_ERR_HW_FAILED;
    } else {
        st = enc->impl->encode_ram(frame, enc_cb_trampoline, &ctx);
    }
    if (st == UCODEC_OK) enc->submitted = true;

    /* Internal test hook: the next N failures land *after* the engine
     * delivered this picture (NVENC drains earlier ready frames, then a
     * lock can fail). Only meaningful on a hardware session - on a
     * software session there would be nothing to rebuild. */
    const char* after_env =
        ::getenv("UCODEC_INJECT_ENCODE_FAIL_AFTER_OUTPUT");
    const int after = after_env ? std::atoi(after_env) : 0;
    bool after_output = false;
    if (!injected && on_hw && st == UCODEC_OK && after > 0 &&
        enc->injected_after_output < after && ctx.packets_for_frame > 0) {
        ++enc->injected_after_output;
        st = UCODEC_ERR_HW_FAILED;
        after_output = true;
    }

    if (st != UCODEC_ERR_HW_FAILED && st != UCODEC_ERR_SW_FAILED) return st;

    /* Runtime fallback (P1-3): only a hardware session can lose its
     * path. A software failure is reported as-is - there is no second
     * hop. UNSUPPORTED/INVALID_ARG never reach this machine: they are
     * input-shape answers, not path health. */
    if (!on_hw) return st;

    std::string why = "hw-failed(";
    why += enc->impl->engine_id();
    why += " @ pts=" + std::to_string(frame->pts) + "): ";
    if (injected || after_output)
        why += "injected";
    else if (!enc->impl->last_error().empty())
        why += enc->impl->last_error();
    else
        why += "engine error";
    if (!maybe_fallback_to_sw(enc, why)) return st;

    if (ctx.packets_for_frame > 0) {
        /* The picture already reached the callback before the path
         * broke; submitting it to the new session would duplicate it.
         * The next picture becomes the resumed stream's first key
         * picture instead. */
        if (enc->impl->request_keyframe() != UCODEC_OK) {
            /* No shipped software engine refuses (P1-1: all implement
             * the knob); a future slot that does leaves the resumed
             * segment without a forced IDR - say so instead of hiding
             * it. */
            enc->path_reason +=
                "; forced IDR after fallback refused: " +
                enc->impl->last_error();
            ULOG_WARN("encoder: %s", enc->path_reason.c_str());
        }
        return UCODEC_OK;
    }
    /* Nothing for this picture reached the callback: encode it on the
     * fresh software session. Its first picture is a key picture by
     * construction (measured for every shipped software engine). */
    st = enc->impl->encode_ram(frame, enc_cb_trampoline, &ctx);
    if (st == UCODEC_OK) enc->submitted = true;
    return st;
}

} // namespace ucodec

extern "C" ucodec_status ucodec_encoder_encode_ram(
    ucodec_encoder* enc, const ucodec_frame* frame,
    ucodec_packet_cb on_packet, void* user) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    if (!frame) return UCODEC_ERR_INVALID_ARG;
    if (!on_packet) return UCODEC_ERR_INVALID_ARG;
    return ucodec::encode_ram_common(enc, frame, on_packet, user);
}

extern "C" ucodec_status ucodec_encoder_flush(ucodec_encoder* enc,
                                               ucodec_packet_cb on_packet,
                                               void* user) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    if (!on_packet) return UCODEC_ERR_INVALID_ARG;
    /* Flush packets go through the same wrapper (dts bias after a
     * fallback); no fallback is attempted from flush - a broken session
     * has nothing left to encode, so the status is reported as-is. */
    ucodec::EncCbCtx ctx{enc, on_packet, user, INT64_MIN};
    return enc->impl->flush(ucodec::enc_cb_trampoline, &ctx);
}

extern "C" ucodec_status ucodec_encoder_encode_dmabuf(
    ucodec_encoder* enc, const ucodec_dmabuf_frame* frame,
    ucodec_packet_cb on_packet, void* user) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    if (!frame || !on_packet) return UCODEC_ERR_INVALID_ARG;
    /* The P1-3 test hook covers DMA-BUF submissions too: the point of the
     * leg is that this input kind never rebuilds on software. */
    const char* inject_env = ::getenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    const int inject = inject_env ? std::atoi(inject_env) : 0;
    ucodec_status st;
    if (inject > 0 && enc->injected_failures < inject) {
        ++enc->injected_failures;
        st = UCODEC_ERR_HW_FAILED;
    } else {
        ucodec::EncCbCtx ctx{enc, on_packet, user, frame->pts};
        st = enc->impl->encode_dmabuf(frame, ucodec::enc_cb_trampoline, &ctx);
        if (st == UCODEC_OK) enc->submitted = true;
    }
    /* Non-VAAPI paths take system memory only (S2/S4 decisions): say so
     * in the log instead of leaving a bare UNSUPPORTED. The session stays
     * fully usable for encode_ram. */
    if (st == UCODEC_ERR_UNSUPPORTED && enc->path != UCODEC_PATH_VAAPI) {
        ULOG_INFO("encoder: dmabuf input not supported on the %s path",
                  enc->path == UCODEC_PATH_NVENC ? "nvenc" : "software");
    }
    /* DMA-BUF input has no software hop (a software session cannot import
     * the descriptor), so a broken hardware session reports the failure
     * instead of rebuilding - P1-3 keeps that leg honest. */
    if (st == UCODEC_ERR_HW_FAILED && enc->path != UCODEC_PATH_SW) {
        const char note[] = "hw encode failed (dmabuf input has no sw fallback)";
        if (enc->path_reason.find(note) == std::string::npos)
            enc->path_reason += std::string("; ") + note;
        ULOG_WARN("encoder: %s", note);
    }
    return st;
}

extern "C" ucodec_status ucodec_encoder_request_keyframe(ucodec_encoder* enc) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    const ucodec_status st = enc->impl->request_keyframe();
    /* Every shipped engine implements the knob; this branch is the
     * honest answer if a future engine slot does not (same shape as
     * encode_dmabuf's UNSUPPORTED reporting above). */
    if (st == UCODEC_ERR_UNSUPPORTED)
        ULOG_INFO("encoder: keyframe request not supported on engine %s",
                  enc->impl->engine_id());
    return st;
}

extern "C" ucodec_status ucodec_encoder_set_bitrate(ucodec_encoder* enc,
                                                    int64_t bps) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    /* Range: positive and inside int32 so every engine's kbps/int/uint32
     * rate-control field carries the value exactly (docs/API.md). */
    if (bps <= 0 || bps > 2147483647LL) {
        ULOG_WARN("encoder: bitrate %lld out of range (1..2147483647)",
                  static_cast<long long>(bps));
        return UCODEC_ERR_INVALID_ARG;
    }
    const ucodec_status st = enc->impl->set_bitrate(bps);
    if (st == UCODEC_OK) {
        /* The live target follows the accepted retarget: a later P1-3
         * rebuild opens the software session with this bitrate. */
        enc->cfg.bitrate = bps;
        ULOG_INFO("encoder: %s target bitrate -> %lld bps",
                  enc->impl->engine_id(), static_cast<long long>(bps));
    } else if (st == UCODEC_ERR_UNSUPPORTED) {
        ULOG_INFO("encoder: bitrate retarget not supported on engine %s",
                  enc->impl->engine_id());
    } else {
        ULOG_WARN("encoder: %s bitrate retarget failed: %s",
                  enc->impl->engine_id(), enc->impl->last_error().c_str());
    }
    return st;
}

extern "C" ucodec_status ucodec_encoder_set_color_info(
    ucodec_encoder* enc, const ucodec_color_info* info) {
    if (!ucodec::handle_registry_contains(enc) || !info)
        return UCODEC_ERR_INVALID_ARG;
    std::string why;
    if (!ucodec::validate_color_info(*info, &why)) {
        ULOG_WARN("encoder: color-info rejected: %s", why.c_str());
        return UCODEC_ERR_INVALID_ARG;
    }
    if (enc->submitted) {
        /* Sequence headers are already in the delivered stream; changing
         * the description now would either lie (old packets keep the old
         * VUI) or silently start a new sequence. Refuse instead. */
        ULOG_WARN("encoder: color-info must be set before the first frame");
        return UCODEC_ERR_INVALID_ARG;
    }
    const ucodec_status st = enc->impl->set_color_info(*info);
    if (st == UCODEC_OK) {
        /* The live description follows the accepted call: a P1-3
         * software rebuild opens the fresh session with it. */
        enc->cfg.has_color = true;
        enc->cfg.color = *info;
        ULOG_INFO("encoder: color-info attached (primaries=%d transfer=%d "
                  "matrix=%d range=%d hdr=%d/%d)",
                  info->primaries, info->transfer, info->matrix, info->range,
                  info->mastering_display_present,
                  info->content_light_level_present);
    } else if (st == UCODEC_ERR_UNSUPPORTED) {
        ULOG_INFO("encoder: color-info not representable on engine %s: %s",
                  enc->impl->engine_id(), enc->impl->last_error().c_str());
    } else {
        ULOG_WARN("encoder: %s color-info failed: %s", enc->impl->engine_id(),
                  enc->impl->last_error().c_str());
    }
    return st;
}

extern "C" ucodec_status ucodec_encoder_set_sw_tuning(
    ucodec_encoder* enc, const ucodec_sw_tuning* tuning) {
    if (!ucodec::handle_registry_contains(enc) || !tuning)
        return UCODEC_ERR_INVALID_ARG;
    /* Tuning is a session-open property: preset/lookahead change the
     * library configuration, which is only lossless before the first
     * picture. */
    if (enc->submitted) {
        ULOG_WARN("encoder: sw tuning must be set before the first frame");
        return UCODEC_ERR_INVALID_ARG;
    }
    /* `fields` selects which members carry a request (zero-init means
     * "change nothing"). A member that carries a value without its bit
     * is a caller mistake and fails loud: silently ignoring it would
     * tune something other than what the caller wrote. */
    const uint32_t known = UCODEC_SW_TUNING_PRESET |
                           UCODEC_SW_TUNING_THREADS |
                           UCODEC_SW_TUNING_LOOKAHEAD |
                           UCODEC_SW_TUNING_BFRAMES |
                           UCODEC_SW_TUNING_VBV;
    if (tuning->fields & ~known) {
        ULOG_WARN("encoder: sw tuning has unknown fields 0x%x",
                  tuning->fields & ~known);
        return UCODEC_ERR_INVALID_ARG;
    }
    const bool want_preset = (tuning->fields & UCODEC_SW_TUNING_PRESET) != 0;
    const bool want_threads = (tuning->fields & UCODEC_SW_TUNING_THREADS) != 0;
    const bool want_lookahead =
        (tuning->fields & UCODEC_SW_TUNING_LOOKAHEAD) != 0;
    const bool want_bframes = (tuning->fields & UCODEC_SW_TUNING_BFRAMES) != 0;
    const bool want_vbv = (tuning->fields & UCODEC_SW_TUNING_VBV) != 0;
    if ((!want_preset && tuning->preset != nullptr) ||
        (!want_threads && tuning->threads != 0) ||
        (!want_lookahead && tuning->lookahead != 0) ||
        (!want_bframes && tuning->bframes != 0) ||
        (!want_vbv && tuning->vbv_ms != 0)) {
        ULOG_WARN("encoder: sw tuning value without its fields bit "
                  "(fields=0x%x preset=%s threads=%d lookahead=%d "
                  "bframes=%d vbv_ms=%d)",
                  tuning->fields, tuning->preset ? tuning->preset : "(null)",
                  tuning->threads, tuning->lookahead, tuning->bframes,
                  tuning->vbv_ms);
        return UCODEC_ERR_INVALID_ARG;
    }
    /* Ranges mirror docs/API.md; the upper bounds stay inside every
     * engine's field (x264 caps threads at 128, 256 is the common
     * contract ceiling). */
    if (want_preset && (!tuning->preset || tuning->preset[0] == '\0')) {
        ULOG_WARN("encoder: sw tuning preset is missing or an empty string");
        return UCODEC_ERR_INVALID_ARG;
    }
    if ((want_threads && (tuning->threads < 0 || tuning->threads > 256)) ||
        (want_lookahead &&
         (tuning->lookahead < 0 || tuning->lookahead > 250)) ||
        (want_bframes && (tuning->bframes < 0 || tuning->bframes > 16)) ||
        (want_vbv &&
         (tuning->vbv_ms < 1 || tuning->vbv_ms > ucodec::sw::kMaxVbvMs))) {
        ULOG_WARN("encoder: sw tuning out of range (threads=%d lookahead=%d "
                  "bframes=%d vbv_ms=%d)", tuning->threads,
                  tuning->lookahead, tuning->bframes, tuning->vbv_ms);
        return UCODEC_ERR_INVALID_ARG;
    }
    /* The low-latency contract is no B-frames and dts == pts; a tuning
     * that asks for buffering cannot be honored without breaking it. */
    if (enc->cfg.low_latency &&
        ((want_lookahead && tuning->lookahead > 0) ||
         (want_bframes && tuning->bframes > 0))) {
        ULOG_WARN("encoder: low-latency session refuses lookahead/bframes "
                  "tuning");
        return UCODEC_ERR_INVALID_ARG;
    }
    if (tuning->fields == 0) {
        ULOG_INFO("encoder: sw tuning requested no changes");
        return UCODEC_OK;
    }

    ucodec::SwTuning next;
    next.has = true;
    if (want_preset)
        next.preset = tuning->preset;
    if (want_threads)
        next.threads = tuning->threads;
    if (want_lookahead)
        next.lookahead = tuning->lookahead;
    if (want_bframes)
        next.bframes = tuning->bframes;
    if (want_vbv)
        next.vbv_ms = tuning->vbv_ms;

    const ucodec_status st = enc->impl->set_sw_tuning(next);
    if (st == UCODEC_OK) {
        /* The live shape follows the accepted call: a P1-3 software
         * rebuild opens the fresh session with it. */
        enc->cfg.sw_tuning = next;
        ULOG_INFO("encoder: sw tuning applied on %s (preset=%s threads=%d "
                  "lookahead=%d bframes=%d vbv_ms=%d)",
                  enc->impl->engine_id(),
                  next.preset.empty() ? "default" : next.preset.c_str(),
                  next.threads, next.lookahead, next.bframes, next.vbv_ms);
    } else if (st == UCODEC_ERR_UNSUPPORTED) {
        ULOG_INFO("encoder: sw tuning not supported on engine %s",
                  enc->impl->engine_id());
    } else {
        ULOG_WARN("encoder: %s sw tuning refused: %s",
                  enc->impl->engine_id(), enc->impl->last_error().c_str());
    }
    return st;
}

extern "C" ucodec_path ucodec_encoder_get_path(ucodec_encoder* enc) {
    if (!ucodec::handle_registry_contains(enc)) {
        ULOG_ERROR("encoder: get_path on invalid handle");
        return UCODEC_PATH_SW;
    }
    return enc->path;
}

extern "C" const char* ucodec_encoder_get_path_reason(ucodec_encoder* enc) {
    if (!ucodec::handle_registry_contains(enc)) return "invalid handle";
    return enc->path_reason.c_str();
}

extern "C" void ucodec_encoder_destroy(ucodec_encoder* enc) {
    if (!enc || !ucodec::handle_registry_contains(enc)) return;
    ucodec::handle_registry_remove(enc);
    delete enc;
}
