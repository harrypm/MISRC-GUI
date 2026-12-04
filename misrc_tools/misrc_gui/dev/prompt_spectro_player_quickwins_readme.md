# Prompt log: Spectro player-mode quick wins

Branch `spectro-player-quickwins` (worktree `MISRC-GUI-web`), on top of
c8f0268. Date: 2026-11-19. Status: committed and pushed to main 2026-11-19 at harrypm's request
("much better commit and push"). The running list is
`AI Notebook/MISRC_GUI_Improvements.md` (harrypm's FUTO notes).

## Input

> I like 4 but it should be Frames / Fields as each frame is 2 fields
> combined, 1/2/3 I like but also thinking about it making markers to mark
> cut points for FLAC-Chop use is also useful
>
> Make a MISRC_GUI_Improvements.md in my FUTO notes and let's start with the
> easyist/quickest to impliment features and work on the major ones later

## Done in this pass

- **Frames / fields span (paused window).**
  - The wheel steps run 1 field, then 1, 2, 3, 5, 10 and 25 frames
    (`s_span_fields`); above that, x1.25 seconds steps up to 60 s.
  - The old 0.1 s floor is gone.
  - The label reads `PAUSED  1 field` / `PAUSED  3 frames` /
    `PAUSED  3.00s window`.
  - The field length comes from `settings.video_system` (the Video panel's
    System dropdown writes it): 625 lines 20 ms, 525 lines 1001/60000 s.
    A field-unit span follows a system change.
  - Timecodes switch to milliseconds (m:ss.sss) for windows under 1 s.
- **Hover readout.**
  - The frequency and time under the mouse, on the axes' own scales:
    rolling shows seconds back from now; paused shows the file's absolute
    timecode.
  - Hidden with the chrome, while a dropdown is open, and over the
    dropdown buttons.
  - Level is not shown: the history stores LUT colours, and a float copy
    would add per-frame CPU / memory.

No new controls, so no new launch flags: the wheel span and the hover are
existing interactions. CPU: one text box per frame while hovered.

## Follow-up (same day)

> it would be nice to have frame/field locked with the decoder mode that is
> active, I dont see any 1 or 3 faems lable stuff
>
> no the labe does show just the pos cotext is not there

harrypm's answers: span control **both** (a dropdown, and pausing opens at
1 frame); the lock is **centred on the playhead**.

- **Span dropdown.** Left of the direction dropdown, shown only while paused.
  - Options: 1 field, 1 / 2 / 3 / 5 / 10 / 25 frames, 1 / 3 / 10 / 30 / 60 s.
  - The wheel steps the same list.
  - Pausing opens at 1 frame.
  - Flag: `--spectro span=1field|1frame|...|60s`.
- **Position context.** For frame / field spans, the axis labels read
  frame.field (`2103.1` = frame 2103, field 1, counted from the file start)
  and the hover reads `frame 2103 f1`. These are nominal until the field
  lock aligns the window to real syncs.
- **Next: the field lock** (the major item 6). The decoders do not track
  file positions, and the live feed drops blocks under load. So the analysis
  worker will find the fields in the paused window itself, the way the
  channel's active Video decoder mode would:
  - CVBS: the broad-pulse vertical-sync slicer;
  - RF Preview: FM demod for its format / system first.
  
  The window is then snapped centred on the playhead.

## Boundary markers, line scale, snapping, Heat default

> I need field and frame boundry markers
> also scale locking at frame / field accurate to lines
> so it clicks on these points when in frame/field level view
> set the deafult to heat map also

- **Boundary markers.** On frame / field spans: a thin line at each field
  start, a brighter, thicker one at each frame start (field 1), and f1 / f2
  tags where a field is at least 22 px.
- **Line scale.** Line ticks on the time edge (bottom; left when Vertical)
  every 1 / 5 / 10 / 25 / 50 / 100 lines, using the finest step at least
  6 px apart, every 5th tick longer. They count frame lines 1..625 / 525
  from each frame start. The hover reads `frame N fK Lnnn`.
