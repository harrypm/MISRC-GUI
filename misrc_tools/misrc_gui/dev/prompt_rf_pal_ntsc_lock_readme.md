# RF Preview: PAL / NTSC sync and colour lock (SECAM-style robustness)

## Request (harrypm, 2026-12-06)

> I think the SECAM decoder code for sync/tbc is better then PAL/NTSC's code right now
> SECAM seems more robost in keeing sync/bust colour lock
> use some realistic samples ... This PM5544 one is a mess
> Munday should be much more stable ... improve it ... I will visually confirm

## Findings (measured, real captures)

Meter: `rf_lock_meter/rf_lock.c` - the GUI's exact path (gui_rf_resampler ->
gui_rf_decoder_process, int16 input like the worker), counting frames, colour
frames, field rejects by reason, colour losses by reason, frame period, and
(debug build, `-DRF_LOCK_DEBUG`) per-field H jitter = |2nd difference| of the
measured line starts (ns).

Real-content captures used (not test patterns; the NV-HS930 PM5544 set is a
damaged tape and is not a reference):

| Capture | Std | Path |
|---|---|---|
| Munday "Walking Around Garden" home video | PAL SP | `L:\From cloud\000 Demo Tapes\Munday_Demo_Tape_VHS-SP\RF Data\Munday-Walking-Around-Garden_Video_RF_DdD_40msps_16-bit.ldf` |
| Gatorade advert tape 1996 | PAL | `E:\Gatorade Advert Tape 1996\FM RF Capture & Decoded Master\2024.08.10-04.23.58-rf-video-40msps.flac` |
| Munday demo snip | PAL SP | `L:\000 RF Captures & Decode Stuff\Decode_Verification_Test_Data\Munday_VHS_PAL_SP\...snip-1-2-frames.flac` |
| Sony SLV-N71 sample | NTSC | `E:\Chrome Dump\2024-2025 Downlaods\sony_slvn71-sample.flac` |
| Panasonic AG-2570 sample | NTSC | `E:\Chrome Dump\2024-2025 Downlaods\panasonic_ag2570-sample.flac` |
| Daimler Chrysler tape 03 | NTSC SP | `L:\000 RF Captures & Decode Stuff\Diamler_Chrysler_NTSC_SP\..._20msps.flac` (20 MSPS) |
| NTSC reference (video from ~2:30) | NTSC | `L:\000 RF Captures & Decode Stuff\Tape_Decoding_Ref_Snips\NTSC\2024.09.12-19.05.13-rf-video-40msps-8-bit.flac` |

FLAC headers store the rate / 1000 (40000 = 40 MSPS); ffprobe each first.

### 1. H sync timing (the "stable" part)

PAL took 0.3 x falling + 0.7 x (rising - running width); NTSC the midpoint.
A pulse whose width fell outside 4.0-5.5 us fell back to the bare FALLING
edge: a noise dip before the sync lengthens the pulse and moves that edge
early, so the whole line lands up to 2.4 us (~15-35 px) off. SECAM always
used the rising edge (minus 4.7 us x tape speed) and never did this.

Line-to-line jitter, median / p95 / worst field's p95 (ns):

| Tape | current | SECAM edge | guarded (shipped) |
|---|---|---|---|
| Munday garden PAL | 11.5 / 109 / **2039** | 11.5 / 40 / 74 | 11.1 / 45 / 106 |
| Gatorade PAL (120 s) | 17.7 / 57 / **2412** | 20.5 / 72 / 190 | 17.7 / 57 / 153 |
| Munday snip PAL | 9.1 / 30 / **1063** | 11.3 / 39 / 53 | 9.1 / 30 / 79 |
| Sony NTSC | 17.7 / 46 / **1704** | 26.3 / 60 / 82 | 21.2 / 52 / 152 |
| Panasonic NTSC | 20.5 / 56 / **1701** | 26.1 / 63 / 87 | 22.4 / 60 / 118 |
| Daimler NTSC (60 s) | 14.7 / 49 / **2442** | 24.5 / 65 / 122 | 14.8 / 49 / 158 |
| NTSC ref | 12.4 / 42 / 59 | 12.9 / 45 / 63 | identical |
| EBU bars VHS SP | 11.8 / 36 / 58 | 15.9 / 49 / 78 | identical |

