// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/*
 * ucodec - Linux hardware-first codec library (VAAPI + software fallback)
 *
 * C-compatible public API. All entry points return ucodec_status and never
 * throw across the boundary. See docs/API.md for semantics.
 *
 * Copyright (c) 2026 ucodec contributors. LGPL-3.0-or-later.
 */
#ifndef UCODEC_H
#define UCODEC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Keep in sync with project(ucodec VERSION ...) in CMakeLists.txt; the
 * configure step hard-fails when these drift. */
#define UCODEC_VERSION_MAJOR 0
#define UCODEC_VERSION_MINOR 4
#define UCODEC_VERSION_PATCH 0

/* Symbol visibility (P2-1). The libraries are built with hidden default
 * visibility plus a linker version script, so only the entry points
 * carrying this attribute are exported. Consumers never define it. */
#if defined(__GNUC__) || defined(__clang__)
#define UCODEC_API __attribute__((visibility("default")))
#else
#define UCODEC_API
#endif

/* Hard ceiling for one frame dimension, in luma samples (P2-3). It
 * applies to both directions:
 *   - encoding: create answers INVALID_ARG for width/height above it;
 *   - decoding: a stream whose SPS declares a coded picture above it is
 *     refused with UCODEC_ERR_UNSUPPORTED before an engine sees the
 *     packet (a malicious parameter set cannot ask the library for a
 *     quarter-gigabyte surface).
 * 8192 covers 8K (7680x4320) and DCI 8K (8192x4320); 16-bit sample
 * formats do not change the limit (it counts samples, not bytes). */
#define UCODEC_MAX_DIMENSION 8192

/* ------------------------------------------------------------------ */
/* Status codes                                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    UCODEC_OK = 0,
    UCODEC_ERR_INVALID_ARG,   /* NULL args, bad config, destroyed handle */
    UCODEC_ERR_NO_DEVICE,     /* no usable GPU render node was found     */
    UCODEC_ERR_UNSUPPORTED,   /* capability genuinely missing (not faked)*/
    UCODEC_ERR_HW_FAILED,     /* hw path chosen and failed; could not be
                                 recovered (fallback denied/unavailable,
                                 dmabuf input, or the rebuild failed) */
    UCODEC_ERR_SW_FAILED,     /* software path runtime failure           */
    UCODEC_ERR_DMABUF,        /* dma-buf import/export failure           */
    UCODEC_ERR_INTERNAL,      /* unexpected internal error               */
} ucodec_status;

/* Stable human-readable name of a status value ("ok", "invalid-arg",
 * "no-device", "unsupported", "hw-failed", "sw-failed", "dmabuf-failed",
 * "internal"). Never NULL, including for values outside the enum
 * ("unknown"). P2-3: callers can log the result without a switch of
 * their own; it is not a replacement for the numeric contract. */
UCODEC_API const char* ucodec_status_str(ucodec_status status);

/* ------------------------------------------------------------------ */
/* GPL companion plugins (P0-4)                                       */
/* ------------------------------------------------------------------ */
/* x264/x265 live in a separately packaged GPL plugin (ucodec-26x).
 * The core library never downloads or installs code: it discovers
 * plugins in these directories, in order:
 *
 *   1. UCODEC_PLUGIN_PATH (colon-separated, explicit override)
 *   2. $XDG_DATA_HOME/ucodec/plugins
 *      (or $HOME/.local/share/ucodec/plugins when XDG_DATA_HOME is
 *       unset; relative XDG_DATA_HOME is ignored per XDG spec)
 *   3. <dir-of-libucodec>/ucodec/plugins   (installed layout)
 *   4. <dir-of-libucodec>/plugins          (build tree)
 *
 * Applications that provide their own plugin download/update UI can
 * query the missing plugin's package/module names, download it, call
 * ucodec_plugin_rescan(), and retry the create. The library performs
 * no network I/O and does not verify distribution signatures: those
 * policies belong to the application/package manager. */

#define UCODEC_PLUGIN_ABI_VERSION 1

/* Information about one plugin-backed engine slot. String fields are
 * owned by the library and remain valid for the process lifetime
 * (plugins are never unloaded). `loaded_path` is NULL when the plugin
 * is not installed/loaded; `package` is the distribution package name
 * ("ucodec-26x") and `module` the shared-object basename
 * ("libucodec-26x.so"). */
typedef struct ucodec_plugin_info {
    uint32_t abi_version;
    const char* engine_id;  /* "x264" / "x265" */
    const char* codec;      /* "h264" / "hevc" */
    const char* package;    /* "ucodec-26x" */
    const char* module;     /* "libucodec-26x.so" */
    const char* loaded_path;/* absolute path when loaded, else NULL */
    int loaded;             /* 1 = loaded and ABI-compatible */
} ucodec_plugin_info;

/* Fill *info for an engine id. Returns OK for a known plugin-backed
 * engine (loaded or not; inspect info->loaded), UNSUPPORTED for an id
 * with no plugin mapping (info is zeroed), and INVALID_ARG for NULL
 * arguments. May scan/load plugins, like encoder/decoder create. */
