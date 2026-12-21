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

## 2026-12-17 — Quality check of the fix: three faults off the panel path, fixed (not user-verified yet)

- harrypm 2026-12-17: "lets do a poor quality code check and see if there is any room for improvements be
  slow and mythodical"
- What was checked: all of commit 4c7e9e1, read twice, plus an independent review; GCC and clang with
  strict warnings, clang-tidy and `gcc -fanalyzer` on the added lines; the harness suite under the address,
  undefined-behaviour and leak sanitizers (GCC) and under MemorySanitizer (clang); time AND executed
  instructions on the panel path and at the capture rate, all three standards; input rates from 8 to
  140 MSPS through the panel plugin; the GUI with the CVBS decoder and with Tape Decode, against v1.3.0
  built here with the same compiler.
- Outcome: the fix does what it was made for (40 MSPS through the Video panel) and had three faults
  everywhere else, none of which the first round measured. The internal Windows build
  `dev-2026-12-17-4c7e9e1` carries all three. Five older weaknesses turned up on the way; they are at the
  end of this section and nothing about them is changed.

### Found and fixed (`signal/gui_cvbs.c`, `test/gui_cvbs_test.c`)

1. Capture-rate decode slower than v1.3.0. Tape Decode, and the CVBS feed when no resampler exists, run
   the same pixel loop at the input rate. `vector4` had no scale test, so `cvbs_pixels4` was called for
   every pixel and returned 0 every time: a group of four needs three steps of exactly one sample, and
   40 MSPS is 2.26 samples per PAL pixel. Line decode 38.9 -> 52.6 us per PAL line (+35 %, table below).
   It is now offered only within 25 % of one
   sample per pixel (`cvbs_pixels4_scale_ok`). Line decode with / without the vector path, PAL colour, by
   scale: 0.77 at 0.81 samples per pixel, 0.45 at 1.00, 0.55 at 1.13, 0.53 at 1.24, then 1.05 at 1.30
   and 1.41 at 1.35.
2. Slow inputs lost their colour through the new resampler. For an input below the panel rate the lower
   Nyquist frequency is the input's, and 0.75 of it ends inside the subcarrier: PAL at 10 MSPS kept 0.37
   of the 4.43 MHz carrier, NTSC at 8 MSPS 0.29 of 3.58 MHz, and NTSC bars at 8 MSPS decoded red with
   0.47 blue (0.05 in v1.3.0). `cvbs_poly_create` now takes rate reductions only; a slower input uses
   soxr as in v1.3.0 (pass band 0.95).
3. SECAM carrier table rebuilt on most lines of a direct feed. Its key was `2 pi f / rate`, compared
   exactly, and on a direct feed the rate is the self-calibrated one: 1,564 builds in 12 fields (59 % of
   the lines). The table now steps at the filter set's rate and is keyed on the block centre and the
   filter generation; the discriminators add back the frequency the table really removed
   (`mix_centre`), so the decoded frequencies stay exact. 12 builds in 12 fields. On the panel path both
   rates are the same number and the output is unchanged.
4. Leaks in the harness. Two hand-written plugin teardowns in the test did not free the new resampler
   (LeakSanitizer: 323,536 bytes in 6 allocations). There is now one `video_cvbs_plugin_destroy` for the
   panel, the vector feed and the tests, and `video_cvbs_plugin_init` zeroes the whole plugin.
5. Smaller: `g_secam_coeffs_valid` was declared `double`; `CVBS_NTSC_AVX2` / `cvbs_ntsc_vector_supported`
   are now `CVBS_AVX2` / `cvbs_vector_supported` (they gate every kernel, not NTSC), with `-DCVBS_AVX2=0`
   to build the plain C paths on x86; three timing comments that quoted three different line totals now
   share one baseline; `gen_secam` asserts its 16-field limit; a shadowed variable in the test.

### Before / after (i9-7980XE, quiet machine)

Work done. Instructions executed by the decoding thread for 8 synthetic fields at 40 MSPS (callgrind). It
does not depend on how a build happens to be laid out, which time on this CPU does (next section):

| Path | v1.3.0 | 4c7e9e1 | Now |
|---|---|---|---|
| Video panel, PAL | 1,542 M | 867 M | 867 M |
| Video panel, NTSC | 868 M | 631 M | 631 M |
| Video panel, SECAM | 1,797 M | 972 M | 972 M |
| Tape Decode, PAL | 1,582 M | 1,939 M | 1,584 M |
| Tape Decode, NTSC | 1,233 M | 1,473 M | 1,235 M |
| CVBS at the capture rate, SECAM | 2,220 M | 1,870 M | 1,472 M |

On the panel path the count is the same as 4c7e9e1 (+0.01 %, +0.06 %, 0.00 %). In Tape Decode it is
v1.3.0's again (+0.2 %); 4c7e9e1 ran 23 % and 19 % more.

Time, capture-rate decode: 10 s of signal at 40 MSPS, `--full` without `--panel` (CVBS mode), best of 3,
the builds side by side on separate cores. "Placed" is the same source built with
`-Wa,-mbranches-within-32B-boundaries` (next section):

| Signal | v1.3.0 | 4c7e9e1 | Now | Now placed |
|---|---|---|---|---|
| PAL | 1.12x (38.9 us/line) | 1.30x (52.6) | 1.11x (38.5) | 0.97x (38.3) |
| NTSC | 2.02x (94.9 us/line) | 1.98x (94.9) | 2.02x (95.3) | 1.86x (94.3) |
| SECAM | 1.33x (56.0 us/line) | 1.30x (52.7) | 1.09x (37.1) | 0.95x (37.1) |

Time, Tape Decode and other rates: 16 synthetic fields, one core, best of 3:

| Case | v1.3.0 | 4c7e9e1 | Now | v1.3.0 placed | 4c7e9e1 placed | Now placed |
|---|---|---|---|---|---|---|
| PAL 40 MSPS, Tape Decode | 1.07x | 1.30x | 1.14x | 1.01x | 1.23x | 1.02x |
| NTSC 40 MSPS, Tape Decode | 1.00x | 1.24x | 1.06x | 0.93x | 1.12x | 0.93x |
| PAL 40 MSPS, CVBS direct | 1.09x | 1.31x | 1.14x | 1.02x | 1.28x | 1.05x |
| PAL 28.636 MSPS, CVBS direct | 0.88x | 1.12x | 0.94x | 0.83x | 1.09x | 0.85x |
| SECAM 40 MSPS, CVBS direct | 1.33x | 1.36x | 1.12x | 1.32x | 1.22x | 1.00x |
| SECAM 28.636 MSPS, CVBS direct | 1.04x | 1.11x | 0.91x | 1.04x | 1.03x | 0.82x |
| NTSC 40 MSPS, CVBS direct | 1.53x | 1.59x | 1.65x | 1.51x | 1.48x | 1.46x |

Time, panel path: 10 s at 40 MSPS, `--panel --full`, one core, one build after the other, best of 3
(resample, process, line cost):

| Signal | 4c7e9e1 | Now | 4c7e9e1 placed | Now placed |
|---|---|---|---|---|
| PAL | 0.58x (1.25 s, 4.59 s, 15.1 us/line) | 0.60x (1.24, 4.71, 15.0) | 0.53x (1.10, 4.19, 15.0) | 0.52x (1.10, 4.10, 15.0) |
| NTSC | 0.56x (1.18 s, 4.43 s, 16.5 us/line) | 0.57x (1.18, 4.51, 16.5) | 0.52x (1.08, 4.08, 16.4) | 0.51x (1.08, 4.01, 16.3) |
| SECAM | 0.67x (1.24 s, 5.48 s, 20.4 us/line) | 0.68x (1.24, 5.58, 20.4) | 0.62x (1.10, 5.07, 20.3) | 0.61x (1.10, 5.01, 20.5) |