- **Snapping.** On frame / field spans the window start snaps to the
  nearest field boundary, so the markers stay put and the window moves a
  field at a time. A field is a whole number of lines (312.5 / 262.5), so
  the scale is exact to lines. The request is resent only when the snapped
  window changes. The axis, markers and hover all use the snapped start.
  Read as "the view clicks onto field boundaries"; click-to-seek snapping
  is not added, pending harrypm.
- **Default palette** is Heat (`--spectro` usage updated).
- Boundaries count from the file start: nominal until the field lock keys
  them to real syncs.
- `test/gui_spectrogram_playback_lifetime_test.c` gains a
  `gui_playback_get_selected_file_info` stub (the paused window now reads
  the file rate).

## Field lock (from the active Video decoder mode)

> Not accurate positioning detection (screenshot: the nominal markers off
> the real field boundaries)

- **Two causes:**
  - The markers were nominal (counted from the file start).
  - The analysis worker clamped every window under 0.1 s up to 0.1 s
    (`PLAYBACK_ANALYSIS_SPAN_MIN_SECONDS`), so a 1-field / 1-frame request
    rendered 5 fields while the panel marked the short span. The floor is
    now 5 ms.
- **`signal/gui_field_locate.{c,h}`** (new, pure C, unit-tested):
  - **Input.** CVBS uses the samples. FM (RF Preview / Tape Decode) uses the
    instantaneous carrier frequency from interpolated zero crossings: every
    FM video format puts the sync tip at the lowest frequency.
  - **Slicer.** 0.5 / 99.5 % levels, slice 22 % up.
  - **Detection.** Broad-pulse trains (low runs of 0.25..0.62 line, at
    least 3 per train, a whole train only). The field start is the first
    broad pulse: 625 lines, line 1 / 313 by ITU numbering; 525 lines, 3 lines
    earlier (line 1 = the first pre-equalising pulse).
  - **Parity.** The train's phase against the last H sync before it: on the
    line grid = field 1, half a line off = field 2.
- **Wiring.**
  - The analysis worker feeds a locator in decode order for frame / field
    spans (it forces a sequential decode) and publishes the marks with the
    window: `gui_playback_request_analysis_window_fields`,
    `gui_playback_analysis_field_marks`.
  - The Spectro panel takes the mode and 625 / 525 from the channel's Video
    panel (`gui_video_panel_sync_source`); without one, CVBS on the Video
    System setting. Field / line lengths follow it.
  - The field lattice is anchored on a detected field 1 (`lattice_t0`).
    Snapping, frame.field and line numbers, the line ticks and the nominal
    fallback all use it. A window more than half a line off is requested
    again.
  - The markers draw the detected starts with their parity.
  - The label reads `PAUSED  1 frame  locked CVBS` / `locked FM` /
    `nominal`.
- **Tests.**
  - `gui_field_locate` (Test Gen, PAL / NTSC, CVBS / VHS RF, 20 / 40 MS/s,
    run started 0.3 field in): every field start found, 0.00 lines off,
    parity right.
  - On real captures (raw via `ffmpeg.exe`, 0.5 s): EBU PAL CVBS and the
    Hellsing PAL stress test give 25 starts each, every gap 312.50 lines,
    parity alternating.
  - FM is checked on the Test Gen only; no real VHS RF capture was found
    on disk.

## Field lock on real tape RF (2026-12-03, branch `perf/capture-cpu`, user-verified)

> PAL frame and field position is off but headswitch is accurate
> for spectograph / line markers

- **Reproduced** on harrypm's file (`VHS_PAL_SP_Tape_04 ... video_rf_8-bit_20msps.flac`): the locator
  found every head switch and 0 field starts, at all 40 positions tried along the tape, so the Spectro
  drew nominal markers. The FM path had only been checked on Test Gen (see above).
- **Causes** (`signal/gui_field_locate.c`, `fl_find`):
  - The slice level came from the 0.5 / 99.5 % points of the demodulated frequency. On tape those are
    dropouts and switching transients (2.7 / 5.8 MHz against a 3.8 MHz sync tip), so the level sat
    below the sync tip and nothing crossed it. In a noisy stretch over 3 % of the trace lies below the
    sync tip, so no fixed percentile works.
  - At the right level noise still breaks a 27 us broad pulse into shorter runs; three clean ones in a
    row were required.
