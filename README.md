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
- **FFmpeg is not version-pinned**: the library only touches the
  libavcodec/libavutil hwframe/hwcontext API surface (VA-API hwaccel,
  DRM_PRIME frame mapping, trial encode/decode) — fully validated on 6.1,
  stable since 4.x. Portable to any FFmpeg build providing that surface.
  The direct engines bind x264 / x265 / libvpx / dav1d and NVENC/NVDEC
  without an FFmpeg version dependency.
- libva / libdrm / EGL / GLESv2: runtime dynamic linking; nothing leaks
  into the public headers
- NVENC/NVDEC: optional build (`-DUCODEC_ENABLE_NVENC=ON`), drivers
  dlopened at runtime — no hard deb dependency, honest refusal on
  driver-less machines

## Compliance summary (engineering view, not legal advice)

| Area | Status |
|---|---|
| This library | MIT OR Apache-2.0 |
| Dependency licenses | libva / libdrm: MIT. FFmpeg: LGPL-2.1+ upstream — **note that some distro builds link GPL-2+ x264/x265 directly, which makes the combined work effectively GPL**. Harmless for FOSS consumers; proprietary callers need an LGPL-only FFmpeg build. |
| Patent pools | H.264: moderate (single pool, ~$0.20/unit with the first 100k units/year free, core patents expiring). HEVC: **high** (three stacked pools, no free-content exemption — do FTO before commercial shipping). MP4 container: low (MPEG-4 Systems patents largely expired — and the library ships no muxer at all). |
| debs | every binary package ships `/usr/share/doc/<pkg>/copyright` |

## Build & verify

```bash
cmake -B build && cmake --build build -j
cd build && ctest        # unit + E2E (33 tests)
```

Gates: default / NVENC+Werror / ASan builds 33/33; soak long-run stability
(fd/RSS drift, double-gated); perf gate 1080p ≥ 60 FPS.

## Packaging (debs)

Two paths, same payload:

1. Quick — CPackDeb:

   ```bash
   cd build && cpack
   # -> libucodec0 / libucodec-egl0 / libucodec-dev .debs
   ```

2. Standard — debhelper / dpkg:

   ```bash
   dpkg-buildpackage -us -uc -b
   # -> three .debs written next to the source tree
   ```

Packages: `libucodec0` (runtime + `ucodec-probe` CLI) · `libucodec-egl0`
(zero-copy EGL helper) · `libucodec-dev` (headers + CMake
`find_package(ucodec)` config with imported targets).

Binary package names follow the SONAME major — the `0` in `libucodec0`
tracks the library major version, like every Debian library. The CPack
path derives the names automatically from the project version (a 1.0.0
release produces `libucodec1` with zero packaging-side changes); the
static debhelper recipe in `debian/` needs the routine Debian package
rename at a SONAME bump (`control`, `*.install`, changelog).

## Documents

- [DESIGN](docs/DESIGN.md) — settled design decisions
- [API](docs/API.md) — public API semantics
- [TESTING](docs/TESTING.md) — test matrix & gates