Shipped: **guarded** - the blend only while both edges agree (width within
0.3 us of the learned width, which only learns from agreeing pulses),
otherwise the rising edge alone. Keeps the old typical jitter, removes the
microsecond outliers. SECAM's own path is unchanged.

### 2. Colour lock

PAL / NTSC decided colour per field from scratch (all valid bursts' phases
must agree: coherence > 0.40 PAL / 0.65 NTSC), no memory; SECAM keeps its
line identification across fields (flywheel, 32 fields) and holds colour on
coverage. Shipped (SECAM-style):
- track rotation remembered per field parity (an unclear field keeps the
  remembered step when that makes its bursts agree better);
- acquire at the old coherence, hold down to half of it (still ~3-5x the
  random-phase floor ~0.06, so monochrome / noise stays grey);
- in a held field, lines whose burst is > 90 degrees from the field's
  consensus go grey (flipped-burst runs).

Frames with colour, before -> after:

| Tape | before | after |
|---|---|---|
| Gatorade PAL (4 min) | 39.6% (grey run 682 frames) | 92.4% (105) |
| Munday garden PAL | 65.6% (grey run 124) | 100% |
| Sony NTSC | 95.1% | 99.6% |
| Panasonic NTSC | 96.9% | 99.6% |
| Daimler NTSC (7.5 min) | 100% | 100% |

Checked by eye: Munday held fields natural colour; Gatorade's black-and-white
section stays grey (no invented colour). Damaged PM5544 S-VHS LP still shows
some wrong-hue lines in held fields (tape fault; not a reference).

### 3. Field cadence

The field-cadence check now uses the measured tape speed (luma_wow) for all
tape formats, as SECAM did. Real tapes run within +/-0.02% so it rarely
matters; Daimler rejects 40 -> 27 over 7.5 min.

Visually confirmed by harrypm in a side-by-side GUI comparison (origin/main
left, this branch right, Munday garden + Gatorade): "A solid improvemnt".
Restore point: `C:\Users\Harry\MISRC-GUI-restore-points\rf-pal-ntsc-lock-2026-12-06(.zip)`.

### 4. NTSC follow-up (harrypm: "also improve NTSC") - outcome: keep 10de624

The guarded edge already removes NTSC's microsecond outliers (worst field
1.7-2.4 us -> 118-158 ns); its typical jitter is a little higher on the
Sony (17.7 -> 21.2 ns) and Panasonic (20.5 -> 22.4 ns) samples. Chasing that
number was a mistake:

- The Sony sample's sync measures 5.65 us instead of 4.84 us for 16-28 s
  (the Macrovision section). A width re-seed (16 consecutive disagreeing
  pulses that agree with each other -> re-learn the width) brought the
  typical jitter down (Sony 18.3, Panasonic 19.4 ns) and harrypm saw the
  Macrovision section stabilise - but "there is still middle picture
  issues".
- Located (`RF_BAD_LINES`, `RF_BAD_CTX` in the debug patch): the remaining
  bad lines were clean ~0.8-1.1 us STEPS in pairs 40-60 lines apart - a
  mid-picture band shifted ~12 px. The falling edge is the one that moves
  (falling-edge-only timing: 4,696 mid-picture step lines on Sony; rising
  edge only: 2) - content-dependent, in bands. The re-seed took a band's
  displaced falling edge for a level step and blended it back in.
