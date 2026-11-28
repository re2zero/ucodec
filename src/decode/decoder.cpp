// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public decoder API + fallback state machine (mirror of encoder.cpp).
 * Additionally implements the consecutive-error fallback: after
 * max_consecutive_errors failing packets on a hw path, rebuild the
 * session on software instead of crashing or retrying forever. */
#include "decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/handle_registry.h"
#include "../common/probe.h"
#include "../common/uc_log.h"
#include "../engine/engine_registry.h"
#include "../parse/color_info.h"
#include "../parse/extradata.h"

#include <cstdlib>
#include <cstring>
#include <new>

struct ucodec_decoder {
    ucodec::DecConfig cfg;
    std::unique_ptr<ucodec::IDecoderImpl> impl;
    ucodec::FrameCb cb;      /* what the API user set */
    ucodec::FrameCb impl_cb; /* counting wrapper handed to the engine */
    ucodec_path path = UCODEC_PATH_SW;
    std::string path_reason;
    int consecutive_errors = 0;
    int injected_errors_ = 0; /* UCODEC_INJECT_DECODE_ERRORS test hook */
    /* S7 error-density window: a latched hw session can answer OK often
     * enough that the consecutive counter never reaches the threshold
     * (cuvid init race - OK/error interleaving, DESIGN section 3.9).
     * The last 32 decode outcomes, one bit per call, newest in bit 0. */
    uint32_t err_window = 0;
    int window_calls = 0;
    bool switched_to_sw = false;
    /* P0-2 no-output watchdog: a hw session that accepts packets but
     * delivers nothing (cuvid latch shape) answers OK forever; the
     * counters below turn that silence into a fallback or a loud
     * HW_FAILED. `frames_in_call` is reset per decode call by the
     * wrapper callback, `silent_calls` counts consecutive non-flush
     * calls that produced no frame. */
    int frames_in_call = 0;
    int silent_calls = 0;
    int injected_silent_ = 0; /* UCODEC_INJECT_SILENT_DECODE test hook */
    int64_t frames_total = 0; /* session lifetime: gates the P1-4 hop */
    /* P1-7: a packet (or a flush) reached the session. The thread budget
     * is an engine-open property, so ucodec_decoder_set_threads() refuses
     * after this point. */
    bool started = false;
    /* B2 length-prefixed relay (E3): the codec row's direct MP4 ->
     * Annex-B converter (h264/hevc rows; pass-through rows and the
     * default mode carry no converter). */
    ucodec::parse::Mp4ToAnnexb lpc;
    bool lpc_active = false;
    /* P1-4 (TD-21) runtime chain continuation. Engines can discover
     * "this stream shape is not mine" only when the first parameter
     * sets arrive; before any frame has been delivered the session can
     * continue down the codec row's chain. The packets that produced no
     * output so far are kept verbatim (already in the engine's
     * elementary form) so a replacement session can replay the prefix
     * and then retry the packet that tripped the refusal. */
    struct PrefixPacket {
        std::vector<uint8_t> bytes;
        int64_t pts = 0;
    };
    std::vector<PrefixPacket> prefix;
    size_t prefix_bytes = 0;
    bool prefix_full = false; /* cap hit: replay cannot be guaranteed */
    int engine_pos = -1;      /* active slot in the row's dec_engines */
    bool injected_first_unsupported_ = false;
    /* P1-6 colour description tracker: parses the elementary packets the
     * public layer relays, so get_color_info() answers from the stream
     * itself on every engine (independent of P1-3/P1-4 path changes). */
    std::unique_ptr<ucodec::parse::ColorInfoTracker> color_tracker;
};

namespace ucodec {

/* Frame-callback wrappers: every delivered frame counts toward the
 * watchdog, then reaches the API user's callback unchanged. */
static void decoder_ram_trampoline(const ucodec_frame* f, void* user) {
    auto* dec = static_cast<ucodec_decoder*>(user);
    ++dec->frames_in_call;
    ++dec->frames_total;
    if (dec->cb.ram) dec->cb.ram(f, dec->cb.user);
}

static void decoder_dmabuf_trampoline(const ucodec_dmabuf_frame* f,
                                      void* user) {
    auto* dec = static_cast<ucodec_decoder*>(user);
    ++dec->frames_in_call;
    ++dec->frames_total;
    if (dec->cb.dmabuf) dec->cb.dmabuf(f, dec->cb.user);
}

bool validate_dec_config(const ucodec_dec_config* c, DecConfig* out,
                         std::string* reason) {
    if (!c || !out) return false;
    std::string codec = canonical_codec(c->codec);
    if (codec.empty()) {
        *reason = "codec must be one of " + codec_name_list();
        return false;
    }
    out->codec = codec;
    out->prefer_hw = c->prefer_hw != 0;
    out->allow_sw_fallback = c->allow_sw_fallback != 0;
    out->max_consecutive_errors = c->max_consecutive_errors > 0
                                      ? c->max_consecutive_errors
                                      : 32;
    /* P2-3: the enum is a closed set. Accepting an out-of-range value
     * would silently behave like RAM (0) for every comparison, so a
     * caller typo would be invisible. */
    if (c->output != UCODEC_OUTPUT_RAM &&
        c->output != UCODEC_OUTPUT_DMABUF) {
        *reason = "output must be UCODEC_OUTPUT_RAM(0) or "
                  "UCODEC_OUTPUT_DMABUF(1)";
        return false;
    }
    out->output = c->output;
    if (c->render_node) out->render_node = c->render_node;
    if (c->extradata_size < 0 || (c->extradata_size > 0 && !c->extradata)) {
        *reason = "extradata_size must be >= 0, with a non-NULL pointer "
                  "when it is > 0";
        return false;
    }
    if (out->output == UCODEC_OUTPUT_DMABUF && !out->prefer_hw) {
        *reason = "dmabuf output requires prefer_hw (software frames are "
                  "RAM-only)";
        return false;
    }
    /* 0.1.4 packet framing (B2). */
    if (c->packet_format != UCODEC_PKTS_ANNEXB &&
        c->packet_format != UCODEC_PKTS_LENGTH_PREFIXED) {
        *reason = "packet_format must be UCODEC_PKTS_ANNEXB(0) or "
                  "UCODEC_PKTS_LENGTH_PREFIXED(1)";
        return false;
    }
    out->length_prefixed =
        c->packet_format == UCODEC_PKTS_LENGTH_PREFIXED;
    if (out->length_prefixed) {
        const CodecDesc* d = find_codec(codec);
        if (d && d->mp4_to_annexb) {
            /* h264/hevc: the bsf injects the parameter sets stored in
             * extradata, so without a blob there is nothing to convert
             * from - a config error, not a runtime one. */
            if (!c->extradata || c->extradata_size <= 0) {
                *reason = "length-prefixed " + codec +
                          " requires extradata (avcC/hvcC)";
                return false;
            }
            out->extradata.assign(c->extradata,
                                  c->extradata + c->extradata_size);
        }
        /* vp9/av1 rows carry no bsf: their container samples already are
         * the elementary form and both modes pass through identically. */
    }
    return true;
}

} // namespace ucodec

