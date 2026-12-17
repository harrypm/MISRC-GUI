# CVBS decoder: PAL / SECAM unstable after 5-10 s (v1.3.0)

## 2026-12-17 — ROOT CAUSE FOUND AND FIXED: the panel decode was slower than real time (not user-verified yet)

- harrypm 2026-12-17: "MISRC GUI - Bugfix CVBS Decoder. V1.3.0 has a hard regression PAL/SECAM decoder is
  unstable after 5~10 seconds, NTSC is dead stable,"
- Not a sync bug. The Video panel's CVBS decode of a 40 MSPS stream cost more than real time on one core
  in PAL and SECAM, so the display thread fell behind, `BUF_DISPLAY` (256 MB, drops when full) overran, and
  every dropped 64K-sample block is a jump in the stream the sync chain then has to absorb. This is
  incident 1 of `cvbs_decoder_realtime_sync_rules.md` again; it is now incident 4 there.
- Reproduced with the v1.3.0 build on this workstation (i9-7980XE), simulated 40 MSPS source,
  `--debug-view`, `[BUFMGR] DISP:` fill: PAL +9 % per 2 s (overrun at ~22 s), SECAM +27 % per 2 s (~7 s),
  NTSC 0 %.
- Where it came from (harness, 10 s of the PAL HackDAC capture, `--panel --full`): v1.2.6 0.81x real
  time, v1.2.7 0.86x, v1.2.8 1.02x, v1.3.0 1.05x. The v1.2.9 AppImage behaves like v1.3.0, in playback
  and live, so the line was crossed in v1.2.8, not in v1.3.0. NTSC stayed under (0.72-0.75x) because it
  got a vector pixel path on 2026-11-23 and PAL / SECAM kept the scalar loop.

### Before / after (harness, i9-7980XE, 10 s of signal at 40 MSPS, `--panel --full`)

| Signal | v1.3.0 | Now |
|---|---|---|
| PAL, HackDAC capture | resample 3.11 s, process 7.36 s, 31.2 us/line, **1.05x** | resample 1.35 s, process 4.54 s, 14.7 us/line, **0.59x** |
| PAL, Test Gen | 30.8 us/line, **1.03x** | 15.2 us/line, **0.60x** |
| SECAM, Test Gen | resample 3.05 s, process 9.21 s, 42.9 us/line, **1.23x** | resample 1.36 s, process 5.54 s, 20.6 us/line, **0.69x** |
| NTSC, HackDAC capture | resample 2.82 s, process 4.69 s, 17.2 us/line, **0.75x** | resample 1.32 s, process 4.48 s, 16.9 us/line, **0.58x** |
| NTSC, Test Gen | 15.8 us/line, **0.72x** | 15.7 us/line, **0.56x** |

Sync on all five: locked, `rejected=0`, except one field at the very start of the NTSC capture (see
"Checked and left alone"). Colour bars: every bar with chroma is within 0.1 degree of its v1.3.0 angle.

### GUI (`scripts/build-local.sh` build, this workstation, machine otherwise idle)

`[BUFMGR] DISP:fill%/waits/drops`, one line per ~2 s, Video panel on channel A, CVBS decoder:

| Run | v1.3.0 | Now |
|---|---|---|
| Simulated 40 MSPS source, PAL, 70 s | +9 % per 2 s, overrun at ~22 s | 31 lines 0 %, 2 lines 1 %, 0 drops |
| Simulated source, SECAM, 70 s | +27 % per 2 s, overrun at ~7 s | 31 lines 0 %, 2 lines 1 %, 0 drops |
| Simulated source, NTSC, 150 s | 70 lines 0 %, 3 lines 1 % | 72 lines 0 %, 1 line 1 %, 0 drops |
| Playback, PAL HackDAC FLAC, 70 s | not run | 33 lines 0 %, 1 line 1 %, 0 drops |
| Playback, NTSC HackDAC FLAC, 70 s | not run | 32 lines 0 %, 2 lines 1 %, 0 drops |

Not run: live capture from the MS2130, and anything on Windows, macOS or arm64. Two earlier NTSC runs
showed the fill wander (to 64 % and to 30 %, 0 drops, back to 0 %) while an unrelated compile job had
every core; repeated on the idle machine they are the 0 % rows above.

### What changed (all in `signal/gui_cvbs.c`; the sync pass, PLL and VBI model are untouched)

1. Pixel loop, PAL colour, SECAM and gray lines: `cvbs_pixels4`, four interior pixels per AVX2 vector,
   the same arithmetic as the scalar loop, which keeps the line edges and the occasional skipped sample.
   PAL 31.2 -> 15.4 us/line. Output byte-identical to the scalar loop on the five signals above.
2. Panel resampler: `cvbs_poly_*`, a rational polyphase FIR with int16 coefficients (40 MSPS -> 17.9 /
   14.3 MSPS, 80 / 112 taps, 70 dB) in place of soxr HQ + the float-to-int16 pass. 3.1 s -> 1.35 s per
   10 s, for all three standards. Its pass band ends at 0.75 x the output Nyquist frequency (6.7 MHz
   PAL / SECAM, 5.4 MHz NTSC); soxr was set to 0.95. Measured on the captures: mean picture difference
   0.01 code values. Rates without a small ratio to the target (28.636 MSPS CX cards) still use soxr,
   and a build without libsoxr now resamples too (it fed the decoder at the input rate before).
