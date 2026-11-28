# Parse-layer provenance (P0-5 / TD-36)

Status: **engineering rewrite complete and accepted by the project owner
(2026-11-28)**. The process limitation below is retained for
transparency.

This document records how `src/parse/` was reimplemented, which
normative clauses each file follows, where the embedded tables come
from, and what evidence backs the replacement. It is the provenance
record required by the P0-5 acceptance criteria and TECH-DEBT TD-36.

## 1. Scope

Rewritten from the published specifications:

| Area | Files |
|---|---|
| Bit/stream services | `bitreader.h` (RBSP reader, Annex-B split, emulation-prevention removal) |
| H.264 | `h264_ps.{h,cpp}`, `h264_slice.{h,cpp}`, `h264_dpb.{h,cpp}` |
| HEVC | `hevc_ps.{h,cpp}`, `hevc_slice.{h,cpp}`, `hevc_dpb.{h,cpp}` |
| VP9 | `vp9_frame.{h,cpp}`, `vp9_refs.h`, `vp9_quant_tables.h` (replaces `vp9_qlookup10.h`) |
| Sample framing | `extradata.{h,cpp}` (MP4/Matroska length-prefixed samples -> Annex-B, avcC/hvcC) |

Audited for FFmpeg-derived wording but not semantically rewritten:
`color_info.cpp` (H.273/SEI colour handling, P1-6) and the VA-API
adapters under `src/hw/va/` (comments now cite `libva` and the codec
specifications; ABI evidence is the recorded iHD DDI behaviour).

Out of scope: `src/sw/` (third-party library wrappers), `src/hw/nv/`
(NVIDIA API), and test code. Those retain legitimate references to
FFmpeg as a test oracle or to the `libffmpeg-nvenc-dev` package name.

## 2. Method

- New code was written against the normative clauses in section 3.
  The previous revision was read to preserve interfaces and behaviour,
  and the existing tests/conformance vectors served as the behavioural
  oracle; no additional FFmpeg source was consulted while writing the
  replacement.
- Public/internal interfaces and data structures were kept stable so
  the existing unit, host and VA-conformance suites remain valid
  oracles. Private helper names were replaced with specification
  vocabulary; no FFmpeg function names or comments remain.
- Embedded tables are either generated `constexpr` from their
  geometric definition, taken from the normative default-matrix
  clauses, or transcribed from the specification and value-checked
  against the old data (VP9). See section 4.
- The behaviours that the VA decoders depend on were preserved
  explicitly, including: H.264 TD-29 cross-SPS IDR re-anchoring and
  TD-30 IDR state reset; missing-reference repeat-previous aliasing;
  HEVC RPS derivation/bumping and RASL skip window; VP9 invisible
  frames delivered only through `show_existing_frame`; and the
  8-bit/10-bit profile gates at the session boundary.
- `vp9_qlookup10.h` was deleted; its two 3x256 tables now live in
  `vp9_quant_tables.h` together with their spec clause reference.

## 3. Specification clause map

### H.264 (ITU-T Rec. H.264)

| File | Clauses |
|---|---|
| `h264_ps.cpp` | 7.3.2.1.1 SPS data; 7.3.2.1.1.1 scaling list data; 7.3.2.2 PPS data; E.1.2 VUI; 7.4.2.1.1/7.4.2.2 semantics; A.1 and Table A-1 (MaxDpbMbs, default reorder window); Annex B NAL/byte-stream syntax |
| `h264_slice.cpp` | 7.3.3 slice header; 7.3.3.1 ref-pic-list modification; 7.3.3.2 pred weight table; 7.3.3.3 dec-ref-pic marking; 7.4.3 semantics; 9.1/9.2 Exp-Golomb |
| `h264_dpb.cpp` | 8.2.1 POC derivation; 8.2.4 ref-list init/modification; 8.2.5 marking (sliding window + MMCO); C.4.4 output order; C.4.5.3 bumping |
| `bitreader.h` | 7.4.1 RBSP/emulation prevention; Annex B byte-stream NAL units; 9.1/9.2 bit reading |

