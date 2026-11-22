// SPDX-License-Identifier: MIT OR Apache-2.0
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

struct EncConfig {
    std::string codec; /* canonical "h264"/"hevc" */
    int width = 0, height = 0, fps = 0;
    int64_t bitrate = 0;
    bool low_latency = false;
    bool prefer_hw = true;
    bool allow_sw_fallback = true;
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

/* Factories return nullptr with `err` set and `reason` filled on failure.
 * The nvenc factory is always declared; without UCODEC_ENABLE_NVENC it is
 * compiled as a stub returning nullptr, keeping the chain in encoder.cpp
 * free of #ifdef ladders. engine_id names the chain slot being filled
 * ("x264"/"x265"/...) - create through the engine registry, not ad hoc. */
std::unique_ptr<IEncoderImpl> create_sw_encoder(const char* engine_id,
                                                const EncConfig& cfg,
                                                std::string* reason);
/* E1 direct engine (src/hw/nv/nvenc_direct.cpp): the "nvenc" chain slot. */
std::unique_ptr<IEncoderImpl> create_nvenc_encoder(const EncConfig& cfg,
                                                   std::string* reason);
/* E1 comparison engine (libavcodec wrapper here): cross-validation only,
 * never a chain slot (DESIGN-ENGINES.md decision 1.2). */
std::unique_ptr<IEncoderImpl> create_ffnvenc_encoder(const EncConfig& cfg,
                                                     std::string* reason);
/* E4 direct engine (src/hw/va/va_enc_h264.cpp): the "va" slot for
 * h264 (hevc keeps the wrapper until E4b; the adapter dispatches). */
std::unique_ptr<IEncoderImpl> create_vah264_encoder(const EncConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason);
/* E2 direct engines (src/sw/): the "x264"/"x265"/"vpx-vp9" chain
 * slots. Defined only when UCODEC_WITH_SWDIRECT; the chain slots
 * otherwise transparently keep the wrapper below. */
std::unique_ptr<IEncoderImpl> create_x264_encoder(const EncConfig& cfg,
                                                  std::string* reason);
std::unique_ptr<IEncoderImpl> create_x265_encoder(const EncConfig& cfg,
                                                  std::string* reason);
std::unique_ptr<IEncoderImpl> create_vpxvp9_encoder(const EncConfig& cfg,
                                                    std::string* reason);
std::unique_ptr<IEncoderImpl> create_vaapi_encoder(const EncConfig& cfg,
                                                   const char* render_node,
                                                   std::string* reason);
std::unique_ptr<IEncoderImpl> create_nvenc_encoder(const EncConfig& cfg,
                                                   std::string* reason);

} // namespace ucodec

#endif
