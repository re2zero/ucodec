// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Engine registry rows (E0, docs/DESIGN-ENGINES.md). Every chain slot
 * is backed by a direct engine: VAAPI (src/hw/va), NVENC/NVDEC
 * (src/hw/nv), upstream software codecs (src/sw). No libavcodec
 * adapters exist anymore. */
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
    if (p.session_node_rejected)
        return {EngineGate::NotSupported, p.session_node_reason};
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
    if (p.session_node_rejected)
        return {EngineGate::NotSupported, p.session_node_reason};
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

/* ---- create adapters (direct engines own every chain slot) -------- */

std::unique_ptr<IEncoderImpl> va_enc_create(const char* id,
                                            const EncConfig& cfg,
                                            const ProbeDetail& probe,
                                            std::string* reason,
                                            ucodec_status* status) {
    (void)id; /* the impl is the va engine: fixed identity */
    const char* node =
        cfg.render_node.empty() ? probe.pub.render_node : cfg.render_node.c_str();
    if (cfg.codec == "h264")
        return create_vah264_encoder(cfg, node, reason, status);
    if (cfg.codec == "hevc")
        return create_vahevc_encoder(cfg, node, reason, status);
    if (reason)
        *reason = "no direct va encoder for " + cfg.codec;
    if (status) *status = UCODEC_ERR_UNSUPPORTED;
    return nullptr;
}

std::unique_ptr<IDecoderImpl> va_dec_create(const char* id,
                                            const DecConfig& cfg,
                                            const ProbeDetail& probe,
                                            std::string* reason,
                                            ucodec_status* status) {
    (void)id;
    (void)status; /* shape refusals surface from the first packet */
    const char* node =
        cfg.render_node.empty() ? probe.pub.render_node : cfg.render_node.c_str();
    if (cfg.codec == "h264")
        return create_vah264_decoder(cfg, node, reason);
    if (cfg.codec == "hevc")
        return create_vahevc_decoder(cfg, node, reason);
    if (cfg.codec == "vp9")
        return create_vavp9_decoder(cfg, node, reason);
    if (reason)
        *reason = "no direct va decoder for " + cfg.codec;
    return nullptr;
}

std::unique_ptr<IEncoderImpl> nvenc_enc_create(const char* id,
                                               const EncConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason,
                                               ucodec_status* status) {
    (void)id; /* the direct engine is the nvenc slot: fixed identity */
    return create_nvenc_encoder(cfg, reason, status);
}

std::unique_ptr<IDecoderImpl> cuvid_dec_create(const char* id,
                                               const DecConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason,
                                               ucodec_status* status) {
    (void)id;
    (void)status;
    return create_nvdec_decoder(cfg, reason);
}

/* Direct upstream software engines. Fixed identity: the impl IS the
 * chain slot, so the injected id is unused. */
std::unique_ptr<IEncoderImpl> x264_enc_create(const char* id,
                                              const EncConfig& cfg,
                                              const ProbeDetail&,
                                              std::string* reason,
                                              ucodec_status* status) {
    (void)id;
    return create_x264_encoder(cfg, reason, status);
}

std::unique_ptr<IEncoderImpl> x265_enc_create(const char* id,
                                              const EncConfig& cfg,
                                              const ProbeDetail&,
                                              std::string* reason,
                                              ucodec_status* status) {
    (void)id;
    return create_x265_encoder(cfg, reason, status);
}

std::unique_ptr<IEncoderImpl> vpx_enc_create(const char* id,
                                             const EncConfig& cfg,
                                             const ProbeDetail&,
                                             std::string* reason,
                                             ucodec_status* status) {
    (void)id;
    return create_vpxvp9_encoder(cfg, reason, status);
}

std::unique_ptr<IDecoderImpl> vpx_dec_create(const char* id,
                                             const DecConfig& cfg,
                                             const ProbeDetail&,
                                             std::string* reason,
                                             ucodec_status* status) {
    (void)id;
    (void)status;
    return create_vpxvp9_decoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> dav1d_dec_create(const char* id,
                                               const DecConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason,
                                               ucodec_status* status) {
    (void)id;
    (void)status;
    return create_dav1d_decoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> openh264_dec_create(const char* id,
                                                  const DecConfig& cfg,
                                                  const ProbeDetail&,
                                                  std::string* reason,
                                                  ucodec_status* status) {
    (void)id;
    (void)status;
    return create_openh264_decoder(cfg, reason);
}

std::unique_ptr<IDecoderImpl> de265_dec_create(const char* id,
                                               const DecConfig& cfg,
                                               const ProbeDetail&,
                                               std::string* reason,
                                               ucodec_status* status) {
    (void)id;
    return create_de265_decoder(cfg, reason, status);
}

std::unique_ptr<IEncoderImpl> svtav1_enc_create(const char* id,
                                                const EncConfig& cfg,
                                                const ProbeDetail&,
                                                std::string* reason,
                                                ucodec_status* status) {
    (void)id;
    return create_svtav1_encoder(cfg, reason, status);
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

    /* Software slots, one id per codec row tail. */
    {"x264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, x264_enc_create, nullptr, nullptr, nullptr},
    {"x265", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, x265_enc_create, nullptr, nullptr, nullptr},
    {"vpx-vp9", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, vpx_enc_create, vpx_dec_create, nullptr, nullptr},
    {"dav1d", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, dav1d_dec_create, nullptr, nullptr},
    {"svt-av1", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, svtav1_enc_create, nullptr, nullptr, nullptr},
    {"openh264", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, openh264_dec_create, nullptr, nullptr},
    {"de265", EngineKind::Software, UCODEC_PATH_SW,
     nullptr, nullptr, nullptr, de265_dec_create, nullptr, nullptr},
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
