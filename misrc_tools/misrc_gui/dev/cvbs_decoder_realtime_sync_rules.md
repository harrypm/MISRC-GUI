# DEV NOTE (HARD): CVBS decoder — real-time budget, stream discontinuities, sync slicing

Status: incident-driven (2026-10-19, the "decoder chokes after 8-10 s" / shifted
top rows saga: five rounds of PLL/VBI/field-buffer changes before the root causes
were measured). Read this before touching `misrc_tools/misrc_gui/signal/gui_cvbs.c`
(the per-sample loop, `decode_line_to_pixels`, `pll_process_hsync`, the VBI model,
`deinterlace_fields`) or the display-thread feed (`gui_extract.c` -> `BUF_DISPLAY`
-> `gui_display_thread.c` -> `panel_process_all`).

Companion notes: `gui_output_verification_rules.md` (render-path verification),
session log `prompt_logs/2026-10-19_cvbs-sync-shift-root-cause_README.md`.

## The incidents (why this note exists)

1. THROUGHPUT. The panel decode (soxr 40->17.9 MHz + per-sample sync pass + per-line
   pixel decode) measured 1.08x REAL TIME on one core (`decode_line_to_pixels` alone
   56 us/line = 88% of a PAL field budget: per-pixel divisions, `cos/sin`, two window
   loops, a 64-bit division, `cvbs_rate()`). The display thread fell behind the feed;
   `BUF_DISPLAY` (up to 256 MB, no-wait "silently drop when full" policy, 160 MB/s
   fill) overran after ~8-10 s and then dropped 64K-sample (~26-line) chunks every
   few fields. Every drop is a stream jump; the PLL snap absorbed it but the frequency
   integrators ingested the wild phase error as a PERIOD measurement: the frozen
   period walked ~3.5 samples (3000 ppm), 29% of VBI trains cadence-rejected, fields
   completing at 264/337 lines, the post-VBI rows shifted horizontally. Toggling the
   decoder off let the ring drain ("works again for 8-10 s"). Playback paces through
   the same ring -> identical symptom on recorded files. The OSD "ms" value (16.8 /
   31.9 ms vs a 20 ms field) showed it on screen all along.
2. BASELINE WANDER. Measured on the raw 40 MSPS EBU HackDAC capture: after the
   vertical broad pulses the whole signal rises ~+22..26 IRE and settles over ~30
   lines (AC coupling, tau ~16 lines). With a FIXED sync slicing threshold (the
   steady-state tip/blank midpoint) the sync tips of field lines ~5-31 never crossed
   it (no H sync at all), line 32 sliced +11 samples late and each following line a
   little less as the offset decayed. Each decoded line's origin followed that error
   (the top-of-picture horizontal shift decaying over ~20 rows); the same offset made
   those rows brighter. NOT a PLL problem; the ring showed it in one look.
3. INT16 TRAP. The first clamp implementation silently never engaged: its gate used
   `levels.range` (int16). In the 16x s16 sample domain `white - tip` = 38619 wraps
   negative and the commit clamps it to 100, so the gate became `|offset| < 50`.
   Found only through a per-line trace of the measured values.