3. SECAM chroma, per line: the mix-down carrier comes from a table kept between lines (0.54 -> 0.09 s per
   10 s), the row-envelope median is a selection instead of an insertion sort (0.55 -> 0.13 s), the
   envelope is computed once instead of four times, the discriminator and the band filter have AVX2
   paths (0.50 -> 0.12 s; the band filter gained little), and the luma notch runs four samples per vector
   (0.97 -> about 0.35 s, read off the line total). 42.9 -> 20.6 us/line. Picture byte-identical to the unvectorised chain.

### Tests (`test/gui_cvbs_test.c`)

- `check_vector_paths_match`: PAL colour, PAL no-burst, NTSC colour, NTSC no-burst and SECAM fixtures
  decoded with the vector paths, with the plain C loops (what arm64 runs) and, for SECAM, with the
  reference notch. Required: the same frame to one code value. Measured: 0 bytes differ.
- `check_panel_resampler`: exact output rate, level held from the first output, gain at 1 MHz, fsc and
  fsc + 1 MHz within 0.5 % (measured 0.9998-1.0000), a tone 1.5 MHz above the output Nyquist frequency
  down 75 dB (17.9 MSPS) / 112 dB (14.3 MSPS), the same output for any block size and for both dot
  products.
- `meson test -C build-local`: 78 / 78 on the idle machine (see "Checked and left alone" for the
  first run's `gui_net_fanout`).

### Platforms

- x86-64 built with GCC or clang (Linux, Windows UCRT64, Intel macOS): AVX2 paths, chosen at run time;
  a CPU without AVX2 runs the plain C loops.
- arm64 (Apple Silicon macOS, Linux arm64): plain C loops. It gets the new resampler, the SECAM carrier
  table, median and the two-step notch, but not the vector pixel loop, which was the largest single gain
  for PAL. Not measured on arm64. If PAL or SECAM still fall behind there, the pixel loop needs a NEON
  twin; step 7 of the verification procedure shows it in a minute.

### Checked and left alone

- NTSC HackDAC capture, harness: `accepted=598 rejected=1 (par 1)` against v1.3.0's `599 / 0`. The one
  rejected field is the first vertical interval of the file. Cutting 400, 800, 2400, 3200 or 8000 samples
  off the start gives v1.3.0 the same `rejected=1`, and 1600 gives it 7: which field the acquisition
  takes first depends on where the stream starts, and the two resamplers do not start it on the same
  sample. Mid-stream nothing is rejected. The start-up weakness itself is old and open.
- The SECAM calibration lines in the suite read `off=484 mad=1611` where v1.3.0 printed `off=636
  mad=862`. The decoder is not the cause: the new `gui_cvbs.c` built against the v1.3.0 test file prints
  636 / 862 and the fixture hash is the same. With the new tests in the file the compiler builds
  `gen_secam` differently and the synthetic fixture moves by one sample at some edges.
- `gui_net_fanout` failed once (line 368, backlog not zero) in the full parallel run while an unrelated
  compile job held every core; it passes 3 / 3 on its own and does not link `gui_cvbs.c`.
- Still above the 0.5x target of rule 1. What is left: the per-sample sync pass (2.3 s per 10 s, all
  standards), the resampler (1.35 s) and the pixel loop (1.2 s).
- The display thread still drops blocks when it does fall behind (a slower CPU, two decoders on one
  thread). A separate, uncommitted effort in `.claude/worktrees/agent-af383347676f58477` sheds picture
  work under backlog instead; it is not part of this change and was not touched.

## 2026-12-17 — Internal test build for Windows

- harrypm 2026-12-17: "update dev notes then make a internal build release on local git for me to test on
  windwows"
- Nothing in this change has run on Windows yet. What to look at there: Video panel, CVBS decoder, PAL and
  SECAM for more than a minute, live and playback, with `--debug-view` if the picture breaks up
  (`[BUFMGR] ... DISP:` must stay at 0 %). The AVX2 paths are compiled by the same UCRT64 GCC route the
  NTSC vector path already used.
- Done: commit 4c7e9e1 on `main`, pushed only to the private CI copy `harrypm/MISRC-GUI-ci` on the local
  Forgejo (the `MISRC-GUI` repository there is a read-only mirror of GitHub). Nothing was pushed to GitHub.
  Run #1 built it on the local runners: Windows x64 (windows-pc, 9 min, smoke test passed, no new
  warnings), Linux x86_64, macOS x86_64 and Android arm64-v8a passed. The Android job is the first arm64
  compile of the plain C paths.
- Pre-release `dev-2026-12-17-4c7e9e1` in `MISRC-GUI-ci` carries
  `Windows_MISRC_GUI_dev-2026-12-17-4c7e9e1_x86.zip` (SHA-256 `3439507d...53f765fe`). The workflow's own
  release job cannot run on Forgejo (it waits for a Windows arm64 runner), so the release was made through
  the API from the job's artifact.
- Waiting for: the Windows test result.
