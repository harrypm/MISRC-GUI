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

### Steps on the RF Preview decoder, in lockstep with the Spectro (2026-12-04, branch `perf/capture-cpu`, not user-verified yet)

> skip back a frame & field is also buggy on RF Preview decoder rather then cleanly stepping back

> frame/field advance is also kyed with spectograph so they both need to be fluid together that is the test case / left spectograph right video decoder

> I think the easyist thing to do is load 20 frames ahead and behind in pause mode / or a whole 1 sec buffer

> Both video and spectrograph should move in lockstep now they move seprate... / skipping back still has the gltiching on video decoding too

> these backwards and forwards steps should be lock-step and instant if there is a before and after pos buffering...

- **Measured before** (`MISRC_STEP_TRACE=1`, Tape_04 PAL VHS, RF Preview, 1.00 core):
  - A step back seeks 0.2 s before the playhead and replays that lead-in. The Video panel's hold ended 80 ms
    after the lead-in was *fed*, but the RF worker decodes it at about real time: 3 to 4 lead-in frames played
    on screen before the picture landed.
  - The worker's live latency bounds (200 ms of queued input, 200 ms of input age) apply to the lead-in too,
    which is 200 ms long: overlapping steps tripped them (`dropped=7`, frame cleared, picture gone until the
    next step).
- **Kept video frames** (`gui_rf_preview_worker.c`):
  - While a file plays, each RF Preview worker keeps its last 48 decoded pictures by RF position
    (`RF_STEP_HISTORY_FRAMES`; about 2 s of PAL, 92 MB at 768 x 626; not LaserDisc, not in capture).
  - They survive seeks. The history empties when the channel's file changes, playback stops, or the output
    controls change.
  - Only settled pictures are kept: not the first two after the decoder starts afresh (a seek, a dropped
    block), which are decoded while it locks. A picture already kept is never replaced by a re-decode. The
    first version kept and replaced both, which showed half-locked pictures on a step back.
  - Paused, the Video panel shows the kept picture whose frame the playhead is in (`gui_vhs_fm_take_step`).
  - Frame grid: the decoder pairs fields from wherever it locked, so a lead-in can decode frames one field
    off the others. A picture on the grid of the picture shown is preferred; an off-grid one in the
    playhead's frame still beats waiting for a re-decode. (Only on-grid pictures counting made the frames
    kept during play useless after the first re-decode on the other grid: every third step back waited.)
  - Tried and withdrawn: making the decoder always pair field 1 with field 2 (one grid everywhere). It
    removed the grid problem (38 of 38 held-rate steps back within one drawn frame) but changes when every
    format's first frame appears: 7 decoder tests failed (`gui_rf_preview`, `gui_rf_field_order`,
    `gui_rf_svhs*`, `gui_rf_mesecam`, `gui_rf_laserdisc`). Left for a decision.
  - Behind the playhead the frames come from play or from earlier steps; each step's lead-in adds its
    settled ones.
- **Look-ahead** (`gui_playback.c`, `gui_extract.c`, worker):
  - Once a step has landed and nothing has been queued for 250 ms, the playback thread asks
    `gui_video_rf_step_ahead` how far to feed on. With fewer than 6 pictures kept in the next 12 frames it
    feeds 14 frames past the playhead as `step_ahead` blocks.
  - Those blocks reach the RF Preview workers only: the extraction thread skips the display, stats and
    monitor copies; the Radio and Hi-Fi taps do not see them; the worker mutes the scope feed and puts
    their pictures in the kept frames only, so its live frame stays the playhead's.
  - The reader is then past the playhead, so the next step seeks (0.2 s lead-in) instead of running on;
    a held key never waits 250 ms, so it keeps the cheaper run-on steps.
  - Not near the end of the file (the last second).
- **Kept Spectro windows** (`gui_spectrogram.c`, frame / field spans only):
  - The Spectro keeps up to 9 finished windows (the one shown and four steps each side, 2 MB each) and,
    with the reader idle, reads the next window not kept yet, the way the playhead last moved first.
  - A read-ahead window passes through the same intake as the playhead's (`spectro_take_window`) but leaves
    the lattice alone. A re-request (span, palette, lattice re-anchor, system change) drops them all.
  - The axis and field marks stay with the window on screen until the new one is shown.
