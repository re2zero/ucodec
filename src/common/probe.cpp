// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "probe.h"

#include "../decode/decoder_impl.h"
#include "../encode/encoder_impl.h"
#include "codec_table.h"
#include "probe_cuda.h"
#include "uc_log.h"

extern "C" {
#include <va/va.h>
#include <va/va_drm.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

namespace ucodec {

namespace {

/* Env helpers: read once per process so tests can rely on stability. */
bool env_flag(const char* name) {
    const char* v = ::getenv(name);
    return v && *v && std::strcmp(v, "0") != 0;
}

std::string env_str(const char* name) {
    const char* v = ::getenv(name);
    return v ? std::string(v) : std::string();
}

/* Enumerate /dev/dri/renderD*, numerically sorted. */
std::vector<std::string> enumerate_render_nodes() {
    std::vector<std::string> nodes;
    DIR* dir = ::opendir("/dev/dri");
    if (!dir) return nodes;
    while (struct dirent* de = ::readdir(dir)) {
        std::string name(de->d_name);
        if (name.compare(0, 7, "renderD") == 0) {
            char* end = nullptr;
            long n = std::strtol(name.c_str() + 7, &end, 10);
            if (end && *end == '\0' && n >= 0)
                nodes.push_back("/dev/dri/" + name);
        }
    }
    ::closedir(dir);
    std::sort(nodes.begin(), nodes.end()); /* renderD128 < renderD129 ... */
    return nodes;
}

/* vaInitialize on a node. Returns true and fills driver string. */
bool try_va_init(const std::string& node, std::string* driver) {
    int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ULOG_DEBUG("probe: open %s failed: %s", node.c_str(), std::strerror(errno));
        return false;
    }
    VADisplay va = vaGetDisplayDRM(fd);
    if (!va) {
        ULOG_DEBUG("probe: vaGetDisplayDRM(%s) returned NULL", node.c_str());
        ::close(fd);
        return false;
    }
    int major = 0, minor = 0;
    VAStatus st = vaInitialize(va, &major, &minor);
    if (st != VA_STATUS_SUCCESS) {
        ULOG_DEBUG("probe: vaInitialize(%s) failed: %d", node.c_str(), st);
        /* vaTerminate on a failed init is legal and frees the display +
         * driver contexts libva already allocated (verified with ASan on
         * libva 2.22: without it 880 bytes leak on every failed node) */
        vaTerminate(va);
        ::close(fd);
        return false;
    }
    const char* drv = vaQueryVendorString(va);
    driver->assign(drv ? drv : "");
    ULOG_INFO("probe: VAAPI up on %s (va %d.%d, driver: %s)", node.c_str(),
              major, minor, driver->c_str());
    vaTerminate(va);
    ::close(fd);
    return true;
}

/* ---- direct-engine trials ------------------------------------------
 * The probe measures the engines that will actually run, never a
 * libavcodec stand-in. Encode trials construct the direct VA encoder
 * for the codec; decode trials construct the direct VA decoder and
 * feed the row's embedded elementary stream. */

bool chain_has(const char* const* chain, const char* id) {
    for (const char* const* e = chain; e && *e; ++e)
        if (std::strcmp(*e, id) == 0) return true;
    return false;
}

bool trial_encode_direct(const char* codec, const char* node, int size) {
    EncConfig cfg;
    cfg.codec = codec;
    cfg.width = size;
    cfg.height = size;
    cfg.fps = 25;
    cfg.bitrate = 200000;
    cfg.low_latency = true;
    std::string why;
    std::unique_ptr<IEncoderImpl> enc =
        std::strcmp(codec, "h264") == 0
            ? create_vah264_encoder(cfg, node, &why, nullptr)
        : std::strcmp(codec, "hevc") == 0
            ? create_vahevc_encoder(cfg, node, &why, nullptr)
            : nullptr;
    if (!enc) {
        ULOG_INFO("probe: direct %s encoder create failed: %s", codec,
                  why.c_str());
        return false;
    }

    std::vector<uint8_t> y(static_cast<size_t>(size) * size, 0x80);
    std::vector<uint8_t> uv(static_cast<size_t>(size) * (size / 2), 0x80);
    ucodec_frame frame{};
    frame.data[0] = y.data();
    frame.data[1] = uv.data();
    frame.linesize[0] = size;
    frame.linesize[1] = size;
    frame.width = size;
    frame.height = size;
    frame.format = UCODEC_FMT_NV12;
    frame.pts = 0;

    int packets = 0;
    PacketCb cb = [](const uint8_t*, int, int64_t, int64_t, int, void* u) {
        ++*static_cast<int*>(u);
    };
    if (enc->encode_ram(&frame, cb, &packets) != UCODEC_OK) return false;
    enc->flush(cb, &packets);
    return packets > 0;
}

bool trial_decode_direct(const char* codec, const char* node,
                         const unsigned char* annexb, unsigned int len) {
    DecConfig cfg;
    cfg.codec = codec;
    cfg.output = UCODEC_OUTPUT_RAM;
    std::string why;
    std::unique_ptr<IDecoderImpl> dec =
        std::strcmp(codec, "h264") == 0
            ? create_vah264_decoder(cfg, node, &why)
        : std::strcmp(codec, "hevc") == 0
            ? create_vahevc_decoder(cfg, node, &why)
        : std::strcmp(codec, "vp9") == 0
            ? create_vavp9_decoder(cfg, node, &why)
            : nullptr;
    if (!dec) {
        ULOG_INFO("probe: direct %s decoder create failed: %s", codec,
                  why.c_str());
        return false;
    }
    int frames = 0;
    FrameCb cb;
    cb.ram = [](const ucodec_frame*, void* user) {
        ++*static_cast<int*>(user);
    };
    cb.user = &frames;
    dec->decode(annexb, static_cast<int>(len), 0, cb);
    dec->flush(cb);
    return frames > 0;
}

} // namespace

void run_hw_trials(const char* render_node, ucodec_codec_caps* caps, int count,
                   std::string* reason) {
    for (int i = 0; i < count && i < codec_table_size(); ++i) {
        const CodecDesc* d = &codec_table()[i];
        ucodec_codec_caps* c = &caps[i];

        /* Only codecs whose chain names the va encoder slot are tried:
         * the probe never invents a capability the chain will not use. */
        const bool enc_claimed = chain_has(d->enc_engines, "va");
        c->vaapi_enc =
            (enc_claimed &&
             trial_encode_direct(d->name, render_node, d->vaapi_trial_size))
                ? 1
                : 0;
        ULOG_INFO("probe: trial encode %s/va on %s: %s", d->name,
                  render_node,
                  enc_claimed ? (c->vaapi_enc ? "ok" : "fail")
                              : "not-claimed");
        if (reason)
            *reason += std::string("trial-enc-") + d->name + "=" +
                       (enc_claimed ? (c->vaapi_enc ? "ok" : "fail")
                                    : "not-claimed") + ";";

        const bool dec_claimed = chain_has(d->dec_engines, "va");
        const bool dec_ok =
            dec_claimed && d->trial_stream && d->trial_stream_len > 0 &&
            trial_decode_direct(d->name, render_node, d->trial_stream,
                                d->trial_stream_len);
        c->vaapi_dec = dec_ok ? 1 : 0;
        ULOG_INFO("probe: trial decode %s/va on %s: %s", d->name,
                  render_node,
                  dec_claimed ? (c->vaapi_dec ? "ok" : "fail")
                              : "not-claimed");
        if (reason)
            *reason += std::string("trial-dec-") + d->name + "=" +
                       (dec_claimed ? (c->vaapi_dec ? "ok" : "fail")
                                    : "not-claimed") + ";";
    }
}

const ProbeDetail& probe_cached() {
    static ProbeDetail detail;
    static std::once_flag once;
    std::call_once(once, [] {
        ProbeDetail& d = detail;
        d.pub.has_vaapi = 0;
        d.pub.has_nvenc = 0; /* S2 optional */
        d.pub.has_nvdec = 0;
        d.pub.render_node[0] = '\0';
        d.pub.va_driver[0] = '\0';
        /* Matrix skeleton: every codec row gets a named entry up front so
         * callers iterate without a has-hw precheck; bits stay 0 until a
         * trial (or a stub build) leaves them at "not verified". */
        d.pub.n_codec_caps = codec_table_size();
        for (int i = 0; i < d.pub.n_codec_caps; ++i)
            std::snprintf(d.pub.codec_caps[i].codec,
                          sizeof(d.pub.codec_caps[i].codec), "%s",
                          codec_table()[i].name);

        d.forced_no_hw = env_flag("UCODEC_FORCE_NO_HW");
        d.forced_hw_fail = env_flag("UCODEC_FORCE_HW_FAIL");

        if (d.forced_no_hw) {
            d.reason = "forced-no-hw (UCODEC_FORCE_NO_HW)";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }

        if (d.forced_hw_fail) {
            /* Simulate: render node present, vaInitialize ok, but every
             * trial encode/decode fails (broken driver). Machine-
             * independent so the three-state fallback tests run
             * everywhere. */
            std::string node = env_str("UCODEC_RENDER_NODE");
            if (node.empty()) node = "/dev/dri/renderD128";
            std::snprintf(d.pub.render_node, sizeof(d.pub.render_node), "%s",
                          node.c_str());
            d.pub.has_vaapi = 1;
            d.reason = "forced-hw-fail (UCODEC_FORCE_HW_FAIL)";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }

        /* Node selection: env override first, then enumeration. Every
         * VAAPI-capable node keeps its own trial matrix (P1-10); the
         * process-wide result below stays the automatic choice (first
         * VAAPI-capable node), sessions resolve per codec. */
        std::vector<std::string> nodes;
        std::string override_node = env_str("UCODEC_RENDER_NODE");
        if (!override_node.empty()) {
            if (override_node == "none") {
                d.reason = "no render node (UCODEC_RENDER_NODE=none)";
                ULOG_INFO("probe: %s", d.reason.c_str());
                return;
            }
            nodes.push_back(override_node);
        } else {
            nodes = enumerate_render_nodes();
        }
        if (nodes.empty()) {
            d.reason = "no /dev/dri/renderD* present";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }

        const int ncodec = codec_table_size();
        for (const auto& node : nodes) {
            NodeCaps nc;
            nc.node = node;
            nc.caps.resize(static_cast<size_t>(ncodec));
            std::string driver;
            if (!try_va_init(node, &driver)) {
                d.reason += "vaInitialize(" + node + ")=fail;";
                d.nodes.push_back(std::move(nc));
                continue;
            }
            nc.vaapi = true;
            nc.driver = driver;
            d.reason += "vaapi-up(" + node + ");";
            run_hw_trials(node.c_str(), nc.caps.data(), ncodec, &d.reason);
            d.nodes.push_back(std::move(nc));
        }

        /* Public/default node: first node with working VAAPI (historic
         * rule). probe_for_session() overrides this per codec. */
        for (const NodeCaps& nc : d.nodes) {
            if (!nc.vaapi) continue;
            std::snprintf(d.pub.render_node, sizeof(d.pub.render_node), "%s",
                          nc.node.c_str());
            std::snprintf(d.pub.va_driver, sizeof(d.pub.va_driver), "%s",
                          nc.driver.c_str());
            d.pub.has_vaapi = 1;
            for (int i = 0; i < ncodec; ++i) {
                d.pub.codec_caps[i].vaapi_enc = nc.caps[i].vaapi_enc;
                d.pub.codec_caps[i].vaapi_dec = nc.caps[i].vaapi_dec;
            }
            break;
        }

        /* CUDA trials run regardless of the VAAPI outcome: NVIDIA-only
         * machines expose /dev/dri/renderD* yet have no VAAPI driver,
         * and an NVIDIA NVENC build must still find its device. Skipped
         * by the forced-no-hw / forced-hw-fail / node=none paths above
         * (those early returns model "no GPU" / "all hw broken"). */
        run_cuda_trials(&d.pub, &d.reason);

        if (!d.pub.has_vaapi) {
            d.reason += "no VAAPI-capable render node";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }
    });
    return detail;
}

namespace {

int codec_index(const std::string& codec) {
    for (int i = 0; i < codec_table_size(); ++i)
        if (codec == codec_table()[i].name) return i;
    return -1;
}

int node_trial_bit(const NodeCaps& nc, int codec_row, bool encode) {
    if (!nc.vaapi || codec_row < 0 ||
        static_cast<size_t>(codec_row) >= nc.caps.size())
        return 0;
    return encode ? nc.caps[codec_row].vaapi_enc : nc.caps[codec_row].vaapi_dec;
}

} // namespace

NodeChoice choose_va_node(const std::vector<NodeCaps>& nodes,
                          const std::string& codec, bool encode,
                          const char* requested) {
    const int row = codec_index(codec);
    if (!requested || !*requested) {
        /* Automatic: a node that proved this codec's trial first, then
         * the historic first VAAPI-capable node (create may still fail
         * and the chain moves on). */
        for (size_t i = 0; i < nodes.size(); ++i)
            if (node_trial_bit(nodes[i], row, encode))
                return {NodePick::Ok, static_cast<int>(i), ""};
        for (size_t i = 0; i < nodes.size(); ++i)
            if (nodes[i].vaapi)
                return {NodePick::Ok, static_cast<int>(i), ""};
        NodeChoice c;
        c.pick = NodePick::Absent;
        c.reason = "no VAAPI-capable render node";
        return c;
    }

    int idx = -1;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].node == requested) {
            idx = static_cast<int>(i);
            break;
        }
    }
    /* An explicit node is a pin, not a hint: never substitute another
     * GPU silently. Every refusal names the requested path. */
    std::string path(requested);
    if (idx < 0) {
        NodeChoice c;
        c.pick = NodePick::Absent;
        c.reason = "render-node(" + path + ") not enumerated";
        return c;
    }
    if (!nodes[idx].vaapi) {
        NodeChoice c;
        c.pick = NodePick::Absent;
        c.index = idx;
        c.reason = "render-node(" + path + ") vaInitialize failed";
        return c;
    }
    if (!node_trial_bit(nodes[idx], row, encode)) {
        NodeChoice c;
        c.pick = NodePick::CodecUnsupported;
        c.index = idx;
        c.reason = "render-node(" + path + ") no VAAPI " + codec +
                   (encode ? " encode" : " decode") + " (trial)";
        return c;
    }
    return {NodePick::Ok, idx, ""};
}

