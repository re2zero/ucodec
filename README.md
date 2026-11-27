# ucodec

[简体中文](README.zh-CN.md) · English

A hardware-first, software-fallback **H.264/HEVC/VP9/AV1 codec library for Linux**.
Pure C++17 with a C11 public API, CMake build, deb packaging.

Current release: **0.3.2**. Repository state: `main` only (no other branches,
tags, or remotes).

## License

Dual-licensed under **MIT OR Apache-2.0** at your option for first-party code:

- [LICENSES/MIT.txt](LICENSES/MIT.txt)
- [LICENSES/Apache-2.0.txt](LICENSES/Apache-2.0.txt)

Every first-party source file carries an SPDX header; full license texts live
in the `LICENSES/` directory (REUSE style).

**Dependency reality (not legal advice):** the default build links x264/x265,
which are GPL-2+, so the combined binary is effectively GPL-2+. The planned
`UCODEC_ENABLE_GPL=OFF` build switch is **not implemented yet**; until it
lands, do not describe default binaries as MIT/Apache-only. See
[Compliance](#compliance-summary-engineering-view-not-legal-advice).

## Architecture

![architecture](docs/architecture.svg)

## Capability surface

| Application | Reuses | Not in the library |
|---|---|---|
| Remote desktop — controlled end | encoding (RAM / DMA-BUF input, low latency) | ACK backpressure, QoS, networking |
| Remote desktop — controller end | decoding + EGL rendering | same |
| Screen recorder | encoding (continuous, B-frames) | muxing, UI, resolution negotiation |
| Player / media app | decoding + EGL render subset | demuxing, clock, seek, A/V sync |

The fallback chain is explicit and always reported:
`ucodec_probe` verifies capabilities once per process (per DRM node
`vaInitialize` + trial encode/decode), sessions walk each codec's ordered
chain (VA-API → NVENC → SW where offered) with every hop recorded in
`get_path_reason()` — no silent degradation. `ucodec_probe_nodes()`
exposes every node's own codec trial matrix, and
`ucodec_enc_config.render_node` / `ucodec_dec_config.render_node` pin a
session to one VAAPI node (empty = automatic best node for that codec;
an explicit unusable node is reported, never silently replaced).

### Current codec matrix

| Codec | Encode | Decode |
|---|---|---|
| H.264 | VAAPI 8-bit, NVENC 8-bit, x264 8-bit | VAAPI 8-bit progressive, NVDEC 8/10-bit, OpenH264 8-bit |
| HEVC | VAAPI Main/Main10 8/10-bit, NVENC 8/10-bit, x265 8/10-bit | VAAPI Main/Main10 8/10-bit, NVDEC 8/10-bit, libde265 8/10-bit |
| VP9 | libvpx Profile0/2 8/10-bit (no NVENC VP9 encode) | VAAPI P0 8-bit / P2 10-bit, NVDEC 8/10-bit, libvpx 8/10-bit |
| AV1 | NVENC 8/10-bit, SVT-AV1 8/10-bit | NVDEC 8/10-bit, dav1d 8/10-bit |

Not supported: H.264 10-bit, 12-bit, 4:2:2/4:4:4,
interlaced, VP9 P1/P3, AV1 P1/P2, VA-API VP9/AV1 encode, VA-API AV1 decode.
10-bit encode is served by x265/SVT-AV1 (software), libvpx (VP9 Profile 2),
VAAPI (HEVC Main 10) and NVENC (HEVC Main 10 / AV1 where the driver has a
10-bit encoder); a driver without one answers UNSUPPORTED and the chain
continues.
Hardware-gated gaps are tracked in [docs/TECH-DEBT.md](docs/TECH-DEBT.md);
software/API gaps are listed in [docs/API.md](docs/API.md).

## Tech stack & portability

- Language: C++17 internals / C11 public headers
- Build: CMake, component install, two deb packaging paths (below)
- **No FFmpeg / libavcodec / libavformat / libavutil dependency.**
  Every chain slot is a direct engine:
  - VA-API VLD decode for H.264 / HEVC / VP9 and direct VA encode for
    H.264 / HEVC (`src/hw/va/`);
  - NVENC / NVDEC through the driver SDK, dlopened at runtime
    (optional build, `src/hw/nv/`);
  - upstream software engines: x264 / x265 encode, SVT-AV1 encode,
    OpenH264 / libde265 decode, libvpx VP9 encode+decode, dav1d AV1
    decode (`src/sw/`).
  The library links those codec libraries directly; only libva / libdrm /
  EGL / GLESv2 stay out of the public headers.
- Capabilities are claimed only where a direct engine exists. VA-API VP9 /
  AV1 encode and VA-API AV1 decode are not offered; the chain falls through
  to NVENC / software and the probe reports the capability as 0.
- libva / libdrm / EGL / GLESv2: runtime dynamic linking; nothing leaks
  into the public headers
- NVENC/NVDEC: optional build (`-DUCODEC_ENABLE_NVENC=ON`), drivers
  dlopened at runtime — no hard deb dependency, honest refusal on
  driver-less machines

## Compliance summary (engineering view, not legal advice)

| Area | Status |
|---|---|
| This library (first-party code) | MIT OR Apache-2.0 |
| Dependency licenses | libva / libdrm: MIT. libvpx / dav1d / OpenH264 / SVT-AV1: BSD-style. libde265: LGPL-3+. **x264 / x265 are GPL-2+; linking them directly makes the default combined binary effectively GPL-2+.** |
| GPL-free build | **Not available yet.** Planned `UCODEC_ENABLE_GPL=OFF` / `UCODEC_ENABLE_LGPL=OFF` switches; until they land, the default packages are not MIT/Apache-only. |
| Provenance | Parts of `src/parse/` are described in-source as FFmpeg n6.1 ports/verbatim tables; the SPDX headers currently say MIT OR Apache-2.0. A provenance/license audit is required before claiming a clean-room MIT/Apache relicensing. |
| Patent pools | H.264: moderate (single pool, ~$0.20/unit with the first 100k units/year free, core patents expiring). HEVC: **high** (three stacked pools, no free-content exemption — do FTO before commercial shipping). AV1: royalty-free pool (AOMedia). MP4 container: low (MPEG-4 Systems patents largely expired — and the library ships no muxer at all). |
| debs | every binary package ships `/usr/share/doc/<pkg>/copyright` |

## Build & verify

```bash
cmake -B build && cmake --build build -j
cd build && ctest        # 35 tests with GBM/EGL available; hardware legs SKIP honestly
```

Gates: default / NVENC+Werror / ASan builds (test count follows the build
shape); soak long-run stability (fd/RSS drift, double-gated); perf gate
1080p ≥ 60 FPS; ABI export surface (`abi_exports`); libFuzzer smoke for the
five parser targets (`-DUCODEC_BUILD_FUZZERS=ON`, clang; see
[docs/TESTING.md](docs/TESTING.md) §4.6). CI jobs live in
`.github/workflows/ci.yml` (hosted runners) and `hardware.yml`
(self-hosted `ucodec-hw` runner). On NVENC/NVDEC machines run GPU/soak
tests **serially**; `-jN` can trigger the known NVDEC init latch. See
[docs/TESTING.md](docs/TESTING.md).

## Packaging (debs)

Two paths, same payload:

1. Quick — CPackDeb:

   ```bash
   cd build && cpack
   # -> libucodec0 / libucodec-dev .debs
   ```

2. Standard — debhelper / dpkg:

   ```bash
   dpkg-buildpackage -us -uc -b
   # -> two .debs written next to the source tree
   ```

Packages: `libucodec0` (runtime: `libucodec.so`, the zero-copy
`libucodec-egl.so` helper and the `ucodec-probe` CLI) · `libucodec-dev`
(headers + CMake `find_package(ucodec)` config with imported targets +
`pkg-config` files). The EGL helper stays a separate `.so` — the core
library does not link EGL/GLESv2 — and ships in the same runtime package.
Plain C consumers can build with
`cc app.c $(pkg-config --cflags --libs ucodec)`; the shared libraries
export only the public C surface (hidden visibility + linker version
script).

Package names follow the SONAME major: current major is **0**, so the
runtime package is `libucodec0`. A future major bump is a deliberate
release decision and requires the corresponding Debian rename; this tree
does not pre-announce a 1.x package name.

## Known limitations (current)

- 10-bit encode is served by x265 / SVT-AV1 (software), libvpx (VP9
  Profile 2), VAAPI (HEVC Main 10) and NVENC (HEVC Main 10 / AV1 where the
  driver exposes a 10-bit encoder). H.264 10-bit / 12-bit / 4:2:2 / 4:4:4 /
  interlaced decode are outside the current contract.
- VA-API VP9/AV1 encode and VA-API AV1 decode have no direct engine
  (TECH-DEBT TD-01/02/03).
- NVDEC DMA-BUF output is built on a linear GBM buffer mapped into CUDA
  through EGL (desktop NVIDIA cannot export CUDA memory as a dma-buf;
  `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` is 0). The decoded surface is
  copied GPU-to-GPU, never through host memory. Builds without libgbm
  answer `UNSUPPORTED` honestly. Mid-stream resolution changes are not
  supported on NVDEC.
- Decoder PTS follows the display position; the multi-frame packet rules
  (VP9 superframes/show_existing, dav1d multi-TU, B-frame reorder) are
  pinned by tests — see API.md "PTS semantics".
- Encoder runtime fallback rebuilds a failed hardware session on the
  software engine of the same codec row (once per session, the
  undelivered picture is re-submitted so it is never lost, the next
  picture is a keyframe, dts stays strictly increasing; frames still
  buffered in the failed session are lost and the stream has a
  discontinuity - see API.md). DMA-BUF input sessions never fall back.
  Keyframe requests (`ucodec_encoder_request_keyframe`) and dynamic
  bitrate retargeting (`ucodec_encoder_set_bitrate`, in-place or via an
  internal session restart per engine) are available; framerate/RC-mode
  reconfiguration is not. Colour metadata
  (`ucodec_encoder_set_color_info` / `ucodec_decoder_get_color_info`)
  covers the SDR triple/range on every encoder and HDR10 static metadata
  (mastering display + content light level) on x265, SVT-AV1 and VAAPI
  H.264/HEVC; x264, libvpx VP9 and NVENC under SDK 12.1 answer
  `UNSUPPORTED` for HDR10 (see API.md).
- Per-session thread budgets and rate control are available:
  `ucodec_encoder_set_sw_tuning` (preset / threads / lookahead / bframes /
  vbv_ms on x264, x265 and libvpx VP9; preset / threads on SVT-AV1) and
  `ucodec_decoder_set_threads` (libde265, dav1d, libvpx), both before the
  first picture/packet. A budget is an upper bound and never changes the
  decoded pictures. Low-latency software sessions are constant bitrate
  (a one-second VBV: libvpx and SVT-AV1 have native CBR, x264/x265 use
  their ABR+VBV CBR shape), recording sessions stay VBR/ABR with an
  optional `vbv_ms` bound; SVT-AV1 1.7 has no VBV knob. The software
  recording profile is memory-bounded by default (x264/x265 frame threads
  follow a frame-pool budget, SVT-AV1 gets at most 4 logical processors).
  OpenH264 and hardware sessions have no decoder thread knob
  (`UNSUPPORTED`); dav1d's default frame threads buffer a few pictures, so
  pass `1` for the lowest decode latency (see API.md). The AV1 recording
  profile (SVT-AV1 random access) is neither real time nor small - about
  1.4 GB / 12 fps at 1080p on a 16-core desktop (TECH-DEBT TD-34).
- Default build links GPL x264/x265; GPL-free build switch not landed.
- `src/parse/` provenance/license audit not finished.

## Documents

- [DESIGN](docs/DESIGN.md) — current architecture & invariants
- [DESIGN-ENGINES](docs/DESIGN-ENGINES.md) — current direct-engine contract
- [TECH-DEBT](docs/TECH-DEBT.md) — hardware-gated capability debt
- [API](docs/API.md) — public API semantics & known limitations
- [TESTING](docs/TESTING.md) — current test matrix, boundary checklist, gates
- [docs/archive/](docs/archive/) — historical design/batch records (**not
  current behavior**)