- **Now:**
  - Level: 32 candidates from the 1 % point to the median, each scored by its H-sync-length low
    pulses one line (+-2 %) after the previous one; the middle of the lowest stretch within 80 % of
    the best. Measured on the middle 60 ms of a long window.
  - Field start: the low time matched against the whole vertical-sync train (low in every broad
    pulse, high in every serration and in the line before and after), best alignment within a train
    length, then the leading edge of the first pulse when one is within a serration of the match.
  - Parity: H syncs within a tenth of a line of either grid vote, from the two lines before the
    vertical interval and the 12 after it. Further back is the head switch, where the other head's
    lines are shifted (0.27 line on Tape_02); dark picture adds sync-length pulses at any phase.
  - A start off the field grid both its neighbours agree on is dropped (a dropout in the vertical
    interval can leave a match half a line off).
  - System from mark spacing accepts whole multiples of a field: a clogged head leaves one start per
    frame, which measured as 625 on an NTSC tape.
- **Results** (0.3 s windows, FM mode with the system hint, old -> new):
  - Tape_04 PAL VHS, 40 positions: all fields found in 0 -> 40 windows; one window 1.25 s into the
    tape has a missing start.
  - Tape_02 PAL VHS (cleaner): 15 of 15 before and after.
  - 1-, 2- and 4-field windows on three segments: every start matches the whole-run result, parity too.
  - PAL CVBS capture, 8 positions: 8 -> 8. Test Gen cases: positions as before (0.00 lines).
  - NTSC "wet heads" reference (heads clogging): old none; new finds the working head's fields.
  - Hi8 was not checked: the sections tried on the one Hi8 file held no signal.
- **Cost:** a 25-frame window takes 0.60 s in the test harness (old 0.66 s).
- **Test:** `gui_field_locate` gains worn-tape cases (Test Gen RF with 5 % dropouts and noise, PAL /
  NTSC, 20 / 40 MS/s); the old locator finds 0 starts on all of them.
- **Not looked at:** on Tape_04 the head switch lies about 21 lines after the field start, on Tape_02
  about 3 lines before it, on the NTSC tape about 6.5 lines before the broad pulses. The head-switch
  detection itself is unchanged; it also reports switches in sections that hold only noise.
- **Verified:** harrypm checked the Spectro frame / field line markers in the GUI built from
  `f9759cd` on 2026-12-03 and confirmed them ("Fixed"). The confirmation covers the markers only,
  not the other changes on the branch.
- **Restore point:** `restore_points/2026-12-03_spectro-field-lock-good_f9759cd.zip`
  (`git archive` of `f9759cd`).

## Arrow-key field step

> add arrow keys to move by field on a tap and slow frame advance on hold

- **Where.** `core/misrc_gui.c` (`gui_field_step_keys`, called beside the
  Space play / pause key).