extern "C" ucodec_status ucodec_decoder_create(const ucodec_dec_config* config,
                                               ucodec_decoder** out) {
    if (!config || !out) return UCODEC_ERR_INVALID_ARG;

    ucodec::DecConfig cfg;
    std::string why;
    if (!ucodec::validate_dec_config(config, &cfg, &why)) {
        ULOG_WARN("decoder config rejected: %s", why.c_str());
        return UCODEC_ERR_INVALID_ARG;
    }

    auto* dec = new (std::nothrow) ucodec_decoder();
    if (!dec) return UCODEC_ERR_INTERNAL;
    dec->cfg = cfg;
    dec->color_tracker =
        std::make_unique<ucodec::parse::ColorInfoTracker>(cfg.codec);
    dec->impl_cb.ram = &ucodec::decoder_ram_trampoline;
    dec->impl_cb.dmabuf = &ucodec::decoder_dmabuf_trampoline;
    dec->impl_cb.user = dec;

    /* B2 (E3): length-prefixed h264/hevc sessions own their direct
     * MP4 -> Annex-B converter up front - a malformed extradata blob
     * is a config error, reported before any path work happens.
     * vp9/av1 rows (no NAL length prefixes) pass through: both modes are
     * already the elementary form. */
    if (cfg.length_prefixed) {
        const ucodec::CodecDesc* d = ucodec::find_codec(cfg.codec);
        if (d && d->mp4_to_annexb) {
            const ucodec::parse::Mp4ToAnnexb::Family fam =
                cfg.codec == "hevc" ? ucodec::parse::Mp4ToAnnexb::Family::Hevc
                                    : ucodec::parse::Mp4ToAnnexb::Family::H264;
            if (!dec->lpc.init(
                    fam, cfg.extradata.data(),
                    static_cast<int>(cfg.extradata.size()))) {
                why = "length-prefixed extradata rejected by the direct "
                      "mp4toannexb converter";
                ULOG_WARN("decoder: %s", why.c_str());
                delete dec;
                return UCODEC_ERR_INVALID_ARG;
            }
            dec->lpc_active = true;
        }
    }

    /* P2-3: an extradata blob is the stream's first parameter-set
     * declaration, so the shape guard runs before any engine is created:
     * an oversized SPS in avcC/hvcC is UNSUPPORTED at create, not an
     * allocation attempt later. A separate tracker keeps this check from
     * pre-populating the session's colour description (the caller may
     * still feed the same blob as a packet). */
    if (!cfg.extradata.empty()) {
        ucodec::parse::ColorInfoTracker shape(cfg.codec);
        shape.feed(cfg.extradata.data(),
                   static_cast<int>(cfg.extradata.size()));
        if (shape.shape_rejected()) {
            why = shape.shape_reason();
            ULOG_WARN("decoder: %s", why.c_str());
            delete dec;
            return UCODEC_ERR_UNSUPPORTED;
        }
    }

    /* P1-10: resolve the per-session VAAPI node once; the chosen path is
     * stored in the session config so thread-budget/engine rebuilds keep
     * it. A refused explicit node stays in the config for the reason. */
    ucodec::ProbeDetail probe =
        ucodec::probe_for_session(cfg.render_node.c_str(), cfg.codec, false);
    if (!probe.session_node_rejected && probe.pub.render_node[0])
        cfg.render_node = probe.pub.render_node;
    dec->cfg = cfg;

    const ucodec_codec_caps* caps = ucodec::find_caps(probe.pub, cfg.codec);
    if (!caps) {
        /* Unreachable for a validated canonical name (the matrix always
         * enumerates the whole codec table); guards table/matrix drift. */
        why = "codec " + cfg.codec + " missing from probe matrix";
        ULOG_WARN("decoder: %s", why.c_str());
        delete dec;
        return UCODEC_ERR_INTERNAL;
    }
    const ucodec::CodecDesc* desc = ucodec::find_codec(cfg.codec);
    if (!desc || !desc->dec_engines) {
        why = "codec " + cfg.codec + " missing from codec table";
        ULOG_WARN("decoder: %s", why.c_str());
        delete dec;
        return UCODEC_ERR_INTERNAL;
    }

    if (!cfg.prefer_hw) dec->path_reason = "forced-sw (prefer_hw=0)";

    /* Table-driven engine chain (E0, docs/DESIGN-ENGINES.md): mirrors
     * encoder.cpp; try order == the codec row's chain, probe gating in
     * each engine's gate, allow_sw_fallback denies the software leg by
     * engine kind. DMABUF output additionally has no software hop (S3):
     * RAM frames cannot become dma-bufs without the copy this API
     * refuses to fake. Reason strings keep their recorded shapes. */
    std::string sw_create_reason; /* software-slot failure detail */
    ucodec_status sw_create_status = UCODEC_ERR_SW_FAILED;
    for (const char* const* e = desc->dec_engines; e && *e; ++e) {
        const ucodec::EngineDesc* ed = ucodec::find_engine(*e);
        if (!ed || !ed->create_decoder) {
            why = std::string("engine ") + *e +
                  " missing from engine registry (table drift)";
            ULOG_WARN("decoder: %s", why.c_str());
            delete dec;
            return UCODEC_ERR_INTERNAL;
        }
        if (ed->kind == ucodec::EngineKind::Software) {
            if (cfg.prefer_hw && !cfg.allow_sw_fallback) break;
            if (cfg.output == UCODEC_OUTPUT_DMABUF) break;
        } else if (!cfg.prefer_hw) {
            continue; /* forced-sw: hardware engines are not candidates */
        }

        if (ed->dec_gate) {
            const ucodec::EngineVerdict v =
                ed->dec_gate(probe, *caps, cfg.codec);
            if (v.verdict == ucodec::EngineGate::Skip) continue;
            if (v.verdict == ucodec::EngineGate::NotSupported) {
                ULOG_INFO("decoder: %s", v.reason.c_str());
                dec->path_reason += v.reason + ";";
                continue;
            }
        }

        std::string create_reason;
        ucodec_status create_status = UCODEC_ERR_SW_FAILED;
        dec->impl = ed->create_decoder(ed->id, cfg, probe, &create_reason,
                                       &create_status);
        if (dec->impl) {
            if (std::strcmp(dec->impl->engine_id(), ed->id) != 0)
                ULOG_WARN("decoder: impl reports engine '%s', chain slot '%s'",
                          dec->impl->engine_id(), ed->id);
            dec->path = ed->path;
            dec->engine_pos = static_cast<int>(e - desc->dec_engines);
            if (ed->kind == ucodec::EngineKind::Software) {
                if (dec->path_reason.empty()) dec->path_reason = "sw";
                else dec->path_reason += " -> sw";
            } else if (ed->path == UCODEC_PATH_VAAPI) {
                dec->path_reason =
                    "hw-ok(" + std::string(probe.pub.render_node) + ")";
            } else { /* UCODEC_PATH_NVDEC */
                dec->path_reason += "nvdec-ok";
                ULOG_INFO("decoder: NVDEC %s", cfg.codec.c_str());
            }
            break;
        }
        /* Create failure: hardware hops record the reason and the chain
         * moves on; the software slot surfaces through the block below. */
        if (ed->kind == ucodec::EngineKind::Software) {
            sw_create_reason = create_reason;
            sw_create_status = create_status;
            break;
        }
        why = std::string(ed->dec_fail_prefix) + ": " + create_reason;
        ULOG_INFO("decoder: %s", why.c_str());
        dec->path_reason += why + ";";
    }

    /* ---- hw chain exhausted: SW per allow_sw_fallback, else fail ---- */
    if (cfg.prefer_hw && !dec->impl && !cfg.allow_sw_fallback) {
        const std::string trail = dec->path_reason;
        delete dec;
        if (probe.pub.has_vaapi || probe.pub.has_nvdec) {
            ULOG_WARN("decoder: hw chain failed (fallback denied): %s",
                      trail.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        ULOG_WARN("decoder: no usable hardware (fallback denied)");
        return UCODEC_ERR_NO_DEVICE;
    }

    /* DMABUF output has no software hop: the (exhausted) hw chain was the
     * last resort. allow_sw_fallback does not apply. */
    if (!dec->impl && cfg.output == UCODEC_OUTPUT_DMABUF) {
        const std::string trail = dec->path_reason;
        delete dec;
        if (probe.pub.has_vaapi || probe.pub.has_nvdec) {
            ULOG_WARN("decoder: dmabuf output unavailable, hw chain: %s",
                      trail.c_str());
            return UCODEC_ERR_HW_FAILED;
        }
        ULOG_WARN("decoder: dmabuf output requires hardware, none found");
        return UCODEC_ERR_NO_DEVICE;
    }

    if (!dec->impl) {
        /* The software slot failed its single attempt (forced-sw, or the
         * chain tail after hardware hops). A permanent stream-shape
         * refusal keeps its own status: the caller must be able to tell
         * "nothing can ever decode this stream" from "the path broke". */
        ULOG_ERROR("decoder: software decoder unavailable: %s",
                   sw_create_reason.c_str());
        delete dec;
        return sw_create_status == UCODEC_ERR_UNSUPPORTED
                   ? UCODEC_ERR_UNSUPPORTED
                   : UCODEC_ERR_SW_FAILED;
    }

    ucodec::handle_registry_add(dec);
    *out = dec;
    return UCODEC_OK;
}

namespace ucodec {

/* ---- P1-4 (TD-21): runtime chain continuation ---------------------- */

/* The replay prefix is bounded: parameter sets plus whatever precedes
 * the first picture are tiny; a "stream prefix" in the megabytes is not
 * a shape-refusal trigger and replay is refused instead of accumulated. */
constexpr size_t kPrefixCapBytes = 1u << 20; /* 1 MiB */
constexpr size_t kPrefixCapPackets = 64;

static void append_reason_once(std::string* reason, const std::string& piece) {
    if (reason->find(piece) == std::string::npos) *reason += "; " + piece;
}

static int chain_index_of(const CodecDesc& desc, const char* engine_id) {
    if (!engine_id || !desc.dec_engines) return -1;
    for (int i = 0; desc.dec_engines[i]; ++i)
        if (std::strcmp(desc.dec_engines[i], engine_id) == 0) return i;
    return -1;
}

/* Keep a packet that answered OK without producing a frame: a later
 * engine needs it to see the same stream prefix (parameter sets, sequence
 * headers) when the current engine refuses the shape. */
static void record_prefix(ucodec_decoder* dec, const uint8_t* data, int size,
                          int64_t pts) {
    if (size <= 0) return;
    if (dec->prefix.size() >= kPrefixCapPackets ||
        dec->prefix_bytes + static_cast<size_t>(size) > kPrefixCapBytes) {
        dec->prefix_full = true;
        dec->prefix.clear();
        dec->prefix_bytes = 0;
        ULOG_INFO("decoder: stream prefix exceeds the replay cap; chain "
                  "continuation disabled for this stream");
        return;
    }
    ucodec_decoder::PrefixPacket p;
    p.bytes.assign(data, data + size);
    p.pts = pts;
    dec->prefix.push_back(std::move(p));
    dec->prefix_bytes += static_cast<size_t>(size);
}

/* Install a replacement session that accepted the prefix and the
 * triggering packet. Fresh engine => fresh error/health counters. */
static ucodec_status commit_chain_candidate(ucodec_decoder* dec,
                                            std::unique_ptr<IDecoderImpl> cand,
                                            int pos, const EngineDesc& ed,
                                            const std::string& from,
                                            const std::string& trail,
                                            ucodec_status status) {
    dec->impl = std::move(cand);
    dec->engine_pos = pos;
    dec->path = ed.path;
    dec->path_reason += trail;
    dec->path_reason +=
        "; chain-continue(" + from + "->" + std::string(ed.id) + ")";
    if (ed.kind == EngineKind::Software) {
        dec->path_reason += " -> sw";
        dec->switched_to_sw = true;
    }
    dec->consecutive_errors = 0;
    dec->err_window = 0;
    dec->window_calls = 0;
    dec->silent_calls = 0;
    ULOG_WARN("decoder: %s", dec->path_reason.c_str());
    return status;
}

/* Engines discover a shape refusal only when the first parameter sets /
 * first picture arrive (VA: no Main10/Main12/4:4:4 profile; cuvid: 4:2:2/
 * 12-bit; software engines: their own contracts). The create-time chain
 * cannot see it. This machine continues the chain at decode time, but
 * only before any frame reached the caller: everything fed so far
 * produced no output, so replaying the prefix into the replacement keeps
 * the session lossless. Candidate eligibility mirrors the create loop
 * (allow_sw_fallback gates the software slot; dmabuf output has no
 * software hop; !prefer_hw skips hardware). The packet that tripped the
 * refusal is retried on the replacement - an engine that refuses a shape
 * has not decoded that picture, so nothing is consumed twice. When no
 * candidate answers, the original session stays in place and the caller
 * keeps the honest UNSUPPORTED. */
static ucodec_status continue_chain_on_unsupported(ucodec_decoder* dec,
                                                   const uint8_t* data,
                                                   int size, int64_t pts,
                                                   const std::string& why) {
    const std::string from = dec->impl ? dec->impl->engine_id() : "?";
    append_reason_once(&dec->path_reason,
                       "run-unsupported(" + from + "): " +
                           (why.empty() ? "no detail" : why));

    if (dec->frames_total > 0) {
        /* Mid-stream refusal: pictures are already at the caller and the
         * rebuilt session could not resume from a keyframe without a
         * caller contract change. Keep the permanent verdict. */
        append_reason_once(&dec->path_reason,
                           "chain-continue denied(" + from +
                               "): frames already delivered");
        return UCODEC_ERR_UNSUPPORTED;
    }
    const CodecDesc* drow = find_codec(dec->cfg.codec);
    const ProbeDetail& probe = probe_cached();
    const ucodec_codec_caps* caps = find_caps(probe.pub, dec->cfg.codec);
    if (!drow || !drow->dec_engines || dec->engine_pos < 0 || !caps) {
        append_reason_once(&dec->path_reason,
                           "chain-continue unavailable(" + from +
                               "): table drift");
        return UCODEC_ERR_UNSUPPORTED;
    }
    if (dec->prefix_full) {
        append_reason_once(&dec->path_reason,
                           "chain-continue denied(" + from +
                               "): stream prefix exceeds the replay cap");
        return UCODEC_ERR_UNSUPPORTED;
    }
    if (dec->switched_to_sw) {
        append_reason_once(&dec->path_reason, "chain-exhausted(" + from + ")");
        return UCODEC_ERR_UNSUPPORTED;
    }

    const int64_t frames_before = dec->frames_total;
    std::string trail;
    for (int i = dec->engine_pos + 1; drow->dec_engines[i]; ++i) {
        const char* id = drow->dec_engines[i];
        const EngineDesc* ed = find_engine(id);
        if (!ed || !ed->create_decoder) continue; /* table drift */
        if (ed->kind == EngineKind::Software) {
            if (dec->cfg.prefer_hw && !dec->cfg.allow_sw_fallback) {
                trail += "; chain-stopped(" + from + "->" + id +
                         "): software fallback denied";
                break;
            }
            if (dec->cfg.output == UCODEC_OUTPUT_DMABUF) {
                trail += "; chain-stopped(" + from + "->" + id +
                         "): dmabuf output has no software hop";
                break;
            }
        } else if (!dec->cfg.prefer_hw) {
            continue; /* forced-sw: hardware engines are not candidates */
        }
        if (ed->dec_gate) {
            const EngineVerdict v = ed->dec_gate(probe, *caps, dec->cfg.codec);
            if (v.verdict == EngineGate::Skip) continue;
            if (v.verdict == EngineGate::NotSupported) {
                trail += std::string("; chain-skip(") + id + "): " + v.reason;
                continue;
            }
        }

        std::string create_reason;
        ucodec_status create_status = UCODEC_ERR_SW_FAILED;
        auto cand = ed->create_decoder(ed->id, dec->cfg, probe,
                                       &create_reason, &create_status);
        if (!cand) {
            trail += "; chain-continue(" + from + "->" + id +
                     "): create failed: " + create_reason;
            continue;
        }
        /* The replacement must see the same prefix the old engine saw. */
        ucodec_status rst = UCODEC_OK;
        for (const auto& p : dec->prefix) {
            rst = cand->decode(p.bytes.data(),
                               static_cast<int>(p.bytes.size()), p.pts,
                               dec->impl_cb);
            if (rst != UCODEC_OK) break;
        }
        if (rst != UCODEC_OK) {
            const std::string detail = cand->last_error();
            trail += "; chain-continue(" + from + "->" + id +
                     "): prefix replay failed: " +
                     (detail.empty() ? "no detail" : detail);
            if (dec->frames_total > frames_before) {
                /* Frames already reached the caller from this candidate:
                 * keeping it is the only duplicate-free end state. */
                trail += "; committed after partial output";
                return commit_chain_candidate(dec, std::move(cand), i, *ed,
                                              from, trail, rst);
            }
            continue;
        }
        const ucodec_status retry = cand->decode(
            data, size, pts, dec->impl_cb);
        if (retry == UCODEC_ERR_UNSUPPORTED) {
            const std::string detail = cand->last_error();
            trail += "; chain-continue(" + from + "->" + id + "): " +
                     (detail.empty() ? "shape refused" : detail);
            if (dec->frames_total > frames_before) {
                trail += "; committed after partial output";
                return commit_chain_candidate(dec, std::move(cand), i, *ed,
                                              from, trail, retry);
            }
            continue;
        }
        return commit_chain_candidate(dec, std::move(cand), i, *ed, from,
                                      trail, retry);
    }
    dec->path_reason += trail;
    append_reason_once(&dec->path_reason, "chain-exhausted(" + from + ")");
    ULOG_WARN("decoder: no engine after %s can serve this stream: %s",
              from.c_str(), dec->path_reason.c_str());
    return UCODEC_ERR_UNSUPPORTED;
}

/* Returns true if the session was rebuilt on software. `forced_reason`
 * (the P0-2 watchdog) bypasses the error counters: the caller already
 * decided the hw path is unhealthy. */
static bool maybe_fallback_after_errors(ucodec_decoder* dec,
                                        const char* forced_reason = nullptr) {
    if (dec->switched_to_sw) return false;
    if (dec->path != UCODEC_PATH_VAAPI && dec->path != UCODEC_PATH_NVDEC)
        return false;
    if (!dec->cfg.allow_sw_fallback) return false;
    if (dec->cfg.output == UCODEC_OUTPUT_DMABUF)
        return false; /* no SW session can honor dmabuf output: keep reporting */

    /* Two triggers, same rebuild: the historic consecutive count, and the
     * S7 density window (>= 24 errors within the last 32 outcomes - a
     * dying session that still answers OK now and then). 24/32 = 75% is
     * above the worst healthy burst and below the measured latched-cuvid
     * density (87%); a full-window requirement keeps short bursts on hw. */
    const bool density = dec->window_calls >= 32 &&
                         __builtin_popcount(dec->err_window) >= 24;
    const bool consecutive = dec->consecutive_errors >=
                             dec->cfg.max_consecutive_errors;
    if (!forced_reason && !consecutive && !density) return false;

    /* Rebuild through the codec row's software engine slot (E0): the new
     * session keeps the row's engine identity instead of an ad hoc name. */
    const CodecDesc* drow = find_codec(dec->cfg.codec);
    const EngineDesc* swd = drow ? sw_chain_engine(*drow, false) : nullptr;
    std::string reason;
    auto sw = swd ? swd->create_decoder(swd->id, dec->cfg, probe_cached(),
                                        &reason, nullptr)
                  : nullptr;
    if (!sw) {
        ULOG_ERROR("decoder: error-triggered sw fallback failed: %s",
                   swd ? reason.c_str() : "no software engine in chain");
        return false;
    }
    dec->impl = std::move(sw);
    dec->path = UCODEC_PATH_SW;
    dec->path_reason =
        forced_reason ? forced_reason
                      : ((!consecutive && density)
                             ? "error-density>=24/32 -> sw fallback"
                             : "consecutive-errors=" +
                                   std::to_string(
                                       dec->cfg.max_consecutive_errors) +
                                   " -> sw fallback");
    dec->switched_to_sw = true;
    const int sw_pos = drow ? chain_index_of(*drow, swd->id) : -1;
    if (sw_pos >= 0) dec->engine_pos = sw_pos;
    dec->consecutive_errors = 0;
    dec->err_window = 0;
    dec->window_calls = 0;
    dec->silent_calls = 0;
    /* P1-4: an early rebuild (no frame delivered yet) must not strand
     * the fresh session without the prefix that shaped the stream -
     * replaying it is lossless because it produced no output. */
    if (dec->frames_total == 0) {
        for (const auto& p : dec->prefix) {
            if (dec->impl->decode(p.bytes.data(),
                                  static_cast<int>(p.bytes.size()), p.pts,
                                  dec->impl_cb) != UCODEC_OK) {
                ULOG_WARN("decoder: sw fallback prefix replay failed: %s",
                          dec->impl->last_error().c_str());
                break;
            }
        }
    }
    ULOG_WARN("decoder: %s", dec->path_reason.c_str());
    return true;
}

/* P0-2 no-output watchdog. A hw engine can accept every packet and
 * deliver nothing while answering OK (measured: cuvid latch under
 * concurrent GPU load - 1797 packets, 0 frames, one error). The error
 * counters never see it because there is no error. A run of 64 silent
 * non-flush calls (~2 s at 30 fps) is far beyond any legitimate reorder
 * delay, so the path is declared unhealthy: rebuild on software when
 * allowed, otherwise fail loudly. Returns UCODEC_OK when the call is
 * still inside normal behaviour.
 *
 * Only RAM sessions are watched: dmabuf output has no SW hop, and its
 * failure shape is already "no frame, no fallback". Parameter-set-only
 * packets count as silent calls too - 64 of them in a row is not a
 * stream a healthy decoder produces either. */
static ucodec_status silent_decode_watchdog(ucodec_decoder* dec) {
    if (dec->path != UCODEC_PATH_VAAPI && dec->path != UCODEC_PATH_NVDEC)
        return UCODEC_OK;
    if (dec->cfg.output != UCODEC_OUTPUT_RAM) return UCODEC_OK;
    if (dec->frames_in_call > 0) {
        dec->silent_calls = 0;
        return UCODEC_OK;
    }
    if (++dec->silent_calls < 64) return UCODEC_OK;

    const std::string why = "no-output-watchdog=64";
    dec->silent_calls = 0;
    if (maybe_fallback_after_errors(dec, (why + " -> sw fallback").c_str()))
        return UCODEC_ERR_HW_FAILED; /* triggering packet is lost */
    dec->path_reason += "; " + why + " (silent hw)";
    ULOG_WARN("decoder: %s", dec->path_reason.c_str());
    return UCODEC_ERR_HW_FAILED;
}

/* Length-prefixed sessions (B2/E3): one caller sample converts to one
 * elementary packet through the codec row's direct MP4 -> Annex-B
 * converter (1:1, the bsf's shape); flush resets the h264 state
 * machine so the next stream starts fresh. One decode_common call is
 * one outcome for the error-density window. */
static bool convert_lpc_packet(ucodec_decoder* dec, const uint8_t* data,
                               int size, std::vector<uint8_t>* converted) {
    if (!dec->lpc.convert(data, size, converted)) {
        /* Conversion refused: the declared framing cannot apply to
         * this data - a deferred config error, not decode health, so
         * it bypasses the error machine (no fallback escalation from
         * bad input). The converter accepted the extradata at create
         * and only fails per-packet (caught live: a garbage avcC has
         * no parameter sets to inject). */
        return false;
    }
    return true;
}

static ucodec_status decode_common(ucodec_decoder* dec, const uint8_t* data,
                                   int size, int64_t pts, bool flush_only) {
    /* Density window bookkeeping: one bit per decode outcome, newest in
     * bit 0. Both the inject hook and the real impl result count. */
    auto record_outcome = [dec](bool ok) {
        dec->err_window = (dec->err_window << 1) | (ok ? 0u : 1u);
        if (dec->window_calls < 32) ++dec->window_calls;
    };

    /* Internal test hook (see docs/TESTING.md): make the first N packets
     * fail like a broken hw path would, to drive the fallback machine.
     * Read per call so tests can toggle it mid-process. */
    const char* inject_env = ::getenv("UCODEC_INJECT_DECODE_ERRORS");
    const int inject = inject_env ? std::atoi(inject_env) : 0;
    if (!flush_only && inject > 0 && dec->injected_errors_ < inject) {
        ++dec->injected_errors_;
        ++dec->consecutive_errors;
        dec->silent_calls = 0;
        record_outcome(false);
        maybe_fallback_after_errors(dec);
        return UCODEC_ERR_HW_FAILED;
    }

    /* P0-2 test hook: the first N decode calls answer OK with zero
     * frames - the shape of a latched hw decoder. The impl is not
     * called, so the injection is deterministic on any hardware. */
    const char* inject_silent_env =
        ::getenv("UCODEC_INJECT_SILENT_DECODE");
    const int inject_silent =
        inject_silent_env ? std::atoi(inject_silent_env) : 0;
    dec->frames_in_call = 0;
    if (!flush_only && inject_silent > 0 &&
        dec->injected_silent_ < inject_silent) {
        ++dec->injected_silent_;
        dec->consecutive_errors = 0;
        record_outcome(true);
        maybe_fallback_after_errors(dec);
        return silent_decode_watchdog(dec);
    }

    /* P1-4 test hook (docs/TESTING.md): the session's first engine
     * refuses its first packet as a stream-shape refusal. The packet is
     * not consumed - the chain machine must continue and the next engine
     * must decode this same packet. */
    bool injected_unsupported = false;
    if (!flush_only) {
        const char* env = ::getenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
        if (env && std::atoi(env) > 0 && !dec->injected_first_unsupported_) {
            dec->injected_first_unsupported_ = true;
            injected_unsupported = true;
        }
    }

    /* B2/E3 relay first: the bytes every impl will see (the P1-4 prefix
     * store and the hop retry must use the same elementary form). */
    std::vector<uint8_t> converted;
    const uint8_t* fed = data;
    int fed_size = size;
    if (flush_only) {
        if (dec->lpc_active) dec->lpc.reset();
    } else if (dec->lpc_active) {
        if (!convert_lpc_packet(dec, data, size, &converted))
            return UCODEC_ERR_INVALID_ARG;
        fed = converted.data();
        fed_size = static_cast<int>(converted.size());
    }
    /* P1-6: parse the elementary form every impl sees. Header-only
     * packets update the description; picture packets are a cheap NAL /
     * OBU scan. The tracker never affects the decode outcome. */
    if (!flush_only && dec->color_tracker)
        dec->color_tracker->feed(fed, fed_size);

    /* P2-3: the same observer is the shape guard. An SPS above the
     * public frame limit is a permanent stream refusal decided by the
     * bitstream, not by an engine: the packet is not handed to any
     * engine, so no surface can be sized from the malicious header. */
    if (!flush_only && dec->color_tracker &&
        dec->color_tracker->shape_rejected()) {
        const std::string& why = dec->color_tracker->shape_reason();
        if (!why.empty() && dec->path_reason.find(why) == std::string::npos)
            dec->path_reason += "; " + why;
        return UCODEC_ERR_UNSUPPORTED;
    }

    bool hop_ran = false;
    ucodec_status st;
    if (flush_only) {
        st = dec->impl->flush(dec->impl_cb);
    } else if (injected_unsupported) {
        hop_ran = true;
        st = continue_chain_on_unsupported(
            dec, fed, fed_size, pts,
            "UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED (first-engine shape "
            "refusal)");
    } else {
        st = dec->impl->decode(fed, fed_size, pts, dec->impl_cb);
        if (st == UCODEC_ERR_UNSUPPORTED) {
            /* P1-4: the engine discovered the shape is not its own. */
            hop_ran = true;
            st = continue_chain_on_unsupported(dec, fed, fed_size, pts,
                                               dec->impl->last_error());
        }
    }
    if (st == UCODEC_OK) {
        dec->consecutive_errors = 0;
        if (!flush_only) record_outcome(true);
        /* Evaluate on OK too: the density window can cross its threshold
         * on the very packet that answered OK (r600-shaped pattern 24 err
         * + 8 ok) - the consecutive counter is reset here, but the window
         * still remembers. */
        maybe_fallback_after_errors(dec);
        /* A silent hw session answers OK with nothing to show; the
         * watchdog turns that into a fallback or a loud failure. Flush
         * is exempt: EOS drains are expected to be shorter. */
        if (!flush_only) st = silent_decode_watchdog(dec);
        else dec->silent_calls = 0;
    } else if (st == UCODEC_ERR_HW_FAILED || st == UCODEC_ERR_SW_FAILED) {
        ++dec->consecutive_errors;
        dec->silent_calls = 0;
        if (!flush_only) record_outcome(false);
        maybe_fallback_after_errors(dec);
        /* The current packet was consumed by the failed impl; after a
         * fallback the caller should re-send from the next keyframe. */
    } else if (st == UCODEC_ERR_UNSUPPORTED && !hop_ran) {
        /* Permanent stream-shape refusal: surface the engine detail on
         * the path-reason channel so a caller holding a created session
         * learns why no frame can ever come. Not a health event - the
         * fallback counters stay untouched. (When the chain machine ran,
         * it already recorded every hop verdict.) */
        const std::string& why = dec->impl->last_error();
        if (!why.empty() && dec->path_reason.find(why) == std::string::npos)
            dec->path_reason += "; " + why;
    }

    /* P1-4 prefix bookkeeping: keep what the active engine saw while no
     * frame has been delivered (a later engine needs the same stream
     * prefix); once a frame reaches the caller the hop is over. A flush
     * drains the session - the next packet starts a fresh segment. */
    if (flush_only) {
        dec->prefix.clear();
        dec->prefix_bytes = 0;
        dec->prefix_full = false;
    } else if (dec->frames_total > 0) {
        if (!dec->prefix.empty()) {
            dec->prefix.clear();
            dec->prefix_bytes = 0;
        }
    } else if (st == UCODEC_OK) {
        record_prefix(dec, fed, fed_size, pts);
    }
    return st;
}

} // namespace ucodec

extern "C" ucodec_status ucodec_decoder_decode(ucodec_decoder* dec,
                                               const uint8_t* data, int size,
                                               int64_t pts) {
    if (!ucodec::handle_registry_contains(dec)) return UCODEC_ERR_INVALID_ARG;
    if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
    dec->started = true;
    return ucodec::decode_common(dec, data, size, pts, false);
}

extern "C" ucodec_status ucodec_decoder_flush(ucodec_decoder* dec) {
    if (!ucodec::handle_registry_contains(dec)) return UCODEC_ERR_INVALID_ARG;
    dec->started = true;
    return ucodec::decode_common(dec, nullptr, 0, 0, true);
}

/* P1-7: the thread budget is applied by rebuilding the active engine
 * through the registry (every engine opens its thread pool at init, and
 * libde265/dav1d/libvpx offer no in-place change). The public layer
 * guarantees no packet was fed, so the rebuild is lossless. The old
 * engine stays in place when the rebuild fails. */
static ucodec_status decoder_apply_threads(ucodec_decoder* dec,
                                           int threads) {
    const char* id = dec->impl->engine_id();
    const ucodec::EngineDesc* ed = ucodec::find_engine(id);
    if (!ed || !ed->create_decoder) {
        ULOG_ERROR("decoder: engine %s missing from registry (table drift)",
                   id ? id : "?");
        return UCODEC_ERR_INTERNAL;
    }
    ucodec::DecConfig next = dec->cfg;
    next.threads = threads;
    std::string reason;
    ucodec_status status = UCODEC_ERR_SW_FAILED;
    auto cand = ed->create_decoder(id, next, ucodec::probe_cached(), &reason,
                                   &status);
    if (!cand) {
        ULOG_WARN("decoder: %s refused a thread budget of %d: %s", id,
                  threads, reason.c_str());
        return status;
    }
    dec->impl = std::move(cand);
    dec->cfg = next;
    ULOG_INFO("decoder: %s thread budget -> %d", id, threads);
    return UCODEC_OK;
}

extern "C" void ucodec_decoder_set_ram_cb(
    ucodec_decoder* dec, void (*on_frame)(const ucodec_frame*, void*),
    void* user) {
    if (!ucodec::handle_registry_contains(dec)) return;
    if (dec->cfg.output == UCODEC_OUTPUT_DMABUF && on_frame)
        ULOG_WARN("decoder: ram callback will never fire on a dmabuf session");
    dec->cb.ram = on_frame;
    dec->cb.user = user;
}

extern "C" void ucodec_decoder_set_dmabuf_cb(
    ucodec_decoder* dec, void (*on_frame)(const ucodec_dmabuf_frame*, void*),
    void* user) {
    if (!ucodec::handle_registry_contains(dec)) return;
    if (dec->cfg.output != UCODEC_OUTPUT_DMABUF && on_frame)
        ULOG_WARN("decoder: dmabuf callback will never fire on a ram session");
    dec->cb.dmabuf = on_frame;
    dec->cb.user = user;
}

extern "C" ucodec_path ucodec_decoder_get_path(ucodec_decoder* dec) {
    if (!ucodec::handle_registry_contains(dec)) {
        ULOG_ERROR("decoder: get_path on invalid handle");
        return UCODEC_PATH_SW;
    }
    return dec->path;
}

extern "C" const char* ucodec_decoder_get_path_reason(ucodec_decoder* dec) {
    if (!ucodec::handle_registry_contains(dec)) return "invalid handle";
    return dec->path_reason.c_str();
}

extern "C" ucodec_status ucodec_decoder_get_color_info(
    ucodec_decoder* dec, ucodec_color_info* out) {
    if (!ucodec::handle_registry_contains(dec) || !out)
        return UCODEC_ERR_INVALID_ARG;
    if (!dec->color_tracker || !dec->color_tracker->has_info())
        return UCODEC_ERR_UNSUPPORTED;
    *out = dec->color_tracker->info();
    return UCODEC_OK;
}

extern "C" ucodec_status ucodec_decoder_set_threads(ucodec_decoder* dec,
                                                    int threads) {
    if (!ucodec::handle_registry_contains(dec)) return UCODEC_ERR_INVALID_ARG;
    /* 256 is dav1d's DAV1D_MAX_THREADS, the widest engine ceiling; the
     * other engines clamp below it (libde265: 32 workers). */
    if (threads < 0 || threads > 256) {
        ULOG_WARN("decoder: thread budget %d out of range (0..256)", threads);
        return UCODEC_ERR_INVALID_ARG;
    }
    /* Thread pools are created when the engine opens; a session that
     * already consumed a packet cannot be rebuilt losslessly. */
    if (dec->started) {
        ULOG_WARN("decoder: thread budget must be set before the first "
                  "packet");
        return UCODEC_ERR_INVALID_ARG;
    }
    if (!dec->impl->supports_threads()) {
        ULOG_INFO("decoder: engine %s has no decoder thread knob",
                  dec->impl->engine_id());
        return UCODEC_ERR_UNSUPPORTED;
    }
    if (threads == dec->cfg.threads) return UCODEC_OK; /* nothing to do */
    return decoder_apply_threads(dec, threads);
}

extern "C" void ucodec_decoder_destroy(ucodec_decoder* dec) {
    if (!dec || !ucodec::handle_registry_contains(dec)) return;
    ucodec::handle_registry_remove(dec);
    delete dec;
}