- **Lockstep** (`core/gui_step_sync.h`): the paused panels of a channel ask once per drawn frame whether to
  show the new playhead's picture; the answer turns true for all of them in the same frame, once each was
  ready in an earlier frame. A panel not ready after 45 drawn frames is left behind. Members: Video panels
  (ready = picture kept, or decoded through the playhead with no hold) and Spectros (ready = window kept;
  other spans: read finished). Not members: Waveform, Vectorscope, WFM, Histogram.
- **When the picture is not kept** (first pause far from decoded material, LaserDisc):
  - `gui_playback_display_hold_channel` lasts until the worker has been fed the step's stream past the
    playhead and has nothing left to decode (`gui_video_rf_decode_busy`, capped at 2 s), so only the landing
    frame shows.
- **Lead-in blocks** (`gui_rf_block_info_t.step_preview`): exempt from both live bounds, so every block is
  decoded; a full queue makes the extraction thread wait (at most 0.5 s) instead of dropping; a step that a
  newer one replaced is skipped, not decoded.
- **Keys** (`misrc_gui.c`): taps and the held repeat queue their fields; a queued step starts once the last
  one has landed (shown from kept frames, or the hold over) and been on screen for one frame. Quick taps add
  up to one jump.
- **Measured after** (same file, Spectro left at a 1-frame span, RF Preview right, timed steps through
  `MISRC_DEBUG_FIELD_STEP`; "+n" = drawn frames after the one the playhead moved in; 60 frames per second):
  - Every run: both panels changed in the same drawn frame on every step where both changed.
  - Frame steps forward, 0.6 s apart (look-ahead used): 11 of 11 at +1.
  - Frame steps forward at 150 ms (held-key rate, no look-ahead): 38 steps, 21 at +0 / +1, 17 at +3 to +5.
  - Frame steps back at 150 ms: 34 steps, 20 within +2, 14 from +3 to +14 where the picture was not kept
    (play had dropped blocks there, or only an unsettled re-decode covered it). Run to run this varies with
    the stretch of tape: one run had 38 of 38 at +0 / +1.
  - Single-field steps back: the picture changes on every second step, in the same frame as the Spectro.
  - Before the kept windows: the Spectro followed the Video by about 85 ms (read + FFT about 50 ms, field
    lock about 20 ms at a 1-frame span; 123 ms + 43 ms at 3 frames).
  - Three consecutive stepped pictures looked at in screenshots (dark scene at 01:30:15): no broken frames.
- **Tests:** `gui_rf_preview_worker` (settled pictures only, never replaced, grid pick, clear; a 328 ms
  lead-in older than 260 ms decoded in full; a replaced step skipped), `gui_rf_routes` (history follows file
  playback and empties on a file change; the decoder-busy query), `gui_step_sync` (alone, two panels in one
  frame either draw order, moved playhead, closed panel, stuck panel). Suite 68 of 71, the same three
  failing as before. The look-ahead has no unit test of its own (checked in the app only).
- **Not checked:** by harrypm yet; NTSC; 40 MSPS files; two RF Preview panels on one channel; spans other
  than 1 frame for the read-ahead; other platforms. FLAC-Chop (local build and v1.0.4) could not cut a test
  clip from Tape_04 past the STREAMINFO sample total ("sox could not reach the cut start"), so the runs used
  the whole file.

### Video and Spectro on the same fields (2026-12-04, branch `perf/capture-cpu`, user-verified except field back steps)

- **Input (harrypm, after a real test on Tape_04 at 01:41:33, a stretch with dropouts):**
  - "Field moves in sync but video still glitches when back stepping, when in frame mode with 2 fields shown
    on spectograph its not stepping together.. 1 frames 2 parts 1 field 1 part etc"
  - Asked what they saw: at the 1-frame span forward and back "it takes 2 presses"; back steps at the
    1-field span "jumps back and forth", on single taps.
  - "the spectogrpah is not 1/2 field mapped with video top/bottom there is a missmatch", "See you can see
    the offset with a dropout", "The lines should match up with dropouts" (screenshot: Spectro Vertical at
    1 frame, Video View: Split).
  - "do we have a CLI time pos in player? if not add a load command".
  - Also: "You failed to ask me for real world input". The earlier report rested on my timed traces only.