- Mid-picture step lines (> 300 ns, field lines 40-229) per method:

  | Method | Sony | Panasonic | Daimler 60 s | typical jitter (S / P / D) |
  |---|---|---|---|---|
  | origin/main | 4686 | 3900 | 8737 | 17.7 / 20.5 / 14.7 ns |
  | width re-seed | 170 | 68 | 360 | 18.3 / 19.4 / 14.8 ns |
  | **guarded (10de624)** | **1** | **0** | **5** | 21.2 / 22.4 / 14.8 ns |
  | guard 0.2 / 0.15 us | 2 | 0 | 5 | same |
  | rising edge only | 2 | 0 | 5 | 26.3 / 26.1 / 24.5 ns |

  The re-seed was dropped; 10de624's guarded edge holds the rising edge
  through such bands (the slightly higher typical figure is the rising
  edge's own noise there, not instability). Lesson: score timing changes
  by visible steps / bands, not only by typical jitter.
- Also tried and dropped: clipped-EMA width tracking (worst fields ~2x),
  line-grid prediction fallback (no effect), NTSC blend weight 0.3 (mixed),
  isolated-line repair (`RF_SPIKE_FIX`: almost no isolated single-line
  errors remain - Sony 0, Daimler 2 in 60 s), and a vertical flywheel that
  placed fields from three clean broad pulses after an EQ-train dropout
  (+3 frames on Daimler, +15 on Gatorade, but parity rejects rose and it
  contradicts the `run_damaged_vertical` contract in gui_rf_preview_test:
  a damaged vertical interval must not become a field boundary).
- Daimler vertical rejects (`RF_PULSE_LOG=1`): about two thirds are real
  signal breaks (9.5 ms gaps, noise bursts); the rest are dropouts across
  the EQ train or a broad pulse split by a spike.
- Field-to-field shift (`RF_FIELD_SHIFT=1`) is the same for every edge
  method; per-row wobble on the static Sony title card (`RF_ROW_JITTER`) is
  0.15-0.19 px frame to frame for both origin/main and this branch.

### 5. NTSC black dashes after bright edges - outcome: luma RF high-pass 2.7 / 2.9 MHz

harrypm: "there is black streaks on NTSC VHS so the params are a little off
but stablity is now solid looking"; picked "Trail after bright edges" (black
dashes / smears to the right of white objects), not "dark outlines".

- First lead, dropped as the target: a Bessel luma I/Q low-pass brought the
  steady dark halo after edges (`quality.py` trail) closer to vhs-decode
  (Daimler 231 s 0.121 -> 0.105, vhs-decode 0.099). That metric measures
  the halo, which harrypm did not pick.
