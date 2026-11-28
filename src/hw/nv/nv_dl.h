// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVIDIA driver library access for the E1 direct engines (DESIGN-
 * ENGINES.md section 5): everything dlopen'd from the driver-shipped
 * libraries (libcuda.so.1 / libnvcuvid.so.1 / libnvidia-encode.so.1),
 * preserving the no-CUDA-SDK-hard-dependency stance (DESIGN section
 * 3.5) - the same loading shape libavcodec's nvenc/cuvid wrappers use.
 * A failed load is an honest runtime failure: the engine factory
 * reports it with the missing library and the chain moves on. */
#ifndef UCODEC_SRC_HW_NV_NV_DL_H
#define UCODEC_SRC_HW_NV_NV_DL_H

extern "C" {
/* ffnvcodec headers (libffmpeg-nvenc-dev): dynlink_loader.h pulls the
 * CUDA + cuvid function tables and nvEncodeAPI.h. */
#include <ffnvcodec/dynlink_loader.h>
}

#include <string>

namespace ucodec {
namespace nv {

struct Api {
    CudaFunctions* cu = nullptr;       /* cuInit(0) done at load */
    CuvidFunctions* cuvid = nullptr;
    /* libnvidia-encode: stable two-symbol C ABI, dlsym'd directly. */
    void* enc_lib = nullptr;
    NVENCSTATUS (*NvEncodeAPICreateInstance)(NV_ENCODE_API_FUNCTION_LIST*) =
        nullptr;
    NVENCSTATUS (*NvEncodeAPIGetMaxSupportedVersion)(uint32_t*) = nullptr;
};

/* Process-level singleton (thread-safe). nullptr when the driver
 * libraries are absent; `reason` then says which one and why. */
const Api* api(std::string* reason = nullptr);

/* Per-session CUDA context on device 0 (0 flags). The caller owns it
 * and destroys it with api->cu->cuCtxDestroy. */
CUcontext make_context(const Api& api, std::string* reason);

/* Error-name helpers for reasons/logs (never empty). */
std::string cu_err(CUresult result);
std::string nv_enc_err(NVENCSTATUS status);

/* RAII: push a session context for the scope of driver calls; pops on
 * destruction. Sessions may live on different threads, so every entry
 * point brackets its driver calls with one of these. */
class CtxGuard {
public:
    CtxGuard(const Api& api, CUcontext ctx) : cu_(api.cu->cuCtxPushCurrent),
                                              pop_(api.cu->cuCtxPopCurrent) {
        if (ctx) cu_(ctx);
    }
    ~CtxGuard() {
        CUcontext popped = nullptr;
        pop_(&popped);
    }
    CtxGuard(const CtxGuard&) = delete;
    CtxGuard& operator=(const CtxGuard&) = delete;

private:
    tcuCtxPushCurrent_v2* cu_;
    tcuCtxPopCurrent_v2* pop_;
};

} // namespace nv
} // namespace ucodec

#endif
