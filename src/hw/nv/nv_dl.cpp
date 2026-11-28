// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVIDIA driver library loader (see nv_dl.h). One-time process load:
 * ffnvcodec's dynlink tables for cuda/cuvid, plus the two exported
 * symbols of libnvidia-encode. Load failures name the library. */
#include "nv_dl.h"

#include <dlfcn.h>

#include <mutex>

namespace ucodec {
namespace nv {

namespace {

struct ApiState {
    Api api;
    bool tried = false;
    std::string error;
};

ApiState& state() {
    static ApiState s;
    return s;
}

bool load_once(std::string* reason) {
    ApiState& s = state();
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (s.tried) {
        if (reason && !s.api.cu) *reason = s.error;
        return s.api.cu != nullptr;
    }
    s.tried = true;

    Api& api = s.api;
    if (cuda_load_functions(&api.cu, nullptr) != 0 || !api.cu) {
        s.error = "libcuda.so.1 load failed (no driver?)";
        if (reason) *reason = s.error;
        return false;
    }
    if (cuvid_load_functions(&api.cuvid, nullptr) != 0 || !api.cuvid) {
        s.error = "libnvcuvid.so.1 load failed (driver without nvdec?)";
        if (reason) *reason = s.error;
        return false;
    }
    CUresult r = api.cu->cuInit(0);
    if (r != CUDA_SUCCESS) {
        s.error = "cuInit: " + cu_err(r);
        if (reason) *reason = s.error;
        return false;
    }

    api.enc_lib = ::dlopen("libnvidia-encode.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!api.enc_lib) {
        s.error = "libnvidia-encode.so.1 load failed (no driver?)";
        if (reason) *reason = s.error;
        return false;
    }
    api.NvEncodeAPICreateInstance =
        reinterpret_cast<NVENCSTATUS (*)(NV_ENCODE_API_FUNCTION_LIST*)>(
            ::dlsym(api.enc_lib, "NvEncodeAPICreateInstance"));
    api.NvEncodeAPIGetMaxSupportedVersion =
        reinterpret_cast<NVENCSTATUS (*)(uint32_t*)>(
            ::dlsym(api.enc_lib, "NvEncodeAPIGetMaxSupportedVersion"));
    if (!api.NvEncodeAPICreateInstance || !api.NvEncodeAPIGetMaxSupportedVersion) {
        s.error = "libnvidia-encode.so.1 missing NvEncodeAPI symbols";
        if (reason) *reason = s.error;
        return false;
    }
    return true;
}

} // namespace

const Api* api(std::string* reason) { return load_once(reason) ? &state().api : nullptr; }

CUcontext make_context(const Api& api, std::string* reason) {
    int devices = 0;
    CUresult r = api.cu->cuDeviceGetCount(&devices);
    if (r != CUDA_SUCCESS || devices < 1) {
        if (reason)
            *reason = r != CUDA_SUCCESS ? "cuDeviceGetCount: " + cu_err(r)
                                        : "no CUDA device";
        return nullptr;
    }
    CUdevice dev = 0;
    r = api.cu->cuDeviceGet(&dev, 0);
    if (r != CUDA_SUCCESS) {
        if (reason) *reason = "cuDeviceGet: " + cu_err(r);
        return nullptr;
    }
    CUcontext ctx = nullptr;
    r = api.cu->cuCtxCreate(&ctx, 0, dev);
    if (r != CUDA_SUCCESS || !ctx) {
        if (reason) *reason = "cuCtxCreate: " + cu_err(r);
        return nullptr;
    }
    return ctx;
}

std::string cu_err(CUresult result) {
    const char* name = nullptr;
    const char* text = nullptr;
    if (state().api.cu) {
        state().api.cu->cuGetErrorName(result, &name);
        state().api.cu->cuGetErrorString(result, &text);
    }
    return std::string(name ? name : "CUresult") + "(" +
           std::to_string(static_cast<int>(result)) + ") " + (text ? text : "");
}

std::string nv_enc_err(NVENCSTATUS status) {
    switch (status) {
        case NV_ENC_SUCCESS: return "success";
        case NV_ENC_ERR_NO_ENCODE_DEVICE: return "no encode device";
        case NV_ENC_ERR_UNSUPPORTED_DEVICE: return "unsupported device";
        case NV_ENC_ERR_INVALID_ENCODERDEVICE: return "invalid encoder device";
        case NV_ENC_ERR_INVALID_DEVICE: return "invalid device";
        case NV_ENC_ERR_DEVICE_NOT_EXIST: return "device does not exist";
        case NV_ENC_ERR_INVALID_PTR: return "invalid pointer";
        case NV_ENC_ERR_INVALID_EVENT: return "invalid event";
        case NV_ENC_ERR_INVALID_PARAM: return "invalid param";
        case NV_ENC_ERR_INVALID_CALL: return "invalid call";
        case NV_ENC_ERR_OUT_OF_MEMORY: return "out of memory";
        case NV_ENC_ERR_ENCODER_NOT_INITIALIZED: return "encoder not initialized";
        case NV_ENC_ERR_UNSUPPORTED_PARAM: return "unsupported param";
        case NV_ENC_ERR_LOCK_BUSY: return "lock busy";
        case NV_ENC_ERR_NOT_ENOUGH_BUFFER: return "not enough buffer";
        case NV_ENC_ERR_INVALID_VERSION: return "invalid version";
        case NV_ENC_ERR_MAP_FAILED: return "map failed";
        case NV_ENC_ERR_NEED_MORE_INPUT: return "need more input";
        case NV_ENC_ERR_ENCODER_BUSY: return "encoder busy";
        case NV_ENC_ERR_EVENT_NOT_REGISTERD: return "event not registered";
        case NV_ENC_ERR_GENERIC: return "generic failure";
        case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY: return "incompatible client key";
        case NV_ENC_ERR_UNIMPLEMENTED: return "unimplemented";
        case NV_ENC_ERR_RESOURCE_REGISTER_FAILED: return "resource register failed";
        case NV_ENC_ERR_RESOURCE_NOT_REGISTERED: return "resource not registered";
        default: return "nvenc status " + std::to_string(static_cast<int>(status));
    }
}

} // namespace nv
} // namespace ucodec