On the same core v1.3.0 measures PAL 1.02x, NTSC 0.73x, SECAM 1.22x, and the plain C build of the present
tree (`-DCVBS_AVX2=0`, what arm64 runs) PAL 0.87x, NTSC 0.75x, SECAM 0.87x.

Input rates through the panel plugin, colour bars, 8 to 140 MSPS: at every rate the present tree decodes
the bars as v1.3.0 does (every bar within 0.01). 4c7e9e1 differed below 20 MSPS: NTSC at 8 MSPS (green bar 0.28 red, red bar 0.47
blue) and PAL at 10 MSPS (green bar 0.20 blue). PAL at 8 MSPS is wrong in all three, as it must be: the
subcarrier is above that input's Nyquist frequency.

The picture: 2 s of each capture, final frame, 4c7e9e1 against now. Panel path: byte-identical for PAL,
NTSC and SECAM. Capture rate: byte-identical for PAL and NTSC; SECAM differs by one code value in 836 of
2,128,125 bytes (the carrier table now steps at the filter set's rate).

### Branch placement: why a few percent appear in code nobody touched

- Builds of the same panel-path source do not time the same: 0.58x for 4c7e9e1, 0.60x now, and 0.62x for
  an earlier build of the present tree that differed in comments and one test. The instruction counts are
  equal (first table). Resampler, sync pass and line decode all move, including the sync pass, which this
  change does not touch.
- Cause: this CPU (Skylake-X) is one of the Intel models where a jump that crosses or ends on a 32-byte
  boundary is kept out of the decoded-instruction cache (Intel notice 000055650, the "Jump Conditional
  Code" erratum; Skylake to Cascade Lake). Which jumps land there changes with any edit to the file, and
  to the test file, which the harness compiles as one unit with the decoder.
- Check: with `-Wa,-mbranches-within-32B-boundaries` on the compile and link line the builds agree
  ("placed" columns), and both are faster than either without it. The resampler alone goes from 1.01 s
  to 0.90 s per 10 s (AVX2) and from 1.17 s to 0.95 s (SSE2).
- The same in `misrc_gui` (Tape Decode table under "Verification"): with the option NTSC Tape Decode
  keeps up at 40 MSPS on this machine and without it does not, for v1.3.0 and for the present tree.
- What follows: on these CPUs every build is a draw of about 5 % either way, in the harness and,
  separately, in `misrc_gui`; a harness delta under 10 % means nothing until both sides are built placed
  or their instructions are counted (rule 1 of the rules file); and the option is worth 10-13 % on the
  panel path on such CPUs. It is not in the build: see "Open after the 2026-12-17 quality check" in the
  rules file.

### A wrong turn, kept as a warning

The resampler's hand-written SSE2 dot product (the path of x86 CPUs without AVX2) first measured no
faster than the plain C loop, 1.18 s against 1.17 s per 10 s, and was removed. Those two numbers came from
two different builds. Inside one build the plain loop took 1.40 s. With placement controlled the three
forms measure 0.90 s (AVX2), 0.95 s (SSE2) and 1.09 s (plain C, vectorised by the compiler) at 17.9 MSPS.
The SSE2 loop is back, with that written beside it.

### Tests added (`test/gui_cvbs_test.c`)

- `check_vector_paths_match`: four more cases (PAL colour at 16 and 20 MSPS, SECAM at 20 and 40 MSPS) and
  the scale gate itself (offered at 17.9 and 20 MSPS, not at 28.636 and 40). 0 bytes differ in all nine.
- `check_panel_resampler`: declines 10 -> 17.9, 8 -> 14.3 and 16 -> 17.9 MSPS; the largest absolute
  coefficient row sum is 1.94 / 1.97 against the int32 limit of 4.00; a full-scale square wave clips at
  the rails in both dot products (with the clip taken out the test fails).
- `check_secam_carrier_table`: 12 fields at 40 MSPS with the self-calibrated rate, at most two table
  builds per field. Measured 12; with the old key the same test counts 1,564 and fails.

### Verification (Linux x86-64, this workstation)

- Harness suite, GCC 11.4: passes in the default build, in the `-DCVBS_AVX2=0` build and in a build
  without libsoxr, same output apart from the timings.
- Address, undefined-behaviour and leak sanitizers (GCC) over the whole suite: no report. On 4c7e9e1 the
  same run reports the leak of item 4 and nothing else.
- MemorySanitizer (clang 14, build without libsoxr): no report through every test up to
  `run_cold_field_end_offset`, where the clang build stops on an assertion that is older than this work
  (item 3 of the last list).
- `scripts/build-local.sh` (static guards, build, smoke test) and `meson test -C build-local`: 78 / 78.
- No new compiler warning in `gui_cvbs.c`: GCC 11.4 and clang 14, with and without libsoxr, with and
  without `-DCVBS_AVX2=0`. The one warning is the old unused `draw_w`.
- GUI, `build-local/misrc_gui`, simulated 40 MSPS source, CVBS decoder, 70 s each,
  `[BUFMGR] DISP:fill%/waits/drops`, one reading per ~2 s:

| Run | Readings |
|---|---|
| PAL | 33 at 0 %, 0 drops |
| SECAM, first run | 31 at 0 %, one at 7 %, one at 1 %, 0 drops |
| SECAM, second run | 32 at 0 %, one at 1 %, 0 drops |
| NTSC | 33 at 0 %, 0 drops |

- GUI, Tape Decode on the same source, 70 s each. Fill change per reading until the display buffer is
  full, then blocks dropped per reading (about 1,250 blocks of 65,536 samples arrive per reading):

| Build | PAL | NTSC |
|---|---|---|
| v1.3.0 AppImage (built by CI) | +13.8 %, then 121 drops | +6.0 %, then 58 drops |
| v1.3.0, built here | +12.0 %, then 106 drops | +5.9 %, then 60 drops |
| Now, built here (two runs) | +15.7 % and +18.5 %, then 143 and 145 drops | +8.0 % and +10.2 %, then 83 and 104 drops |
| v1.3.0, built here, placed | +4.3 %, then 41 drops | drains to 0 %, no drops |
| Now, built here, placed | +6.8 %, then 59 drops | drains to 0 %, no drops |

  Read with the instruction counts: the present tree does v1.3.0's work in Tape Decode and its builds here
  run 1.5 to 4 % behind v1.3.0's, which is inside what placement and run-to-run load move (the two runs
  of one binary in the NTSC column differ by as much). Not separated further.

Not run: Windows, macOS, arm64, a live capture device, a real tape through Tape Decode.

### Older than this work, found on the way, not changed

1. TAPE DECODE DOES NOT KEEP UP AT 40 MSPS ON THIS CPU, IN v1.3.0 EITHER (table above): PAL fills the
   display buffer in about 12 s and then drops roughly one block in twelve, NTSC in about 28 s. It decodes
   at the capture rate, 2.26 samples per PAL pixel, where the CVBS decoder resamples to 17.9 MSPS first.
   This is the mechanism of the bug this file is about, in the other decoder.
2. FIXED LEVEL MODE TAKES ITS LEVELS ONCE, AT THE START. `fixed_black_level` / `fixed_white_level` come
   from the minimum and maximum of the first buffer after a cold start (or the first field's adaptive
   levels, whichever runs first), the receiver's `fixed_gain_span` from the first valid gain, and they are
   held from then on, by design also across a loss of sync. On an AC-coupled input the first buffer's
   extremes depend on where it starts. Measured with the scenario of `run_cold_field_end_offset` (50 ohm
   mode, Fixed levels, 6 kHz corner, offset stripe at each field end), started from 960 random positions
   within one frame; "wrong" is the suite's own check (yellow bar not 0.35 brighter than the black bar at
   row 240) after 12 fields:
   - NTSC: 217 wrong in v1.3.0, 216 now. PAL: 97 and 87 (17 and 19 of them no picture at all).
   - By input block size, NTSC, v1.3.0 / now: 228 / 229 at 16,384 samples, 242 / 240 at 32,768,
     217 / 216 at 65,536 (the display block), 102 / 99 at 131,072, 59 / 60 at 262,144. The levels come
     from the first buffer, and a longer one sees more of the signal.
   - They stay wrong: on a grid of 480 starts, 96 are wrong at field 12 and 93 at field 60 (v1.3.0), 123
     and 122 (now).
   - With Auto levels on the same signal no picture is wrong (240 starts; 1 NTSC and 7 or 8 PAL starts
     show no picture within 12 fields), in v1.3.0, 4c7e9e1 and now.
   - A caution about the method. The first runs used a regular grid of starts, 11 lines apart, and showed
     the present tree worse than v1.3.0: 252 wrong against 199. That was the grid. The bad starts lie in
     bands narrower than its step, and the two resamplers cut the stream into blocks about one line apart
     (libsoxr holds some 1,100 output samples back at the start), so one grid sampled the bands
     differently for each. The present tree with libsoxr put back reproduced v1.3.0 start for start, a
     wider pass band or no start-up hold changed nothing, and with random starts the two trees are equal
     at every block size (numbers above).
