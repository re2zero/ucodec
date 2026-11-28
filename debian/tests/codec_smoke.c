// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Installed-package smoke helper (P2-4 / TD-24).
 *
 * This is compiled by the autopkgtest scripts against the *installed*
 * libucodec-dev payload (pkg-config ucodec), so it exercises exactly what
 * a consumer gets: headers, link line, soname and runtime lookup.
 *
 * Subcommands:
 *   boundary                 public API argument/status/plane geometry
 *   roundtrip <codec>        software encode -> decode closed loop
 *   plugin-meta <0|1>        ucodec_plugin_query metadata + expected state
 *   expect-missing <codec>   SW create must say UNSUPPORTED and notify
 *
 * Everything is software-only (prefer_hw=0): the smoke must be
 * deterministic on autopkgtest runners with and without a GPU. */
#include <ucodec/ucodec.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SMOKE_W 128
#define SMOKE_H 96
#define SMOKE_FRAMES 5

static void failf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("FAIL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) failf(__VA_ARGS__);                                       \
    } while (0)

/* ------------------------------------------------------------- packets */

typedef struct {
    uint8_t* data;
    int size;
    int64_t pts;
    int key;
} packet;

typedef struct {
    packet* items;
    size_t count;
    size_t capacity;
    size_t bytes;
} packet_list;

static void packet_cb(const uint8_t* data, int size, int64_t pts, int64_t dts,
                      int key, void* user) {
    packet_list* list = (packet_list*)user;
    (void)dts;
    CHECK(size > 0, "encoder delivered an empty packet");
    CHECK(data != NULL, "encoder delivered a NULL packet");
    if (list->count == list->capacity) {
        size_t next = list->capacity ? list->capacity * 2 : 16;
        packet* grown = (packet*)realloc(list->items, next * sizeof(packet));
        CHECK(grown != NULL, "out of memory growing the packet list");
        list->items = grown;
        list->capacity = next;
    }
    packet* p = &list->items[list->count++];
    p->data = (uint8_t*)malloc((size_t)size);
    CHECK(p->data != NULL, "out of memory copying a packet");
    memcpy(p->data, data, (size_t)size);
    p->size = size;
    p->pts = pts;
    p->key = key;
    list->bytes += (size_t)size;
    CHECK(list->bytes <= 64u * 1024u * 1024u, "encoded stream exceeded 64 MiB");
}

static void packet_list_free(packet_list* list) {
    for (size_t i = 0; i < list->count; ++i) free(list->items[i].data);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

/* -------------------------------------------------------------- frames */

typedef struct {
    int count;
    int width;
    int height;
    int format;
} frame_stats;

static void frame_cb(const ucodec_frame* frame, void* user) {
    frame_stats* stats = (frame_stats*)user;
    CHECK(frame != NULL, "decoder delivered a NULL frame");
    CHECK(frame->width > 0 && frame->height > 0,
          "decoder delivered %dx%d", frame->width, frame->height);
    CHECK(frame->data[0] != NULL, "decoder delivered no luma plane");
    CHECK(frame->linesize[0] >= frame->width,
          "luma stride %d < width %d", frame->linesize[0], frame->width);
    if (stats->count == 0) {
        stats->width = frame->width;
        stats->height = frame->height;
        stats->format = frame->format;
    } else {
        CHECK(frame->width == stats->width && frame->height == stats->height,
              "frame size changed mid-stream: %dx%d -> %dx%d", stats->width,
              stats->height, frame->width, frame->height);
        CHECK(frame->format == stats->format,
              "frame format changed mid-stream: %d -> %d", stats->format,
              frame->format);
    }
    ++stats->count;
}

/* ----------------------------------------------------------- subcommands */

static int boundary(void) {
    ucodec_probe_result probe;
    ucodec_enc_config enc_cfg;
    ucodec_dec_config dec_cfg;
    ucodec_encoder* enc = NULL;
    ucodec_decoder* dec = NULL;
    ucodec_plugin_info info;
    int i;

    CHECK(ucodec_probe(NULL) == UCODEC_ERR_INVALID_ARG,
          "probe(NULL) was not INVALID_ARG");
    memset(&probe, 0, sizeof(probe));
    CHECK(ucodec_probe(&probe) == UCODEC_OK, "probe failed on this machine");
    CHECK(probe.n_codec_caps > 0 && probe.n_codec_caps <= UCODEC_MAX_CODECS,
          "probe reported %d codec rows", probe.n_codec_caps);
    for (i = 0; i < probe.n_codec_caps; ++i) {
        CHECK(probe.codec_caps[i].codec[0] != '\0',
              "probe codec row %d has no name", i);
        CHECK(probe.codec_caps[i].vaapi_enc == 0 ||
                  probe.codec_caps[i].vaapi_enc == 1,
              "probe capability bit is not 0/1");
    }

    CHECK(strcmp(ucodec_status_str(UCODEC_OK), "ok") == 0,
          "status_str(OK) is not \"ok\"");
    CHECK(strcmp(ucodec_status_str(UCODEC_ERR_UNSUPPORTED), "unsupported") == 0,
          "status_str(UNSUPPORTED) is not \"unsupported\"");
    CHECK(strcmp(ucodec_status_str((ucodec_status)12345), "unknown") == 0,
          "status_str(out-of-range) is not \"unknown\"");

    CHECK(ucodec_format_plane_count(UCODEC_FMT_YUV420P) == 3,
          "YUV420P plane count");
    CHECK(ucodec_format_plane_count(UCODEC_FMT_NV12) == 2, "NV12 plane count");
    CHECK(ucodec_format_plane_count(UCODEC_FMT_NV16) == 2, "NV16 plane count");
    CHECK(ucodec_format_plane_count(UCODEC_FMT_YUV422P) == 3,
          "YUV422P plane count");
    CHECK(ucodec_format_plane_count(UCODEC_FMT_BGRA) == 1, "BGRA plane count");
    CHECK(ucodec_format_plane_count(UCODEC_FMT_P010) == 2, "P010 plane count");
    CHECK(ucodec_format_plane_count(UCODEC_FMT_YUV420P10) == 3,
          "YUV420P10 plane count");
    CHECK(ucodec_format_plane_count(999) == 0, "bad format plane count");

    memset(&enc_cfg, 0, sizeof(enc_cfg));
    enc_cfg.codec = "h264";
    enc_cfg.width = SMOKE_W;
    enc_cfg.height = SMOKE_H;
    enc_cfg.fps = 30;
    enc_cfg.bitrate = 500000;
    enc_cfg.prefer_hw = 0;

    enc_cfg.width = 0;
    CHECK(ucodec_encoder_create(&enc_cfg, &enc) == UCODEC_ERR_INVALID_ARG,
          "create with width=0 was not INVALID_ARG");
    CHECK(enc == NULL, "create left a handle on INVALID_ARG");
    enc_cfg.width = SMOKE_W;
    enc_cfg.codec = NULL;
    CHECK(ucodec_encoder_create(&enc_cfg, &enc) == UCODEC_ERR_INVALID_ARG,
          "create with codec=NULL was not INVALID_ARG");
    CHECK(ucodec_encoder_create(NULL, &enc) == UCODEC_ERR_INVALID_ARG,
          "create(NULL config) was not INVALID_ARG");
    CHECK(ucodec_encoder_create(&enc_cfg, NULL) == UCODEC_ERR_INVALID_ARG,
          "create(NULL out) was not INVALID_ARG");
    ucodec_encoder_destroy(NULL);

    memset(&dec_cfg, 0, sizeof(dec_cfg));
    dec_cfg.codec = "h264";
    dec_cfg.prefer_hw = 0;
    dec_cfg.output = UCODEC_OUTPUT_RAM;
    dec_cfg.output = (ucodec_output)7;
    CHECK(ucodec_decoder_create(&dec_cfg, &dec) == UCODEC_ERR_INVALID_ARG,
          "decoder create with output=7 was not INVALID_ARG");
    CHECK(dec == NULL, "decoder create left a handle on INVALID_ARG");
    CHECK(ucodec_decoder_create(NULL, &dec) == UCODEC_ERR_INVALID_ARG,
          "decoder create(NULL config) was not INVALID_ARG");
    ucodec_decoder_destroy(NULL);

    memset(&info, 0, sizeof(info));
    CHECK(ucodec_plugin_query(NULL, &info) == UCODEC_ERR_INVALID_ARG,
          "plugin_query(NULL id) was not INVALID_ARG");
    CHECK(ucodec_plugin_query("x264", NULL) == UCODEC_ERR_INVALID_ARG,
          "plugin_query(NULL info) was not INVALID_ARG");
    CHECK(ucodec_plugin_query("no-such-engine", &info) ==
              UCODEC_ERR_UNSUPPORTED,
          "plugin_query(unknown) was not UNSUPPORTED");

    printf("boundary: PASS (%d codec rows, no GPU required)\n",
           probe.n_codec_caps);
    return 0;
}

static void fill_frame(uint8_t* y, uint8_t* u, uint8_t* v, int frame_index) {
    int x, yy;
    for (yy = 0; yy < SMOKE_H; ++yy) {
        for (x = 0; x < SMOKE_W; ++x) {
            y[yy * SMOKE_W + x] =
                (uint8_t)((x * 3 + yy * 5 + frame_index * 17) & 0xff);
        }
    }
    for (yy = 0; yy < SMOKE_H / 2; ++yy) {
        for (x = 0; x < SMOKE_W / 2; ++x) {
            u[yy * (SMOKE_W / 2) + x] = (uint8_t)(96 + frame_index * 3);
            v[yy * (SMOKE_W / 2) + x] = (uint8_t)(160 + frame_index * 5);
        }
    }
}

static int roundtrip(const char* codec) {
    uint8_t y[SMOKE_W * SMOKE_H];
    uint8_t u[(SMOKE_W / 2) * (SMOKE_H / 2)];
    uint8_t v[(SMOKE_W / 2) * (SMOKE_H / 2)];
    ucodec_enc_config enc_cfg;
    ucodec_dec_config dec_cfg;
    ucodec_encoder* enc = NULL;
    ucodec_decoder* dec = NULL;
    ucodec_frame frame;
    packet_list packets;
    frame_stats stats;
    ucodec_status st;
    int i;
    size_t n;

    memset(&packets, 0, sizeof(packets));
    memset(&stats, 0, sizeof(stats));
    memset(&enc_cfg, 0, sizeof(enc_cfg));
    enc_cfg.codec = codec;
    enc_cfg.width = SMOKE_W;
    enc_cfg.height = SMOKE_H;
    enc_cfg.fps = 30;
    enc_cfg.bitrate = 500000;
    enc_cfg.low_latency = 1;
    enc_cfg.prefer_hw = 0;
    enc_cfg.allow_sw_fallback = 1;

    st = ucodec_encoder_create(&enc_cfg, &enc);
    CHECK(st == UCODEC_OK, "encoder create (%s) failed: %s", codec,
          ucodec_status_str(st));
    CHECK(enc != NULL, "encoder create returned no handle");
    CHECK(ucodec_encoder_get_path(enc) == UCODEC_PATH_SW,
          "software session reports a non-SW path");
    CHECK(ucodec_encoder_get_path_reason(enc) != NULL,
          "encoder path reason is NULL");

    memset(&frame, 0, sizeof(frame));
    frame.data[0] = y;
    frame.data[1] = u;
    frame.data[2] = v;
    frame.linesize[0] = SMOKE_W;
    frame.linesize[1] = SMOKE_W / 2;
    frame.linesize[2] = SMOKE_W / 2;
    frame.format = UCODEC_FMT_YUV420P;
    frame.width = SMOKE_W;
    frame.height = SMOKE_H;

    for (i = 0; i < SMOKE_FRAMES; ++i) {
        fill_frame(y, u, v, i);
        frame.pts = i;
        st = ucodec_encoder_encode_ram(enc, &frame, packet_cb, &packets);
        CHECK(st == UCODEC_OK, "encode %s frame %d failed: %s", codec, i,
              ucodec_status_str(st));
    }
    st = ucodec_encoder_flush(enc, packet_cb, &packets);
    CHECK(st == UCODEC_OK, "encoder flush (%s) failed: %s", codec,
          ucodec_status_str(st));
    ucodec_encoder_destroy(enc);
    enc = NULL;

    CHECK(packets.count > 0, "%s encoder produced no packets", codec);
    CHECK(packets.items[0].key == 1,
          "%s first packet is not marked key", codec);

    memset(&dec_cfg, 0, sizeof(dec_cfg));
    dec_cfg.codec = codec;
    dec_cfg.prefer_hw = 0;
    dec_cfg.allow_sw_fallback = 0;
    dec_cfg.max_consecutive_errors = 8;
    dec_cfg.output = UCODEC_OUTPUT_RAM;
    st = ucodec_decoder_create(&dec_cfg, &dec);
    CHECK(st == UCODEC_OK, "decoder create (%s) failed: %s", codec,
          ucodec_status_str(st));
    ucodec_decoder_set_ram_cb(dec, frame_cb, &stats);

    for (n = 0; n < packets.count; ++n) {
        st = ucodec_decoder_decode(dec, packets.items[n].data,
                                   packets.items[n].size,
                                   packets.items[n].pts);
        CHECK(st == UCODEC_OK, "decode %s packet %zu failed: %s", codec, n,
              ucodec_status_str(st));
    }
    st = ucodec_decoder_flush(dec);
    CHECK(st == UCODEC_OK, "decoder flush (%s) failed: %s", codec,
          ucodec_status_str(st));
    ucodec_decoder_destroy(dec);

    CHECK(stats.count == SMOKE_FRAMES, "%s roundtrip decoded %d of %d frames",
          codec, stats.count, SMOKE_FRAMES);
    CHECK(stats.width == SMOKE_W && stats.height == SMOKE_H,
          "%s decoded size %dx%d", codec, stats.width, stats.height);
    CHECK(stats.format == UCODEC_FMT_YUV420P,
          "%s decoded format %d, expected YUV420P", codec, stats.format);

    printf("roundtrip %s: PASS (%zu packets, %d frames, %zu bytes)\n", codec,
           packets.count, stats.count, packets.bytes);
    packet_list_free(&packets);
    return 0;
}

static int plugin_meta(int expect_loaded) {
    ucodec_plugin_info info;

    memset(&info, 0, sizeof(info));
    CHECK(ucodec_plugin_query("x264", &info) == UCODEC_OK,
          "plugin_query(x264) failed");
    CHECK(info.abi_version == UCODEC_PLUGIN_ABI_VERSION,
          "x264 plugin ABI version %u", info.abi_version);
    CHECK(info.engine_id && strcmp(info.engine_id, "x264") == 0,
          "x264 engine_id metadata");
    CHECK(info.codec && strcmp(info.codec, "h264") == 0,
          "x264 codec metadata");
    CHECK(info.package && strcmp(info.package, "ucodec-26x") == 0,
          "x264 package metadata");
    CHECK(info.module && strcmp(info.module, "libucodec-26x.so") == 0,
          "x264 module metadata");
    CHECK(info.loaded == expect_loaded, "x264 loaded=%d, expected %d",
          info.loaded, expect_loaded);
    if (expect_loaded) {
        CHECK(info.loaded_path != NULL, "loaded plugin has no loaded_path");
        CHECK(strstr(info.loaded_path, "/ucodec/plugins/libucodec-26x.so") !=
                  NULL,
              "plugin loaded from unexpected path: %s", info.loaded_path);
    } else {
        CHECK(info.loaded_path == NULL, "absent plugin has a loaded_path");
    }

    memset(&info, 0, sizeof(info));
    CHECK(ucodec_plugin_query("x265", &info) == UCODEC_OK,
          "plugin_query(x265) failed");
    CHECK(info.codec && strcmp(info.codec, "hevc") == 0,
          "x265 codec metadata");
    CHECK(info.loaded == expect_loaded, "x265 loaded=%d, expected %d",
          info.loaded, expect_loaded);

    CHECK(ucodec_plugin_rescan() == UCODEC_OK, "plugin_rescan failed");
    printf("plugin-meta: PASS (loaded=%d)\n", expect_loaded);
    return 0;
}

typedef struct {
    int calls;
    char engine[32];
    char codec[16];
    char package[64];
    char module[64];
} missing_capture;

static void missing_cb(const char* engine_id, const char* codec,
                       const char* package, const char* module, void* user) {
    missing_capture* cap = (missing_capture*)user;
    ++cap->calls;
    snprintf(cap->engine, sizeof(cap->engine), "%s", engine_id ? engine_id : "");
    snprintf(cap->codec, sizeof(cap->codec), "%s", codec ? codec : "");
    snprintf(cap->package, sizeof(cap->package), "%s", package ? package : "");
    snprintf(cap->module, sizeof(cap->module), "%s", module ? module : "");
}

static int expect_missing(const char* codec) {
    const char* engine = strcmp(codec, "h264") == 0 ? "x264" : "x265";
    missing_capture cap;
    ucodec_enc_config enc_cfg;
    ucodec_encoder* enc = NULL;
    ucodec_status st;

    memset(&cap, 0, sizeof(cap));
    CHECK(ucodec_plugin_set_missing_cb(missing_cb, &cap) == UCODEC_OK,
          "plugin_set_missing_cb failed");

    memset(&enc_cfg, 0, sizeof(enc_cfg));
    enc_cfg.codec = codec;
    enc_cfg.width = SMOKE_W;
    enc_cfg.height = SMOKE_H;
    enc_cfg.fps = 30;
    enc_cfg.bitrate = 500000;
    enc_cfg.prefer_hw = 0;
    enc_cfg.allow_sw_fallback = 1;

    st = ucodec_encoder_create(&enc_cfg, &enc);
    CHECK(st == UCODEC_ERR_UNSUPPORTED,
          "%s create without the plugin returned %s, expected unsupported",
          codec, ucodec_status_str(st));
    CHECK(enc == NULL, "%s create returned a handle without the plugin", codec);

    CHECK(cap.calls == 1, "missing-plugin callback ran %d times, expected 1",
          cap.calls);
    CHECK(strcmp(cap.engine, engine) == 0, "callback engine %s", cap.engine);
    CHECK(strcmp(cap.codec, codec) == 0, "callback codec %s", cap.codec);
    CHECK(strcmp(cap.package, "ucodec-26x") == 0, "callback package %s",
          cap.package);
    CHECK(strcmp(cap.module, "libucodec-26x.so") == 0, "callback module %s",
          cap.module);

    CHECK(ucodec_plugin_set_missing_cb(NULL, NULL) == UCODEC_OK,
          "clearing the missing-plugin callback failed");
    printf("expect-missing %s: PASS (UNSUPPORTED + %s feedback)\n", codec,
           cap.package);
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr,
                "usage: %s boundary | roundtrip <codec> | plugin-meta <0|1> | "
                "expect-missing <h264|hevc>\n",
                argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "boundary") == 0) return boundary();
    if (strcmp(argv[1], "roundtrip") == 0 && argc == 3)
        return roundtrip(argv[2]);
    if (strcmp(argv[1], "plugin-meta") == 0 && argc == 3)
        return plugin_meta(atoi(argv[2]) ? 1 : 0);
    if (strcmp(argv[1], "expect-missing") == 0 && argc == 3)
        return expect_missing(argv[2]);
    fprintf(stderr, "unknown subcommand\n");
    return 2;
}