- **Causes found:**
  - A tap always moved one field. At a frame span the Spectro and the Video show whole frames, so the first
    tap showed nothing new.
  - The decoder publishes a frame as soon as two fields are in, and on every source it publishes on field 1
    (`gui_rf_field_order_test`): each picture was field 2 of one Spectro frame plus field 1 of the next,
    half a frame off.
  - Paused, the Video showed the last picture that ended before the playhead; the Spectro shows the
    frame / field the playhead is in.
  - Vertical paused windows ran upward (field 1 at the bottom); the Split view has field 1 on top, scanning
    down, so a dropout sat at mirrored heights.
  - After a pause from Play the Video kept the decoder's last live picture, 0.24 s (6 frames) behind the
    playhead.
  - At the 1-field span the Spectro never locked to the syncs (a 1-field window often has no field 1
    start): it used the nominal lattice from the file start, 17 lines off here.
- **Changes** (behaviour changes signed off by harrypm in the quotes above, hard rule 0):
  - Tap size follows the Spectro span (`gui_field_step_tap_fields`, `gui_spectrogram_step_fields`): a frame
    span makes a tap one frame, the 1-field span one field; no Spectro or a span in seconds keeps the field
    tap. Held keys still move a frame. Status line "Frame +1" / "Field +1".
  - `gui_rf_decoder_set_field1_first`: the worker turns it on while the step history is on (file playback,
    not LaserDisc); a field 2 + field 1 pair is then not published. Live capture and the decoder tests keep
    the old pairing, which is why the withdrawn version (always on) failed 7 tests and this one fails none.
  - Kept-picture pick: the first picture that ends after the playhead (the frame it is in).
  - Every paused seek (step, timeline click, `--seek`) feeds 45 ms past the playhead
    (`PLAYBACK_STEP_TAIL_SECONDS`) so that frame is complete; a forward step runs on from the end of the
    last tail instead of seeking.
  - A pause from Play on a channel with an RF Preview re-reads the playhead as a step
    (`gui_playback_set_rf_preview_query`).
  - Spectro Vertical, paused windows only: time runs down, field 1 on top. The rolling view keeps the
    newest at the top. Labels, line ticks, field / HS / cut marks and the hover read the same way.
  - Spectro lock: without a lock and with no field 1 start in the window, a field 2 start locks the
    lattice one field earlier.
  - `--seek [a:|b:]<hh:mm:ss[.fff]|mm:ss|seconds>` (inventory in `gui_automation_flags_rules.md`).
- **Measured** (Tape_04 at `--seek 01:41:33`, Spectro + RF Preview, `MISRC_DEBUG_FIELD_STEP`, check script
  comparing the Spectro window with the end of the picture shown):
  - Frame steps forward 8 of 8, back 8 of 8, field steps back 11 of 11 (1-field span), after a paused seek
    5 of 5, after a pause from Play 5 of 5: the picture is the Spectro's frame (field span: holds the
    Spectro's field). The picture's frame boundary sits 3 lines (0.19 ms) before the Spectro's in every
    run: the decoder and the Spectro's locator place a field's start differently. Not changed.
  - Back steps: the picture moved exactly one frame back each time it changed, never forward.
  - Before these changes: the first picture after a seek and after a pause was one frame and six frames
    behind; the 1-field span sat 19 lines off.
- **Tests:** `gui_rf_field_order` also runs with the pairing on (every frame ends on field 2; PAL, NTSC,
  SECAM); `gui_rf_preview_worker` step-history checks rewritten for the new pick. Suite 68 of 71, the same
  three failing.
- **Not checked:** by harrypm (by eye: dropouts at the same height in Spectro and Split view); NTSC tape;
  two channels.

#### Follow-up: the Spectro was drawn upside down (same day)