3. THE SUITE PASSES ONLY WHEN BUILT WITH GCC. Built with clang 14 and the project's flags it stops in
   `run_cold_field_end_offset`: v1.3.0 in the PAL 8 kHz case, 4c7e9e1 and the present tree in the NTSC
   6 kHz case, where the first displayed frame is wrong. Adding a print to that test makes the clang build
   pass it. It is item 2 at start position 0: the fixture differs by a few counts between compilers and
   builds (`-ffast-math`), and over the same 120 start positions the clang and GCC builds of one tree fail
   equally often (NTSC first frame: 33 and 33 for v1.3.0, 44 and 44 for the present tree). The sanitizers
   find no undefined behaviour and no uninitialised read. CI runs the suite in the Linux x86-64 job only
   (GCC); the Windows x86-64 build is GCC too (UCRT64), Windows arm64 and macOS are built with clang, the
   Windows jobs run one FLAC test and the macOS jobs none.
4. COLD START WITH DEFAULT SETTINGS, clean signal, 480 start positions: the first displayed frame is wrong
   in 20 (NTSC) and 40 (PAL) of them, in v1.3.0 and now alike; none is wrong after 30 fields.
5. NTSC HUE BY INPUT RATE: through the panel the green bar of the NTSC fixture carries 0.11-0.18 blue at
   16, 50, 64, 100, 120 and 140 MSPS, against 0.00-0.07 at 8, 10, 12, 20, 28.636, 40 and 80, in v1.3.0
   and now, with either resampler. Untraced; the fixture generator has not been ruled out.

### Left open

- In the rules file ("Open after the 2026-12-17 quality check"): the five items above, the branch
  placement option and the plain C margin.
- The panel path is still above the 0.5x target of rule 1.
- Structure, not touched: `decode_line_to_pixels`, `gui_cvbs_process_buffer` and
  `cvbs_secam_decode_line` are several hundred lines each in a file of 11,900; the resampler's two run
  loops repeat the output stepping, because the AVX2 one has to be compiled whole under its target
  attribute; an unused `draw_w` parameter (the one warning the file has) and a dead store
  (`luma_body_done`), both older than this work.
- The synthetic fixtures are not bit-stable from build to build under `-ffast-math` (noted in the first
  round): numbers printed by the suite can move by a few counts when the test file changes, and item 3
  above is what that costs.

## 2026-12-17 — Follow-up: the user's answers to the quality check (not user-verified yet)

- harrypm 2026-12-17, answering the five points of the check: "1 all formats should be 20/24msps
  downsampling", "2 if it does not cost anything this seems useful for Win/Linux", "3 I see the value here
  it would need key dev notes and regresson testing", "4 ? expand on the value of this", "5 let's tab and go
  over later".
- Read as: (1) Tape Decode converts a faster capture to its tape family's rate before decoding, every
  family; (2) branch padding as a build option for Windows and Linux, with its cost measured, because it is
  not free; (3) Levels: Fixed takes its levels after lock instead of at the start, with dev notes and
  regression tests; (4) an answer, no change; (5) the plain C margin, the NTSC hue by input rate and the
  long functions stay as they are.

### 1. Tape Decode at 20 / 24 MSPS (`signal/gui_cvbs.c`)

- `video_tape_target_rate`: 20 MSPS for VHS / Betamax / Video8, 24 MSPS for S-VHS / Hi8 / U-matic, the
  table the low-rate warning already shows. `video_tape_wants_resample`: only a capture more than 2 % faster
  than that is converted; one at or below it is decoded as it comes, as before.
- The conversion is the CVBS plugin's (`cvbs_resampler_t`, now shared): the polyphase filter where the rates
  reduce to a short ratio (40 -> 20 is 1/2, 40 -> 24 is 3/5), libsoxr otherwise. A CX card's 28,636,363 Hz
  shares no factor with 20 MSPS, and through libsoxr the conversion alone cost 0.31-0.37x of real time and
  put NTSC at 1.00x. Tape Decode therefore takes the nearest short ratio within 1 ppm
  (`VIDEO_TAPE_RATE_TOLERANCE`; 44/63 from 28.636 MSPS). That is allowed here and not in the CVBS plugin:
  Tape Decode's rate stays untrusted (a tape's line rate is the deck's, and the decoder measures it), the
  CVBS plugin's output rate is trusted and must be exact.
- Time, 16 synthetic fields at 40 MSPS in, one core: PAL 1.14x -> 0.59x, NTSC 1.06x -> 0.75-0.77x, SECAM
  0.69-0.70x at 20 MSPS; at 24 MSPS PAL 0.89-0.91x, NTSC 0.82-0.83x, SECAM 0.85-0.86x. The 24 MSPS
  families keep up here with little to spare.
- Test: `check_tape_decode_rate` (family table, ratios, the 2 % margin, nine decodes; rules file,
  Contracts).

### 2. Branch padding as a build option (`meson.build`, `meson_options.txt`)

- `branch_padding` (feature, `auto`): GCC release builds for x86 Linux and Windows get
  `-Wa,-mbranches-within-32B-boundaries` on the compile and link lines when the compiler accepts it.
  Debug builds, clang (macOS, Android) and other CPUs are unchanged; `enabled` fails where it cannot apply,
  `disabled` turns it off. The build log says which (`Branch padding (Intel JCC erratum): on`).
- It is not free: `misrc_gui` text 6,960,162 -> 7,025,482 bytes (+0.94 %), and on the CVBS panel path
  +0.75 % (PAL), +1.09 % (NTSC), +0.78 % (SECAM) instructions executed, all of them padding, on every CPU.
  The gain is on Skylake-family Intel only: 10-13 % on that path here. Not timed on a CPU without the
  erratum; not built on Windows (the same GCC and assembler option there).

### 3. Levels: Fixed after lock (`signal/gui_cvbs.c`, `gui_cvbs.h`, `test/gui_cvbs_test.c`)

The rule, its reasons and the numbers are in the rules file (incident 6, hard rule 11) and above
`CVBS_FIXED_AGREE` in `gui_cvbs.c`. How it was arrived at:

1. Before: Fixed held the cold-start seed of one buffer (direct path) and the span of the first line that
   had one (50 ohm receiver). Measured over random start positions, synthetic and real (tables below).
2. First rule: latch from three whole fields in a row whose line timing has settled and whose readings
   agree within 1.5 % of the sync depth; at the 25th whole field, latch anyway from that field. Every
   synthetic case passed. The clang build of the suite now passed too (its one failure was this bug).