4. THROUGHPUT AGAIN (2026-12-17, v1.3.0: "PAL/SECAM decoder is unstable after 5~10
   seconds, NTSC is dead stable"). Incident 1 came back one feature at a time. The
   panel decode of 10 s of 40 MSPS signal measured (harness, i9-7980XE): v1.2.6
   0.81x, v1.2.7 0.86x, v1.2.8 to v1.3.0 1.02-1.05x for PAL and 1.23x for SECAM;
   NTSC 0.72-0.75x, because only NTSC had been given a vector pixel path
   (2026-11-23). No release carried a `LIVE profile:` line for the standard it did
   not touch, so nobody saw PAL cross 1.0x. In the GUI (simulated 40 MSPS source,
   `--debug-view`) the `[BUFMGR] DISP:` fill rose 9 % per 2 s in PAL (overrun at
   ~22 s) and 27 % per 2 s in SECAM (~7 s), 0 % in NTSC. The v1.2.9 AppImage
   measures the same as v1.3.0: the change that crossed the line is v1.2.8.
   Fix: every stage got cheaper, nothing in the sync logic changed. PAL 0.59x,
   NTSC 0.58x, SECAM 0.69x (numbers and what was done: `prompt_cvbs_pal_secam_realtime_bug.md`).
5. THE PATH NOBODY TIMED (2026-12-17, quality check of the incident 4 fix). That fix
   was measured on the panel path only: 40 MSPS in, resampled, all three standards.
   The same line decode also runs at the CAPTURE rate (Tape Decode; the CVBS feed
   when no resampler exists for the rate pair), and three things in the fix were
   wrong there and invisible through the panel:
   - the new vector pixel loop was offered on every pixel and could never form a
     group (40 MSPS is 2.26 samples per PAL pixel): line decode +31 %, Tape Decode
     PAL 1.07x -> 1.30x of real time, NTSC 1.00x -> 1.24x;
   - the SECAM carrier table was keyed on the self-calibrated rate, a different
     double on most lines of a direct feed: rebuilt on 59 % of them;
   - the new resampler also took inputs SLOWER than the panel rate, where 0.75 of
     the lower Nyquist frequency ends inside the colour subcarrier (PAL at 10 MSPS
     kept 0.37 of it).
   All three were found by reading the code, none by a measurement. Fixed the same
   day; rule 1 now names both paths and rule 10 the cache keys.
6. LEVELS: FIXED HELD THE START OF THE STREAM (2026-12-17, found by the quality
   check, older than v1.3.0). Fixed takes black and white once and holds them. It
   took them from the first buffer after a cold start (the seed of
   `cvbs_get_sync_threshold`: the first 26 lines at 40 MSPS) and, with the 50 ohm
   input, the gain from the first line that had a sync span. Over random start
   positions that held black 7 IRE low on the synthetic bars from every start;
   -10.0 to -0.3 IRE off on the HackDAC PAL capture and -21 to +0.6 on the NTSC
   one; and on an AC-coupled 50 ohm NTSC input 217 of 960 starts gave a picture
   that stayed wrong. Fixed now latches after lock (rule 11). The first version of
   that rule still held black 2.1 IRE high on one real start in 48, and more than
   1 IRE off on 1 to 13 starts per path. Only a capture shows that: the porch
   reading prefers lines near the committed level, so while that level is wrong
   the readings walk with it and can agree on the way. The synthetic porch reads
   the same on every line. The rule now also waits for the committed level.

## HARD RULES

1. REAL-TIME BUDGET IS A CONTRACT. The video panel's whole cost per field (resampler
   + per-sample pass + per-line decode) must stay well under the field budget (PAL
   20 ms / NTSC 16.7 ms) on ONE core with headroom for the other panels: target
   <= 0.5x real time measured headlessly. Any change to the per-sample loop or the
   per-pixel loop lands WITH a before/after `LIVE profile:` line from the harness
   (`gui_cvbs_test.exe --panel` on a real capture, see Verification). Reference after
   the 2026-10-19 rewrite: 13-15 us/line, total 0.40-0.43x real time.
   Reference after 2026-12-17 (i9-7980XE, 10 s at 40 MSPS, `--panel --full`): PAL
   14.7 us/line, 0.59x; NTSC 16.9 us/line, 0.58x; SECAM 20.6 us/line, 0.69x. That
   is above the 0.5x target: what is left is the per-sample sync pass (2.3 s of
   10 s), the resampler (1.35 s) and the pixel loop (1.2 s). Do not spend it.
   MEASURE ALL THREE STANDARDS, every time: a change to shared code (luma kernel,
   pixel loop, sync pass, resampler) lands with PAL, NTSC and SECAM lines, also
   when it was made for one of them (incident 4).
   MEASURE BOTH PATHS, every time (incident 5): the panel path (`--panel`) and the
   capture-rate decode (the same command without `--panel`; Tape Decode runs this
   line decode with `decoder_mode` TAPE), and at least one input rate that is not
   40 MSPS. Reference 2026-12-17 for the capture-rate decode (10 s at 40 MSPS,
   `--full`, CVBS mode): PAL 38.5 us/line, 1.11x; NTSC 95.3 us/line, 2.02x; SECAM
   37.1 us/line, 1.09x. That is above real time, as in v1.3.0; the CVBS decoder
   runs it only when no resampler exists for the rate pair. Tape Decode ran there
   too (16 synthetic fields at 40 MSPS: PAL 1.14x, NTSC 1.06x; v1.3.0 1.07x /
   1.00x) and now converts a faster capture to its tape family's rate first
   (`video_tape_target_rate`: 20 MSPS for VHS / Video8 / Betamax, 24 MSPS for
   S-VHS / Hi8 / U-matic). Reference for that, same 16 fields at 40 MSPS in, one
   core: PAL 0.59x, NTSC 0.75-0.77x, SECAM 0.69-0.70x at 20 MSPS; PAL 0.89-0.91x,
   NTSC 0.82-0.83x, SECAM 0.85-0.86x at 24 MSPS, which leaves little headroom.
   A FEW PERCENT IN CODE YOU DID NOT TOUCH IS BRANCH PLACEMENT. On Intel's Skylake
   family (this i9-7980XE; Skylake to Cascade Lake per Intel's notice 000055650,
   the "Jump Conditional Code" erratum) a jump that crosses or ends on a 32-byte
   boundary costs a trip through the slow decoder, and which jumps do so changes
   with every edit anywhere in the file, the test file included (the harness
   compiles both as one unit). Measured 2026-12-17: the same panel-path source in
   three harness builds, 0.58x, 0.60x and 0.62x (PAL). Before believing a delta
   under 10 %, build both sides with `-Wa,-mbranches-within-32B-boundaries` (GCC;
   clang: `-mbranches-within-32B-boundaries`) added to compile AND link flags and
   compare those: 0.53x against 0.52x for the first two above. The harness and
   `misrc_gui` are different binaries with different placement, so a harness delta
   of that size says nothing about the GUI either way. Since 2026-12-17 GCC
   release builds for x86 Linux and Windows carry the option (meson option
   `branch_padding`, see Contracts): meson builds of `misrc_gui` and of the test
   harness are padded, and a harness built by hand is padded only if given the flag.
