// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public encoder API + hardware-first/software-fallback state machine.
 *
 * Decision order at create time (spec §2.1): the codec row's ordered
 * engine chain (codec_table enc_engines, resolved through the engine
 * registry) is tried engine by engine under prefer_hw; probe gates each
 * engine (skipped engines explain themselves in path_reason, never
 * silently), allow_sw_fallback denies the software leg by engine kind.
 */
#include "encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/handle_registry.h"
#include "../common/probe.h"
#include "../common/uc_log.h"
#include "../engine/engine_registry.h"

#include <cstring>

#include <new>

struct ucodec_encoder {
    ucodec::EncConfig cfg;
    std::unique_ptr<ucodec::IEncoderImpl> impl;
    ucodec_path path = UCODEC_PATH_SW;
    std::string path_reason;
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
    if (c->width > 8192 || c->height > 8192) {
        *reason = "width/height over 8192 unsupported";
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
    out->codec = codec;
    out->width = c->width;
    out->height = c->height;
    out->fps = c->fps;
    out->bitrate = c->bitrate;
    out->low_latency = c->low_latency != 0;
    out->prefer_hw = c->prefer_hw != 0;
    out->allow_sw_fallback = c->allow_sw_fallback != 0;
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
    enc->cfg = cfg;

    const ucodec::ProbeDetail& probe = ucodec::probe_cached();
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

    if (!cfg.prefer_hw) enc->path_reason = "forced-sw (prefer_hw=0)";

    /* Table-driven engine chain (E0, docs/DESIGN-ENGINES.md): one loop
     * replaces the per-hop blocks; try order == the codec row's chain,
     * probe gating lives in each engine's gate, and allow_sw_fallback
     * gates by engine kind instead of chain position (S2 semantics:
     * hw->hw failover stays inside prefer_hw, denial only blocks the
     * software leg). Reason strings keep their recorded shapes - unit
     * tests and harnesses parse path_reason. */
    std::string sw_create_reason; /* software-slot failure detail */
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
        enc->impl = ed->create_encoder(ed->id, cfg, probe, &create_reason);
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
         * chain tail after hardware hops). */
        reason = "software encoder unavailable: " + sw_create_reason;
        ULOG_ERROR("encoder: %s", reason.c_str());
        delete enc;
        return UCODEC_ERR_SW_FAILED;
    }

    ucodec::handle_registry_add(enc);
    *out = enc;
    return UCODEC_OK;
}

extern "C" ucodec_status ucodec_encoder_encode_ram(
    ucodec_encoder* enc, const ucodec_frame* frame,
    ucodec_packet_cb on_packet, void* user) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    if (!frame) return UCODEC_ERR_INVALID_ARG;
    if (!on_packet) return UCODEC_ERR_INVALID_ARG;
    return enc->impl->encode_ram(frame, on_packet, user);
}

extern "C" ucodec_status ucodec_encoder_flush(ucodec_encoder* enc,
                                               ucodec_packet_cb on_packet,
                                               void* user) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    if (!on_packet) return UCODEC_ERR_INVALID_ARG;
    return enc->impl->flush(on_packet, user);
}

extern "C" ucodec_status ucodec_encoder_encode_dmabuf(
    ucodec_encoder* enc, const ucodec_dmabuf_frame* frame,
    ucodec_packet_cb on_packet, void* user) {
    if (!ucodec::handle_registry_contains(enc)) return UCODEC_ERR_INVALID_ARG;
    if (!frame || !on_packet) return UCODEC_ERR_INVALID_ARG;
    const ucodec_status st = enc->impl->encode_dmabuf(frame, on_packet, user);
    /* Non-VAAPI paths take system memory only (S2/S4 decisions): say so
     * in the log instead of leaving a bare UNSUPPORTED. The session stays
     * fully usable for encode_ram. */
    if (st == UCODEC_ERR_UNSUPPORTED && enc->path != UCODEC_PATH_VAAPI) {
        ULOG_INFO("encoder: dmabuf input not supported on the %s path",
                  enc->path == UCODEC_PATH_NVENC ? "nvenc" : "software");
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
    if (st == UCODEC_ERR_UNSUPPORTED) {
        ULOG_INFO("encoder: bitrate retarget not supported on engine %s",
                  enc->impl->engine_id());
    } else if (st == UCODEC_OK) {
        ULOG_INFO("encoder: %s target bitrate -> %lld bps",
                  enc->impl->engine_id(), static_cast<long long>(bps));
    } else {
        ULOG_WARN("encoder: %s bitrate retarget failed: %s",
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
