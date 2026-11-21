// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Engine registry rows (E0, docs/DESIGN-ENGINES.md). Backings today are
 * the existing libavcodec wrappers; the va row's E4/E5 replacement and
 * the direct nvenc/cuvid/x264/... adapters land in place - the chain
 * slots, ids, gates and reason strings stay. */
#include "engine_registry.h"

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

/* ---- create adapters (E0 backings: the libav wrapper factories) --- */

std::unique_ptr<IEncoderImpl> va_enc_create(const char* id,
                                            const EncConfig& cfg,
                                            const ProbeDetail& probe,
                                            std::string* reason) {
    (void)id; /* the impl is the va engine: fixed identity */
    return create_vaapi_encoder(cfg, probe.pub.render_node, reason);
}

std::unique_ptr<IDecoderImpl> va_dec_create(const char* id,
                                            const DecConfig& cfg,
                                            const ProbeDetail& probe,
                                            std::string* reason) {
    (void)id;
    return create_vaapi_decoder(cfg, probe.pub.render_node, reason);
}

std::unique_ptr<IEncoderImpl> nvenc_enc_create(const char* id,
                                               const EncConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason) {
    (void)id;
    return create_nvenc_encoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> cuvid_dec_create(const char* id,
                                               const DecConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason) {
    (void)id;
    return create_nvdec_decoder(cfg, reason);
}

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

/* ---- registry ------------------------------------------------------ */

const EngineDesc kEngines[] = {
    /* Platform hardware: VAAPI, per render node. */
    {"va", EngineKind::PlatformHw, UCODEC_PATH_VAAPI,
     gate_va_enc, gate_va_dec, va_enc_create, va_dec_create,
     "vaapi session create failed", "vaapi session create failed"},

    /* Vendor hardware: driver-shipped SDKs, dlopen'd. */
    {"nvenc", EngineKind::VendorHw, UCODEC_PATH_NVENC,
     gate_nvenc_enc, nullptr, nvenc_enc_create, nullptr,
     "nvenc session create failed", nullptr},
    {"cuvid", EngineKind::VendorHw, UCODEC_PATH_NVDEC,
     nullptr, gate_cuvid_dec, nullptr, cuvid_dec_create,
     nullptr, "nvdec session create failed"},

    /* Software slots, one id per codec row tail. E0 backing is the
     * libavcodec wrapper (create_sw_*); E2 swaps x264/x265/vpx/dav1d
     * to direct upstream bindings in place. ff-h264/ff-hevc keep their
     * libav backing by decision (DESIGN-ENGINES.md section 1.1). */
    {"x264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
    {"x265", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
    {"vpx-vp9", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, sw_dec_create, nullptr, nullptr},
    {"svt-av1", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, sw_enc_create, nullptr, nullptr, nullptr},
    {"ff-h264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, sw_dec_create, nullptr, nullptr},
    {"ff-hevc", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, sw_dec_create, nullptr, nullptr},
    {"dav1d", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, sw_dec_create, nullptr, nullptr},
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
