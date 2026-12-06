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

### 4. NTSC follow-up (harrypm: "also improve NTSC") - in progress

- The guarded edge already removes NTSC's microsecond outliers (worst field
  1.7-2.4 us -> 118-158 ns), but raised the typical jitter on the Sony
  sample (17.7 -> 21.2 ns) and Panasonic (20.5 -> 22.4 ns).
- Cause: the measured sync width is bimodal. Sony 16-28 s: 94-96% of the
  pulses measure ~5.65 us against 4.84 us before (a level step - it widens
  both edges, so the midpoint stays right); the learned width only learns
  from agreeing pulses, so it never re-learns and every line takes the
  rising-edge fallback with a stale width. The old code fell back to the
  falling edge there instead.
- Tried (debug build, `results_ntsc_edge_knobs.txt`,
  `results_width_tracking.txt`): guard 0.3 vs 0.5 us - identical; line-grid
  prediction fallback - no effect; NTSC blend weight 0.3 - better on two
  tapes, worse on Daimler / Sony; clipped-EMA width tracking over every
  pulse - typical jitter back to / below old (Sony 18.3, Panasonic 19.5) but
  worst fields ~2x (a dropout burst drags the width). Next candidate: re-seed
  the width only after 16 consecutive disagreeing pulses that agree with
  each other (spread < 0.3 us) - a level step, not a dropout burst.
- NTSC vertical rejects (Daimler 7.5 min: 15 "broad pulses lack EQ cadence",
  8 cadence, 3 parity) - pulse log instrumentation is in the debug patch
  (`RF_PULSE_LOG=1`), not analysed yet.
- Field-to-field shift (measured from the picture, `RF_FIELD_SHIFT=1`) is
  the same for every edge method, so the edge choice does not cause combing.

## Still open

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
  `RF_EDGE_STATS=1|2`, `RF_LOCK_LINES=1`, `RF_PULSE_LOG=1`). Apply with
  `git apply`, build the meter with `EXTRA=-DRF_LOCK_DEBUG`; never commit it
  applied.
- `build.sh`, `jitter.sh`, `run_real.sh`, `hue_rows.py`, `results_*.txt`.

## Commands

    # MSYS2 UCRT64 login shell; one shell at a time (two concurrent
    # `bash -l` sessions killed each other's background jobs)
    bash rf_lock_meter/build.sh misrc_tools rf_lock.exe
    git apply misrc_tools/misrc_gui/dev/rf_lock_meter/rf_lock_debug.patch
    EXTRA=-DRF_LOCK_DEBUG bash rf_lock_meter/build.sh misrc_tools rf_lock_dbg.exe
    git apply -R misrc_tools/misrc_gui/dev/rf_lock_meter/rf_lock_debug.patch
    rf_lock.exe <capture> <rate_hz> pal_vhs|ntsc_vhs|pal_svhs [max_s] [skip_s]
