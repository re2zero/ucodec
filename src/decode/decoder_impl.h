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

/* Every chain slot is a direct engine; no libavcodec adapter exists.
 * engine_id names the chain slot being filled - create through the
 * engine registry, not ad hoc. */
std::unique_ptr<IDecoderImpl> create_nvdec_decoder(const DecConfig& cfg,
                                                   std::string* reason);
std::unique_ptr<IDecoderImpl> create_vpxvp9_decoder(const DecConfig& cfg,
                                                    std::string* reason);
std::unique_ptr<IDecoderImpl> create_dav1d_decoder(const DecConfig& cfg,
                                                   std::string* reason);
std::unique_ptr<IDecoderImpl> create_openh264_decoder(const DecConfig& cfg,
                                                      std::string* reason);
/* `status` reports why a factory refused the session: UNSUPPORTED is a
 * permanent stream-shape refusal (the create-time chain propagates it
 * instead of collapsing to SW_FAILED). */
std::unique_ptr<IDecoderImpl> create_de265_decoder(const DecConfig& cfg,
                                                   std::string* reason,
                                                   ucodec_status* status);
std::unique_ptr<IDecoderImpl> create_vah264_decoder(const DecConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason);
std::unique_ptr<IDecoderImpl> create_vahevc_decoder(const DecConfig& cfg,
                                                    const char* render_node,
                                                    std::string* reason);
std::unique_ptr<IDecoderImpl> create_vavp9_decoder(const DecConfig& cfg,
                                                   const char* render_node,
                                                   std::string* reason);

} // namespace ucodec

#endif