- Demod clicks (`RF_CLICK_LOG=1 RF_CLICK_HIST=1`): the 5 MSPS phase
  difference wraps at +/-2.5 MHz from fm_center (6.4 MHz on NTSC). White
  overshoots reach +2.0..+2.4 MHz, and wrapped ones fold to black. Below
  -1.5 MHz (past the recorder's dark clip at about -1.35 MHz): Sony 812,
  Panasonic 2438, Munday 1788 samples, 1-2.5 per frame, 95-98% single
  samples. Holding the last in-range value (`RF_CLICK_FIX`) removed only
  ~15-20% of the visible dashes. Repairing the positive side as well
  (+2.3 MHz) made new dashes, because real overshoots on sharp rising edges
  were replaced. Repairing the timing path too gave one 3-line tear on
  Sony. Not adopted.
- Random-dash count (`temporal_dash.py`): pixels that leave the per-pixel
  temporal median of a static scene by more than 20% of the luma span, in
  runs of 3 px or more. It is scale-free, so a vhs-decode TBC compares
  directly. Dark dashes per 10k px on the static title (18-27 s):

  | Variant | Sony | Panasonic |
  |---|---|---|
  | vhs-decode TBC (raw, before dropout correction) | 0.0 | 10.4 (+7.5 bright) |
  | 10de624 (RF high-pass 1.3 MHz) | 3.1 | 11.3 |
  | click hold | 2.5 | - |
  | Bessel I/Q low-pass | 0.1 | 2.3 |
  | I/Q low-pass 2.0 MHz | 6.0 | - |
  | fm_center 4.1 / 4.3 MHz | 0.1 / 0.1 | 0.9 / 0.0 |
  | RF high-pass 2.5 / 2.7 / 2.9 / 3.0 MHz | 0.1 / 0.1 / 0.1 / 0.1 | 0.2 / 0.1 / 0.0 / 0.0 |

- Cause: the 2nd-order 1.3 MHz high-pass passes colour-under (629 kHz), the
  Hi-Fi carriers (1.3 / 1.7 MHz) and low-band noise into the luma I/Q
  window. The 5 MSPS reduction folds what is left of them into the picture
  band, and they click where the white carrier is weak. vhs-decode
  suppresses the same band with its RF ramp (linear, zero at colour-under)
  and demodulates at 40 MSPS. SECAM VHS, which harrypm found the most
  robust, already uses a 4th-order high-pass at 1.6 MHz.
- Timing, mid-picture step lines / rejected fields:

  | RF high-pass | Sony | Panasonic | Daimler 60 s | Munday PAL |
  |---|---|---|---|---|
  | 1.3 MHz (10de624) | 1 / 0 | 0 / 0 | 5 / 16 | 25 / 2 |
  | 2.5 MHz | 3 / 0 | 0 / 0 | 1 / 15 | 10 / 0 |
  | **2.7 MHz** | **3 / 0** | **0 / 0** | **1 / 16** | 7 / 0 |
  | **2.9 MHz** | 3 / 0 | 0 / 0 | 1 / 19 | **6 / 0** |
  | 3.0 MHz | 4 / 0 | 1 / 0 | 0 / 19 | 6 / 0 |

  Typical jitter: Sony 21.2 -> 19.5 ns, Daimler 14.8 -> 13.5 ns, Panasonic
  22.4 -> 23.0 ns, Munday 11.1 -> 11.2 ns. Sony's extra step lines are all
  one field at 26.7 s (rows 90-92), where a tape defect hits sync. 10de624
  has its one bad line in the same field.
- Picture (`quality.py` against vhs-decode's TBC frame):
  - Edge rise time is unchanged (NTSC 660 / 495 / 495 ns, PAL 338 ns).
  - Flat-area noise is lower: Daimler 231 s 0.76 -> 0.64-0.67% (vhs-decode
    0.59); PAL Munday 1.18 -> 1.08% (vhs-decode 0.96).
  - The dark halo is at or below vhs-decode: Daimler 231 s 0.121 ->
    0.092-0.103 (vhs-decode 0.099); PAL 0.129 -> 0.110 (vhs-decode 0.114).
- PAL EBU bars (NV-HS930, static): dark dashes 4.8 -> 3.0 at 2.9 MHz
  (bright 3.0 -> 2.4). Bessel 5.2 (no help on PAL).
- Adopted: `rf_low` NTSC VHS 2.7 MHz, PAL VHS 2.9 MHz. These are profile
  constants on the same biquad, so the CPU cost is unchanged: Sony 33.5 s
  took 18.41-18.59 s CPU on 10de624 and 18.22-18.78 s with the change.
  gui_rf_preview_test passes. Other profiles are unchanged; there are no
  verified captures for them in this pass.

- Confirmed by harrypm side by side (10de624 left, this right; Panasonic
  and Sony NTSC samples from the title at 17 s): "this is a good
  improvement".

### 6. Gatorade frame losses - missed verticals between two good ones (UNCOMMITTED, awaiting harrypm)

harrypm picked "Gatorade sync rejects" (2026-12-07).

- The "~14% lost" was partly blank tape. vhs-decode's own TBC
  (VHS-Decode-Output.tbc.json) runs to 246.1 s, but past 229.6 s its sync
  confidence drops from 45 to 10 and the picture is snow: unrecorded tape.
  Over the recorded span (3.2-229.6 s) vhs-decode has about 5,629 frames
  (99.4%). main had 5,356 (94.6%).
- Losses track tape dropouts. 120-180 s and 210-230 s (vhs-decode 10-26
  dropouts per field) hold most of them. Meter `RF_FRAME_LOG=<file>` logs
  frame end times.
- Every vertical boundary classified (debug `VB` log, field length vs
  parity), out of 10,780 normal:

  | Count | Case |
  |---|---|
  | 85 | one field later, parity repeated |
  | 71 | exactly two fields later, consistent parity |
  | 26 | exactly three fields later, consistent parity |
  | ~20 | four fields later |
  | 13 | inconsistent |

  One missed vertical costs two fields: the next good one lands two
  fields later and was rejected for cadence.
- Change (`rf_vertical_start`): when the next validated vertical arrives
  2-4 fields later within the cadence tolerance, with parity consistent
  with the count, the missed boundaries are placed on the line grid
  (312 / 313, NTSC 263 / 262 lines by parity, as `rf_render_field` counts
  them) and every field is rendered. Both ends are validated verticals;
  nothing is predicted ahead.
  - An even 312.5-line split was tried: line-map rejects rose 11 -> 74,
    because starts half a line off miss every H.
  - `run_damaged_vertical` and all RF Preview tests pass. It stops before
    the next vertical, so the contract is unchanged.
- Gatorade to 229.6 s: frames 5,356 -> 5,496 (93.3 -> 95.7% of the span),
  cadence rejects 259 -> 155. Field-to-field shift is unchanged (sd 2.24 /
  2.26 px). Sony and Panasonic are unchanged (no gaps). Daimler and Munday
  are NOT yet re-checked: the L: drive was offline.
- Left: the 85 parity repeats. A wrong half-line parity reading under a
  dropout makes the next good vertical look like a repeat too (37 of 85
  follow another repeat). This is not touched.

## Still open

- S-VHS, Beta and MESECAM may fold the low band the same way. There are no
  verified captures for them in this pass.
- Gatorade loses ~14% of frames to sync rejects (cadence 309 / parity 159 /
  broad pulses 152 over 4 min) - untouched by this work.
- A unit test for the colour hold, the colour killer under hold and the
  guarded edge (disturbed falling edge, level step).

## CPU (decoder process only, min of 3 alternating runs, origin/main vs this)

| Capture | origin/main | this branch | |
|---|---|---|---|
| EBU bars VHS SP (same output) | 10.66 s | 10.48 s | -1.6% |
| NTSC ref, 60 s (same output) | 38.05 s | 38.11 s | +0.2% (runs vary 38-42 s) |
| Daimler NTSC, 60 s | 33.78 s | 34.20 s | +1.2% |
| Munday garden PAL, 30 s | 21.11 s | 22.27 s | +5.5% |

Where the output is the same the new code costs nothing measurable; the
Munday increase is the chroma demodulation of the ~34% of frames that used
to render grey (65.6% -> 100% in colour) - more picture, not overhead.

## Meter (`rf_lock_meter/`)

- `rf_lock.c` - frames, colour frames, rejects / colour losses by reason,
  frame period, optional field-to-field shift (`RF_FIELD_SHIFT=1`) and frame
  dumps (`RF_DUMP_FRAME=n RF_DUMP_PATH=x.ppm`). Works on the normal decoder.
- `rf_lock_debug.patch` - the decoder instrumentation used above (per-field
  H jitter `JITTER`, burst stats `FIELD`, `RF_EDGE=old|guarded|start|secam`,
  `RF_NTSC_WFALL`, `RF_GUARD`, `RF_FALLBACK=predict`, `RF_WIDTH_TRACK=1|2`,
  `RF_EDGE_STATS=1|2`, `RF_LOCK_LINES=1`, `RF_PULSE_LOG=1`). Section 5
  knobs:
  - demod clicks: `RF_CLICK_LOG=1`, `RF_CLICK_HIST=1`, `RF_CLICK_FIX=1|2`,
    `RF_CLICK_LO` / `RF_CLICK_HI` (Hz from fm_center), `RF_CLICK_MAXRUN`;
  - luma RF band: `RF_HP_HZ` / `RF_HP_Q`, `RF_LP_HZ` / `RF_LP_Q`;
  - I/Q window: `RF_FM_CENTER`, `RF_YLP_HZ`, `RF_YLP_BESSEL=1`.

  Apply with `git apply`, build the meter with `EXTRA=-DRF_LOCK_DEBUG`;
  never commit it applied.
- Frame dumps: `RF_DUMP_EVERY_S=<s> RF_DUMP_DIR=<dir>` (sub-second steps
  are named `our_c<centiseconds>.ppm`), `RF_DUMP_FROM_S=<s>`.
- `temporal_dash.py` - random dash count on a static scene (section 5).
- `quality.py` - halo / rise / noise.
- `tbc_frame.py` - a vhs-decode TBC frame at an RF-file time, for A/B
  against the meter's dumps.
- `build.sh`, `jitter.sh`, `run_real.sh`, `hue_rows.py`, `results_*.txt`.

## Commands

    # MSYS2 UCRT64 login shell; one shell at a time (two concurrent
    # `bash -l` sessions killed each other's background jobs)
    bash rf_lock_meter/build.sh misrc_tools rf_lock.exe
    git apply misrc_tools/misrc_gui/dev/rf_lock_meter/rf_lock_debug.patch
    EXTRA=-DRF_LOCK_DEBUG bash rf_lock_meter/build.sh misrc_tools rf_lock_dbg.exe
    git apply -R misrc_tools/misrc_gui/dev/rf_lock_meter/rf_lock_debug.patch
    rf_lock.exe <capture> <rate_hz> pal_vhs|ntsc_vhs|pal_svhs [max_s] [skip_s]
