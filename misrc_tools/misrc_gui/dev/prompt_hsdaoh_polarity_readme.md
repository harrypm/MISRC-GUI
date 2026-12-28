# Prompt log: HSDAOH mode inverts the waveform (2026-12-26)

## Request (harrypm)

> Critical bug HSDAOH mode inverting waveform with CVBS on MISRC GUI

> It is reported on the latest release

Hardware (harrypm, 2026-12-26): an RP2350 / AD9226 HSDAOH board.

## Cause

HSDAOH mode is the upstream backend (`gui_capture.c`, `use_upstream_backend`): libhsdaoh's own
format converter calls `gui_capture_upstream_callback` with the ADC's 12-bit codes. The callback
wrote each code into the capture ring as it came (`samples[i] & 0x0FFF`).

The ring holds MISRC words and `extract.c` decodes every field as `2047 - field`, because the
MISRC front end inverts. Every other backend stores `2047 - sample` so that decode gives the sample
back: CXADC (`gui_cxadc.c`), DdD (`gui_ddd.h` `DDD_PACK_12BIT`), FX3 (`gui_fx3.c`), Magewell
(`gui_mwadc.c`), RTL-SDR, Test Gen and Playback. HSDAOH was the only exception, so its ADC reading
came out negated on screen, in the decoders and in recorded files. A sign flip does not change FM
RF after demodulation, but CVBS shows its sync tips at the top.

- Not a v1.3.x regression: the upstream packing is unchanged since the first import (9f592e5,
  2026-08-09), and the vendored hsdaoh tree is identical from v1.2.8 to v1.3.1.
- Why the simulator did not show it: the HSDAOH stand-in forces the raw-parser path
  (`gui_device_sim_standin.c`, `capture_backend_upstream = false`), so `--simulate-device`
  never runs the upstream packing.
- libhsdaoh formats (`third_party/hsdaoh/src/format_convert.c`): PIO_12BIT, PIO_12BIT_DUAL and
  FPGA_12BIT_DUAL are offset binary (`is_signed = false`). PIO_DUALCHAN_12BIT is two's complement
  (`is_signed = true`).
- A MISRC board in HSDAOH mode is a different case. Its gateware sends no format ID, so libhsdaoh
  passes the dword-packed payload through raw (RAW_8BIT). The result is unusable both before and
  after this change; MISRC boards belong in MISRC mode.

## Change

- `input/gui_hsdaoh_field.h`: `field = (code ^ mask) & 0xFFF`, mask 0xFFF for offset binary
  (= 4095 - code = 2047 - (code - 2048)) and 0x7FF for two's complement (= 2047 - s).
- `gui_capture_upstream_callback`: the single-ADC loop and the dual-ADC merge use it. The
  buffered channel A keeps its own mask (`s_upstream_chb_mask`).
- Test `gui_hsdaoh_field` (`test/gui_hsdaoh_field_test.c`): all 4096 codes in both lanes through
  `extract_AB_C` and through the function `gui_extract.c` picks (`get_conv_function`, SIMD on
  x86_64); the signed path; equal fields to DdD's packing at the same level. Linked with
  `common/extract.c` + `nasm_genb`, like `gui_rf_playback_reconnect_test`.

## Buffers between the ADC and the screen (gui_output_verification_rules.md, rule 5)

1. libhsdaoh unpack -> uint16 codes: vendored and unchanged; read from source, not tested here.
2. `gui_capture_upstream_callback` -> ring field: **covered** by `gui_hsdaoh_field` (pure helper).
3. Ring -> extraction -> int16 A/B: **covered**; the test runs the same extraction function the GUI picks.
4. int16 A/B -> panels, decoders, FLAC writer: unchanged, the same path every other backend uses.
5. Real board polarity (AD9226 front end): **not covered**. Needs harrypm's check on the RP2350 board
   with a CVBS source.

## Checks run (2026-12-26, scratchpad, MSYS2 UCRT64 gcc + nasm win64, 4 files only)

- Fixed packing: `gui_hsdaoh_field: OK` with extract_AB_C and the SSSE3 extraction function.
- Control with the v1.3.1 packing: `C offset binary code 0: A 2047 (want -2048)`. The test fails,
  which shows the inversion.
- CPU, packing loop only (-O3 release flags, 3 x 41 alternating runs, ns per sample, min):
  old 0.0551-0.0559, new 0.0558-0.0565. About +0.0007 ns per sample, roughly 0.03 ms of CPU per
  second at 40 MSPS, smaller than the run-to-run scatter.

## 2026-12-27: test build

- harrypm: "commit and push to GH run a test build I'll link to users for testing"; build on the local
  runners (picked over GitHub runners), result as a public GitHub pre-release.
- Forgejo run #27 (83e7a67): Windows x64 link failed, `ld: cannot find -latomic`. MSYS2 gcc 16.2.0-9
  moved libatomic.a to the optional `mingw-w64-ucrt-x86_64-libatomic`; fixed in 0f4387b (build.yml).
- Forgejo run #28 (0f4387b): every job with a runner passed. Linux `meson test` 80 OK, 2 skipped,
  `gui_hsdaoh_field` OK; Windows smoke tests pass. No macOS arm64 / Windows arm64 runner.
- Pre-release `dev-2026-12-27-0f4387b` on GitHub: Windows x86, Linux x86 + arm64, Android arm64.
  SHA-256:
  - `4900ac40...6b5622aa` Windows_MISRC_GUI_dev-2026-12-27-0f4387b_x86.zip
  - `a1ec3434...044ee8b3` Linux_MISRC_GUI_dev-2026-12-27-0f4387b_x86.zip
  - `be75e1c6...b9a16f` Linux_MISRC_GUI_dev-2026-12-27-0f4387b_arm64.zip
  - `f0777c58...8e25c1c` Android_MISRC_GUI_dev-2026-12-27-0f4387b_arm64.apk

## 2026-12-28: confirmed

- harrypm: "Fix is good, kill pre-release cleanup make dev notes and lets get a new release cut", then
  "No lets hold off on release actually sync trigger update is meant to be merged before next update".
- Pre-release `dev-2026-12-27-0f4387b` and its tag deleted (body backed up first); `releases/latest`
  still v1.3.1. Forgejo runs #27/#28 cancelled, CI branch deleted.

## Status

Fixed and confirmed by harrypm on 2026-12-28. Ships with the next release, which waits for the sync
trigger update.
