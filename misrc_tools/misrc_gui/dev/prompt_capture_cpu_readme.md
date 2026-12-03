# Prompt log - capture path CPU optimisation (branch `perf/capture-cpu`)

Started 2026-12-03, i9-7980XE workstation (Linux 5.15, MS2130, MISRC mode, A+B at 40 MSPS).
Not user-verified on a tape capture yet.

## Requests (harrypm, 2026-12-03)

- "Is there any CPU optimisaions to be done?" / "I know ARM64 needs a lot of work for multi-core for
  boards running Linux etc" / "I know there was a 14% on the table improvement for the decoders?"
- "install any debugging tools needed to test" / "for cores etv" / "give me a prompt for sudo perms
  dont ignore getitng the best tools" / "make that a hard rule"
- "yeah lets make a test branch and start improvents"

## Tools installed on the workstation (sudo via a desktop password prompt)

perf (linux-tools), valgrind, bpftrace, bcc tools, rt-tests, stress-ng, hwloc, trace-cmd,
gcc-aarch64-linux-gnu + qemu-user (ARM64 build and emulation). `kernel.perf_event_paranoid=1` and
`kernel.kptr_restrict=0` are set until the next reboot.

Profiling recipe: the GUI starts through the GPU-rescue supervisor, which exits after 2 s, so
`perf record -- misrc_gui` only sees 2 s. Start the GUI, then `perf record -F 499 -p $(pgrep -x misrc_gui)
-- sleep 35`. Compare runs by cycles per thread (`perf script -F tid,period`), not by %CPU: intel_pstate
(powersave) lowers the clock of threads that get lighter, so their %CPU falls less than their work.

## Baseline profile (live capture, RF Preview on, no tape, 35 s)

| Thread | Hot spot | G cycles/s |
|---|---|---|
| capture callback | `frame_process` (line CRC) 86 % | 2.03 |
| extraction | per-sample clip / peak loop 79 % | 1.08 |
| render | `rlVertex3f` 48 % | 0.95 |
| libusb event | kernel USB copy | 0.81 |
| RF Preview worker | front end 28 %, resampler 25 %, `atanf` 19 % | 0.64 |
| RF Preview resampler (2nd) | `gui_rf_resampler_process` 95 % | 0.44 |
| display | `memmove`, soxr | 0.29 |
| RF Preview audio | `vhs_iq_step` | 0.15 |
| **total** | | **6.39** |

## Change 1 - line CRC by carry-less multiply (`common/frame_crc16.h`)

- The parser checked every line with the byte-wise table: 9.2 ms of an 11.8 ms callback per frame
  (frame period 16.7 ms), 450 MB/s. The same CRC by PCLMULQDQ folding runs at about 6,300 MB/s.
- x86-64: `target("pclmul,ssse3")` function chosen at run time. ARM64: PMULL when it is in the build
  baseline (Apple Silicon, `-march=...+crypto`), or on Linux with GCC built for the one function and
  chosen by `getauxval(AT_HWCAP)`. Everything else keeps the table (Android, Windows on ARM, clang on
  Linux ARM64 without `+crypto`). A one-time comparison against the table disables the folded path if
  it ever disagrees.
- Synthetic full-size frames: callback 11.8 ms -> 2.6 ms per frame.
- Test `frame_crc16`: every length 0-600 at 17 alignments, line sizes, single-bit flips. Run here on
  x86-64 gcc and clang, on qemu x86-64 without PCLMUL (Nehalem: table) and with (Westmere), and on qemu
  ARM64 (gcc run-time detect on max / A72 / A53, gcc and clang with `+crypto`, clang without: table).
  Not run: an ARM CPU without PMULL (this qemu cannot model one), macOS, Windows, Android.

## Change 2 - clip / peak statistics (`processing/gui_rf_level_stats.h`)

- `gui_extract_update_stats` walked every sample of both channels with branches, the peak window test
  and the MISRC_DEBUG capture inside the loop. Clip counting is now a 16-bit compare loop the compiler
  vectorises (x86 and NEON); peaks scan the first 1000 samples as before; the debug capture runs only
  when it is going to print. The mixed-rate playback path uses the same kernels. Counts are identical.