ProbeDetail probe_for_session(const char* requested, const std::string& codec,
                              bool encode) {
    const ProbeDetail& base = probe_cached();
    ProbeDetail view = base;
    view.nodes.clear();
    /* Forced simulations answer for the whole process; an explicit node
     * must not escape them. */
    if (view.forced_no_hw || view.forced_hw_fail) return view;

    const bool explicit_node = requested && *requested;
    const NodeChoice c = choose_va_node(base.nodes, codec, encode, requested);
    if (c.index < 0) {
        if (explicit_node) {
            view.session_node_rejected = true;
            view.session_node_reason = c.reason;
            view.reason += c.reason + ";";
        }
        return view;
    }

    const NodeCaps& nc = base.nodes[c.index];
    if (explicit_node) {
        std::snprintf(view.pub.render_node, sizeof(view.pub.render_node), "%s",
                      requested);
        if (nc.driver.empty()) view.pub.va_driver[0] = '\0';
    }
    if (nc.vaapi) {
        view.pub.has_vaapi = 1;
        std::snprintf(view.pub.va_driver, sizeof(view.pub.va_driver), "%s",
                      nc.driver.c_str());
        for (int i = 0; i < codec_table_size() &&
                        static_cast<size_t>(i) < nc.caps.size(); ++i) {
            view.pub.codec_caps[i].vaapi_enc = nc.caps[i].vaapi_enc;
            view.pub.codec_caps[i].vaapi_dec = nc.caps[i].vaapi_dec;
        }
    }
    if (c.pick != NodePick::Ok) {
        view.session_node_rejected = true;
        view.session_node_reason = c.reason;
        view.reason += c.reason + ";";
    }
    return view;
}

} // namespace ucodec

