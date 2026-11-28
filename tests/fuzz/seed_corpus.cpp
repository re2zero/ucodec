// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* P2-2 seed-corpus generator for the libFuzzer targets.
 *
 * Usage: uc-fuzz-seedgen <outdir> [conformance-dir...]
 *
 * The deterministic seeds come from the in-repo corpus generator (x264 /
 * x265 / libvpx APIs): a tiny keyframe-only stream per codec, converted
 * into the shapes each harness consumes (avcC + length-prefixed sample
 * for Mp4ToAnnexb, Annex-B for the parameter-set harnesses, a raw VP9
 * keyframe). A few xorshift bytes per target cover the "random corpus"
 * branch, and optional conformance directories contribute elementary
 * .264/.h264/.265/.hevc/.ivf files (capped at 1 MiB each).
 *
 * The generator writes the corpus before the ctest smoke entries run
 * (FIXTURES_SETUP in tests/fuzz/CMakeLists.txt). */
#include "corpus_gen.h"

#include "parse/bitreader.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

bool read_file(const fs::path& path, std::vector<uint8_t>* out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0) {
        std::fclose(f);
        return false;
    }
    out->resize(static_cast<size_t>(n));
    const bool ok = std::fread(out->data(), 1, out->size(), f) ==
                    out->size();
    std::fclose(f);
    return ok;
}

bool write_file(const fs::path& path, const uint8_t* data, size_t size) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data, 1, size, f) == size;
    std::fclose(f);
    return ok;
}

bool write_file(const fs::path& path, const std::vector<uint8_t>& v) {
    return write_file(path, v.data(), v.size());
}

/* avcC from the SPS/PPS NALs of an Annex-B stream (ISO/IEC 14496-15:
 * version 1, profile/compat/level, lengthSizeMinusOne=3, one SPS, one
 * PPS). Returns false when the stream carries no SPS/PPS pair. */
bool make_avcc(const std::vector<uint8_t>& annexb, std::vector<uint8_t>* out) {
    std::vector<ucodec::parse::RawNal> nals;
    if (!ucodec::parse::split_annexb(annexb.data(),
                                     static_cast<int>(annexb.size()),
                                     &nals)) {
        return false;
    }
    const ucodec::parse::RawNal* sps = nullptr;
    const ucodec::parse::RawNal* pps = nullptr;
    for (const auto& n : nals) {
        if (n.type == 7 && !sps && n.size >= 4) sps = &n;
        if (n.type == 8 && !pps) pps = &n;
    }
    if (!sps || !pps) return false;
    out->clear();
    out->push_back(1); /* configurationVersion */
    out->push_back(sps->data[1]);
    out->push_back(sps->data[2]);
    out->push_back(sps->data[3]);
    out->push_back(0xff); /* lengthSizeMinusOne = 3 */
    out->push_back(0xe1); /* one SPS */
    out->push_back(static_cast<uint8_t>(sps->size >> 8));
    out->push_back(static_cast<uint8_t>(sps->size));
    out->insert(out->end(), sps->data, sps->data + sps->size);
    out->push_back(1); /* one PPS */
    out->push_back(static_cast<uint8_t>(pps->size >> 8));
    out->push_back(static_cast<uint8_t>(pps->size));
    out->insert(out->end(), pps->data, pps->data + pps->size);
    return true;
}

/* First IDR of an Annex-B h264 stream, length-prefixed (4-byte BE). */
bool first_idr_sample(const std::vector<uint8_t>& annexb,
                      std::vector<uint8_t>* out) {
    std::vector<ucodec::parse::RawNal> nals;
    if (!ucodec::parse::split_annexb(annexb.data(),
                                     static_cast<int>(annexb.size()),
                                     &nals)) {
        return false;
    }
    for (const auto& n : nals) {
        if (n.type != 5 || n.size <= 0) continue;
        out->clear();
        out->push_back(static_cast<uint8_t>(n.size >> 24));
        out->push_back(static_cast<uint8_t>(n.size >> 16));
        out->push_back(static_cast<uint8_t>(n.size >> 8));
        out->push_back(static_cast<uint8_t>(n.size));
        out->insert(out->end(), n.data, n.data + n.size);
        return true;
    }
    return false;
}

