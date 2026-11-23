# ucodec

[简体中文](README.zh-CN.md) · English

A hardware-first, software-fallback **H.264/HEVC/VP9/AV1 codec library for Linux**.
Pure C++17 with a C11 public API, CMake build, deb packaging.

## License

Dual-licensed under **MIT OR Apache-2.0** at your option:

- [LICENSES/MIT.txt](LICENSES/MIT.txt)
- [LICENSES/Apache-2.0.txt](LICENSES/Apache-2.0.txt)

Every first-party source file carries an SPDX header; full license texts live
in the `LICENSES/` directory (REUSE style).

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
`vaInitialize` + trial encode/decode), sessions walk **VA-API → NVENC → SW**
with every hop recorded in `get_path_reason()` — no silent degradation.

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
  AV1 encode and VA-API AV1 decode are not offered (no direct engine); the
  chain falls through to NVENC / software and the probe reports the
  capability as 0. Missing shapes and their hardware unlock conditions are
  tracked in [docs/TECH-DEBT.md](docs/TECH-DEBT.md).
- libva / libdrm / EGL / GLESv2: runtime dynamic linking; nothing leaks
  into the public headers
- NVENC/NVDEC: optional build (`-DUCODEC_ENABLE_NVENC=ON`), drivers
  dlopened at runtime — no hard deb dependency, honest refusal on
  driver-less machines

## Compliance summary (engineering view, not legal advice)

| Area | Status |
|---|---|
| This library | MIT OR Apache-2.0 |
| Dependency licenses | libva / libdrm: MIT. libvpx / dav1d / OpenH264 / SVT-AV1: BSD-style. libde265: LGPL-3+. **x264 / x265 are GPL-2+ (commercial licenses available); linking them directly makes the combined binary effectively GPL-2+.** Distributions that need an MIT/Apache-only artifact must build without the x264/x265 engines. |
| Patent pools | H.264: moderate (single pool, ~$0.20/unit with the first 100k units/year free, core patents expiring). HEVC: **high** (three stacked pools, no free-content exemption — do FTO before commercial shipping). AV1: royalty-free pool (AOMedia). MP4 container: low (MPEG-4 Systems patents largely expired — and the library ships no muxer at all). |
| debs | every binary package ships `/usr/share/doc/<pkg>/copyright` |

## Build & verify

```bash
cmake -B build && cmake --build build -j
cd build && ctest        # unit + E2E
```

Gates: default / NVENC+Werror / ASan builds (test count follows the build
shape); soak long-run stability (fd/RSS drift, double-gated); perf gate
1080p ≥ 60 FPS.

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
(headers + CMake `find_package(ucodec)` config with imported targets).
The EGL helper stays a separate `.so` — the core library does not link
EGL/GLESv2 — but since 0.3.1 it ships in the same runtime package.

Binary package names follow the SONAME major — the `0` in `libucodec0`
tracks the library major version, like every Debian library. The CPack
path derives the names automatically from the project version (a 1.0.0
release produces `libucodec1` with zero packaging-side changes); the
static debhelper recipe in `debian/` needs the routine Debian package
rename at a SONAME bump (`control`, `*.install`, changelog).

## Documents

- [DESIGN](docs/DESIGN.md) — settled design decisions
- [DESIGN-ENGINES](docs/DESIGN-ENGINES.md) — direct engine contract
- [TECH-DEBT](docs/TECH-DEBT.md) — hardware-gated capability debt
- [API](docs/API.md) — public API semantics
- [TESTING](docs/TESTING.md) — test matrix & gates