### HEVC (ITU-T Rec. H.265)

| File | Clauses |
|---|---|
| `hevc_ps.cpp` | 7.3.2.1 VPS; 7.3.2.2 SPS; 7.3.2.2.1 short-term RPS; 7.3.2.3 PPS; 7.3.3 profile_tier_level; 7.3.4 scaling_list_data; 7.3.6.2 long-term RPS; E.2.3 VUI; A.4 PTL semantics; 7.4.3.2 SPS/PPS/scaling-list semantics; 8.3.1 POC; 6.5.3 up-right diagonal scan order |
| `hevc_slice.cpp` | 7.3.6.1 slice segment header; 7.3.6.2 long-term RPS; 7.3.6.3 pred weight table; 7.4.7.1 semantics; 8.3.1 POC |
| `hevc_dpb.cpp` | 8.3.1 POC; 8.3.2 RPS derivation; 8.3.3 ref-list construction; C.5.2 reference-list/bumping/output process |
| `bitreader.h` | 7.3.1 NAL unit / RBSP syntax; Annex B byte stream; 9.2 Exp-Golomb |

### VP9 (VP9 Bitstream & Decoding Process Specification v0.6, 2016-03-31)

| File | Clauses |
|---|---|
| `vp9_frame.cpp` | 6.2.1 frame sync; 6.2.2 colour config; 6.2.3/6.2.4/6.2.5 frame and render size; 6.2.7 interpolation filter; 6.2.8 loop filter; 6.2.9 quantization; 6.2.11 segmentation; 6.2.13 tile info; 6.2.14 tile size; 4.9.2 signed literal; Annex B superframe index |
| `vp9_refs.h` | 7.2.6 refresh_frame_flags / reference slot update |
| `vp9_quant_tables.h` | 8.6 dequantization tables (`dc_qlookup[3][256]`, `ac_qlookup[3][256]`) |

### Sample framing

| File | Clauses |
|---|---|
| `extradata.cpp` | ISO/IEC 14496-15 5.3.3.1 AVCDecoderConfigurationRecord; 8.3.3.1 HEVCDecoderConfigurationRecord; H.264 Annex B (7.4.1.2.3) and H.265 Annex B start-code framing; `lengthSizeMinusOne` -> big-endian NAL length |

## 4. Table provenance

| Table | Source and derivation |
|---|---|
| H.264 4x4/8x8 default scaling lists (`kDefaultScaling4`, `kDefaultScaling8`) | ITU-T H.264 Tables 7-3 and 7-4 (Intra/Inter defaults), transcribed as normative constants |
| H.264 zigzag scan (`kZigzag4x4`, `kZigzag8x8`) | H.264 8.5.6 inverse scanning process, generated at compile time by `make_zigzag_scan<N>()` from the diagonal geometry; no stored table |
| H.264 level DPB limits | ITU-T H.264 Annex A Table A-1 (`MaxDpbMbs`), transcribed per level_idc |
| HEVC default scaling matrices (`kDefaultScalingIntra`, `kDefaultScalingInter`) | ITU-T H.265 7.4.3.2.1 default scaling matrices; 4x4 is flat 16, 8x8 rows are the normative intra/inter matrices and are replicated upward for 16x16/32x32 per the VA IQ-matrix contract |
| HEVC up-right diagonal scan (`kDiagScan4x4`, `kDiagScan8x8`) | H.265 6.5.3 scan order, generated at compile time by `make_diagonal_scan<N>()` from the geometry; no stored table |
| VP9 `dc_qlookup`/`ac_qlookup` | VP9 specification v0.6 clause 8.6. Transcribed from the published PDF with a generator; all 6 x 256 values were compared against the previous arrays and matched exactly |
| H.264/HEVC PTL, VUI, HRD, RPS, MMCO, POC | Syntax and derived quantities computed from the clauses above; no copied lookup tables |