extern "C" ucodec_status ucodec_probe(ucodec_probe_result* out) {
    if (!out) return UCODEC_ERR_INVALID_ARG;
    const ucodec::ProbeDetail& d = ucodec::probe_cached();
    *out = d.pub; /* POD copy */
    return UCODEC_OK;
}

extern "C" ucodec_status ucodec_probe_nodes(ucodec_node_caps* out, int capacity,
                                            int* count) {
    if (!count || capacity < 0 || (capacity > 0 && !out))
        return UCODEC_ERR_INVALID_ARG;
    const ucodec::ProbeDetail& d = ucodec::probe_cached();
    const int total = static_cast<int>(d.nodes.size());
    *count = total;
    const int n = capacity < total ? capacity : total;
    for (int i = 0; i < n; ++i) {
        ucodec_node_caps& row = out[i];
        std::memset(&row, 0, sizeof(row));
        const ucodec::NodeCaps& nc = d.nodes[i];
        std::snprintf(row.node, sizeof(row.node), "%s", nc.node.c_str());
        std::snprintf(row.driver, sizeof(row.driver), "%s", nc.driver.c_str());
        row.vaapi = nc.vaapi ? 1 : 0;
        row.n_codec_caps = ucodec::codec_table_size();
        for (int j = 0; j < row.n_codec_caps; ++j) {
            std::snprintf(row.codec_caps[j].codec,
                          sizeof(row.codec_caps[j].codec), "%s",
                          ucodec::codec_table()[j].name);
            if (static_cast<size_t>(j) < nc.caps.size()) {
                row.codec_caps[j].vaapi_enc = nc.caps[j].vaapi_enc;
                row.codec_caps[j].vaapi_dec = nc.caps[j].vaapi_dec;
            }
        }
    }
    return UCODEC_OK;
}

extern "C" const char* ucodec_probe_last_reason(void) {
    /* probe_cached() is immutable after first call; the pointer stays
     * valid for the process lifetime. */
    return ucodec::probe_cached().reason.c_str();
}