- **Behaviour.**
  - Left / Right move every playing channel's playhead one field per tap
    (per-channel seek, each in its file's own samples).
  - Held for 0.4 s, they advance one frame every 150 ms.
  - Playing playback pauses on the first press.
- **Field length.** Channel A's Video panel system (625 / 525) through
  `gui_video_panel_sync_source`, else the Video System setting.
- **Editors.** The keys stand down while an editor owns the keyboard: the
  new `gui_ui_keyboard_captured()` covers text fields, the record-limit
  timecode, and the metadata / record-limit / version windows.
- **Flags.** A key binding, not a GUI control, so no launch flag.

### Steps on the RF Preview decoder (2026-12-04, branch `perf/capture-cpu`, not user-verified yet)

> skip back a frame & field is also buggy on RF Preview decoder rather then cleanly stepping back

> frame/field advance is also kyed with spectograph so they both need to be fluid together that is the test case / left spectograph right video decoder

> I think the easyist thing to do is load 20 frames ahead and behind in pause mode / or a whole 1 sec buffer

- **Measured before** (`MISRC_STEP_TRACE=1`, Tape_04 PAL VHS, RF Preview, 1.00 core):
  - A step back seeks 0.2 s before the playhead and replays that lead-in. The Video panel's hold ended 80 ms
    after the lead-in was *fed*, but the RF worker decodes it at about real time: 3 to 4 lead-in frames played
    on screen before the picture landed.
  - The worker's live latency bounds (200 ms of queued input, 200 ms of input age) apply to the lead-in too,
    which is 200 ms long: overlapping steps tripped them (`dropped=7`, frame cleared, picture gone until the
    next step).
- **Kept frames** (harrypm's buffer; `gui_rf_preview_worker.c`):
  - While a file plays, each RF Preview worker keeps its last 48 decoded pictures by RF position
    (`RF_STEP_HISTORY_FRAMES`; about 2 s of PAL, 92 MB at 768 x 626, not LaserDisc, not in capture).
  - They survive seeks. A picture decoded again replaces its old copy. The history empties when the
    channel's file changes, playback stops, or the output controls change.
  - Paused, the Video panel shows the newest kept picture ending at or before the playhead
    (`gui_vhs_fm_take_step`), within a frame and a half, instead of waiting for the lead-in.
  - Frame grid: the decoder pairs fields from wherever it locked, so a lead-in can decode frames one field
    off the others. The pick stays on the grid of the picture shown; a field step then changes the picture
    every second step and never twice.
  - Behind the playhead the frames come from play or from earlier steps; each step's lead-in adds five more
    behind, so a held Left keeps finding them. Ahead of the playhead nothing is pre-decoded: a step forward
    decodes its one frame on demand (no seek), then it is kept.
- **When the picture is not kept** (first pause far from decoded material, LaserDisc):
  - `gui_playback_display_hold_channel` now lasts until the worker has been fed the step's stream past the
    playhead and has nothing left to decode (`gui_video_rf_decode_busy`, capped at 2 s), so only the landing
    frame shows.
- **Lead-in blocks** (`gui_rf_block_info_t.step_preview`): exempt from both live bounds, so every block is
  decoded; a full queue makes the extraction thread wait (at most 0.5 s) instead of dropping; a step that a
  newer one replaced is skipped, not decoded.
- **Keys** (`misrc_gui.c`): taps and the held repeat queue their fields; a queued step starts once the last
  one has landed (shown from kept frames, or the hold over) and been on screen for one frame. Quick taps add
  up to one jump.
- **Spectro:** unchanged. Its paused window publishes about 85 ms after a step at a 1-frame span (read +
  FFT about 50 ms, field lock about 20 ms; a 3-frame span measured 123 ms + 43 ms), in the same runs.
- **Measured after** (same file, Spectro left, RF Preview right, timed steps through `MISRC_DEBUG_FIELD_STEP`):
  - 70 frame steps back at 150 ms (held-key rate): every one shown from kept frames in the frame the playhead
    moved, one picture change each except two places where play had dropped blocks (filled by the lead-in).
    No blocks dropped while stepping.
  - 12 single-field steps back at 0.4 s: one picture change every second step.
  - Not kept case before the kept frames existed in this session: 8 steps back, held through the whole
    lead-in, released once on the landing frame.
- **Tests:** `gui_rf_preview_worker` (kept pictures by position, re-decode replaces, grid pick, clear; a
  328 ms lead-in older than 260 ms is decoded in full; a replaced step is skipped) and `gui_rf_routes`
  (history follows file playback and empties on a file change; the decoder-busy query). Suite 67 of 70, the
  same three failing as before.
- **Not checked:** by eye on the screen (trace only); NTSC; 40 MSPS files; two RF Preview panels on one
  channel; other platforms. FLAC-Chop (local build and v1.0.4) could not cut a test clip from Tape_04 past
  the STREAMINFO sample total ("sox could not reach the cut start"), so the runs used the whole file.

## Verification

- Build clean; suite 58 / 59 (`update_cli` environmental;
  `gui_capture_watchdog` excluded, an upstream link break).
- GUI, player mode, `PAL/10sec/...Video_RF_8-bit_20msps.flac`: rolling
  Spectro with the hover readout showing `2.730 MHz  -0.371s` against axis
  labels to 10.0M.
- The paused window (field / frame steps, ms timecodes) needs a pause
  click: not yet checked.

## Next (quick items, from the list)

- Frequency range / zoom.
- Tape-format markers.
- dB range.