UCODEC_API ucodec_status ucodec_plugin_query(const char* engine_id,
                                             ucodec_plugin_info* info);

/* Scan the plugin directories again. Newly installed plugins become
 * available without restarting the process; already loaded ids are not
 * replaced (plugin updates take effect on the next process). This is
 * safe to call from any thread and is intended after the application
 * finishes a download/install. */
UCODEC_API ucodec_status ucodec_plugin_rescan(void);

/* Optional notification when a plugin-backed engine is missing. The
 * callback runs on the thread that called encoder/decoder create, with
 * no library lock held. It must not re-enter create; schedule the
 * download and call ucodec_plugin_rescan() later, then retry. Passing
 * NULL clears the handler. `user` is passed through unchanged. */
typedef void (*ucodec_plugin_missing_cb)(const char* engine_id,
                                         const char* codec,
                                         const char* package,
                                         const char* module,
                                         void* user);

UCODEC_API ucodec_status ucodec_plugin_set_missing_cb(
    ucodec_plugin_missing_cb cb, void* user);

/* Current path of an encoder/decoder session (see get_path). */
typedef enum {
    UCODEC_PATH_SW = 0,
    UCODEC_PATH_VAAPI,
    UCODEC_PATH_NVENC,        /* optional build, S2+ */
    UCODEC_PATH_NVDEC,        /* optional build, S2+ */
} ucodec_path;

/* Decoder output mode; chosen at create time, never implicit. */
typedef enum { UCODEC_OUTPUT_RAM = 0, UCODEC_OUTPUT_DMABUF } ucodec_output;

/* Packet framing accepted by ucodec_decoder_decode (0.1.4). Default 0
 * is the historic per-codec elementary form: h264/hevc Annex-B, vp8/vp9
 * raw frames, av1 low-overhead OBU. Mode 1 is the per-sample form a
 * demuxer hands out of MP4/Matroska (length-prefixed NALs, parameter
 * sets in extradata): the session converts through the codec's
 * bitstream filter in-library, so a player integrates with a single
 * create call and no bsf plumbing of its own. vp8/vp9/av1 accept both
 * modes identically (their samples already are the elementary form). */
enum {
    UCODEC_PKTS_ANNEXB = 0,
    UCODEC_PKTS_LENGTH_PREFIXED = 1,
};

/* Pixel formats for ucodec_frame.format (library-local, not FFmpeg values).
 *
 * UCODEC_FMT_YUV422P, UCODEC_FMT_NV16 and UCODEC_FMT_BGRA are reserved
 * placeholders, not working faces (P2-3): no shipped encoder accepts
 * them as input and no shipped decoder produces them (4:2:2 and packed
 * RGB have no engine in the chain; every engine answers INVALID_ARG for
 * a frame carrying one). They stay in the enum so the numeric values of
 * the working formats do not move before 1.0, and
 * ucodec_format_plane_count() still reports their plane geometry, but a
 * consumer must not expect a frame in one of them. */
enum {
    UCODEC_FMT_NONE    = 0,
    UCODEC_FMT_YUV420P = 1,
    UCODEC_FMT_NV12    = 2,
    UCODEC_FMT_YUV422P = 3, /* reserved placeholder, no engine (P2-3)  */
    UCODEC_FMT_NV16    = 4, /* reserved placeholder, no engine (P2-3)  */
    UCODEC_FMT_BGRA    = 5, /* reserved placeholder, no engine (P2-3)  */
    UCODEC_FMT_DRM_PRIME = 6, /* frame lives in a dmabuf, see ucodec_dmabuf_frame */
    /* 10-bit 4:2:0, 2 planes (Y + interleaved UV), one 16-bit word per
     * sample with the 10 significant bits in the HIGH bits (VAAPI
     * P010 form; the direct HEVC Main10 / VP9 Profile2 delivery). */
    UCODEC_FMT_P010    = 7,
    /* 10-bit 4:2:0, 3 planar planes, one 16-bit word per sample with
     * the 10 significant bits in the LOW bits (the software decoder
     * output - yuv420p10le - and the conformance reference files). */
    UCODEC_FMT_YUV420P10 = 8,
};

/* ------------------------------------------------------------------ */
/* Probe                                                               */
/* ------------------------------------------------------------------ */

/* Per-codec capability row of the probe matrix. Every codec the library
 * understands gets an entry (n_codec_caps mirrors the built-in table),
 * so callers iterate instead of testing hand-named fields. Bits are 1
 * only when the corresponding trial actually succeeded on this machine;
 * 0 means "not verified / unsupported", never a guess. */
#define UCODEC_CODEC_NAME_MAX 16
#define UCODEC_MAX_CODECS 8

typedef struct {
    char codec[UCODEC_CODEC_NAME_MAX]; /* canonical name, see config.codec */
    int vaapi_enc;                     /* trial-encode verified on this node */
    int vaapi_dec;                     /* trial-decode verified on this node */
    int nvenc;                         /* NVENC trial-encode verified
                                          (optional build, 0 when absent)   */
    int nvdec;                         /* NVDEC trial-decode verified       */
} ucodec_codec_caps;