2. NOTHING PER-LINE-CONSTANT INSIDE THE PIXEL LOOP. `decode_line_to_pixels` pass 2
   runs ~18M times/s: no divisions, trig, rate lookups, `cvbs_us_to_samples`, or
   window loops per pixel. Window quantities are PREFIX-SUM differences
   (`g_pf_s/c/n/i/q`), reciprocals are per-line / per-window-length tables, the window
   centre is an exact Bresenham walk. Keep the luma FIR in the outer-taps /
   inner-samples form (it vectorises at -O3; the per-sample inner reduction did not).
3. A STREAM JUMP IS NOT A PERIOD MEASUREMENT. Width-classified H syncs always SNAP
   the phase (jump recovery), but every frequency integrator (AUTO `phase_integral`,
   FIXED acquisition integral, FIXED `fixed_period_ema`, transitional EMA) only accepts
   a GOOD sync (|phase_error| < lock_threshold). Never feed a wild error into a period
   estimate. `stream_jumps` (locked H > 0.3 line off prediction) is surfaced in the
   Stats OSD as `jumps:` - a clean feed reads 0; a climbing value means the FEED is
   dropping (`[BUFMGR] ... DISP:fill%/waits/drops` on stderr every ~2 s), not that the
   PLL is broken. Diagnose the feed first.
4. SLICE SYNC LIKE A CLAMPED SEPARATOR. The sync threshold is the committed tip/blank
   midpoint PLUS the current line's measured back-porch offset (`dc_offset`, measured
   mid-line the moment the porch is complete, gated on PLL lock and a plausible
   tip-to-porch swing 0.35..1.6x nominal, |offset| < one swing). The same offset
   shifts that line's luma black (DC restoration). Do not go back to a per-field or
   per-chunk constant threshold: real sources wander by tens of IRE across the VBI.
   The field blanking commit prefers the on-baseline lines (clean subset) so a sag
   never biases the committed black.
5. THE VBI BOUNDARY IS A CADENCE, NOT A PULSE. A field boundary candidate is only
   evaluated after a pre-EQ train (>= 3 EQ at half-line cadence) is followed by three
   broad pulses at half-line cadence (`v_run == 3`), as in the RF decoder
   (`rf_vertical_start`). Never trigger on "first EQ-width pulse after an H": real
   signals produce stray EQ-width pulses. Candidates must equal accepted + rejected.
