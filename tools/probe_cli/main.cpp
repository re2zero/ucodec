// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* ucodec-probe: print discovered codec capabilities as JSON.
 * Exit 0 unless the probe API itself fails; "has_vaapi":0 on machines
 * without a usable GPU is a valid, successful answer. */
#include "ucodec/ucodec.h"

#include <cstdio>
#include <cstring>

static void jstr(const char* s) {
    std::putchar('"');
    for (const char* p = s ? s : ""; *p; ++p) {
        if (*p == '"' || *p == '\\') std::putchar('\\');
        std::putchar(*p);
    }
    std::putchar('"');
}

int main() {
    ucodec_probe_result r;
    ucodec_status st = ucodec_probe(&r);
    if (st != UCODEC_OK) {
        std::fprintf(stderr, "ucodec_probe failed: %d\n", static_cast<int>(st));
        return 1;
    }
    std::printf("{\n");
    std::printf("  \"has_vaapi\": %d,\n", r.has_vaapi);
    std::printf("  \"has_nvenc\": %d,\n", r.has_nvenc);
    std::printf("  \"has_nvdec\": %d,\n", r.has_nvdec);
    std::printf("  \"vaapi\": {\n");
    std::printf("    \"h264_enc\": %d,\n", r.has_vaapi_h264_enc);
    std::printf("    \"h264_dec\": %d,\n", r.has_vaapi_h264_dec);
    std::printf("    \"hevc_enc\": %d,\n", r.has_vaapi_hevc_enc);
    std::printf("    \"hevc_dec\": %d\n", r.has_vaapi_hevc_dec);
    std::printf("  },\n");
    std::printf("  \"render_node\": ");
    jstr(r.render_node);
    std::printf(",\n  \"va_driver\": ");
    jstr(r.va_driver);
    std::printf(",\n  \"reason\": ");
    jstr(ucodec_probe_last_reason());
    std::printf("\n}\n");
    return 0;
}