typedef struct {
    int has_vaapi;  /* 1 if a render node passed vaInitialize            */
    int has_nvenc;  /* 1 if any codec's NVENC trial passed (optional)    */
    int has_nvdec;  /* 1 if any codec's NVDEC trial passed (optional)    */
    /* Per-codec matrix; n_codec_caps == the library's codec table size.
     * Entries always exist - a machine without usable hardware simply
     * reports all-zero bits. */
    ucodec_codec_caps codec_caps[UCODEC_MAX_CODECS];
    int n_codec_caps;
    char render_node[64];       /* selected /dev/dri/renderD* path, "" if none */
    char va_driver[64];         /* VA driver in use, "" if none            */
} ucodec_probe_result;

/* Enumerate render nodes, run VAAPI init + one trial encode/decode per
 * process. Cheap after the first call (cached). Never crashes when
 * /dev/dri is missing or permissions are wrong: reports has_vaapi=0. */
UCODEC_API ucodec_status ucodec_probe(ucodec_probe_result* out);

/* P1-10: every enumerated render node with its own per-codec trial bits.
 * The default result above is the automatic choice for a codec-less
 * session (first VAAPI-capable node); this table exposes what each node
 * can actually do, so a caller can pin sessions with
 * ucodec_*_config.render_node. Rows are ordered like the probe: node
 * path ascending, codec rows in ucodec_probe_result.codec_caps order.
 * A node whose vaInitialize failed keeps vaapi=0 and all-zero codec
 * bits. Fills up to capacity rows and always stores the total in
 * *count; out may be NULL only when capacity is 0. Cached with the
 * probe, so the result is stable for the process lifetime. */
#define UCODEC_MAX_NODES 8

typedef struct {
    char codec[UCODEC_CODEC_NAME_MAX]; /* canonical name                 */
    int vaapi_enc;                     /* trial-encode verified on node  */
    int vaapi_dec;                     /* trial-decode verified on node  */
} ucodec_node_codec_caps;

typedef struct {
    char node[64];       /* /dev/dri/renderD* path                       */
    char driver[64];     /* VA vendor string, "" when vaapi=0            */
    int vaapi;           /* 1 if vaInitialize succeeded on this node     */
    int n_codec_caps;    /* rows filled in codec_caps                   */
    ucodec_node_codec_caps codec_caps[UCODEC_MAX_CODECS];
} ucodec_node_caps;

UCODEC_API ucodec_status ucodec_probe_nodes(ucodec_node_caps* out,
                                             int capacity, int* count);

/* Human-readable last probe decision log (fallback reasons etc.). Returns
 * a NUL-terminated static string, valid until next ucodec_probe call. */
UCODEC_API const char* ucodec_probe_last_reason(void);

/* ------------------------------------------------------------------ */
/* Frame descriptions                                                  */
/* ------------------------------------------------------------------ */

/* RAM frame. data[i] valid for plane_count(format) planes. */
typedef struct {
    uint8_t* data[4];
    int linesize[4];
    int format;              /* UCODEC_FMT_*                            */
    int width, height;
    int64_t pts;
} ucodec_frame;

/* DMA-BUF frame (decode output since S3; encoder input S4). drm_format is
 * a fourcc (DRM_FORMAT_*). Some drivers export YUV as one NV12 layer,
 * others as separate R8/GR88 layers (Mesa r600) - both are flattened to
 * plane_count with the combined fourcc. Most exports share one dma-buf
 * (fd[i] identical); a per-plane fd array covers multi-object exports.
 * fds are owned by the callback scope: valid only until the callback
 * returns, never close() them. */
typedef struct {
    int fd[4];               /* per-plane dma-buf fds                      */
    int plane_count;         /* 1 packed, 2 NV12, 3 YUV420                 */
    uint32_t offset[4];      /* per-plane byte offset into its dma-buf     */
    uint32_t stride[4];      /* per-plane byte stride                      */
    int width, height;
    uint32_t drm_format;     /* DRM_FORMAT_* fourcc of the whole image     */
    uint64_t modifier;       /* DRM_FORMAT_MOD_* (INVALID if unknown)      */
    int64_t pts;
} ucodec_dmabuf_frame;

/* ------------------------------------------------------------------ */
/* Colour description / HDR10 static metadata (P1-6)                   */
/* ------------------------------------------------------------------ */