/* Mp4ToAnnexb harness input: [u8 xd_size][extradata][sample]. */
bool write_mp4_seed(const fs::path& path, const std::vector<uint8_t>& xd,
                    const std::vector<uint8_t>& sample) {
    if (xd.size() > 255) return false;
    std::vector<uint8_t> blob;
    blob.push_back(static_cast<uint8_t>(xd.size()));
    blob.insert(blob.end(), xd.begin(), xd.end());
    blob.insert(blob.end(), sample.begin(), sample.end());
    return write_file(path, blob);
}

/* First frame payload of an IVF file (32-byte header, LE32 size blocks). */
bool first_ivf_frame(const std::vector<uint8_t>& ivf,
                     std::vector<uint8_t>* out) {
    if (ivf.size() < 32 || std::memcmp(ivf.data(), "DKIF", 4) != 0)
        return false;
    if (ivf.size() < 36) return false;
    const uint8_t* p = ivf.data() + 32;
    const uint32_t n = static_cast<uint32_t>(p[0]) |
                       (static_cast<uint32_t>(p[1]) << 8) |
                       (static_cast<uint32_t>(p[2]) << 16) |
                       (static_cast<uint32_t>(p[3]) << 24);
    if (n == 0 || 36 + n > ivf.size()) return false;
    out->assign(ivf.begin() + 36, ivf.begin() + 36 + n);
    return true;
}

