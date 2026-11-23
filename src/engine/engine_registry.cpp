// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Engine registry rows (E0, docs/DESIGN-ENGINES.md). Backings today are
 * the existing libavcodec wrappers; the va row's E4/E5 replacement and
 * the direct nvenc/cuvid/x264/... adapters land in place - the chain
 * slots, ids, gates and reason strings stay. */
#include "engine_registry.h"

#include "../common/uc_log.h"

#include <cstring>

namespace ucodec {

namespace {

/* ---- gates (recorded reason shapes, verbatim) --------------------- */

EngineVerdict gate_va_enc(const ProbeDetail& p, const ucodec_codec_caps& caps,
                          const std::string& codec) {
    if (!p.pub.has_vaapi)
        return {EngineGate::NotSupported, "no VAAPI device: " + p.reason};
    if (p.forced_hw_fail)
        return {EngineGate::NotSupported,
                "hw-forced-fail: encode trial suppressed"};
    if (!caps.vaapi_enc)
        return {EngineGate::NotSupported,
                "vaapi " + codec + " encode not supported by driver (trial)"};
    return {};
}

EngineVerdict gate_va_dec(const ProbeDetail& p, const ucodec_codec_caps& caps,
                          const std::string& codec) {
    if (!p.pub.has_vaapi)
        return {EngineGate::NotSupported, "no VAAPI device: " + p.reason};
    if (p.forced_hw_fail)
        return {EngineGate::NotSupported,
                "hw-forced-fail: decode trial suppressed"};
    if (!caps.vaapi_dec)
        return {EngineGate::NotSupported,
                "vaapi " + codec + " decode not supported by driver (trial)"};
    return {};
}

EngineVerdict gate_nvenc_enc(const ProbeDetail& p,
                             const ucodec_codec_caps& caps,
                             const std::string& codec) {
    if (caps.nvenc) return {};
    /* No nvenc anywhere (or not built): silent skip, the recorded hop
     * behavior - only a present-but-unverified engine explains itself. */
    if (p.pub.has_nvenc)
        return {EngineGate::NotSupported,
                "nvenc " + codec + " encode not supported (trial)"};
    return {EngineGate::Skip, ""};
}

EngineVerdict gate_cuvid_dec(const ProbeDetail& p,
                             const ucodec_codec_caps& caps,
                             const std::string& codec) {
    if (caps.nvdec) return {};
    if (p.pub.has_nvdec)
        return {EngineGate::NotSupported,
                "nvdec " + codec + " decode not supported (trial)"};
    return {EngineGate::Skip, ""};
}

/* ---- create adapters (E1: direct nv engines own the chain slots;
 * E4: the va row rides the direct h264 encoder, hevc keeps the
 * wrapper) ----------------------------------------------------------- */

std::unique_ptr<IEncoderImpl> va_enc_create(const char* id,
                                            const EncConfig& cfg,
                                            const ProbeDetail& probe,
                                            std::string* reason) {
    (void)id; /* the impl is the va engine: fixed identity */
    /* E4 landed (DESIGN-ENGINES section 5.9): h264 rides the direct
     * va encoder; the hevc leg keeps the wrapper until its direct
     * encoder lands. A failed direct init falls through to the
     * wrapper before the chain moves past the va slot. */
    if (cfg.codec == "h264") {
        if (auto direct = create_vah264_encoder(cfg, probe.pub.render_node,
                                                reason))
            return direct;
        *reason += "; va-direct init failed, wrapper retried";
    }
    return create_vaapi_encoder(cfg, probe.pub.render_node, reason);
}

std::unique_ptr<IDecoderImpl> va_dec_create(const char* id,
                                            const DecConfig& cfg,
                                            const ProbeDetail& probe,
                                            std::string* reason) {
    (void)id;
    /* E5/E5b/E5c landed (DESIGN-ENGINES.md sections 5.10-5.12): h264,
     * hevc and vp9 ride the direct decoders; av1 keeps the wrapper
     * until its evaluation lands. A failed direct init (unsupported
     * stream contract, broken device) falls through to the wrapper
     * before the chain moves past the va slot. */
    if (cfg.codec == "h264") {
        if (auto direct = create_vah264_decoder(cfg, probe.pub.render_node,
                                                reason))
            return direct;
        *reason += "; va-direct init failed, wrapper retried";
    } else if (cfg.codec == "hevc") {
        if (auto direct = create_vahevc_decoder(cfg, probe.pub.render_node,
                                                reason))
            return direct;
        *reason += "; va-direct init failed, wrapper retried";
    } else if (cfg.codec == "vp9") {
        if (auto direct = create_vavp9_decoder(cfg, probe.pub.render_node,
                                               reason))
            return direct;
        *reason += "; va-direct init failed, wrapper retried";
    }
    return create_vaapi_decoder(cfg, probe.pub.render_node, reason);
}

std::unique_ptr<IEncoderImpl> nvenc_enc_create(const char* id,
                                               const EncConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason) {
    (void)id; /* the direct engine is the nvenc slot: fixed identity */
    return create_nvenc_encoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> cuvid_dec_create(const char* id,
                                               const DecConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason) {
    (void)id;
    return create_nvdec_decoder(cfg, reason);
}

#if defined(UCODEC_WITH_NVENC) && defined(UCODEC_WITH_FFENGINE)
/* Comparison engines (decision 1.2): cross-validation only. */
std::unique_ptr<IEncoderImpl> ff_nvenc_enc_create(const char* id,
                                                  const EncConfig& cfg,
                                                  const ProbeDetail&,
                                                  std::string* reason) {
    (void)id;
    return create_ffnvenc_encoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> ff_cuvid_dec_create(const char* id,
                                                  const DecConfig& cfg,
                                                  const ProbeDetail&,
                                                  std::string* reason) {
    (void)id;
    return create_ffcuvid_decoder(cfg, reason);
}
#endif

std::unique_ptr<IEncoderImpl> sw_enc_create(const char* id,
                                            const EncConfig& cfg,
                                            const ProbeDetail&,
                                            std::string* reason) {
    return create_sw_encoder(id, cfg, reason);
}

std::unique_ptr<IDecoderImpl> sw_dec_create(const char* id,
                                            const DecConfig& cfg,
                                            const ProbeDetail&,
                                            std::string* reason) {
    return create_sw_decoder(id, cfg, reason);
}

#if defined(UCODEC_WITH_SWDIRECT)
/* Direct upstream SW engines (E2). Fixed identity: the impl IS the
 * chain slot, so the injected id is unused. */
std::unique_ptr<IEncoderImpl> x264_enc_create(const char* id,
                                              const EncConfig& cfg,
                                              const ProbeDetail&,
                                              std::string* reason) {
    (void)id;
    return create_x264_encoder(cfg, reason);
}

std::unique_ptr<IEncoderImpl> x265_enc_create(const char* id,
                                              const EncConfig& cfg,
                                              const ProbeDetail&,
                                              std::string* reason) {
    (void)id;
    return create_x265_encoder(cfg, reason);
}

std::unique_ptr<IEncoderImpl> vpx_enc_create(const char* id,
                                             const EncConfig& cfg,
                                             const ProbeDetail&,
                                             std::string* reason) {
    (void)id;
    return create_vpxvp9_encoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> vpx_dec_create(const char* id,
                                             const DecConfig& cfg,
                                             const ProbeDetail&,
                                             std::string* reason) {
    (void)id;
    return create_vpxvp9_decoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> dav1d_dec_create(const char* id,
                                               const DecConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason) {
    (void)id;
    return create_dav1d_decoder(cfg, reason);
}
#endif

/* ---- registry ------------------------------------------------------ */

const EngineDesc kEngines[] = {
    /* Platform hardware: VAAPI, per render node. */
    {"va", EngineKind::PlatformHw, UCODEC_PATH_VAAPI,
     gate_va_enc, gate_va_dec, va_enc_create, va_dec_create,
     "vaapi session create failed", "vaapi session create failed"},

    /* Vendor hardware: driver-shipped SDKs, dlopen'd. E1 backings are
     * the direct engines (src/hw/nv/); the libavcodec wrappers stay as
     * ff-nvenc/ff-cuvid comparison rows below (decision 1.2). */
    {"nvenc", EngineKind::VendorHw, UCODEC_PATH_NVENC,
     gate_nvenc_enc, nullptr, nvenc_enc_create, nullptr,
     "nvenc session create failed", nullptr},
    {"cuvid", EngineKind::VendorHw, UCODEC_PATH_NVDEC,
     nullptr, gate_cuvid_dec, nullptr, cuvid_dec_create,
     nullptr, "nvdec session create failed"},

    /* Software slots, one id per codec row tail. E2 backings: direct
     * upstream engines (src/sw/) as their adapters land, otherwise the
     * libavcodec wrapper transparently keeps the slot (SW is the
     * honesty baseline - never stubs). svt-av1 stays wrapper-backed
     * (no direct counterpart yet); ff-h264/ff-hevc keep their libav
     * backing by decision (DESIGN-ENGINES.md section 1.1). */
#if defined(UCODEC_WITH_SWDIRECT)
    {"x264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, x264_enc_create, nullptr, nullptr, nullptr},
#else
    {"x264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
#endif
#if defined(UCODEC_WITH_SWDIRECT)
    {"x265", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, x265_enc_create, nullptr, nullptr, nullptr},
#else
    {"x265", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
#endif
    {"vpx-vp9", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, sw_dec_create, nullptr, nullptr},
#if defined(UCODEC_WITH_SWDIRECT)
    {"vpx-vp9", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, vpx_enc_create, vpx_dec_create, nullptr, nullptr},
    {"dav1d", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, dav1d_dec_create, nullptr, nullptr},
#else
    {"dav1d", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, sw_dec_create, nullptr, nullptr},
#endif
    {"svt-av1", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
    {"ff-h264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, sw_dec_create, nullptr, nullptr},
    {"ff-hevc", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, sw_dec_create, nullptr, nullptr},

#if defined(UCODEC_WITH_NVENC) && defined(UCODEC_WITH_FFENGINE)
    /* Comparison engines: same hardware behind the libavcodec wrapper,
     * for the cross-validation tests (nvenc_crossval/cuvid_crossval).
     * Not referenced by any codec row chain; retires with the FFEngine
     * flag after the one-version-cycle window (decision 1.2). */
    {"ff-nvenc", EngineKind::VendorHw, UCODEC_PATH_NVENC,
     gate_nvenc_enc, nullptr, ff_nvenc_enc_create, nullptr,
     "ff-nvenc session create failed", nullptr},
    {"ff-cuvid", EngineKind::VendorHw, UCODEC_PATH_NVDEC,
     nullptr, gate_cuvid_dec, nullptr, ff_cuvid_dec_create,
     nullptr, "ff-cuvid session create failed"},
#endif

#if defined(UCODEC_WITH_SWDIRECT) && defined(UCODEC_WITH_FFENGINE)
    /* SW comparison engines: the wrapper side of the sw_crossval tests
     * (bit-exact encode / pixel-exact decode). Not chain slots. */
    {"ff-x264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
    {"ff-x265", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
    {"ff-vp9", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, sw_dec_create, nullptr, nullptr},
    {"ff-av1", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, sw_dec_create, nullptr, nullptr},
#endif
};

} // namespace

const EngineDesc* find_engine(const char* id) {
    if (!id) return nullptr;
    for (const EngineDesc& e : kEngines)
        if (std::strcmp(e.id, id) == 0) return &e;
    return nullptr;
}

const EngineDesc* sw_chain_engine(const CodecDesc& desc, bool encode) {
    const char* const* chain = encode ? desc.enc_engines : desc.dec_engines;
    for (const char* const* e = chain; e && *e; ++e) {
        const EngineDesc* ed = find_engine(*e);
        if (ed && ed->kind == EngineKind::Software) return ed;
    }
    return nullptr;
}

} // namespace ucodec