/* One colour description, carried in the codec bitstream itself (VUI /
 * VP9 colour_config / AV1 sequence header) plus the optional HDR10
 * static metadata groups (mastering display colour volume and content
 * light level SEI / metadata OBU). Field values are the raw bitstream
 * code points and units so an encode -> parse round trip is exact:
 *
 *   primaries/transfer/matrix: H.273 code points, 1..255 (2 means
 *     unspecified; the encoder writes the value verbatim)
 *   range: 0 = limited/TV, 1 = full/PC
 *   display_primaries_x/y[3]: G, B, R order, 0.00002 units (0..65535)
 *   white_point_x/y: 0.00002 units
 *   max_luminance/min_luminance: 0.0001 cd/m^2 units
 *   max_content_light_level / max_pic_average_light_level: cd/m^2
 *     (0..65535)
 *
 * mastering_display_present / content_light_level_present gate the HDR
 * groups; both 0 is a plain SDR description. A zeroed struct with
 * primaries/transfer/matrix at 2 is "unspecified SDR".
 *
 * The HDR groups use the H.264/H.265 SEI units on every codec; the AV1
 * HDR_MDCV metadata OBU's 0.16 / 24.8 / 18.14 fixed-point fields are
 * converted with rounding on the way in and out, so one description
 * means the same thing on all engines. */
typedef struct {
    int primaries;
    int transfer;
    int matrix;
    int range;
    int mastering_display_present;
    int display_primaries_x[3];
    int display_primaries_y[3];
    int white_point_x;
    int white_point_y;
    int max_luminance;
    int min_luminance;
    int content_light_level_present;
    int max_content_light_level;
    int max_pic_average_light_level;
} ucodec_color_info;

/* ------------------------------------------------------------------ */
/* Encoder                                                             */
/* ------------------------------------------------------------------ */

typedef struct ucodec_encoder ucodec_encoder;

typedef struct {
    const char* codec;      /* canonical name: "h264" / "hevc" / "vp9" /
                               "av1" (see ucodec_probe_result
                               codec_caps[].codec)                      */
    int width, height;      /* > 0 required                              */
    int fps;                /* > 0 required                              */
    int64_t bitrate;        /* bits/s, > 0 required                      */
    int low_latency;        /* 1: remote assist (zerolatency, no B-frames,
                               dts == pts); 0: recording-friendly
                               defaults, B-frames allowed (S7). The
                               recording software profile is
                               memory-bounded (lookahead 10, capped
                               frame threads); see
                               ucodec_encoder_set_sw_tuning. */
    int prefer_hw;          /* 1: try VAAPI first                        */
    int allow_sw_fallback;  /* 0: hw failure => UCODEC_ERR_HW_FAILED.
                               With 1, a hardware encode failure at run
                               time rebuilds the session on the software
                               engine (see ucodec_encoder_encode_ram). */
    /* Encoder session bit depth (P1-5, additive): 0 or 8 = 8-bit,
     * 10 = 10-bit; other values are INVALID_ARG. The depth is part of
     * the session contract - a 10-bit session takes
     * UCODEC_FMT_YUV420P10 / UCODEC_FMT_P010 RAM frames and refuses
     * 8-bit frames (nothing is upconverted silently), an 8-bit session
     * takes UCODEC_FMT_YUV420P (h264 also NV12). Engines that cannot
     * serve the requested depth say so with UCODEC_ERR_UNSUPPORTED:
     * x265, SVT-AV1, the libvpx VP9 Profile 2 encoder, VAAPI (HEVC
     * Main 10) and NVENC (HEVC Main 10 / AV1 where the driver exposes
     * a 10-bit encoder) serve 10-bit; x264 and H.264 10-bit stay
     * outside the contract. create returns UCODEC_ERR_UNSUPPORTED when
     * no engine that could serve the requested depth exists on this
     * machine. */
    int bit_depth;
    /* Render node selection (P1-10, additive): a specific
     * "/dev/dri/renderD*" path pins the VAAPI session to that node
     * (typically one row of ucodec_probe_nodes()). NULL/"" selects
     * automatically: the first node whose VAAPI trial verified this
     * codec's encode, else the first VAAPI-capable node. An explicit
     * node that cannot serve the codec is never replaced silently by
     * another GPU: the VAAPI hop records the node and is skipped, and
     * the chain continues according to allow_sw_fallback. NVENC/NVDEC
     * sessions ignore this field (they address the CUDA device, not a
     * DRM render node). */
    const char* render_node;
} ucodec_enc_config;

UCODEC_API ucodec_status ucodec_encoder_create(
    const ucodec_enc_config* config, ucodec_encoder** out);

/* Packet callback (S7 signature: pts + dts + key). Packets arrive in
 * decode order: dts is monotonic (with B-frames it runs ahead of pts);
 * pts is the presentation timestamp in the same unit the caller used
 * for ucodec_frame->pts (frame index when feeding at fps cadence).
 * low_latency=1 sessions never emit B-frames and deliver dts == pts.
 * key is 1 for keyframes (IDR / parameter-set-bearing packets), 0
 * otherwise - the honest encoder flag, not a guess. data is only valid
 * during the callback. */
typedef void (*ucodec_packet_cb)(const uint8_t* data, int size, int64_t pts,
                                 int64_t dts, int key, void* user);