- **Input (harrypm):** "Top bottom orenetation is not correct on Spectogrpah? outherwise this looks good";
  asked, "Fields swapped"; "in horisontal mode they should be top / bottom", "visually 1:1"; asked,
  Horizontal "Same as Vertical", Vertical "is right"; "The issue is in split view I think" (screenshot,
  Vertical 1 frame + Split, frame 152344).
- **Ground truth:** that frame's RF read straight from the FLAC (6093.7589 s, 800000 samples): field syncs at
  lines 5-18 and 318-333 (the window is on the fields), the long dropout (149 us) at 78.5 % of the frame, in
  field 2. The Video's Split view showed it at 79 % (bottom block). The Spectro showed it at 21 %.
- **Cause:** the texture was drawn with a negative source height (the render-target idiom), which flips an
  ordinary texture: buffer row 0 at the bottom. Before today paused windows were drawn time-down while
  their marks / labels ran up (the 42 % / 58 % mirror in the first screenshot); after the paused flip above
  the data ran up and the marks down ("fields swapped"). The same flip put Horizontal's frequency axis
  upside down against its labels and the rolling Vertical view's newest line at the bottom.
- **Changes:**
  - Draw the texture the right way up (all views: paused, rolling, both Dirs).
  - Horizontal at a paused field / frame span is laid out as Vertical (`spectro_apply_dir`; the Dir button
    keeps the user's pick; rolling and second spans stay Horizontal).
  - A Spectro opened paused (no live frame yet) takes its frequency scale from the file's rate (it read
    0..1).
  - An RF Preview that appears on a paused channel (opened paused at `--seek`, or a panel switched to it)
    re-reads the playhead like a step; it stayed empty until the next step.
- **Measured after:** same frame, the Spectro's dropout at 78.5 % (row 662 of 843), the Video's at 79 %
  (row 667), both in field 2. Suite 68 of 71, same three failing.
- **harrypm, by eye on Tape_04:** "Just back mode on field view is an issue everything else looks good".
  Signed off: dropouts line up with the Split view, the Horizontal paused layout, frame steps both ways,
  forward field steps. Still open: back steps at the 1-field span.
- **Restore point:** `restore_points/2026-12-04_spectro-video-split-aligned-good_432eb3c.zip`

#### Follow-up: Field view back steps (same day, user-verified)

- **Input (harrypm):** asked which view: "Video view: single field"; a back tap "Jumps back and forth".
- **Cause:** the RF Preview's Field view picks the top or bottom block from `last_field_parity`, the
  decoder's newest field. Paused, `gui_vhs_fm_take_step` runs every drawn frame and copied the worker's
  live stats with the kept picture, so the parity was the field the decoder had reached since. A back
  step's lead-in decodes 0.2 s, and that parity flips every field, so the same kept picture swapped
  blocks. Frame and Split views do not read it.
- **Changes:**
  - Each kept picture stores the parity of its newest field (`rf_ld_frame_t.newest_parity`, from the
    decode status at publish); `gui_rf_preview_worker_take_step_frame` returns it in place of the live one.
  - `gui_vhs_fm_take_step`: a playhead in the older half of the kept picture shows the other parity, so
    Field view shows the field the playhead is in (the Spectro's 1-field window).
- **Test:** `gui_rf_preview_worker`: the mock decoder marks each picture's newest field; a kept picture
  keeps its own after the decoder has moved on.
- **harrypm, in the GUI (Field view, Spectro 1 field, Tape_04 at 01:41:33):** "Fixed!"
- **Restore point:** `restore_points/2026-12-04_field-view-step-good_b115d13.zip`
- **Open question, not changed:** with the Spectro at 1 frame a tap is a frame, so Field view shows the
  same parity each tap. Whether Field view should make a tap one field needs harrypm's sign-off
  (hard rule 0).
- **Not ours:** `gui_capture_watchdog_test` does not link (`test/gui_playback_audio_stub.c` defines
  `gui_app_start_capture` / `gui_app_stop_capture`, also compiled in from `gui_capture.c`; since
  `14ab280`).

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
