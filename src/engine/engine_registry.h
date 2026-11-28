// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Engine registry (E0, docs/DESIGN-ENGINES.md): one row per engine slot
 * the create-time chains can fill. The codec table's per-row
 * enc_engines/dec_engines lists reference these ids in try order; the
 * encoder/decoder state machines iterate the lists through this registry
 * instead of hardcoding per-path hops. Every slot is backed by its own
 * direct engine (VAAPI, NVENC/NVDEC, or an upstream software library) —
 * the libavcodec wrappers were removed in 0.3.0. */
#ifndef UCODEC_SRC_ENGINE_ENGINE_REGISTRY_H
#define UCODEC_SRC_ENGINE_ENGINE_REGISTRY_H

#include "../common/codec_table.h"
#include "../common/probe.h"
#include "../decode/decoder_impl.h"
#include "../encode/encoder_impl.h"

#include <string>

namespace ucodec {

enum class EngineKind {
    Software,    /* in-process direct engine (x264, openh264, dav1d, ...) */
    PlatformHw,  /* OS/GPU-driver API (VAAPI now, D3D11/MFT/VT later)   */
    VendorHw,    /* vendor SDK riding the driver (NVENC, cuvid)         */
};

/* Create-time verdict of one engine against the probe state. Skip stays
 * silent (today's "no nvenc device at all" hop); NotSupported records a
 * reason and the chain moves on. */
enum class EngineGate { Skip, NotSupported, Try };

struct EngineVerdict {
    EngineGate verdict = EngineGate::Try;
    std::string reason; /* filled when NotSupported */
};

/* Gates keep the recorded reason shapes verbatim - unit tests and the
 * harnesses parse path_reason (TESTING.md). codec is the canonical row
 * name. nullptr gate = always Try (software engines are not probed). */
using EngineGateFn = EngineVerdict (*)(const ProbeDetail& probe,
                                       const ucodec_codec_caps& caps,
                                       const std::string& codec);

/* Unified factory signature: the registry passes the row's id so
 * per-codec software slots report their injected identity; hardware
 * engines take what they need from the probe (va: render_node). */
using EncoderFactory = std::unique_ptr<IEncoderImpl> (*)(
    const char* engine_id, const EncConfig& cfg, const ProbeDetail& probe,
    std::string* reason, ucodec_status* status);
/* `status` carries the refusal kind when the factory returns nullptr:
 * UCODEC_ERR_UNSUPPORTED means the requested shape (codec/bit depth) can
 * never be served (the create chain answers UNSUPPORTED instead of
 * SW_FAILED); every other value keeps the historic session-create-
 * failure shape. */
using DecoderFactory = std::unique_ptr<IDecoderImpl> (*)(
    const char* engine_id, const DecConfig& cfg, const ProbeDetail& probe,
    std::string* reason, ucodec_status* status);

struct EngineDesc {
    const char* id;
    EngineKind kind;
    ucodec_path path;
    EngineGateFn enc_gate = nullptr;
    EngineGateFn dec_gate = nullptr;
    EncoderFactory create_encoder = nullptr; /* null = role not served */
    DecoderFactory create_decoder = nullptr;
    /* Session-create failure reason prefix, recorded shapes preserved
     * ("vaapi session create failed" / "nvenc session create failed").
     * Unused for software engines (their failure surfaces through the
     * chain tail's SW_FAILED block). */
    const char* enc_fail_prefix = nullptr;
    const char* dec_fail_prefix = nullptr;
};

/* Row lookup by registry id; nullptr when unknown (the chain reports a
 * table/registry drift INTERNAL error). */
const EngineDesc* find_engine(const char* id);

/* The codec row's chain software engine, for the online-switch machine
 * and forced-sw sessions (rebuilt sessions keep the row's engine
 * identity). nullptr = row lists no software engine (drift). */
const EngineDesc* sw_chain_engine(const CodecDesc& desc, bool encode);

} // namespace ucodec

#endif
