// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVENC/NVDEC stubs for builds without UCODEC_ENABLE_NVENC. Keeping the
 * symbols defined unconditionally lets the engine registry and the
 * probe reference the vendor slots without #ifdef ladders; the honest
 * answer is "not built". */
#include "../../encode/encoder_impl.h"
#include "../../decode/decoder_impl.h"

#ifndef UCODEC_WITH_NVENC

namespace ucodec {

std::unique_ptr<IEncoderImpl> create_nvenc_encoder(const EncConfig&,
                                                   std::string* reason,
                                                   ucodec_status* status) {
    if (reason) *reason = "nvenc not built (UCODEC_ENABLE_NVENC=OFF)";
    if (status) *status = UCODEC_ERR_UNSUPPORTED;
    return nullptr;
}

std::unique_ptr<IDecoderImpl> create_nvdec_decoder(const DecConfig&,
                                                   std::string* reason) {
    if (reason) *reason = "nvdec not built (UCODEC_ENABLE_NVENC=OFF)";
    return nullptr;
}

} // namespace ucodec

#endif /* !UCODEC_WITH_NVENC */