/* Encode one frame from RAM. `frame->format` must match the session's
 * bit depth (ucodec_enc_config.bit_depth): an 8-bit session takes the
 * UCODEC_FMT_* accepted by the active path (YUV420P / NV12), a 10-bit
 * session takes UCODEC_FMT_YUV420P10 (planar, 10 bits low) or
 * UCODEC_FMT_P010 (2-plane, 10 bits high). Cross-depth frames are
 * rejected with UCODEC_ERR_INVALID_ARG - no silent truncation or
 * upconversion. on_packet is invoked 0..n times, synchronously, with
 * Annex-B byte streams (VP9/AV1 deliver their elementary packet form).
 *
 * Runtime fallback (P1-3): when a VAAPI/NVENC session answers HW_FAILED/
 * SW_FAILED and allow_sw_fallback is set, the session is rebuilt once on
 * the codec row's software engine. If this picture was not delivered
 * yet it is submitted to the fresh session (whose first picture is a key
 * picture), so it is not lost; if it was already delivered it is not
 * submitted twice - the next picture is forced to be an IDR instead.
 * Either way the call returns UCODEC_OK and the switch is visible
 * through get_path()/get_path_reason(). Pictures still buffered inside
 * the failed session are lost, so the stream has a discontinuity; dts
 * stays strictly increasing across the switch (a constant bias is
 * applied to the resumed segment, zero for low_latency sessions).
 * DMABUF input never falls back. */
UCODEC_API ucodec_status ucodec_encoder_encode_ram(
    ucodec_encoder* enc, const ucodec_frame* frame,
    ucodec_packet_cb on_packet, void* user);

/* Flush any buffered packets (end of stream). Same callback contract. */
UCODEC_API ucodec_status ucodec_encoder_flush(ucodec_encoder* enc,
                                              ucodec_packet_cb on_packet,
                                              void* user);

/* DMA-BUF input (S4). Zero-copy on VAAPI sessions: the frame is imported
 * as a VA surface and encoded with no hwupload/hwdownload. Only
 * DRM_FORMAT_NV12 with all planes in one dma-buf is accepted (modifier
 * passes through; DRM_FORMAT_MOD_INVALID is imported as linear).
 * Sessions on other paths (software / nvenc sysmem-direct) return
 * UCODEC_ERR_UNSUPPORTED - the caller decides whether to re-encode from
 * RAM; nothing is downloaded implicitly. Same on_packet contract as
 * encode_ram (S7 signature: pts + dts + key). A hardware failure here is
 * reported as-is and never rebuilds on software (a software session
 * cannot import the descriptor). */
UCODEC_API ucodec_status ucodec_encoder_encode_dmabuf(
    ucodec_encoder* enc, const ucodec_dmabuf_frame* frame,
    ucodec_packet_cb on_packet, void* user);

/* Request an IDR at the next submission (P1-1, additive). Each call
 * queues one forced IDR: two calls before the next encode_ram /
 * encode_dmabuf make the next two frames IDRs. The queue is consumed by
 * the next accepted submission, so the request survives a failed encode
 * call. With B-frame reordering (low_latency=0) the forced IDR is a
 * submission-order promise: packets already pending in the encoder's
 * reorder window are still delivered first, so the IDR is the key frame
 * for the next submitted picture, not necessarily the next callback.
 * Low-latency sessions (no B-frames) emit it immediately, keeping the
 * dts == pts identity. Requesting on a session whose engine has no knob
 * returns UCODEC_ERR_UNSUPPORTED (reason in the log); every shipped
 * engine implements it. Requests queued when a runtime fallback switches
 * paths are satisfied by the resumed stream's key picture (they collapse
 * into that one IDR). Session APIs are single-threaded: do not call
 * this concurrently with encode/destroy. */
UCODEC_API ucodec_status ucodec_encoder_request_keyframe(ucodec_encoder* enc);

/* Retarget the session's bitrate (P1-2, additive). bps must be in
 * 1..2147483647 bits/s (the range every engine's rate-control field can
 * carry exactly). The new target applies from the next submitted frame;
 * pictures already submitted keep the old target. Frame size, fps, GOP,
 * the session object and get_path() are unchanged.
 *
 * Engines with an in-session rate-control knob retarget in place
 * (libvpx vpx_codec_enc_config_set, NVENC nvEncReconfigureEncoder, the
 * direct VAAPI encoders' per-frame misc rate-control buffer). Engines
 * whose library cannot retarget a running ABR session (x264, x265,
 * SVT-AV1 - measured: their reconfig calls accept but ignore the new
 * bitrate) restart the encoder at the next submission: pictures already
 * queued are delivered through the callback first, then a fresh session
 * encodes this frame as its first picture. That restart is visible in
 * the bitstream as a key picture and resets rate-control state; no frame
 * is dropped, dts stays monotonic, and low_latency=1 keeps dts == pts.
 *
 * INVALID_ARG for NULL/destroyed handles or out-of-range bps;
 * UNSUPPORTED when an engine slot has no knob (none of the shipped
 * engines, kept as the honest default for future slots). A queued
 * restart that fails when it is actually attempted surfaces as
 * SW_FAILED from the following encode call (the request itself cannot
 * run without that call's packet callback). The live target is carried
 * into a P1-3 software rebuild, so a retarget accepted before the switch
 * still applies. Session APIs are single-threaded: do not call this
 * concurrently with encode/destroy. */