3. The same rule on the real HackDAC captures (48 random starts per path, 40 fields, Fixed against Auto
   from the same start): 1 to 13 starts per path still held black more than 1 IRE off, one 2.10 IRE (PAL
   start 420,973). A per-field trace of that start showed why: a partial first field seeded the committed
   porch level 6 IRE high; the porch reading's clean subset (the lines within about 4 IRE of the committed
   level) then held the lines of the post-VBI rise, and the reading walked down from +3 IRE by 30 to 50
   counts a field while the all-lines mean stayed put. Three fields agreed on the way down.
4. Offline, on recorded per-field traces of the real and synthetic starts, four variants of the rule were
   replayed (`porch_now` or the committed level as the reading; the end of the wait holding the field's
   reading or Auto's levels). The one kept: a field counts only when the committed level before it agrees
   with its reading as well, and the end of the wait holds what Auto shows. On the real CVBS and Tape
   Decode traces it held -0.13 to +0.36 IRE off the true porch, where the first rule held up to +2.16. On
   an AC-coupled synthetic input whose picture level alternates by field, where every start reaches the
   end of the wait, the committed porch level (which Auto's black follows) was -0.78 to +0.16 IRE off and
   the field's own reading up to 3 IRE either way.
5. Built, and measured again as built (below). The cost is time: the real captures latch after 6.9 to
   10.5 fields on average instead of 4.9 to 7.8 (CVBS and Tape Decode paths).

Real captures, held black minus Auto's settled porch after 40 fields, 48 random starts per path (HackDAC
PAL and NTSC test patterns through the MISRC v1.5, 10 s at 40 MSPS each):

| Path | Before | First rule | As built |
|---|---|---|---|
| PAL, CVBS | -10.04..-0.27 IRE (46 starts > 2 IRE) | +0.08..+2.10 (4 > 1 IRE) | +0.08..+0.32 |
| PAL, Tape Decode | -10.12..-0.15 (46 > 2) | -0.13..+2.01 (6 > 1) | -0.13..+0.32 |
| PAL, 50 ohm | -10.36..-0.96 (46 > 2) | -0.07..+1.61 (12 > 1) | -0.01..+0.28 |
| NTSC, CVBS | -21.35..+0.59 (44 > 2) | -0.23..+1.59 (1 > 1) | -0.06..+0.22 |
| NTSC, Tape Decode | -7.58..+0.92 (44 > 2) | +0.08..+1.69 (13 > 1) | +0.03..+0.25 |
| NTSC, 50 ohm | -13.50..+0.09 (44 > 2) | -4.37..+1.00 (2 > 2) | -0.39..+0.17 |

- Before, every start of the CVBS and Tape Decode paths ended with a 32x32 block of the final picture more
  than 8 code values from Auto's (up to 86); now none does, on any path, except two NTSC 50 ohm starts
  whose rows tear in Auto as well (rules file, open item 8).
- Latched by field 40: all 48 starts on the PAL CVBS and Tape Decode paths and NTSC Tape Decode; 46 on PAL
  50 ohm; 41 on NTSC CVBS and on NTSC 50 ohm. Each start that had not latched had accepted 0 to 18 fields
  by then, in Auto as well (open items 7 to 9).
- Auto's final frames are byte-identical before and after the change (36 of 36 compared).

Synthetic bars (the suite's fixtures at 40 MSPS), as built, 480 random starts per case, 40 fields (SECAM
14, the fixture's limit). Held values as the spread around their median over the starts, 32 counts per
IRE; for 50 ohm the receiver's gain:

| Case | Latched | After field (mean) | Held |
|---|---|---|---|
| PAL CVBS | 480 | 4-20 (6.7) | black -4..+0, white -1..+2 counts |
| NTSC CVBS | 480 | 4-26 (7.9) | black -1..+1, white -2..+3 |
| SECAM CVBS, 14 fields | 368 | 4-14 (6.5) | black -5..+13, white -1..+2 |
| PAL Tape Decode | 480 | 4-20 (6.5) | black -5..+0, white -4..+1 |
| NTSC Tape Decode | 479 | 4-21 (7.3) | black +0..+3, white -2..+7 |
| SECAM Tape Decode, 14 fields | 463 | 4-14 (6.3) | black -5..+1, white -2..+2 |
| PAL 50 ohm, DC-coupled | 480 | 5-6 (5.4) | gain -0.02..+0.02 % |
| NTSC 50 ohm, DC-coupled | 480 | 5-6 (5.7) | -0.02..+0.11 % |
| PAL 50 ohm, 100 Hz corner | 480 | 5-8 (5.6) | -0.08..+0.02 % |
| NTSC 50 ohm, 100 Hz | 480 | 5-10 (6.1) | -0.02..+0.05 % |
| PAL 50 ohm, 6 kHz | 465 | 5-13 (6.5) | -0.03..+0.11 % |
| NTSC 50 ohm, 6 kHz | 480 | 6-18 (6.9) | -0.15..+0.30 % |
| PAL 50 ohm, 8 kHz | 354 | 5-23 (8.0) | -0.59..+0.31 % |
| NTSC 50 ohm, 8 kHz | 480 | 6-14 (7.1) | -0.05..+0.14 % |
| PAL CVBS, 160 Hz corner and a dark stripe at each field end | 260 | 26-40 (27.9) | black -10..+16 |
| NTSC CVBS, the same | 0 | | |

Starts whose final picture is more than 0.10 off the settled one, Fixed / Auto from the same starts: PAL
50 ohm 6 kHz 5 / 5, 8 kHz 124 / 128; SECAM CVBS 32 / 32, Tape Decode 10 / 10; NTSC Tape Decode 1 / 1 (the
same start: 2 fields accepted, 8 rejected); 160 Hz and stripe, PAL 95 / 95, NTSC 342 / 342; 0 in every other
case. None of them comes from Fixed: Auto shows the same (rules file, open items 10, 11 and 13).

- The known start positions in `run_fixed_cold_starts` (40 MSPS samples into the suite's fixtures) and
  what an earlier version of the rule held there (two fields within 3 %, no settled condition):
  SECAM direct (settled porch 8,180 counts, 32 counts per IRE) 738,592: +208 counts; 1,545,188: +169;
  899,895: +79. 50 ohm, NTSC 6 kHz corner (settled span 1,277.2) 1,005,496: -1.95 %; 1,003,461: -1.71 %.
  NTSC 8 kHz 982,913: -2.17 %. PAL 6 kHz 635,205: -1.71 %. PAL 8 kHz 669,373: +4.14 %; 599,081: +3.98 %;
  366,667: -2.37 %.
- The suite's liveness check was "at least half of each case's starts latch within 14 fields". With the
  committed-level condition two cases latch 71 % (PAL 50 ohm, 8 kHz corner) and 77 % (SECAM direct) of the
  time per start, and two GCC builds of the same tree latched 4 and 6 of the 7 SECAM starts: one more lost
  start and some build would fail. It is now "every case latches somewhere, and three quarters of all 48
  starts do" (45 to 47 of 48 in the builds tried).

### 4. What running the suite beyond GCC on x86-64 is worth (an answer; nothing changed)

- Today CI runs `meson test` in the Linux x86-64 job only (GCC). The Linux arm64 job builds everything and
  skips the tests (`if: matrix.arch == 'x86_64'`), the Windows jobs run one FLAC test, macOS none. So the
  decoder code that arm64 users run (Apple Silicon, Linux arm64, Windows arm64), the plain C path, never
  runs in CI; on x86 it runs only in a hand-made `-DCVBS_AVX2=0` build.
- When tried, it found a real bug. The clang 14 build of the suite failed `run_cold_field_end_offset`; that
  failure was incident 6 (Levels: Fixed held the start of the stream, in every release). The GCC build
  passed the same test because its fixture came out a few counts differently under `-ffast-math`.
- What such runs would catch: build-dependent float differences (fragile tests, and real bugs that hide
  behind them, as above); faults in the plain C kernels that only arm64 runs; compiler-specific undefined
  behaviour (the sanitizers find none today).
- Cost: CI minutes and runner queues. The decoder suite takes 2 min 16 s (GCC) to 2 min 35 s (clang) on
  this desktop, more on CI runners (`--timeout-multiplier 2`). The macOS and Windows arm64 runners are
  scarce; the Linux arm64 runner already builds everything.
- Cheapest first step: run the suite in the Linux arm64 job too (GCC on arm64, the plain C paths). Next: a
  clang build of the suite in the Linux x86-64 job (a second compiler without a macOS runner). Not done: a
  CI change is the user's call.

### 5. Tabled by the user ("let's tab and go over later")

The plain C margin and a NEON twin for the pixel loop, the NTSC hue by input rate, and the length of
`decode_line_to_pixels`, `gui_cvbs_process_buffer` and `cvbs_secam_decode_line`. Rules file, open items 3
and 4.

### Verification of the follow-up (Linux x86-64, this workstation)

- Harness suite, final tree, built by hand with the project's `-O3 -ffast-math` flags and LTO, five builds
  run side by side while another long job was running: GCC 11.4 190 s; clang 14 198 s; GCC with
  `-DCVBS_AVX2=0` (the plain C paths) 210 s; GCC without libsoxr 198 s; GCC with ASan, UBSan and
  LeakSanitizer 630 s. All five pass, with no sanitizer report. `Levels Fixed cold starts:` 46, 47, 46, 46
  and 46 of 48. Each build also prints about 20 `FAIL <case> bar N ch N` lines; those are messages, not
  failed tests, with the same values as a run from before the follow-up (rules file, open item 14).
- `scripts/build-local.sh` (static guards, build, smoke test): OK, the log shows
  `Branch padding (Intel JCC erratum): on`. No new compiler warning in `gui_cvbs.c` or the test (the one
  warning is the old unused `draw_w`).
- `meson test -C build-local`: 78 / 78; `gui_cvbs_baseband` 169 s with another job running (the budget is
  360 s). A first run under `nice -n 10` failed `gui_rf_preview_worker`, which checks that the RF preview
  worker lowers its own scheduling priority; without `nice` it passes. Run the suite without `nice`.
- The new tests were mutation-checked (rules file, Contracts): without the committed-level condition the
  real-capture replay holds +68 counts (2.12 IRE) and fails; with the end of the wait holding the field's
  own reading, the drift case fails and the wandering case holds +55 counts (1.7 IRE) and fails.
- Instruction counts (callgrind, 8 synthetic fields at 40 MSPS, decoding thread). Panel path: PAL 867.5 M,
  NTSC 632.4 M, SECAM 971.8 M, against 867.2 M, 631.3 M, 971.5 M before items 1-3 (+0.04 %, +0.18 %,
  +0.03 %; the NTSC difference is all in `decode_line_to_pixels`, where item 3 added two per-line
  counters, and the rest of it is code layout). Tape Decode through its plugin, 40 MSPS in: at 20 MSPS
  (VHS) PAL 975 M, NTSC 1,028 M, SECAM 1,062 M; at 24 MSPS (S-VHS) 1,474 M, 1,143 M, 1,318 M; decoded at
  40 MSPS as before, 1,613 M, 1,255 M, 1,437 M. PAL costs half as much again at 24 MSPS as at 20 MSPS: at
  20 MSPS a PAL line is 1.13 samples per pixel and the vector pixel loop runs, at 24 MSPS it is 1.35 and
  the loop is not offered (it would be slower there, quality check item 1).
- Auto is unchanged: 36 final frames of the real captures in Auto (six starts on each of the six paths)
  are byte-identical before and after item 3.
- Not re-run on the final tree, because the machine was busy with another long job: the `LIVE profile:`
  timings, the Tape Decode timings of item 1 and the GUI checks. Those were measured with item 1 in place
  and before item 3, whose code runs once per field (the instruction counts above). The GUI check then:
  `build-local/misrc_gui`, simulated 40 MSPS source, Tape Decode (VHS family, so 20 MSPS), 70 s per
  standard; 34 `[BUFMGR] DISP:` readings each, all 0 % or 1 %, no waits, no drops (before item 1: the
  Tape Decode table under "Quality check of the fix", Verification).
- Not run at all: Windows, macOS, arm64; a live capture device; a real tape through Tape Decode; Levels:
  Fixed in the GUI on a capture.

## 2026-12-17 — Second internal test build for Windows

- harrypm 2026-12-17: "commit and push and lets make a test build"
- Done: commit 239ab1e on `main` (the quality check's three fixes and the follow-up's items 1-3), pushed with
  ff11268 only to the private CI copy `harrypm/MISRC-GUI-ci` on the local Forgejo. Nothing was pushed to
  GitHub.
- Run #2 built it on the local runners:
  - Windows x64 (windows-pc, MSYS2 GCC 16.2, 4 min 46 s; the vendored dependencies came from run #1's
    cache): passed, smoke tests included. The log has `Compiler for C supports arguments
    -Wa,-mbranches-within-32B-boundaries: YES` and `Branch padding (Intel JCC erratum): on`, so the MSYS2
    assembler takes the option. No new warning; the one in `gui_cvbs.c` is the old unused `draw_w`.
  - Linux arm64 (rockpro64-arm, GCC 11.4), Android arm64-v8a (NDK 25 clang) and macOS x86_64 (Apple clang
    17): passed, with `Branch padding (Intel JCC erratum): not used for this target` and the same single
    warning in `gui_cvbs.c`. The two arm64 jobs compile the plain C paths.
  - Linux x86_64 (decode-station): `meson test` 76 OK and 2 skipped, the same two as in run #1
    (`gui_polyline_ab`, `thread_rtkit`); `gui_cvbs_baseband` took 146 s against its CI budget of 720 s
    (360 s, multiplier 2). All guard tests passed. The AppImage step after them failed: `curl` could not
    resolve github.com (exit 6) when fetching linuxdeploy. Not the code: the host resolved it at the same
    time, and run #1 fetched the same file.
  - macOS arm64: mbp-m1 took the job and its log stops in the checkout step (the MacBook went back to sleep
    holding it). Windows arm64 has no runner. The run was cancelled once the other jobs had ended.
  - Annotations: both Linux AppImage jobs carry `appstreamcli command is missing` and `AppStream upstream
    metadata is missing` from appimagetool, in run #1 as well. Older than this change; not fixed here.
- Pre-release `dev-2026-12-17-239ab1e` in `MISRC-GUI-ci` carries
  `Windows_MISRC_GUI_dev-2026-12-17-239ab1e_x86.zip` (SHA-256 `038d5e33...85be43ff`, compared again after
  the upload). It replaces `dev-2026-12-17-4c7e9e1` for testing; its text lists what changed and what to
  test.
- What to test on Windows: the PAL / SECAM / NTSC stability check of the first build, and Levels: Fixed (the
  Auto levels for a moment after a start, then held, with black as in Auto; PAL and NTSC with 50 ohm on as
  well; switching from Auto to Fixed holds at once).
- Waiting for: the Windows test result.

## 2026-12-18 — Release check, merge with GitHub main, push

- harrypm 2026-12-18: "Anyhting left to check before a new release?", then, on the answer: "update notes,
  comnmit and push code, update local wiki notes and" (the message ends there).
- Found in the check:
  - GitHub main had moved on: d48e844 (Linux: keep the started process for the GUI's whole life; no crash
    without a display) and e441b04 (`--auto-record`: say why a recording stopped early), pushed from the
    `linux-launch-fixes` worktree, both green on GitHub. Local main was 4 ahead and 2 behind.
  - Three fixes made for the wiki pictures were only on the branch `worktree-agent-af383347676f58477`:
    974b415 (Magewell temperature: `-ffast-math` folds `isnan` away, so a failed read showed "nan"),
    9e80d37 (Spectro: `--spectro dir=` was ignored, and the Dir pick was lost after a paused field / frame
    span) and 3f1ffb7 (lossless simulator, display backlog cuts, `--radio` NaN: 14 files, one conflict with
    239ab1e in `gui_cvbs.c`).
  - The NTSC Tape Decode cold-start run from the follow-up (Auto against Fixed) had finished on 2026-12-17;
    its shell then sat a day in a wait loop whose `pgrep -f` matched its own command line. Result: rules
    file, item 15.
  - GitHub CI, latest runs: the macOS x86_64 job spends 76, 79 and 94 min in "Install build dependencies"
    (Homebrew has no Intel bottles; `brew install ffmpeg` builds python@3.15 from source, and the job's
    relink fallback clears a `brew link` error annotation). The AppStream warnings are in the GitHub Linux
    logs as well (prefixed `[appimage/stderr]`, so GitHub does not raise them as annotations). The v1.3.0 tag
    run shows as failed only because the macos-15 guard-test job got no runner for 15 min and was
    cancelled; all six assets were published.
  - For a release nothing changes in `update_manifest.json` or the README (the version comes from the tag).
    The texts of v1.2.8, v1.2.9 and v1.3.0 are hand-written `# Highlights` sections that replaced the
    workflow's commit list.
- Done:
  - b4d904c merges GitHub main into main. A merge, not a rebase, so 4c7e9e1 and 239ab1e keep the hashes
    these notes and the test build `dev-2026-12-17-239ab1e` cite. 974b415 and 9e80d37 were cherry-picked as
    caba35a and d49ca1b. The horizontal Spectro pictures on the wiki were made with 9e80d37's build, so that
    fix has run in the GUI. 3f1ffb7 stays on its branch for a later release.
  - Tested d49ca1b: release build, LTO, branch padding on, GCC 11.4, 66 s; no new warning (the one in
    `gui_cvbs.c` is the old unused `draw_w`); `meson test` 78 OK, 0 failed, 0 skipped, 203 s. Run the suite
    at normal priority: under `nice -n 19` `gui_rf_preview_worker` fails ("worker explicitly lowers its own
    scheduling priority"). The worker sets its thread to nice 5, and a process at nice 19 may not raise
    itself. The same build passes at nice 0.
  - Rules file: item 2 (branch padding built on Windows), item 15 (new). `dev_notes_README.md` updated.
  - Pushed main to GitHub with this notes commit, so GitHub builds all six packages. Windows arm64 and the
    macOS arm64 half of the universal app had not been built with 239ab1e before.
  - Local wiki (`~/MISRC-GUI.wiki`, not pushed): a Levels line in the Video panel list, the `--auto-record`
    early-stop reason, and the picture-build notes in `tools/README.md`.
- Not done: the v1.3.1 tag (it waits for the Windows test and a green GitHub run); the release text; the
  AppStream fix (test it on the Forgejo copy first: an AppStream file that fails `appstreamcli` validation
  stops appimagetool and would fail both Linux packages); a prebuilt Intel ffmpeg for the macOS job.
- GitHub run 50378141802 on 265212d: green on its second attempt.
  - All six packages built. Windows arm64 and the macOS universal app are the first builds of 239ab1e on
    those targets.
  - Linux x86_64: `meson test` 76 OK, 2 skipped.
  - Windows x64: branch padding on, smoke tests pass, `Windows_MISRC_GUI_dev-2026-12-18-265212d_x86.zip`.
  - The first attempt lost three jobs between 20:06 and 20:08 UTC: github.com refused connections from
    GitHub's own runners, and githubstatus.com showed no incident.
    - Windows x64: a git fetch failed (`RPC failed; curl 56 Unexpected TLS EOF`, exit 128).
    - Android and Linux arm64: curl exit 7.
    - Linux x86_64's checkout was refused twice and passed on its third fetch, which left two error
      annotations on a green job.
  - `gh run rerun --failed` once the run had ended (GitHub does not allow it while a run is in progress):
    all three passed, with no annotations.
  - macOS x86_64: 76 min, 73 of them installing dependencies, with the known Homebrew annotations (see
    the best-practices runner note).
- Waiting for: the Windows test result of `dev-2026-12-17-239ab1e`.

## 2026-12-19 — Code side before v1.3.1: CI, network monitor, simulator merge, Intel FFmpeg

- harrypm 2026-12-19: "actions passed, anything left on the code side". The answer listed four items:
  1. CI annotations and retries;
  2. bug #25;
  3. the two decoder cleanups;
  4. the simulator branch and the monitor's video path.

  The reply: "1 lets sort this all then 3 yes, 4 lets get the simulator in this release and tidy this up
  FFmpeg should have been sorted ages ago". Item 2, bug #25 (the Windows desktop freeze), was not picked.
- Found while doing it:
  - CI AppImages were missing two things that afd25c1 (2026-11-30) had put only into
    `build-appimage-local.sh`:
    - The HSDAOH udev rules. AppRun's first-launch install found nothing to install for release users.
    - An OpenGL 2.1 raylib for arm64. The arm64 raylib was built for 3.3, while meson defines
      `GRAPHICS_API_OPENGL_21` on Linux aarch64.
  - AppStream id. The plain id `misrc_gui` fails `appstreamcli validate-tree` (`cid-desktopapp-is-not-rdns`,
    rc 3, appstreamcli 0.15.2 as on ubuntu-22.04), and appimagetool stops on that failure. The metadata is
    therefore `io.github.harrypm.misrc_gui`; the launcher keeps the desktop id `misrc_gui.desktop`.
  - Network monitor:
    - It decoded CVBS through its own libsoxr resampler and Tape Decode at the capture rate. The panel had
      moved to the polyphase filter, and to 20 / 24 MSPS for Tape Decode (239ab1e).
    - Its decode threads added to and reset the panel's decode timing (OSD "ms", profile counters).
  - AV1 in the monitor client: FFmpeg's own AV1 decoder works only through a hardware accelerator. The
    minimal Windows and Android FFmpeg has that decoder and no software one, so those clients offered AV1
    and showed a black stream from a server that encodes it in hardware.
  - Pixel formats: `AVCodec.pix_fmts` is deprecated from libavcodec 61.13 (FFmpeg 7.1). The code used the
    new query only from 62, so the minimal n7.1.3 builds compiled the deprecated field with a warning.
- Done (local main; pushed to the Forgejo copy before GitHub):
  - 2fa7e53 merges 3f1ffb7 (lossless simulator, display backlog cuts, `--radio` NaN) from
    `worktree-agent-af383347676f58477`. It had one conflict, in `gui_cvbs.c`: the display-cut fields now sit
    in `video_cvbs_plugin_t`. Levels: Fixed does not depend on load shedding. 78/78.
  - 0114376: `gui_cvbs_render_osd` loses its unused width parameter, the decoder's only compiler warning.
    The bar amplitudes that the suite reports but does not assert print as "note", not "FAIL".
  - 63f54c6 (rules item 12):
    - `gui_cvbs_process_converted` and a per-decoder `gui_cvbs_converter_t` give a decoder fed outside the
      panel the panel's two conversion paths, picked by decoder mode. The panel plugins call the same
      functions.
    - A decoder with a monitor frame sink leaves the panel's timing alone.
    - Tape Decode clears the trusted rate on every block, because one monitor decoder switches between
      modes.
    - Test `check_monitor_converter` covers CVBS PAL 17.9 and NTSC 14.3 MSPS (trusted) and Tape Decode PAL
      VHS 20 and NTSC S-VHS 24 MSPS (self-calibrated). At each rate the monitor path gives the panel's
      picture byte for byte and leaves the panel timing unchanged. A CVBS decoder switched to Tape Decode
      loses the trusted rate.
  - bd3a9d8, CI:
    - AppStream metadata, `appstream` in both AppImage jobs, and validation before packaging.
    - The udev rules are bundled, and the packaged AppImage is checked for them and for the metadata.
    - The arm64 raylib is built for GL 2.1, and the deps cache key carries the GL version.
    - Retries: curl `--retry` everywhere, `scripts/ci-retry.sh` for every git clone (5 attempts, 15 s
      apart), and PowerShell downloads retry everything but a 4xx.
    - Guard tests for each, each run against a workflow with the fix taken out.
  - a48eedb, FFmpeg:
    - The Intel slice links the minimal FFmpeg n7.1.3 statically, with libdav1d 1.5.5 and VideoToolbox.
      It is built by `build-monitor-ffmpeg-minimal.sh macos` and cached on the script's hash
      (`-Dffmpeg_static=true`). The script checks `config_components.h` for the VideoToolbox and dav1d
      parts.
    - The build step checks that no FFmpeg dylib is linked, that FFmpeg's entry points are in the binary,
      and that its headers come ahead of a Homebrew ffmpeg's.
    - Apple Silicon keeps Homebrew's FFmpeg.
    - Trade-off: the Intel Monitor server has no software AV1 / VP9 / HEVC encoder. It uses HEVC through
      VideoToolbox where the Mac has it, else H.264.
    - The monitor client offers AV1 only with a software decoder (libdav1d, libaom-av1) or with a working
      hardware path. Checked against minimal builds made here: without dav1d, AV1 is not offered; with
      dav1d, libdav1d opens.
    - The `pix_fmts` query switches at 61.13.
  - Tests: `meson test` 78 OK, 0 failed, after 63f54c6 and again after a48eedb, at normal priority. Guard
    tests: 53 static and 58 full checks pass.
  - Rules file: items 12 and 14 done. `dev_notes_README.md` updated.
  - Local wiki (`~/MISRC-GUI.wiki`, 4a68cf4, not pushed): `tools/README.md` says the simulator fixes are on
    main and the pictures can be re-run with v1.3.1.
- Not done:
  - Bug #25.
  - The v1.3.1 tag and its release text.
- Forgejo run #3 (id 474) on a48eedb: every job that ran passed.
  - macOS Intel (macmini-intel): 5 min 25 s, including the first build of the minimal FFmpeg and dav1d
    (3.5 min). The GUI links no FFmpeg dylib, and `avcodec_send_packet` and `sws_scale` are in the binary.
    The minimal FFmpeg's headers come first: offset 701, against 816 for Homebrew's include directory.
    The smoke test, the post-build guard tests and the packaging passed.
  - Linux x86_64: 6 min, `meson test` 76 OK, 2 skipped. appimagetool prints "AppStream upstream metadata
    found" and the validation passes with one pedantic note. The udev rules and the metadata are in the
    packaged AppImage.
  - Linux arm64 (rockpro64): 13.5 min. raylib configures as `GRAPHICS_API_OPENGL_21` (the new cache key
    rebuilt it once). The AppStream and udev results match x86_64.
  - Windows x64: 5 min. `Get-Download` fetched the mwadc DLL and its checksum, and the minimal FFmpeg
    came from the deps cache.
  - Android: 6.5 min.
  - No `::warning` or `::error` lines. The compiler warnings come from inside FFmpeg (its own deprecated
    fields) or are the known clang ones in our code (thread-function casts through `threading.h`, unused
    functions).
  - mbp-m1 went offline at 15:09:39 in the macOS guard-test job's "Setup Python". Forgejo marked that job
    failed at 15:20:59 as a lost runner. The macOS arm64 and universal jobs never started, and the run was
    cancelled at 15:24.
  - Found in the log: the macOS Intel job printed the GUI's whole symbol table (34 772 lines, 2.7 MB),
    because `set -x` prints a variable assignment with its value. a3c7d91 writes the list to a file, and
    runs the header check with tracing off and its own error message. The new condition was tested against
    four compile commands.
- Forgejo run #4 (id 475) on fbb1ad1, every job that ran passed:
  - macOS Intel: 114 s, with the minimal FFmpeg from its cache. The log was 1 164 lines (136 KB), and the
    header check printed one line: "the minimal build's at offset 701, ahead of Homebrew's include at 816".
  - Windows x64: 5 min. Linux x86_64: 5.5 min. Android: 5 min. Linux arm64: 11 min.
  - mbp-m1 was still asleep, so the run was cancelled at the end.
- Follow-up, the next slow pieces of the GitHub Intel job (from the log of GitHub run 50378141802):
  - `brew install fftw` came first: fftw's Intel bottle depends on libomp, which has none. Homebrew built
    libomp from source (4.5 min). Before that it upgraded cmake 4.4.3 -> 4.5.1 from source as libomp's
    build tool (20 min).
  - Homebrew counts an installed but outdated build dependency as missing (`dependency.rb`: `installed?`
    is true only for the latest version). `HOMEBREW_NO_INSTALL_UPGRADE` covers only the named formula.
    So libuvc (no Intel bottle, builds with cmake) would have rebuilt cmake next. In that run it escaped
    only because fftw had just done it.
  - `brew install --ignore-dependencies` avoids the rebuild, but brew warns about it, and on GitHub brew's
    warnings are annotations.
  - 2c5043d: `scripts/build-fftw-static.sh` builds FFTW 3.3.11 for the Intel slice, single precision,
    static. It is Homebrew's version and SIMD flags, with the tarball checked against the sha256 in
    Homebrew's formula. The prefix is cached on the script's hash, and the link check refuses an FFTW
    dylib. MISRC uses only the plain single-precision API.
  - 764984e: libuvc v0.0.9 (Homebrew's tag), static, without JPEG (as Homebrew's), built into
    `.deps/install` before hsdaoh:
    - hsdaoh's dylib links it through pkg-config, so libuvc now sits inside `libhsdaoh.dylib`.
    - The packaged Intel app is checked to carry no libuvc dylib.
    - A deps cache without it rebuilds hsdaoh. The raylib checkout is cleared first, for the Forgejo Mac's
      kept workspace.
    - fftw, libuvc and ffmpeg come from Homebrew on Apple Silicon only, in one list.
  - Guard tests for both, each run against a copy with the fix taken out. INSTALLATION.md and
    TECHNICAL.md tell Intel Mac users about it.
  - The configure step of the downloaded FFTW was not run on this machine: running downloaded code was
    refused here. The flags are Homebrew's, and the Forgejo Mac builds it.
- Forgejo run #5 (id 476) on 764984e: every job that ran passed.
  - macOS Intel: 309 s. The static FFTW built in 146 s, and libuvc, the hsdaoh rebuild, the GUI and the
    packaging took 126 s.
  - FFTW: "Run-time dependency fftw3f found: YES 3.3.11", and `fftwf_execute` is in the binary.
  - libuvc: hsdaoh found "libuvc, version 0.0.9". The packaged app carries no libuvc dylib.
  - Linux arm64 11 min, Linux x86_64 5.5 min, Android 6.5 min, Windows x64 5 min.
  - mbp-m1 was asleep, so there was no macOS arm64 or universal build there either. GitHub runs them.
- New in the log, left as they are:
  - hsdaoh's dylib and its three tools print `ld: warning: ignoring duplicate libraries: .../libuvc.a`.
  - Cause: hsdaoh links libusb, then libuvc's pkg-config list, which carries libusb again (libuvc.pc
    `Requires: libusb-1.0`). With a static item in that list, CMake repeats it. Checked by configuring
    the vendored hsdaoh here against a stand-in libuvc.a: the link line is
    `libusb libuvc.a libusb libuvc.a`.
  - The linker drops the copy. The lines appear only when the deps cache is rebuilt, and they are not
    annotations. Avoiding them would mean changing the vendored hsdaoh or libuvc's pkg-config file.
- b1e8e7b drops `CMAKE_POLICY_VERSION_MINIMUM` from the libuvc build: v0.0.9 asks for CMake 3.13, and CMake
  warned that the variable was unused. The same warning from the rtl-sdr build is older.
- Pushed main to GitHub: 265212d up to this notes commit.
- GitHub run 50507929766 on 8755ff1: every job passed, 13.5 min for the whole run.
  - macOS Intel: 12 min 15 s with every cache cold. The previous runs spent 76-94 min in "Install build
    dependencies" alone.
    - Homebrew took 73 s: bottles for flac, nasm, libsoxr and opus, and openh264 built from source in 17 s.
      Nothing else was built from source, and cmake was not upgraded.
    - The minimal FFmpeg took 4 min 9 s, the static FFTW 3 min 40 s, and libuvc, hsdaoh, raylib, the GUI and
      the packaging 2 min 52 s. With the three caches filled, the Forgejo Mac needed 114 s.
  - macOS arm64 3 min. Universal: 26 s. It merged the libraries present for both architectures and copied
    the arm64-only FFmpeg, FFTW and libuvc dylibs as they are. `verify-macos-app.py` and the RTL-SDR check
    passed on both slices.
  - Windows arm64 6.5 min, Windows x64 4 min, Linux x86_64 6 min, Linux arm64 3 min, Android 4 min.
  - Annotations:
    - Three notices: GitHub's own "capacity constraints" notice on the arm64 Mac jobs.
    - Five warnings on the Intel job: Homebrew's "You are using macOS on Intel x86_64 ... Tier 3"
      notice, once per `brew install` call. There was one call for each formula the macos-15-intel image
      lacks: flac, nasm, libsoxr, opus and openh264.
- 11b4754 installs every missing macOS formula in one `brew install`, so Intel gets one notice:
  - The Apple Silicon-only fftw, libuvc and ffmpeg join the same list.
  - The count test before `"${missing[@]}"` covers macOS bash 3.2, where an empty array fails under
    `set -u`.
  - The python relink fallback retries only the formulas still missing.
  - The guard test requires the combined call and refuses any other `brew install` line. It was run
    against five broken copies of the workflow, and the step's shell was run against a stub `brew` (nothing
    missing, Intel, Apple Silicon, a failed first install).
- Left as they are, both older than this pass and only in the log:
  - `ld: warning: no platform load command found in '.../extract.o'` on Intel. nasm writes `extract.asm`'s
    object without a macOS version record. nasm's `--macho-min-os` would add one, but it is not certain
    that upstream nasm has it.
  - The compiler warnings inside FFmpeg.
- Pushed 11b4754 to the Forgejo copy first. Run #6 (id 477): every core job passed. On macmini-intel every
  formula was already there: the trace shows `(( 0 > 0 ))` and no `brew install`, with no error from
  macOS bash 3.2 under `set -u`. The Intel job took 120 s with the three caches filled.
- Found while reading the macOS warnings in those logs (all older than this pass):
  - 9238780: `parse_record_limit_timecode` (the record-limit timecode) wrote one byte past each of two
    `char` variables:
    - `%1[:/]` stores the character and then a NUL.
    - Clang had flagged it in every macOS build (`-Wfortify-source`, "destination buffer ... has size 1").
    - The separators are now two-byte buffers.
    - AddressSanitizer on the old and new function bodies: the old one stops with "stack-buffer-overflow
      ... WRITE of size 2". The new one runs clean, with the same results for eight inputs.
  - f6667d5, no behaviour change:
    - The popup and the UI-scale HUD use `CLAY_BORDER_OUTSIDE(1)` for their border widths: four values had
      been given for five fields.
    - `gui_ui_cxadc_base_rate_khz` is removed. It had no caller since 34535bd (2026-09-10).
    - The pop-out stubs `fs_restore`, `fs_capture_settings` and `fs_shutdown` are compiled only in the
      builds without pop-out windows, the only ones that call them.
  - `meson test` 78 OK after both. In the GUI's own code, the local GCC build now warns only about the
    `threading.h` thread-function cast.
- Still in the macOS logs, older and not changed here (each needs more than a one-line change):
  - The `threading.h` cast of an `int (*)(void *)` thread function to `void *(*)(void *)`. Fixing it needs
    a small trampoline in the pthread fallback.
  - `misrc_capture.c`: the "No C threads" `#warning`, `thrd_join` redefined, and an unused libFLAC string
    table.
  - `simple_capture_avfoundation.m`: the deprecated `AVCaptureDeviceTypeExternalUnknown`.
- Forgejo run #7 (id 478, 2e84a07) failed in all its guard-test jobs, and no build started:
  - The CXADC rate probe contract required `gui_cxadc_get_effective_rate_hz(card_idx, false` in
    `gui_ui.c`. That text was only in the base-rate getter f6667d5 removed.
  - The entry was added on 2026-10-02 (3bf7ff7), after the getter had already lost its callers.
  - My last guard run had come before the C edits.
  - 0bbac30 drops the entry. The UI's one rate getter, `gui_ui_cxadc_hw_rate_for_tenbit`, keeps its own entry.
  - Guard tests: 58 full and 53 static checks pass.
- Forgejo run #8 (0bbac30): the guard tests passed, and so did macOS Intel, both Linux AppImages and
  Android. mbp-m1 woke up and passed the macOS guard tests. It then fell asleep at 18:43:04 in the macOS
  arm64 job's checkout, and Forgejo failed that job as a lost runner at 18:55:59. GitHub runs arm64 and
  universal.
  - Windows x64 failed in its MSYS2 setup. pacman's mirrors stalled ("Operation too slow. Less than 1
    bytes/sec transferred the last 10 seconds"), so the transaction failed. The workflow's retry without the
    cache then stopped at once: "Trying to install MSYS2 to ...\tmp\msys64 but that already exists, cannot
    continue".
  - The retry had never worked. The first attempt always leaves its `msys64` behind, and setup-msys2 does
    not install over it.
  - d8fd6f8 adds a step between the two attempts in both Windows jobs:
    - It stops any process running from that `msys64` and removes the folder (three tries, then a clear
      error).
    - It then waits 30 s for the mirrors.
    - The network retry guard requires the step right before every MSYS2 retry. It was run against four
      broken copies of the workflow.
  - Tested on windows-pc with a throwaway workflow on a temporary branch, since deleted. A stand-in
    `msys64` held `ping.exe` running from inside it, a read-only file and a partial download. The step
    cleared it on the first try.
- Forgejo run #10 (b03e3ff): every core job passed, Windows x64 included. Its first MSYS2 attempt worked,
  so the new steps were skipped. mbp-m1 fell asleep again in the macOS arm64 job.
- Pushed main to GitHub: 8755ff1..b03e3ff. GitHub run 50530200590 on b03e3ff: every job passed, 8 min for the
  whole run.
  - macOS Intel: 3 min 52 s. The deps, FFmpeg and FFTW caches all hit. One
    `brew install flac nasm libsoxr opus openh264` took 73 s, openh264's source build included. Building
    and packaging took 136 s.
  - macOS arm64 2.5 min. Universal: 22 s. Windows arm64 7 min, Windows x64 5 min, Linux x86_64 5.5 min,
    Linux arm64 3 min, Android 3.5 min.
  - Annotations: one Homebrew Tier 3 warning on the Intel job (five before 11b4754), and GitHub's
    "capacity constraints" notice on the three arm64 Mac jobs.
