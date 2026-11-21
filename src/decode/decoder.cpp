// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public decoder API + fallback state machine (mirror of encoder.cpp).
 * Additionally implements the consecutive-error fallback: after
 * max_consecutive_errors failing packets on a hw path, rebuild the
 * session on software instead of crashing or retrying forever. */
#include "decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/ffmpeg_util.h"
#include "../common/handle_registry.h"
#include "../common/probe.h"
#include "../common/uc_log.h"
#include "../engine/engine_registry.h"

#include <cstdlib>
#include <cstring>
#include <new>

struct ucodec_decoder {
    ucodec::DecConfig cfg;
    std::unique_ptr<ucodec::IDecoderImpl> impl;
    ucodec::FrameCb cb;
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
    /* B2 length-prefixed relay: the codec row's bsf (h264/hevc only);
     * null for pass-through rows or the default mode. */
    ucodec::ff::BsfPtr bsf;
    ucodec::ff::PacketPtr bsf_out = ucodec::ff::make_packet();
};

namespace ucodec {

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
    out->output = c->output;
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
        if (d && d->mp4_bsf) {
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

    /* B2: length-prefixed sessions own their conversion filter up
     * front - a bogus extradata is a config error, reported before
     * any path work happens. */
    if (cfg.length_prefixed) {
        const ucodec::CodecDesc* d = ucodec::find_codec(cfg.codec);
        if (d && d->mp4_bsf) {
            const AVBitStreamFilter* bsf = av_bsf_get_by_name(d->mp4_bsf);
            AVBSFContext* raw = nullptr;
            if (!bsf || av_bsf_alloc(bsf, &raw) < 0 || !raw) {
                ULOG_WARN("decoder: bsf %s missing from libavcodec build",
                          d->mp4_bsf);
                delete dec;
                return UCODEC_ERR_INTERNAL;
            }
            dec->bsf.reset(raw);
            auto* par = dec->bsf->par_in;
            par->codec_id = d->av_codec_id;
            par->extradata = static_cast<uint8_t*>(
                av_memdup(cfg.extradata.data(), cfg.extradata.size()));
            if (!par->extradata) {
                delete dec;
                return UCODEC_ERR_INTERNAL;
            }
            par->extradata_size = static_cast<int>(cfg.extradata.size());
            if (av_bsf_init(dec->bsf.get()) < 0) {
                why = std::string("length-prefixed extradata rejected by ") +
                      d->mp4_bsf;
                ULOG_WARN("decoder: %s", why.c_str());
                delete dec;
                return UCODEC_ERR_INVALID_ARG;
            }
        }
        /* Rows without mp4_bsf (vp9/av1) pass through: both modes are
         * already the elementary form, no filter to build. */
    }

    const ucodec::ProbeDetail& probe = ucodec::probe_cached();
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
        dec->impl = ed->create_decoder(ed->id, cfg, probe, &create_reason);
        if (dec->impl) {
            if (std::strcmp(dec->impl->engine_id(), ed->id) != 0)
                ULOG_WARN("decoder: impl reports engine '%s', chain slot '%s'",
                          dec->impl->engine_id(), ed->id);
            dec->path = ed->path;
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
         * chain tail after hardware hops). */
        ULOG_ERROR("decoder: software decoder unavailable: %s",
                   sw_create_reason.c_str());
        delete dec;
        return UCODEC_ERR_SW_FAILED;
    }

    ucodec::handle_registry_add(dec);
    *out = dec;
    return UCODEC_OK;
}