UCODEC_API ucodec_status ucodec_encoder_set_bitrate(ucodec_encoder* enc,
                                                    int64_t bps);

/* Attach a colour description to the session (P1-6, additive). Must be
 * called before the first picture is submitted: the description is part
 * of the session's sequence headers (H.264/HEVC VUI, VP9 colour_config,
 * AV1 sequence header), and engines either reopen their encoder
 * configuration or bake it into the next sequence header - both are only
 * lossless while nothing has been coded. A call after a picture was
 * accepted answers UCODEC_ERR_INVALID_ARG and changes nothing.
 *
 * Out-of-range values are INVALID_ARG (primaries/transfer/matrix outside
 * 1..255, range outside 0..1, the mastering/CLL groups outside their
 * 16-bit or non-negative ranges). UNSUPPORTED means the session's engine
 * cannot carry the requested part of the description in-band - nothing
 * is applied and the session keeps its previous description. Engines
 * that carry every SDR triple but not HDR10 static metadata (x264,
 * libvpx VP9, NVENC under the linked SDK) answer UNSUPPORTED for a call
 * that asks for mastering_display/content_light_level; the caller can
 * retry with the SDR-only description. On OK the description is carried
 * into a P1-3 software rebuild whenever the software slot can carry it. */
UCODEC_API ucodec_status ucodec_encoder_set_color_info(ucodec_encoder* enc,
                                            const ucodec_color_info* info);

/* ------------------------------------------------------------------ */
/* Software-encoder tuning (P1-7)                                      */
/* ------------------------------------------------------------------ */

/* Per-session tuning for the direct software encoders. The `fields`
 * bitmask says which members carry a request:
 *
 *   UCODEC_SW_TUNING_PRESET    - preset is a request.
 *   UCODEC_SW_TUNING_THREADS   - threads is a request.
 *   UCODEC_SW_TUNING_LOOKAHEAD - lookahead is a request.
 *   UCODEC_SW_TUNING_BFRAMES   - bframes is a request.
 *   UCODEC_SW_TUNING_VBV       - vbv_ms is a request.
 *
 * Members whose bit is clear are ignored, so a zero-initialised struct
 * means "change nothing" and returns OK. Filling a member without its
 * bit (or setting a bit without a usable value) is INVALID_ARG: a typo
 * fails loud instead of silently tuning something else. Unknown bits are
 * INVALID_ARG as well.
 *
 * Request values:
 *   preset    - the engine's preset name: x264/x265 "ultrafast" ..
 *               "placebo"; SVT-AV1 its enc_mode "0".."13"; libvpx VP9
 *               its cpu-used speed "0".."8". Engines without a preset
 *               knob refuse a preset request.
 *   threads   - frame threads / logical processors, an upper bound:
 *               0..256; 0 keeps the engine default. An engine caps the
 *               count at its own maximum (x264 128, x265 16) instead of
 *               refusing.
 *   lookahead - rate-control lookahead in frames, 0..250; 0 disables
 *               the lookahead (no frame pool held).
 *   bframes   - consecutive B-frames, 0..16; 0 disables B-frames.
 *   vbv_ms    - rate-control VBV (decoder) buffer duration in
 *               milliseconds, 1..10000. The buffer caps how far the
 *               bitrate may swing around the target; see the rate
 *               control paragraph below for the profile defaults.
 *
 * Rate control (P1-8): a low_latency=1 session is constant bitrate.
 * x264 and x265 have no separate CBR rate-control mode in their public
 * API - their CBR shape is ABR with a VBV whose peak rate equals the
 * target - while libvpx runs VPX_CBR and SVT-AV1 runs
 * SVT_AV1_RC_MODE_CBR; all four use a one-second buffer by default.
 * A low_latency=0 (recording) session keeps its quality-oriented
 * VBR/ABR shape without a VBV unless vbv_ms is requested, which then
 * bounds the swing without pinning the bitrate. The buffer constrains
 * the bitrate, not the reorder: the low-latency contract (no B-frames,
 * dts == pts) is unchanged. SVT-AV1 1.7 has no VBV buffer knob
 * (upstream removed vbv_bufsize in 1.5), so a vbv_ms request on that
 * engine answers UCODEC_ERR_UNSUPPORTED and applies nothing.
 *
 * Engines: x264 and x265 implement all five knobs. SVT-AV1 implements
 * preset and threads only; libvpx VP9 implements preset, threads,
 * lookahead and vbv. A request containing a knob the engine does not
 * have answers UCODEC_ERR_UNSUPPORTED and applies nothing - SVT-AV1's
 * lookahead cannot be cut below its mini-GOP without changing the
 * prediction structure, and neither it nor VP9 has a consecutive-B-
 * frame knob (on a low_latency session, lookahead 0 / bframes 0 is
 * vacuous and accepted).
 *
 * The recording profile (low_latency=0) is memory-bounded by default:
 * the software engines hold rc-lookahead at 10 frames (x264) and cap
 * their frame threads by a frame-pool budget, because a 4K x264
 * `medium` session otherwise allocates ~3 GB of frame buffers (40-frame
 * lookahead plus auto threads = 24 frame threads on a 16-core
 * machine). x265 starts from its own automatic frame-thread count
 * capped by the same budget, and SVT-AV1 gets at most 4 logical
 * processors. A tuning call overrides those defaults per session.
 *
 * low_latency=1 sessions keep their contract (no B-frames, one packet
 * per submitted picture, dts == pts): asking for lookahead > 0 or
 * bframes > 0 is refused with UCODEC_ERR_INVALID_ARG (the zerolatency
 * tune already disables both). So is threads > 1 on x265: x265 frame
 * threads pipeline pictures, so that budget would hold the current
 * picture back. x264 (sliced threads under zerolatency), SVT-AV1 and
 * libvpx stay latency-free at any count.
 *
 * The call must happen before the first picture is submitted: a preset,
 * lookahead or vbv_ms change rebuilds the library configuration, which
 * is only lossless while nothing has been coded. Afterwards INVALID_ARG,
 * nothing changes. Out-of-range values and presets the engine does not
 * know are INVALID_ARG. The tuning is implemented by the direct software
 * engines (x264, x265, SVT-AV1, libvpx VP9); hardware sessions answer
 * UCODEC_ERR_UNSUPPORTED and apply nothing, as does a request for a
 * knob the engine lacks. Accepted values are kept in the session and
 * carried into a P1-3 software rebuild. Session APIs are single-
 * threaded: do not call this concurrently with encode/destroy. */