- In isolation: about 18 % -> 2 % of a core at 40 MSPS A+B. Test `gui_rf_level_stats` (x86-64 gcc /
  clang, qemu ARM64).

## Result (same live capture, 35 s)

| Thread | Before | After (G cycles/s) |
|---|---|---|
| capture callback | 2.03 | 0.41 |
| extraction | 1.08 | 0.29 |
| all other threads | 3.28 | 3.04 |
| **total** | **6.39** | **3.74 (-41 %)** |

By time the process went from about 284 % to 259 % of a core: the remaining threads ran at a lower
clock. Live MISRC_DEBUG run with the new build: sync, no frame-error bursts, levels and clip counter
behave (one torn frame realigned, clip count stepped once).

Suite: 65 / 68 pass; `gui_rf_playback_start`, `gui_audio_hifi_monitor`, `gui_cvbs_baseband` fail and
`gui_capture_watchdog_test` does not link, all as before this branch.

## Change 3 - block halfband decimator (`signal/gui_rf_resampler.c`), 2026-12-03 "Lets continue"

- The exact 2:1 / 4:1 / 8:1 paths pushed one sample at a time into a 32-entry ring and evaluated the
  15 taps with masked indices: 5-8 ns per input sample. The stage now works on blocks: the window is
  split into its two alternating streams, so each output is unit-stride arithmetic the compiler
  vectorises across outputs. Same taps, same order of operations per output, same delay.
- In isolation (GUI flags, i9-7980XE): 40 -> 20 MSPS 6.1 -> 1.7 ns per input, 40 -> 5 MSPS (Hi-Fi)
  8.2 -> 1.6 ns. Live capture: resampler functions 0.43 -> 0.13 G cycles/s, process total 3.74 -> 3.48.
- NOT bit-identical in the GUI build. Under strict IEEE arithmetic the new stage equals the old filter
  bit for bit (test `gui_rf_resampler_exact`, built with `-fno-fast-math -ffp-contract=off`; x86-64 gcc /
  clang, qemu ARM64). The GUI builds with `-ffast-math`, where the compiler orders the additions
  differently: about half the samples differ by one float rounding step (max 1.5e-7 of full scale, the
  12-bit ADC step is 2.4e-4). Picture effect on Tape_02 PAL VHS upsampled to 40 MSPS: 66 of 1,327,119
  colour values differ, by 1 of 255; same 143 frames. Same class as the 2026-11-22 pipeline change
  (0.0015 %, 1 of 255) that harrypm accepted; this one still needs his decision before a merge.
- RF Preview at 40 MSPS is limited by its Cores budget on this machine, so the saving shows up as more
  decoded picture, not less CPU: `gui_rf_preview_file --realtime`, budget 1.00, 6 s: dropped blocks
  868 -> 409, frames 101 -> 124 (0.50: 2917 -> 2768, 16 -> 23).
- 20 MSPS input (factor 1) is unchanged and bit-identical.

## Decoder `atan2f` (the "14 %")

Tape_02 PAL VHS, 10 s at 20 MSPS: 50,000,000 `atan2f` calls at 24.3 ns (glibc 2.35) = about 1.2 s of
8.7 s decoder CPU = 14 % ceiling. A polynomial stand-in (about 1e-5 rad error) saved 4.5 % end to end
(8.69 s -> 8.30 s median of 6). It changes picture values; declined by harrypm on 2026-11-22, unchanged.

## Next candidates (not started)

- Render thread `rlVertex3f` (immediate-mode vertices): 0.95 G cycles/s, the largest thread now.
- Rest of the callback: `frame_copy_payloads_cb` re-parses lines and copies; idle-counter check.
- Capture thread priority (no RT / nice permission for a normal user; see the RockPro64 note).
- Board check: build this branch on the RockPro64 and repeat the profile under live capture.