uint32_t xorshift(uint32_t* s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

void write_random_seeds(const fs::path& dir, const char* tag, uint32_t seed) {
    for (int i = 0; i < 3; ++i) {
        const size_t n = 64 + (i * 97) + (seed % 61);
        std::vector<uint8_t> v(n);
        uint32_t s = seed + static_cast<uint32_t>(i) * 0x9e3779b9u;
        for (size_t k = 0; k < n; ++k)
            v[k] = static_cast<uint8_t>(xorshift(&s));
        char name[64];
        std::snprintf(name, sizeof(name), "random_%s_%d", tag, i);
        write_file(dir / name, v);
    }
}

/* Optional conformance dirs: elementary streams only (a demuxer is out
 * of scope here). The extension decides the harness bucket. */
void copy_conformance(const fs::path& corpus, const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    for (fs::recursive_directory_iterator it(dir, ec), end; it != end;
         it.increment(ec)) {
        if (ec || !it->is_regular_file(ec)) continue;
        const auto size = it->file_size(ec);
        if (ec || size == 0 || size > (1u << 20)) continue;
        const std::string ext = it->path().extension().string();
        const char* bucket = nullptr;
        if (ext == ".264" || ext == ".h264" || ext == ".avc")
            bucket = "h264_ps";
        else if (ext == ".265" || ext == ".hevc" || ext == ".h265")
            bucket = "hevc_ps";
        else if (ext == ".ivf")
            bucket = "vp9_header";
        if (!bucket) continue;
        std::vector<uint8_t> data;
        if (!read_file(it->path(), &data)) continue;
        char name[96];
        std::snprintf(name, sizeof(name), "conf_%08x_%s",
                      static_cast<unsigned>(std::hash<std::string>{}(
                          it->path().string()) & 0xffffffffu),
                      it->path().filename().c_str());
        write_file(corpus / bucket / name, data);
        if (std::strcmp(bucket, "hevc_ps") == 0)
            write_file(corpus / "hevc_extradata" / name, data);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <outdir> [conformance-dir...]\n",
                     argv[0]);
        return 2;
    }
    const fs::path corpus = argv[1];
    const char* dirs[] = {"mp4toannexb", "h264_ps", "hevc_ps",
                          "vp9_header", "hevc_extradata"};
    for (const char* d : dirs) {
        std::error_code ec;
        fs::create_directories(corpus / d, ec);
        if (ec) {
            std::fprintf(stderr, "seedgen: cannot create %s\n",
                         (corpus / d).c_str());
            return 1;
        }
    }

    /* Encode the source streams in a scratch dir under the corpus root
     * (never /tmp: the artifacts belong to this build tree), then remove
     * it; the corpus files are self-contained. */
    std::string tmpl = (corpus / "seedgen-XXXXXX").string();
    std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
    tmpl_buf.push_back('\0');
    const char* tmp = ::mkdtemp(tmpl_buf.data());
    if (!tmp) {
        std::fprintf(stderr, "seedgen: mkdtemp failed\n");
        return 1;
    }
    const fs::path scratch(tmp);
    const fs::path h264 = scratch / "h264.264";
    const fs::path hevc = scratch / "hevc.hevc";
    const fs::path vp9 = scratch / "vp9.ivf";

    bool ok = ucodec_corpus::encode_x264(
        h264.string(), 64, 64, 4, "keyint=1:bframes=0:scenecut=0");
    ok = ok && ucodec_corpus::encode_x265(
                   hevc.string(), 64, 64, 4, "keyint=1:bframes=0");
    ok = ok && ucodec_corpus::encode_vp9_ivf(vp9.string(), 64, 64, 4, "");
    if (!ok) {
        std::fprintf(stderr, "seedgen: encoder corpus failed\n");
        fs::remove_all(scratch);
        return 1;
    }

    std::vector<uint8_t> h264_buf, hevc_buf, vp9_buf;
    ok = read_file(h264, &h264_buf) && read_file(hevc, &hevc_buf) &&
         read_file(vp9, &vp9_buf);
    if (!ok) {
        std::fprintf(stderr, "seedgen: cannot read encoder output\n");
        fs::remove_all(scratch);
        return 1;
    }

    std::vector<uint8_t> avcc, sample;
    if (!make_avcc(h264_buf, &avcc) || !first_idr_sample(h264_buf, &sample)) {
        std::fprintf(stderr, "seedgen: avcC/sample extraction failed\n");
        fs::remove_all(scratch);
        return 1;
    }
    write_mp4_seed(corpus / "mp4toannexb" / "h264_avcc_idr", avcc, sample);
    /* hevc/annex-b extradata exercises the pass-through branch; the
     * sample stays Annex-B (pass-through copies it). */
    write_mp4_seed(corpus / "mp4toannexb" / "hevc_annexb", hevc_buf,
                   hevc_buf);
    write_mp4_seed(corpus / "mp4toannexb" / "empty_extradata", {},
                   h264_buf);

    write_file(corpus / "h264_ps" / "x264_keyint1", h264_buf);
    write_file(corpus / "hevc_ps" / "x265_keyint1", hevc_buf);
    write_file(corpus / "hevc_extradata" / "x265_keyint1_annexb", hevc_buf);
    std::vector<uint8_t> vp9_frame;
    if (first_ivf_frame(vp9_buf, &vp9_frame))
        write_file(corpus / "vp9_header" / "keyframe", vp9_frame);

    write_random_seeds(corpus / "mp4toannexb", "mp4", 0x12345678u);
    write_random_seeds(corpus / "h264_ps", "h264", 0x23456789u);
    write_random_seeds(corpus / "hevc_ps", "hevc", 0x3456789au);
    write_random_seeds(corpus / "vp9_header", "vp9", 0x456789abu);
    write_random_seeds(corpus / "hevc_extradata", "xd", 0x56789abcu);

    for (int i = 2; i < argc; ++i) copy_conformance(corpus, argv[i]);

    fs::remove_all(scratch);
    std::printf("seedgen: corpus written to %s\n", corpus.c_str());
    return 0;
}
