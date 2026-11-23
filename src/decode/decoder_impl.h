// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Internal decoder interfaces. Public API lives in decode/decoder.cpp. */
#ifndef UCODEC_SRC_DECODE_DECODER_IMPL_H
#define UCODEC_SRC_DECODE_DECODER_IMPL_H

#include "ucodec/ucodec.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ucodec {

struct FrameCb {
    void (*ram)(const ucodec_frame*, void*) = nullptr;
    void (*dmabuf)(const ucodec_dmabuf_frame*, void*) = nullptr;
    void* user = nullptr;
};

struct DecConfig {
    std::string codec; /* canonical table name */
    bool prefer_hw = true;
    bool allow_sw_fallback = true;
    int max_consecutive_errors = 32;
    ucodec_output output = UCODEC_OUTPUT_RAM;
    /* 0.1.4 packet framing: UCODEC_PKTS_LENGTH_PREFIXED sessions relay
     * every packet through the codec row's bitstream filter (公共层,
     * decoder.cpp) before it reaches any impl - impls only ever see the
     * codec's elementary form. */
    bool length_prefixed = false;
    std::vector<uint8_t> extradata; /* avcC/hvcC copy, when required */
};

/* One decoder path implementation. `errors` reports how many consecutive
 * packets failed inside the impl (for the fallback state machine). */
class IDecoderImpl {
public:
    virtual ~IDecoderImpl() = default;
    virtual ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                                 const FrameCb& cb) = 0;
    virtual ucodec_status flush(const FrameCb& cb) = 0;
    virtual ucodec_path path() const = 0;
    /* Engine identity (E0, docs/DESIGN-ENGINES.md): the registry slot
     * this session fills; software impls report the injected id. */
    virtual const char* engine_id() const = 0;
    virtual const std::string& last_error() const = 0;
};

/* engine_id names the chain slot being filled ("ff-h264"/"dav1d"/...) -
 * create through the engine registry, not ad hoc. */
std::unique_ptr<IDecoderImpl> create_sw_decoder(const char* engine_id,
                                                const DecConfig& cfg,
                                                std::string* reason);
/* E1 direct engine (src/hw/nv/cuvid_direct.cpp): the "cuvid" chain slot. */
std::unique_ptr<IDecoderImpl> create_nvdec_decoder(const DecConfig& cfg,
                                                   std::string* reason);
/* E1 comparison engine (libavcodec wrapper here): cross-validation only. */
std::unique_ptr<IDecoderImpl> create_ffcuvid_decoder(const DecConfig& cfg,
                                                     std::string* reason);
/* E2 direct engine (src/sw/vpx_vp9.cpp): the "vpx-vp9" chain slot. */
std::unique_ptr<IDecoderImpl> create_vpxvp9_decoder(const DecConfig& cfg,
                                                    std::string* reason);
/* E2 direct engine (src/sw/dav1d_decoder.cpp): the "dav1d" chain slot.
 * Defined only when UCODEC_WITH_SWDIRECT; the chain slot otherwise
 * transparently keeps the wrapper below. */
std::unique_ptr<IDecoderImpl> create_dav1d_decoder(const DecConfig& cfg,
                                                   std::string* reason);
std::unique_ptr<IDecoderImpl> create_vaapi_decoder(const DecConfig& cfg,
                                                   const char* render_node,
                                                   std::string* reason);
/* E5 direct engine (src/hw/va/va_dec_h264.cpp): the "va" chain slot's
 * h264 decode backing (src/hw/va/va_dec_h264.cpp). The wrapper stays
 * as the retry leg (same dispatch shape as the E4 encoder). */
std::unique_ptr<IDecoderImpl> create_vah264_decoder(const DecConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason);
/* E5b direct engine (src/hw/va/va_dec_hevc.cpp): the "va" chain slot's
 * hevc decode backing. Same dispatch shape: failed direct init falls
 * through to the wrapper before the chain moves past the va slot. */
std::unique_ptr<IDecoderImpl> create_vahevc_decoder(const DecConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason);
/* E5c direct engine (src/hw/va/va_dec_vp9.cpp): the "va" chain slot's
 * vp9 decode backing - the no-parameter-set family (inline
 * uncompressed header + 8-slot refresh ring, the driver owns the
 * compressed header and tiles). Same dispatch shape. */
std::unique_ptr<IDecoderImpl> create_vavp9_decoder(const DecConfig& cfg,
                                                   const char* render_node,
                                                   std::string* reason);
/* Always declared; stub (nullptr) when built without NVENC support, so
 * the fallback chain in decoder.cpp needs no #ifdef. */
std::unique_ptr<IDecoderImpl> create_nvdec_decoder(const DecConfig& cfg,
                                                   std::string* reason);

} // namespace ucodec

#endif