## 5. Behavioural contract preserved

- H.264: 8-bit 4:2:0 progressive direct-decode contract; field pictures
  are parsed bit-exactly and rejected by the caller; frame_num gaps
  become short-ref filler entries aliasing the previous reference's
  surface; TD-29 cross-SPS IDR re-anchor and TD-30 IDR state reset are
  unchanged.
- HEVC: 8/10-bit 4:2:0 progressive gate; dependent slice segments
  inherit the last independent segment's values; truncated PPS
  extensions are retained; SPS dedup by content; RASL skip window and
  sequence counters unchanged.
- VP9: no parameter sets; uncompressed header state persists across
  frames with the specified resets; visible frames deliver in decode
  order, `show_frame=0` frames only through `show_existing_frame`;
  superframe index splitting unchanged.
- BSF: Annex-B pass-through when the blob already starts with a start
  code; H.264 SPS/PPS splice before the first IDR only when the packet
  omits them; HEVC parameter-set blob spliced before the first IRAP of
  every packet; zero-length HEVC NALs are rejected.

## 6. Verification evidence (2026-11-28)

Environment: Linux x86-64, GCC 12.3 (`build-all`, `build-asan`,
`build-nv`), clang 17 + libFuzzer (`build-fuzz`).

Host parser suites:

- `ctest --test-dir build-all`: **38/38 passed**, 1 expected SKIP
  (`e2e_decode_dmabuf_egl`, no EGL/dmabuf device in this environment).
- `va_h264_host`: 11/11 cases; `va_hevc_host`: 13/13; `va_vp9_host`:
  12/12; `packet_formats` (MP4 -> Annex-B forms): passed.
- Conformance suites (staged dirs, see `docs/TESTING.md` §4.1):
  - H.264 (`UCODEC_H264_CONFORMANCE_DIR`): passed=126, excluded=11,
    pool_limited=1, failed=0 (139 vectors).
  - HEVC (`UCODEC_HEVC_CONFORMANCE_DIR`): passed=186, excluded=2,
    failed=0 (188 vectors).
  - VP9 (`UCODEC_VP9_CONFORMANCE_DIR`): passed=226, failed=0.
- ASan build (`build-asan`): **38/38 passed**, same 1 expected SKIP; no
  sanitizer findings.
- NVENC configuration (`build-nv`, warnings-as-errors): builds clean.
- Fuzz smoke (`build-fuzz`, `ctest -L fuzz`): seed-corpus generation
  plus all five libFuzzer targets (`fuzz_mp4_to_annexb`, `fuzz_h264_ps`,
  `fuzz_hevc_ps`, `fuzz_vp9_header`, `fuzz_hevc_extradata`) passed,
  **6/6 tests** at `-runs=3000 -max_len=65536`.

Audit:

```text
$ grep -ri ffmpeg src/parse src/hw/va
(no matches)
$ grep -rniE 'libav|avcodec|avctx|get_bits|hls_slice|vaapi_(h264|hevc|vp9)|hwaccel|hwcontext' src/parse src/hw/va
(no matches)
```

SPDX headers in the rewritten files now name only
`2026 ucodec project contributors`; the FFmpeg upstream copyright lines
were removed with the derived code. `NOTICE`, `debian/copyright`, the
READMEs and the current design/API documents no longer claim FFmpeg
derivation.

## 7. Clean-room limitation

This is a **specification-based reimplementation**, not a certified
clean-room rewrite. The authors had read the previous FFmpeg-derived
revision and had used FFmpeg n6.1 as a behavioural reference in earlier
sessions; the rewrite was not performed by an isolated implementer and
no independent clean-room certification is claimed. The code contains
no FFmpeg source and the provenance of every table is recorded above.

The project owner reviewed this record and confirmed on 2026-11-28 that
the result is accepted for the project's licensing purposes; TD-17 and
TD-36 are closed on that basis. This acceptance does not assert an
independent clean-room process; the description above is kept as an
accurate record.