enum {
    UCODEC_SW_TUNING_PRESET = 1u << 0,
    UCODEC_SW_TUNING_THREADS = 1u << 1,
    UCODEC_SW_TUNING_LOOKAHEAD = 1u << 2,
    UCODEC_SW_TUNING_BFRAMES = 1u << 3,
    UCODEC_SW_TUNING_VBV = 1u << 4
};

typedef struct {
    uint32_t fields; /* UCODEC_SW_TUNING_* bitmask */
    const char* preset;
    int threads;
    int lookahead;
    int bframes;
    int vbv_ms; /* rate-control VBV buffer duration in ms, 1..10000 */
} ucodec_sw_tuning;

UCODEC_API ucodec_status ucodec_encoder_set_sw_tuning(ucodec_encoder* enc,
                                           const ucodec_sw_tuning* tuning);

UCODEC_API ucodec_path ucodec_encoder_get_path(ucodec_encoder* enc);

/* Why the session runs on its current path ("hw-ok" / "vaapi-trial-encode-
 * failed: ..." / "forced-sw" ...). Valid until next call on this handle. */
UCODEC_API const char* ucodec_encoder_get_path_reason(ucodec_encoder* enc);

UCODEC_API void ucodec_encoder_destroy(ucodec_encoder* enc);

/* ------------------------------------------------------------------ */
/* Decoder                                                             */
/* ------------------------------------------------------------------ */

typedef struct ucodec_decoder ucodec_decoder;

typedef struct {
    const char* codec;               /* see ucodec_enc_config.codec      */
    int prefer_hw;
    int allow_sw_fallback;
    int max_consecutive_errors;      /* >0: after N consecutive corrupt
                                        packets, switch path / report.
                                        0 => default 32. S7 addition:
                                        a session failing >= 24 of its
                                        last 32 decodes switches too, even
                                        if intermittent OKs keep the
                                        consecutive count reset (latched
                                        hw sessions - see DESIGN 3.9). */
    ucodec_output output;            /* RAM, or DMABUF (hardware paths:
                                        VAAPI and NVDEC deliver dma-buf;
                                        software decoders are RAM-only).
                                        Any other value is INVALID_ARG. */
    int packet_format;               /* UCODEC_PKTS_* (0.1.4); 0 default */
    /* avcC/hvcC blob, required with UCODEC_PKTS_LENGTH_PREFIXED for
     * h264/hevc (parameter sets must live somewhere); ignored in the
     * default mode; optional for vp8/vp9/av1 (av1C may be passed, current
     * versions do not consume it - the stream carries what decoders
     * need). Copied at create: caller memory may die right after. */
    const uint8_t* extradata;
    int extradata_size;              /* > 0 together with extradata */
    /* Per-session VAAPI render node (P1-10, additive); same semantics as
     * ucodec_enc_config.render_node. Auto when NULL/"". NVDEC sessions
     * ignore it. */
    const char* render_node;
} ucodec_dec_config;

UCODEC_API ucodec_status ucodec_decoder_create(
    const ucodec_dec_config* config, ucodec_decoder** out);

/* Feed one Annex-B packet (one access unit). Truncated/corrupt input is
 * tolerated: errors are counted, at the threshold the decoder either
 * falls back (allow_sw_fallback) or starts returning UCODEC_ERR_HW/SW_FAILED.
 * A stream-shape UCODEC_ERR_UNSUPPORTED before any frame was delivered
 * continues the codec's engine chain: the same packet is retried on the
 * next eligible engine and get_path()/get_path_reason() reflect the
 * switch (P1-4; mid-stream refusals stay permanent).
 * Frames are delivered via the RAM or DMABUF callback set below. */