6. FIELD BUFFERS: NO STALE ROWS. A new anchored field clears its destination buffer
   and resets its valid-row count; the deinterlacer weaves/bobs only the valid rows of
   each field and never writes past `frame_height` (625/525 are odd: the bob paths
   bounds-check the last odd row - the first version crashed `gui_cvbs_baseband` with
   0xc0000005). The OSD deinterlace label comes from `last_weave`, not the ready
   flags (the current field's flag is cleared at its start).
7. INT16 LEVEL FIELDS ARE NOT SAFE FOR RANGES. `cvbs_levels_t.range` and friends are
   int16; the s16 (12-bit<<4) domain exceeds them. Any new gate/ratio on signal levels
   computes in int32/double from `white_level - sig_min` (or the committed swing
   `porch_level - sig_min`), never from `levels.range`. The commit's range clamp now
   saturates instead of wrapping.
8. NO FILE I/O ON THE DISPLAY THREAD. `CVBS_LIVE_DIAG` (periodic 2 MB PPM + state
   dumps) is 0 in the GUI build; the headless harness defines it to 1 before including
   the decoder. Do not add logging/dumps to the decode path that run in the GUI.
9. MEASURE BEFORE THEORISING. The 2026-10-19 saga spent four rounds on plausible
   PLL/VBI/buffer theories. The facts came from: the diag ring (per-line phase error
   -> which lines have no sync / arrive late), the row-edge scan of the woven frame
   (which rows shift and by how much), the raw-signal probe (per-line levels and
   pulse widths around a VBI), and the throughput profile. Run those BEFORE changing
   decoder logic, and put the numbers in the prompt log.
10. WHAT IS KEPT BETWEEN LINES IS KEYED ON WHAT A FIELD COMMITS, NEVER ON THE
   MEASURED RATE. On a direct feed `cvbs_rate()` is the self-calibrated rate and
   moves by a few Hz on most lines. Anything cached across lines (the SECAM filter
   set, the SECAM carrier table) either compares it through a threshold
   (`CVBS_SECAM_RECENTRE_HZ`) or does not depend on it: an exact compare rebuilds
   on every line, and at 40 MSPS through the panel, where the rate is trusted and
   constant, nobody sees it (incident 5: 1,564 table builds in 12 fields, 12 after
   the fix; `check_secam_carrier_table` holds it).
11. LEVELS: FIXED HOLDS WHAT SETTLED FIELDS AGREE ON, NEVER THE START OF A STREAM
   (incident 6). What Fixed holds is measured once and never corrected. Both
   latches wait for the same evidence, decided by one function
   (`cvbs_fixed_wait_field`; the rule and its reasons above `CVBS_FIXED_AGREE` in
   `gui_cvbs.c`):
   - `CVBS_FIXED_FIELDS` (3) whole fields in a row, each settled, whose readings
     lie within `CVBS_FIXED_AGREE` (1.5 %) of the sync depth of each other. Whole:
     the field ended on a verified boundary and three quarters of its lines were
     measured under lock. Settled, direct path: three quarters of the lines started
     within `CVBS_PORCH_TRIM` samples of their sync, AND the committed porch level
     before the field agrees with the field's reading, within the same tolerance.
   - Then the direct path holds that field's back porch as black and 90 % of the
     way to that field's luma peak as white; the 50 ohm receiver holds that
     field's mean sync span as its gain.
   - No such run by the `CVBS_FIXED_MAX_WAIT`th (25th) whole field: the direct
     path holds what Auto shows at that moment, the receiver that field's span.
   - Until the latch Fixed shows Auto's levels. Switching to Fixed with a picture
     up holds what is on screen at once.
   Do not latch from fewer fields, from a field that is not whole, or from the
   trackers' smoothed values at the moment of agreement (they still carry the
   acquisition). Do not drop the committed-level condition: the porch reading
   prefers lines near the committed level (rule 4), so on a real AC-coupled
   capture a wrong committed level drags the readings with it and three of them
   can agree on the way (incident 6: +2.1 IRE held).
   Measured 2026-12-17, the rule as built, held black minus Auto's settled porch
   after 40 fields, 48 random starts per path on the HackDAC PAL and NTSC test
   captures (MISRC v1.5, 40 MSPS): PAL CVBS +0.08..+0.32 IRE, Tape Decode
   -0.13..+0.32, 50 ohm -0.01..+0.28; NTSC CVBS -0.06..+0.22, Tape Decode
   +0.03..+0.25, 50 ohm -0.39..+0.17. Before the fix -10.4..-0.15 IRE (PAL) and
   -21.4..+0.9 (NTSC); the first version of the rule up to +2.10 IRE (PAL) and
   -4.37 (NTSC 50 ohm). It latched after 6.9 to 10.5 fields on average on the
   CVBS and Tape Decode paths, 16.8 to 21.5 with 50 ohm. Every start that had not
   latched by field 40 had accepted 0 to 18 fields by then, in Auto as well.
   On the synthetic bars, 480 random starts per case, 40 fields (SECAM 14, the
   fixture's limit), held value minus its median over the starts: black -5..+3
   counts (32 per IRE) and white -4..+7 on every CVBS and Tape Decode case but
   SECAM CVBS, black -5..+13 there; the 50 ohm gain -0.15..+0.30 % with no
   coupling corner, 100 Hz, 6 kHz, and NTSC at 8 kHz, -0.59..+0.31 % for PAL at
   8 kHz. Latched: all 480 starts in every DC-coupled PAL and NTSC case except
   NTSC Tape Decode (479), PAL 50 ohm at 6 kHz (465) and at 8 kHz (354); SECAM
   CVBS 368 and Tape Decode 463 within 14 fields. Coupled at 160 Hz with a dark
   stripe at each field end, where no three fields agree, 260 PAL starts latched
   at the end of the wait, black -0.31..+0.50 IRE around their median, and no
   NTSC start had a whole field in 40 (open item 13). Where a picture ends up off
   the settled one, Auto's picture from the same start is off the same way.
   WHEN CHANGING THIS, MEASURE IT THE SAME WAY: random start positions, never a
   grid (the wrong starts lie in narrow bands); real captures as well as the
   fixtures (the fixture's porch reads the same on every line, so the clean
   subset never matters there, and the 2.1 IRE case exists only on a capture);
   Fixed against Auto from the same start (a start that is wrong in both is an
   acquisition problem); and a mutation check of the tests (Contracts).

## Verification procedure (mandatory for any decoder/sync/feed change)

Commands below are written for Windows (`build-local\gui_cvbs_test.exe`,
`scripts\build-local.ps1`). On Linux and macOS the same steps use
`build-local/gui_cvbs_test` and `scripts/build-local.sh`; the flags are the same.

1. Extract a real capture to raw s16 (FLAC headers say 40 kHz; `-t` is in header
   seconds: `ffmpeg.exe -t 20000 -i <flac> -f s16le -acodec pcm_s16le out.raw` = 20 s
   at 40 MSPS = 1.6 GB). Reference capture: the 1-minute EBU PAL HackDAC file
   (`cvbs-pal-ebu_2026.10.19_18.02.31_Video_RF_12-bit.flac`).
2. Headless EXACT GUI path (soxr to 4x fsc + FIXED sync + full frame), from a scratch
   dir so the diag dumps land there:
   `build-local\gui_cvbs_test.exe --pal --rate=40 --s16 --panel --full --ppm=out.ppm out.raw`
   Required: `accepted=N rejected=0`, every bar within +-1 deg of the EBU vectors with
   coherence ~1.00, `fixed=` period flat across the dumps, `LIVE profile` total
   <= 0.5x real time, `dc=` small mid-field.
   Then the same command WITHOUT `--panel`: the capture-rate decode (rule 1). Its
   `LIVE profile` line goes in the prompt log beside the panel one, for PAL, NTSC
   and SECAM. And once with `-DCVBS_AVX2=0` added to the C flags: that x86 build
   runs the plain C loops, which is what Apple Silicon and Linux arm64 run.
3. Row-edge scan of the woven frame (`python misrc_tools/test/cvbs_row_edges.py out.ppm
   [rows...]`: per-row left/right edge of the white bar + row mean luma): the first
   picture rows must sit at the same x as mid-frame and bottom rows; row luma flat.
   Raw-signal probe around a VBI (per-line levels + pulse widths/kinds at the
   steady-state threshold): `python misrc_tools/test/cvbs_vbi_probe.py out.raw 0.30`.
4. Diag ring in `cvbs_live_diag_N.txt`: H syncs present from the first post-VBI
   lines (PAL from ~line 6-9), per-line phase error ~0; the `dc` clamp trace shows
   `acc=1` on normal lines.
5. `meson test -C build-local` (every test; 78 on 2026-12-17) and `scripts\build-local.ps1` smoke.
6. GUI: run >= 60 s on playback AND live; OSD Minimal "ms" well under the field
   budget; OSD Stats `jumps:` stays 0 and `VBI rej` does not climb; user confirms.
7. GUI without hardware, once per standard (`pal`, `ntsc`, `secam`), >= 60 s each:
   `misrc_gui --config <scratch.json> --debug-view --simulate-device misrc
   --select-device "MISRC (simulated)" --gen-system pal --panel-view a:video
   --video decoder=cvbs,system=pal --auto-capture`, stderr to a file. Every
   `[BUFMGR] ... DISP:fill%/waits/drops` line (one per ~2 s) must read `0%/0/0`. A
   fill that climbs means the display thread is slower than the feed, whatever the
   harness said. Do this on an otherwise idle machine: a compile job on all cores
   makes the fill wander (seen 2026-12-17, up to 64 %, no drops) and proves nothing.

## Contracts in force

- `gui_cvbs_profile_get()` + the harness `LIVE profile:` line (throughput split).
- `stream_jumps` counter (Stats OSD `jumps:`), `dc_offset` (`dc=` in LIVE line and dumps).
- `misrc_tools/test/gui_cvbs_test.c`: synthetic PAL/NTSC colour + no-burst contracts,
  damaged-VBI cadence reject, full-view hybrid contracts, render-blit contract, and the
  `--panel` live diagnostic with per-bar U/V, profile and PPM dump.
- Vector paths (2026-12-17). x86-64 built with GCC or clang (Linux, Windows UCRT64,
  Intel macOS) runs AVX2 versions of the pixel loop (`cvbs_pixels4`), the SECAM band
  filter, discriminator and luma notch, and the resampler's dot product, chosen at
  run time. Every other target (Apple Silicon, Linux arm64) runs the plain C loops
  beside them. `check_vector_paths_match` decodes PAL, NTSC and SECAM fixtures both
  ways (`g_cvbs_vector`) and requires the same frame to one code value, so the two
  cannot drift apart; a new vector kernel needs its plain C twin and a case there.
  The arm64 builds get the resampler, the SECAM mixer table, median and notch
  look-ahead, but not the vector kernels: not measured on arm64 yet.
  The switch is `CVBS_AVX2` (`-DCVBS_AVX2=0` builds the plain C paths on x86) and
  the run-time test `cvbs_vector_supported()`. The vector pixel loop is offered
  only within 25 % of one sample per pixel (`cvbs_pixels4_scale_ok`): 17.9 MSPS
  PAL / SECAM and nearby rates, not the capture-rate decode, where no group of
  four exists and offering it cost 31 % (incident 5). The cases in
  `check_vector_paths_match` cover 16, 17.9, 20 and 40 MSPS.
- Panel resampler (2026-12-17): `cvbs_poly_*`, a rational polyphase FIR (40 MSPS ->
  17.9 / 14.3 MSPS, 80 / 112 taps, pass band 0.75 x the output Nyquist, 70 dB) replacing soxr for
  small rate ratios; other input rates (28.636 MSPS CX cards) still use soxr.
  `check_panel_resampler`: exact rate, level from the first output, flat to fsc +
  1 MHz, alias below -54 dB, same output for any block size and for both paths.
  Rate REDUCTIONS only (2026-12-17 quality check): an input at or below the panel
  rate keeps soxr, whose pass band runs to 0.95. The test also holds the int32
  headroom (largest absolute coefficient row sum 1.94 / 1.97, overflow at 4.00) and
  that a full-scale edge clips at the rails instead of wrapping, in both dot
  products. x86 without AVX2 runs an SSE2 dot product: keep it as intrinsics, the
  compiler's own version of the plain loop measured 15-16 % slower (1.09 s against
  0.95 s per 10 s at 17.9 MSPS, 1.21 s against 1.04 s at 14.3 MSPS, branch
  placement controlled).