namespace ucodec {

/* Returns true if the session was rebuilt on software. */
static bool maybe_fallback_after_errors(ucodec_decoder* dec) {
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
    if (!consecutive && !density) return false;

    /* Rebuild through the codec row's software engine slot (E0): the new
     * session keeps the row's engine identity instead of an ad hoc name. */
    const CodecDesc* drow = find_codec(dec->cfg.codec);
    const EngineDesc* swd = drow ? sw_chain_engine(*drow, false) : nullptr;
    std::string reason;
    auto sw = swd ? swd->create_decoder(swd->id, dec->cfg, probe_cached(),
                                        &reason)
                  : nullptr;
    if (!sw) {
        ULOG_ERROR("decoder: error-triggered sw fallback failed: %s",
                   swd ? reason.c_str() : "no software engine in chain");
        return false;
    }
    dec->impl = std::move(sw);
    dec->path = UCODEC_PATH_SW;
    dec->path_reason =
        (!consecutive && density)
            ? "error-density>=24/32 -> sw fallback"
            : "consecutive-errors=" +
                  std::to_string(dec->cfg.max_consecutive_errors) +
                  " -> sw fallback";
    dec->switched_to_sw = true;
    dec->consecutive_errors = 0;
    dec->err_window = 0;
    dec->window_calls = 0;
    ULOG_WARN("decoder: %s", dec->path_reason.c_str());
    return true;
}

/* Length-prefixed sessions (B2): one caller sample becomes one or more
 * elementary packets through the codec row's bitstream filter; flush
 * first drains the filter so no converted AU is lost. One decode_common
 * call is one outcome for the error-density window, whatever the number
 * of packets the relay produced. */
static ucodec_status relay_through_bsf(ucodec_decoder* dec,
                                       const uint8_t* data, int size,
                                       int64_t pts, bool flush_only) {
    if (!flush_only) {
        ff::PacketPtr in(ff::make_packet());
        if (av_new_packet(in.get(), size) < 0) return UCODEC_ERR_INTERNAL;
        std::memcpy(in->data, data, static_cast<size_t>(size));
        in->pts = pts;
        if (av_bsf_send_packet(dec->bsf.get(), in.get()) < 0)
            return UCODEC_ERR_INTERNAL;
    } else {
        av_bsf_send_packet(dec->bsf.get(), nullptr); /* EOF: drain */
    }

    ucodec_status st = UCODEC_OK;
    while (true) {
        int err = av_bsf_receive_packet(dec->bsf.get(), dec->bsf_out.get());
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
        if (err < 0) {
            /* Conversion refused: the declared framing cannot apply to
             * this data - a deferred config error, not decode health, so
             * it bypasses the error machine (no fallback escalation from
             * bad input). The bsf accepted the extradata at init with a
             * warning and only fails per-packet (caught live: a garbage
             * avcC has no parameter sets to inject). */
            return UCODEC_ERR_INVALID_ARG;
        }
        st = dec->impl->decode(dec->bsf_out->data, dec->bsf_out->size,
                               dec->bsf_out->pts, dec->cb);
        av_packet_unref(dec->bsf_out.get());
        if (st != UCODEC_OK) break; /* surfaces to the error machine; the
                                       next call re-relays from the caller */
    }
    if (flush_only && st == UCODEC_OK) st = dec->impl->flush(dec->cb);
    return st;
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
        record_outcome(false);
        maybe_fallback_after_errors(dec);
        return UCODEC_ERR_HW_FAILED;
    }

    ucodec_status st = dec->bsf
                           ? relay_through_bsf(dec, data, size, pts, flush_only)
                           : (flush_only ? dec->impl->flush(dec->cb)
                                         : dec->impl->decode(data, size, pts,
                                                             dec->cb));
    if (st == UCODEC_OK) {
        dec->consecutive_errors = 0;
        if (!flush_only) record_outcome(true);
        /* Evaluate on OK too: the density window can cross its threshold
         * on the very packet that answered OK (r600-shaped pattern 24 err
         * + 8 ok) - the consecutive counter is reset here, but the window
         * still remembers. */
        maybe_fallback_after_errors(dec);
    } else if (st == UCODEC_ERR_HW_FAILED || st == UCODEC_ERR_SW_FAILED) {
        ++dec->consecutive_errors;
        if (!flush_only) record_outcome(false);
        maybe_fallback_after_errors(dec);
        /* The current packet was consumed by the failed impl; after a
         * fallback the caller should re-send from the next keyframe. */
    }
    return st;
}

} // namespace ucodec

extern "C" ucodec_status ucodec_decoder_decode(ucodec_decoder* dec,
                                               const uint8_t* data, int size,
                                               int64_t pts) {
    if (!ucodec::handle_registry_contains(dec)) return UCODEC_ERR_INVALID_ARG;
    if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
    return ucodec::decode_common(dec, data, size, pts, false);
}

extern "C" ucodec_status ucodec_decoder_flush(ucodec_decoder* dec) {
    if (!ucodec::handle_registry_contains(dec)) return UCODEC_ERR_INVALID_ARG;
    return ucodec::decode_common(dec, nullptr, 0, 0, true);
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

extern "C" void ucodec_decoder_destroy(ucodec_decoder* dec) {
    if (!dec || !ucodec::handle_registry_contains(dec)) return;
    ucodec::handle_registry_remove(dec);
    delete dec;
}