UCODEC_API ucodec_status ucodec_decoder_decode(ucodec_decoder* dec,
                                               const uint8_t* data,
                                               int size, int64_t pts);

/* Flush the decoder (end of stream): drains remaining frames. */
UCODEC_API ucodec_status ucodec_decoder_flush(ucodec_decoder* dec);

/* RAM output callback. Frame buffers are valid only during the callback.
 * Used when output == UCODEC_OUTPUT_RAM. */
UCODEC_API void ucodec_decoder_set_ram_cb(
    ucodec_decoder* dec,
    void (*on_frame)(const ucodec_frame* frame, void* user), void* user);

/* DMABUF output callback (output == UCODEC_OUTPUT_DMABUF, VAAPI sessions).
 * fd and plane layout stay alive until the callback returns. Sessions on
 * other paths never invoke it. */
UCODEC_API void ucodec_decoder_set_dmabuf_cb(
    ucodec_decoder* dec,
    void (*on_frame)(const ucodec_dmabuf_frame* frame, void* user), void* user);

UCODEC_API ucodec_path ucodec_decoder_get_path(ucodec_decoder* dec);
UCODEC_API const char* ucodec_decoder_get_path_reason(ucodec_decoder* dec);

/* Report the colour description of the decoded stream (P1-6, additive).
 * The description is parsed from the elementary bitstream by the public
 * layer, so the answer is engine-independent (it survives P1-3 rebuilds
 * and P1-4 chain continuation) and reflects the most recent parameter
 * sets / sequence header seen:
 *   - h264/hevc: SPS VUI (video_signal_type + colour_description) and
 *     the HDR10 mastering-display/CLL SEI messages;
 *   - vp9: colour_config of the latest key/intra-only frame;
 *   - av1: sequence header colour_config and HDR_CLL/HDR_MDCV metadata
 *     OBUs.
 * UCODEC_ERR_UNSUPPORTED until the first parameter set / sequence
 * header has been fed (or for a codec whose header parser cannot see
 * the description). OK fills *out; fields that the stream marks
 * "unspecified" keep the H.273 value 2 and the HDR groups stay cleared.
 * Fails INVALID_ARG for NULL/destroyed handles or a NULL out pointer. */
UCODEC_API ucodec_status ucodec_decoder_get_color_info(ucodec_decoder* dec,
                                            ucodec_color_info* out);

/* Bound the decoder's thread usage for this session (P1-7, additive).
 * `threads` is an upper bound on the worker threads the software
 * engine spawns (engines keep a few bookkeeping threads of their own):
 *   0  keep the engine default - libde265: min(cpu, 4) worker threads
 *      (P1-7; it used to decode in the calling thread); dav1d and
 *      libvpx: one thread per logical CPU. The UCODEC_DEC_THREADS
 *      process override still applies to libde265 sessions that say
 *      nothing here.
 *   1  single-threaded - the picture is decoded inside the call that
 *      fed it, nothing is buffered behind worker threads (the lowest-
 *      latency shape),
 *   n  at most n threads; an engine that cannot use that many applies
 *      its own ceiling (libde265 starts at most 32 workers) rather than
 *      refusing. 256 is the widest engine ceiling (dav1d).
 * The thread count never changes the decoded pictures: every count
 * yields the same frames, pixel for pixel, on every supported engine.
 *
 * The budget belongs to the session's active engine: a hardware
 * session answers UNSUPPORTED and keeps nothing, so a session that only
 * later falls back to software runs the software engine's default. Use
 * prefer_hw=0 when the budget matters (lowest-latency software decode).
 *
 * Implemented by the software decoders that own a thread knob:
 * libde265 (worker threads), dav1d (its n_threads; frame threads
 * buffer up to a few pictures, so 1 is the latency-free choice) and
 * libvpx VP9 (tile threads, no added latency). Hardware sessions
 * (VAAPI / NVDEC) and OpenH264 have no decoder thread knob here and
 * answer UCODEC_ERR_UNSUPPORTED; nothing changes on that session.
 *
 * The call must happen before the first packet is fed: engines open
 * their thread pools when they start, so the session's engine is
 * rebuilt with the new budget, which is lossless only while nothing
 * was decoded. Afterwards UCODEC_ERR_INVALID_ARG. INVALID_ARG also for
 * NULL/destroyed handles or a value outside 0..256. Session APIs are
 * single-threaded: do not call this concurrently with decode/destroy. */
UCODEC_API ucodec_status ucodec_decoder_set_threads(ucodec_decoder* dec,
                                                    int threads);

UCODEC_API void ucodec_decoder_destroy(ucodec_decoder* dec);

/* Utility: number of planes for a UCODEC_FMT_* (0 for unknown format). */
UCODEC_API int ucodec_format_plane_count(int ucodec_fmt);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* UCODEC_H */