- SECAM carrier table (2026-12-17): `check_secam_carrier_table` decodes 12 fields
  of a 40 MSPS direct feed (self-calibrated rate) and requires at most two table
  builds per field (rule 10).
- Tape Decode rate (2026-12-17): `check_tape_decode_rate` holds the family table
  (20 / 24 MSPS), the ratios (exact where the rates reduce; from a CX card's
  28.636 or 35.795 MSPS the nearest short ratio within 1 ppm, and only for Tape
  Decode, whose rate stays untrusted), the 2 % margin below which nothing is
  converted, and the decoded bars for nine family / rate / standard cases, three
  of them against the same fixture generated at the decode rate.
- Levels: Fixed (2026-12-17, rule 11): `run_fixed_wait_rule` (the rule on its own:
  three in a row, what breaks a run, what counts towards the wait, Auto's levels
  at the end of it), `run_fixed_level_commits` (the direct path's latch field by
  field, including the replay of the real capture that showed incident 6's
  2.1 IRE tail), `run_fixed_gain_fields` (the receiver's latch),
  `run_fixed_cold_starts` (nine cases from random start positions plus the
  positions that broke earlier versions; every latched start must hold the
  settled level, every case must latch somewhere and three quarters of all
  starts within 14 fields), `run_fixed_wandering_level` (a level that never
  settles). Mutation-checked: without the committed-level condition
  the replay holds +2.12 IRE and fails; with the end of the wait holding the
  field's own reading instead of Auto's levels, the drift case and the wandering
  case fail (+1.7 IRE). Older Fixed tests stay: `run_fixed_rgb_black`,
  `run_50ohm_fixed_levels`, `run_cold_field_end_offset`.
- Branch padding (2026-12-17): meson option `branch_padding` (feature, `auto`).
  Auto adds `-Wa,-mbranches-within-32B-boundaries` to compile and link
  arguments for GCC release builds on x86 Linux and Windows when the compiler
  accepts it, and logs `Branch padding (Intel JCC erratum): on`; debug builds,
  clang (macOS, Android) and other CPUs are unchanged. `enabled` fails where it
  cannot be used, `disabled` builds without it. Cost: `misrc_gui` 0.94 % larger
  (64 KB of text) and 0.75-1.09 % more instructions executed on the CVBS panel
  path, all of it padding. Gain on Skylake-family Intel: 10-13 % on that path.
  Not built on Windows yet.

## Open after the 2026-12-17 quality check

Numbers, method and tables: `prompt_cvbs_pal_secam_realtime_bug.md`, sections "Quality check of the fix" and
"Follow-up". The user answered the check the same day, point by point: "1 all formats should be 20/24msps
downsampling", "2 if it does not cost anything this seems useful for Win/Linux", "3 I see the value here it
would need key dev notes and regresson testing", "4 ? expand on the value of this", "5 let's tab and go over
later". Items 1, 2 and 5 below are done, 3 and 4 are tabled, 6 has its answer in the prompt log.

1. DONE: TAPE DECODE AT 20 / 24 MSPS (user's point 1). It decoded at the capture rate and did not keep up at
   40 MSPS on the i9-7980XE, in v1.3.0 already (the display buffer filled in 12 to 28 s, then blocks were
   dropped). A faster capture is now converted to its tape family's rate first (rule 1 has the numbers). The
   rate stays untrusted: a tape's line rate is the deck's, and the decoder measures it as it does on a
   capture made at that rate. Not done: a real tape through it; the 24 MSPS families leave little headroom
   (rule 1); the network monitor (item 12).
2. DONE: BRANCH PADDING (user's point 2). A meson option, on by default for GCC release builds on x86 Linux
   and Windows (Contracts). It is not free: about 1 % more code and instructions everywhere, 10-13 % faster
   on Skylake-family Intel. Built on Windows in run #2 of the internal CI copy (2026-12-17: MSYS2 GCC 16.2
   takes the option, smoke tests pass); not timed there, nor on a CPU without the erratum.
3. TABLED BY THE USER (point 5, 2026-12-17): PLAIN C MARGIN. The plain C build (arm64, x86 without AVX2;
   `-DCVBS_AVX2=0`) measured PAL 0.87x, NTSC 0.75x, SECAM 0.87x on this CPU through the panel: under real
   time here, not on a slower core. arm64 is still unmeasured; the pixel loop would need a NEON twin.
4. TABLED BY THE USER (point 5): NTSC HUE BY INPUT RATE (in v1.3.0 too, untraced): through the panel the
   green bar of the NTSC fixture carries 0.11-0.18 blue at 16, 50, 64, 100, 120 and 140 MSPS in, against
   0.00-0.07 at 8, 10, 12, 20, 28.636, 40 and 80. Both resamplers give the same values, so it is not the
   resampler; the fixture generator itself has not been ruled out. Also tabled: the length of
   `decode_line_to_pixels`, `gui_cvbs_process_buffer` and `cvbs_secam_decode_line`.
5. DONE: LEVELS: FIXED NO LONGER TAKES ITS LEVELS AT THE START (user's point 3): incident 6, rule 11,
   Contracts. WHEN MEASURING ANYTHING AT COLD START, USE RANDOM START POSITIONS: a regular grid of starts
   showed a difference between the two resamplers that was not there (the bad starts lie in narrow bands,
   and the resamplers cut the stream into blocks about one line apart).
6. THE SUITE IS ONLY EVER RUN IN GCC BUILDS (user's point 4 asked what running it elsewhere is worth; the
   answer is in the prompt log). CI runs `meson test` in the Linux x86-64 job; Windows x86-64 is GCC as
   well; Windows arm64 and macOS are clang builds that never run it. Built with clang 14 on Linux the suite
   now passes (2 min 35 s; GCC 2 min 16 s): its one failure, in `run_cold_field_end_offset`, was item 5 at
   start position 0. The fixtures still differ by a few counts from build to build under `-ffast-math`, so a
   clang CI run could find the next such case before a user does. Nothing changed in CI.

Found during the follow-up, older than it, not changed:

7. REAL NTSC CAPTURE, COLD START: about one start in eight (HackDAC NTSC test pattern, 40 MSPS) accepts no
   field within 40 fields, and some take about 50. v1.3.0 the same: over 96 random starts and 150 fields,
   4 never accepted a field in v1.3.0, 3 now. Starts to reproduce with: 1636659 and 1885160 (samples into
   the capture).
8. 50 OHM RECEIVER ON THE DC-COUPLED REAL NTSC CAPTURE tears rows, in Auto and in Fixed. 4 of 48 random
   starts accepted no field in 40; at start 1641248 the adaptive span collapses to about 3,340 counts (about
   5,850 when settled) at field 23.
9. AUTO RECOVERS SLOWLY FROM A HIGH PORCH SEED. The porch reading prefers lines near the committed level
   (the clean subset, rule 4), so a level committed during a bad acquisition pulls the readings with it.
   Real PAL capture, 50 ohm, start 2792762: the committed porch reached +13 IRE before the first accepted
   field and was still +1.3 IRE 13 fields later, Auto's black +3 IRE. Fixed waits that out (rule 11); Auto
   shows it.
10. SECAM CVBS PATH, COLD START: after 14 fields, 17 of 240 random starts of the synthetic SECAM bars give a
   picture more than 0.10 off the settled one (8 of 240 in Tape Decode), in Auto and Fixed alike; some start
   in a displaced-line state.
11. PAL 50 OHM WITH AN 8 KHZ COUPLING CORNER, COLD START: after 14 fields, 71 of 240 random starts give a
   picture more than 0.10 off the settled one in Auto (69 in Fixed, which holds the right gain).
12. DONE (2026-12-19, 63f54c6): THE NETWORK MONITOR'S VIDEO PATH (`net/gui_monitor_video_server.c`)
   decoded Tape Decode at the capture rate and converted CVBS through its own libsoxr. It now goes through
   `gui_cvbs_process_converted`, the panel plugins' own two conversion paths picked by decoder mode
   (`cvbs_decode_at_panel_rate`: 14.3 / 17.9 MSPS, trusted; `cvbs_decode_at_tape_rate`: 20 / 24 MSPS,
   self-calibrated), so the polyphase filter serves it as it serves the panel. Tape Decode clears the
   trusted flag on every block: the monitor switches one decoder between the modes. A decoder with a
   monitor frame sink no longer writes the panel's timing counters (`cvbs_panel_accounting`), which both
   threads wrote before. `check_monitor_converter`: fed the same blocks, the monitor's path gives the
   plugin's picture byte for byte in all four cases.
13. NTSC, AC-COUPLED AT 160 HZ WITH A DARK STRIPE AT EACH FIELD END (synthetic stress case of the cold-start
   sweep, CVBS direct path): after 40 fields 342 of 480 random starts give a picture more than 0.10 off the
   settled one, in Auto and Fixed alike, and no start completes a whole field (verified boundary, three
   quarters of its lines measured), so Fixed never latches there. PAL in the same case: 95 starts off, 260
   latched at the end of the wait. Not seen on a capture; Auto is unchanged by this work; not compared with
   v1.3.0.
14. DONE (2026-12-19, 0114376): THE DECODER SUITE PRINTED `FAIL` LINES WHEN IT PASSED. They print as
   `note ... (more than 0.14 off; not asserted)` now; the two `FAIL` prints that precede an assert stay.
   The original finding: `check_bars` in `test/gui_cvbs_test.c` prints
   every colour channel of a bar more than 0.14 off as `FAIL <case> bar N ch N`, and asserts only the hue
   order and the limits for bar 7 (since 83a97e8, 2026-10-19). Every build prints about 20 of them (the
   SECAM fixtures, and blue in bar 5 of NTSC), with the same values as a run made before the follow-up;
   clang prints one more (SECAM studio bar 5, 0.151). Someone reading a CI log can take them for failures.

Found in the release check (2026-12-18), not changed:

15. NTSC THROUGH TAPE DECODE, COLD START (synthetic bars at 40 MSPS, DC-coupled, 480 random starts, 40
   fields each): one start is still scrambled at the end (bar margin 0.05, against 0.20 to 0.35 for every
   other start; 2 fields accepted, 8 rejected). It is the same start, with the same numbers, in Auto and in
   Fixed, so item 5 did not cause it. The other 479 end within 0.05 of the settled Auto picture. Fixed held
   its levels in 479 starts, after field 4 to 21 (mean 7.3), black within +0 to +3 counts and white within -2
   to +7 counts of Auto's settled levels (32 counts = 1 IRE). Start to reproduce with: 154196 samples into
   the fixture (start 220 of the fixed-seed sweep). Tape Decode is hidden in the UI; not compared with
   v1.3.0, whose Tape Decode ran at the capture rate (item 1).

## Backlog (user-prioritised, 2026-10-19)

1. DONE (2026-10-20): player-mode drag-and-drop of capture files - per-channel
   panel zones + audio-rate monitor source in one drop (user-confirmed); see
   `playback_drag_drop_audio.md`.
2. DONE (2026-10-20): the Windows move/resize freeze - a subclassed window proc
   drives render-only WM_TIMER frames inside DefWindowProc's modal loop
   (user-confirmed); see `windows_modal_resize_render.md`.
3. Sync robustness on real media: live decode still loses sync on some 4:3 material
   (e.g. anime with fast action) and trips a little on the Philips test pattern.
   Capture those as raw excerpts and run the Verification procedure on them; expect
   level/threshold interaction with high-contrast content and large luma swings next
   to the sync (front-porch clamp window, tip tracking during whites), plus
   head-switching/tape sources needing the RF decoder's split-broad recovery ported.
4. SHIPPED (2026-10-20, colour user-verified on a real capture): the SECAM FM-chroma
   decoder - the tbc-tools secamdecoder pipeline ported to the streaming per-line
   decode (bell-free picture demod, causal pre-warped de-emphasis IIR, porch
   calibration + ident ladder, rails/concealment, one-line hold), a SECAM entry in
   the CVBS System dropdown (+ the persisted `video_system` setting + a one-slot
   panel view-state cache so view switches keep the decoders alive), the OSD SECAM
   diag line, and physically-correct harness fixtures. The reported vertical
   rolling was FIXED (2026-10-21, headless on the user's real baseband EBU
   SECAM capture): three root causes, all measured - the harness --panel
   mode never applied --secam (decoded in PAL), the VBI classifier's width
   bands break on the AC-coupling baseline sag through the vertical
   blanking (sag-inflated EQs crossing the 3.5 us EQ/H edge; the 3rd+ broads
   suppressed below the per-line threshold - fixed with cadence-assisted
   reclassification + the 2-broad handshake), and the system soxr's INT16
   output dithers with a run-varying seed (fixed: FLOAT32 output +
   deterministic conversion). VERIFIED: 364 accepted fields, calibration
   within 206 Hz, bars matching the EBU reference angles; the PAL control
   stays 499/499. Full record: `secam_fm_chroma_decoder.md` (the baseband
   rolling section) +
   `prompt_logs/2026-10-20_secam-fm-chroma-port_README.md`.
