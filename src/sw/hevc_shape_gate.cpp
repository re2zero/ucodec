// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC stream-shape gate. See hevc_shape_gate.h; the logic is the
 * libde265 engine's original in-file gate, moved out so the fuzz target
 * exercises the same code. */
#include "hevc_shape_gate.h"

#include "parse/bitreader.h"

#include <algorithm>

namespace ucodec {

namespace {

const char* chroma_name(int idc) {
    switch (idc) {
    case 0:
        return "4:0:0";
    case 1:
        return "4:2:0";
    case 2:
        return "4:2:2";
    case 3:
        return "4:4:4";
    default:
        return "unknown";
    }
}

} // namespace

bool hevc_param_set_parse(parse::HevcParamSets* ps, const uint8_t* data,
                          int size) {
    if (!data || size < 3) return false;
    const int type = (data[0] >> 1) & 0x3f;
    if (type != parse::HEVC_NAL_VPS && type != parse::HEVC_NAL_SPS &&
        type != parse::HEVC_NAL_PPS) {
        return false;
    }
    std::vector<uint8_t> scratch;
    const uint8_t* rbsp = parse::unescape_rbsp(data + 2, size - 2, &scratch);
    const int rbsp_size = rbsp == scratch.data()
                              ? static_cast<int>(scratch.size())
                              : size - 2;
    parse::BitReader rb(rbsp, rbsp_size);
    if (type == parse::HEVC_NAL_VPS) return ps->put_vps(&rb);
    if (type == parse::HEVC_NAL_SPS) return ps->put_sps(&rb);
    return ps->put_pps(&rb);
}

bool hevc_sps_supported(const parse::HevcSps& sps, std::string* why) {
    if (sps.chroma_format_idc != 1 || sps.separate_colour_plane_flag) {
        if (why) {
            *why = std::string("libde265 direct: chroma ") +
                   chroma_name(sps.chroma_format_idc) +
                   " outside the 4:2:0 output contract";
        }
        return false;
    }
    if ((sps.bit_depth != 8 && sps.bit_depth != 10) ||
        (sps.bit_depth_chroma != 8 && sps.bit_depth_chroma != 10) ||
        sps.bit_depth != sps.bit_depth_chroma) {
        if (why) {
            *why = "libde265 direct: bit depth " +
                   std::to_string(sps.bit_depth) + "/" +
                   std::to_string(sps.bit_depth_chroma) +
                   " outside the 8/10-bit output contract";
        }
        return false;
    }
    return true;
}

bool hevc_extradata_supported(const std::vector<uint8_t>& xd,
                              parse::HevcParamSets* ps, std::string* why) {
    if (xd.size() < 2) return true;
    if (xd.size() >= 3 && xd[0] == 0 && xd[1] == 0 &&
        (xd[2] == 1 ||
         (xd.size() >= 4 && xd[2] == 0 && xd[3] == 1))) {
        /* Annex-B extradata: same NAL walk as the packet path. */
        std::vector<parse::RawNal> nals;
        if (!parse::split_annexb(xd.data(), static_cast<int>(xd.size()),
                                 &nals)) {
            return true;
        }
        for (const parse::RawNal& nal : nals)
            hevc_param_set_parse(ps, nal.data, nal.size);
    } else if (xd[0] == 1 && xd.size() >= 23) {
        /* ISO/IEC 14496-15 hvcC: 22 header bytes, then arrays. */
        int pos = 22;
        const int arrays = xd[static_cast<size_t>(pos++)];
        for (int a = 0; a < arrays; ++a) {
            if (pos + 3 > static_cast<int>(xd.size())) return true;
            const int type = xd[static_cast<size_t>(pos++)] & 0x3f;
            const int cnt = (xd[static_cast<size_t>(pos)] << 8) |
                            xd[static_cast<size_t>(pos + 1)];
            pos += 2;
            for (int j = 0; j < cnt; ++j) {
                if (pos + 2 > static_cast<int>(xd.size())) return true;
                const int len = (xd[static_cast<size_t>(pos)] << 8) |
                                xd[static_cast<size_t>(pos + 1)];
                pos += 2;
                if (len <= 0 || pos + len > static_cast<int>(xd.size()))
                    return true;
                if (type == parse::HEVC_NAL_VPS ||
                    type == parse::HEVC_NAL_SPS ||
                    type == parse::HEVC_NAL_PPS) {
                    hevc_param_set_parse(ps, xd.data() + pos, len);
                }
                pos += len;
            }
        }
    } else {
        return true; /* not hvcC / Annex-B: first VCL decides */
    }

    bool have_sps = false;
    bool any_supported = false;
    std::string rejected;
    for (int id = 0; id < parse::kHevcMaxSpsCount; ++id) {
        const parse::HevcSps* sps = ps->sps(id);
        if (!sps) continue;
        have_sps = true;
        std::string detail;
        if (hevc_sps_supported(*sps, &detail)) {
            any_supported = true;
        } else if (rejected.empty()) {
            rejected = detail;
        }
    }
    if (!have_sps || any_supported) return true;
    if (why) *why = rejected;
    return false;
}

} // namespace ucodec
