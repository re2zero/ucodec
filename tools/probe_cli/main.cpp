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
    std::printf("  \"codecs\": [\n");
    for (int i = 0; i < r.n_codec_caps; ++i) {
        const ucodec_codec_caps* c = &r.codec_caps[i];
        std::printf("    {\"codec\": ");
        jstr(c->codec);
        std::printf(", \"vaapi_enc\": %d, \"vaapi_dec\": %d, "
                    "\"nvenc\": %d, \"nvdec\": %d}%s\n",
                    c->vaapi_enc, c->vaapi_dec, c->nvenc, c->nvdec,
                    i + 1 < r.n_codec_caps ? "," : "");
    }
    std::printf("  ],\n");
    ucodec_node_caps nodes[UCODEC_MAX_NODES];
    int n_nodes = 0;
    ucodec_status nst =
        ucodec_probe_nodes(nodes, UCODEC_MAX_NODES, &n_nodes);
    if (nst != UCODEC_OK) {
        std::fprintf(stderr, "ucodec_probe_nodes failed: %d\n",
                     static_cast<int>(nst));
        return 1;
    }
    const int shown = n_nodes < UCODEC_MAX_NODES ? n_nodes : UCODEC_MAX_NODES;
    std::printf("  \"n_nodes\": %d,\n", n_nodes);
    std::printf("  \"nodes\": [\n");
    for (int i = 0; i < shown; ++i) {
        const ucodec_node_caps* n = &nodes[i];
        std::printf("    {\"node\": ");
        jstr(n->node);
        std::printf(", \"driver\": ");
        jstr(n->driver);
        std::printf(", \"vaapi\": %d, \"codecs\": [", n->vaapi);
        for (int j = 0; j < n->n_codec_caps; ++j) {
            std::printf("{\"codec\": ");
            jstr(n->codec_caps[j].codec);
            std::printf(", \"vaapi_enc\": %d, \"vaapi_dec\": %d}%s",
                        n->codec_caps[j].vaapi_enc,
                        n->codec_caps[j].vaapi_dec,
                        j + 1 < n->n_codec_caps ? ", " : "");
        }
        std::printf("]}%s\n", i + 1 < shown ? "," : "");
    }
    std::printf("  ],\n");
    std::printf("  \"render_node\": ");
    jstr(r.render_node);
    std::printf(",\n  \"va_driver\": ");
    jstr(r.va_driver);
    std::printf(",\n  \"reason\": ");
    jstr(ucodec_probe_last_reason());
    std::printf("\n}\n");
    return 0;
}
