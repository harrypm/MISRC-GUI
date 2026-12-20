# Prompt log: loop icon, cut markers, field-step cue fix (2026-11-19)

Branch `playback-cut-markers`, from main fc96d56.

## Input (harrypm)

- "I want to fix the loop icon"
- "and add a marker option icon next to the play/loop icon for cutting" (FLAC-Chop cut points)
- "< & > keys do not advance/rewind by frames just loop a by 1 sec.."
- "just missing the marker icon continue"

## Output

### Field step / paused playhead (bug)

A seek while paused does not land on the target. The worker rewinds to `target - preview window` (min(3 s, 256 batches): about 0.84 s at 20 MS/s) and plays a preroll up to the target, then stops up to one batch (65,536 samples, about 52 lines at 20 MS/s) past it. The arrow-key field step read the raw playhead, so each tap stepped from somewhere inside the preroll; the result looked like a ~1 s loop.

- `input/gui_playback.c`: a per-channel `cue_sample` holds the paused seek's exact target. The worker clears it whenever the channel plays.
- New `gui_playback_get_cue_samples_channel()`:
  - while paused, returns the pending seek, else the cue;
  - otherwise returns the raw position.
- `gui_playback_get_position_samples_channel()` is unchanged. `gui_rf_playback_start_test` relies on it being the raw preroll playhead. A first attempt that changed it failed that test.
- The cue is used by:
  - the field step (`core/misrc_gui.c`);
  - the timeline timecode (`ui/gui_ui.c`);
  - the wheel scrub;
  - the Spectro paused window centre;
  - Set IN / Set OUT.

### Loop icon

`ui/clay_renderer_raylib.c`: the ring arrow read as an "O" at 12–20 px. It is now a repeat glyph:

- a rounded rectangle, open at the top-right and bottom-left;
- a right-pointing head on the top run;
- a left-pointing head on the bottom run.

The triangles are drawn counter-clockwise on screen.

### Cut markers

- New module `input/gui_cut_markers.{c,h}`. It holds IN / OUT per channel in real RF samples, bound to the file they were set on.
  - IN at or after OUT clears OUT; OUT at or before IN clears IN.
  - It builds `flac-chop --gui "<file>" [--in N] [--out N] --units samples`, quoted for the host shell: `".."` on Windows, `'..'` on POSIX.
  - FLAC-Chop's parser (`flac-chop/gui/main.cpp`) takes exactly these flags.
- `[ | ]` button beside Play / Loop (`PlaybackMarkerBtn`). The IN bracket turns green once IN is set, the OUT bracket red once OUT is set.
- Its menu has six items:
  - Set IN at playhead (I)
  - Set OUT at playhead (O)
  - Go to IN \<time\>
  - Go to OUT \<time\>
  - Clear IN / OUT
  - Copy FLAC-Chop command (to the clipboard; also logged as `[CUT]`)
- The click handler runs before the scrub-track hit test.
- The layout budget now holds three transport buttons.
- Scrub track: IN / OUT ticks (green / red with a dark edge) and a span line under the track. The ticks pass clicks through to the track.
- Spectro paused window: IN / OUT lines with tags.
- Keys: I / O set IN / OUT at the playhead. They use the field-step arrows' gate, and Ctrl / Cmd chords are ignored.
- Flag: `--markers <a|b>:in=<samples>,out=<samples>,menu=open|closed`.

## Tests

- New `gui_cut_markers` test covers:
  - per-file binding;
  - crossing marks;
  - preset binding;
  - command text and quoting;
  - buffer overflow.
- `gui_spectrogram_playback_lifetime_test`: stub for the cue getter.
- Suite 60/61; `update_cli` is environmental. `gui_capture_watchdog_test` still does not link (upstream, since PR #30).
- `--markers` parse checked: good values, out<=in, bad channel, negative, unknown key.

## Not yet confirmed by harrypm

- Arrow keys now step a field / frame from the exact cue.
- Loop and marker icons are legible.
- The menu actions and ticks work.

## Commands

- Patches: scratchpad `patch_cue.py`, `patch_cue2.py`, `patch_loopicon.py`, `patch_marker_icon.py`, `patch_marker_ui.py`, `patch_marker_core.py`.
- Build: `ninja -k 0 -C build-ucrt` (UCRT64).
- Tests: `suite_skip.sh`.

## Follow-up (same session)

### Input (harrypm)

- "Forward advance is now good, backwards needs to be fixed."
- "fix the one last issue of clipping indicators reading data wrong when source files clearly are not clipping (i.g L:\000 RF Captures & Decode Stuff\Tape_03\Diamler_Chrysler_NTSC_SP_Tape_03_video_rf_20msps.flac)"
- "fix player mode persistance": the panel view modes per channel (e.g. FM RF + CVBS monitoring).
- "set the RF Preview and CVBS decoders OSD to off as the stock open setting, rename budget to just Cores : XXX"
- Back step: "Flicker / Replay same as forward action issue before".

### Output

- **Step path** (`gui_playback_step_sample_channel`, used by the arrow keys):
  - Forward hops of up to 1 s from where the paused preroll stopped just run the preroll on: no seek, no rewind.
  - Back steps seek with a 0.2 s lead-in, not the scrub's 3 s / 256 batches.
  - While a step-back lead-in runs (plus an 80 ms settle), `gui_playback_display_hold_channel` is true. The Video panel then skips its frame swaps (CVBS, Tape Decode, RF Preview), so the previous picture stays until the step lands.
  - Held arrows only fire the next frame once the hold has cleared.
  - Log check (`[DBGA]`): back targets were exactly one field (400,000 samples at 20 MS/s) apart; the lead-in was 63 batches.
- **Clipping:** measured on 2 s of the Daimler file (40 million samples):
  - peaks are −2,180 / +2,140 and 84 ppm of samples go past ±2,047;
  - the histogram tails off smoothly with no rail pile-up, so the signal is not clipped.
  - Cause: the conv16 PASS mode clamps those peaks onto the 12-bit container rails, and the extractor counted rail values as clips (about 3,400 every 2 s).
  - Fix: new `app->rf_clip_rail_clamped[ch]` is set by playback while the channel's conv16 mode is PASS. Both extractor paths (paired and independent) skip rail clip counting for that channel. 12-bit, 8-bit, recorder and full-range 16-bit files still count clips.
- **OSD:** CVBS opens with its OSD off (Tape Decode keeps Minimal). RF Preview opens with Stats Off (`overlay.stats_view = 2`).
- **Label:** "Budget: x core (shared)" is now "Cores : x" (Video panel and monitor client).
- **Panel persistence:**
  - Settings keys `panel_view_a` / `panel_view_b` (`--panel-view` names, `left[,right]`) and `video_decoder_a` / `video_decoder_b` (`cvbs|tape|rf`, `-` for non-Video slots).
  - Captured at exit and applied after `gui_app_init`; `--panel-view` still overrides.
  - New `gui_video_panel_get_decoder` / `gui_video_panel_set_decoder`.
  - Round-trip test on a config copy: run 1 set `a:spectro,video` and `b:video`; with B edited to `rf`, run 2 restored both channels and kept `rf` through its own exit save.
- **Side effect, undone:** a test launch with the Daimler file as a positional argument loaded it into channel A of harrypm's real settings. `playback_file_a` was restored to the EBU file; a backup of the settings before the fix is in the scratchpad. Later tests used `--config` copies.

### Not yet confirmed by harrypm

- Back step: no visible replay, and the 80 ms settle is enough.
- Clip indicators stay clear on the Daimler file.
- Saved panels restore in the real app.

## Follow-up 2: the copied FLAC-Chop command (2026-12-20)

### Input (harrypm)

- "also the copy flac chop command is broken and does not provide samples number etc"

### What was wrong

With IN / OUT set, the copied line itself was right. In the 2026-12-19 container check of the b03e3ff AppImage, FLAC-Chop v1.2.2 opened `tape_20msps.flac` with IN 2,000,000 and OUT 8,000,000 from it. What failed around it:

1. The line started with a bare `flac-chop`, and only the Linux .deb puts that on PATH (`/usr/bin/flac-chop`). FLAC-Chop's other releases (checked in its `assets/installer/flac-chop.iss`, CI and `scripts/build-deb.sh`):
   - Windows: the installer is per user, in `%LOCALAPPDATA%\Programs\FLAC-Chop\flac-chop.exe`, with no PATH change;
   - macOS: `FLAC-Chop.app/Contents/MacOS/FLAC-Chop`;
   - Linux: an AppImage anywhere.

   So the pasted line failed with "not recognized" / "command not found".
2. The status bar showed `Copied: <the whole command>`. The sample numbers came after the capture's full path and fell off the end of the bar.
3. With no marks set, the line had no `--in` / `--out`, and nothing said so.

### Output

- `gui_cut_flac_chop_locate()` (`input/gui_cut_markers.c`) finds the executable, in this order:
  1. settings `flac_chop_path` (new key; on macOS the `.app` is enough; a relative path is made absolute, since the command runs in a terminal's folder);
  2. Windows: `%LOCALAPPDATA%\Programs\FLAC-Chop\flac-chop.exe`, then `%ProgramFiles%\FLAC-Chop\flac-chop.exe`;
  3. macOS: `/Applications/FLAC-Chop.app`, then `~/Applications/FLAC-Chop.app`;
  4. `flac-chop` on PATH (only PATH: on Windows a NULL `SearchPathW` path would also take MISRC's own folder and the system folders, which a terminal does not search). The command then says just `flac-chop`;
  5. Linux: the newest runnable `*FLAC-Chop*.AppImage` (case ignored) next to MISRC's own AppImage (`$APPIMAGE`), in `~/Applications` or in `~/Downloads`.

  Not found: the command says `flac-chop` and the status bar says so.
- `gui_cut_marks_flac_chop_command()` takes the executable:
  - It is left bare when every shell runs it so: ASCII letters, digits and `/ . _ - + : ~`, no leading `~`. That set adds `\` on Windows; POSIX adds UTF-8 instead, and leaves out `\`, which escapes in sh.
  - Otherwise POSIX quotes it `'..'`.
  - Windows uses the 8.3 path when the real one has a space or a non-ASCII letter, so cmd and PowerShell both run it without quotes. Where the volume keeps no short names it writes `& "<exe>"`, PowerShell's form (the Windows Terminal default; cmd cannot take a leading `&`).
  - A buffer that is too small now leaves an empty string, never a cut-off line.
- Status bar: `IN <n> - OUT <n> samples: FLAC-Chop command copied (CH A)`, or `IN <n> samples, no OUT`, or `No IN / OUT set (I / O at the playhead)` at the start. The whole command still goes to stderr as `[CUT]`.
  - Not found: `<samples>: command copied (CH A), but finding FLAC-Chop failed - install it, or set flac_chop_path in the settings`. "failed" is one of the status bar's error words (`status_is_error` in `render_main_panels`), so the bar shows the whole line, on two rows if needed. The first version put a plain hint at the end, and the live check below showed the bar cut it off.
- The key has no field in the Settings panel. It is written empty on the first save, so it only has to be filled in.
  - The settings file is JSON with escapes (format 2), so a hand-typed Windows path needs `/` or `\\`: `C:\Tools\...` is refused as an unknown escape and `C:\new\...` is read with a newline. The wiki example uses `/`, which the Windows file calls accept (`GetFullPathNameW` turns it into `\`).
- Docs: `--help` (`--markers`), `gui_automation_flags_rules.md`, and the wiki Home page's cut-marker bullets (with the settings-file table link).

### Tests

- `gui_cut_markers` (`test/gui_cut_markers_test.c`):
  - The command: the new signature; NULL / empty executable; executables that stay bare and ones that get quoted (both platforms, including a `'` in a POSIX path and `,` on Windows); OUT only; no marks; the exact buffer edge (line + NUL fits, every size below fails).
  - The finder on POSIX, in a temp HOME / PATH / APPIMAGE: nothing installed; on PATH; not executable on PATH; configured; configured but missing; configured relative; AppImage next to MISRC's, the newest wins, a non-runnable or non-FLAC-Chop one is skipped, PATH comes first.
  - macOS: a configured `.app`, and `~/Applications/FLAC-Chop.app`. These use only POSIX calls, so they were also built on Linux with `-D__APPLE__` (gcc and clang, `-Wall -Wextra -Wformat=2 -Wshadow`) and passed. On a Mac with FLAC-Chop in `/Applications` the test expects that copy.
  - Windows: a relative stand-in for `%LOCALAPPDATA%`, nothing installed, and a configured path made absolute. Built with Fedora 44's mingw64-gcc in a throwaway container, with and without `-D_POSIX_C_SOURCE=200809L` (the CI flag): no warnings.
- Running the Windows test under Wine (Fedora 44 `wine-core`) hung in Wine's own prefix setup three times: with no display, with Mono / Gecko turned off, and under Xvfb. So the Windows branch is checked by compiling only; Windows CI builds the test but does not run it.
- Suite 78/78 in build-local; guard tests 58 (full) / 53 (static).
- Live check, Forgejo AppImage `dev-2026-12-20-6342226` in the fc-shots container (Ubuntu 22.04, Xvfb), with FLAC-Chop v1.2.2's AppImage in the same folder:
  - `--markers a:in=2000000,out=8000000,menu=open` on `tape_20msps.flac`, then Copy FLAC-Chop command. The clipboard held `/w/linux_FLAC-Chop_v1.2.2_x86.AppImage --gui '/w/tape_20msps.flac' --in 2000000 --out 8000000 --units samples`: found next to MISRC's AppImage through `$APPIMAGE`, which is set in extract-and-run mode too. The status bar read `IN 2000000 - OUT 8000000 samples: FLAC-Cho...`.
  - The clipboard text, run by bash as pasted, opened FLAC-Chop with IN 00:00:00.100, OUT 00:00:00.400, start sample 2,000,000 and length 6,000,000.
  - Clear IN / OUT, then copy: `... --gui '/w/tape_20msps.flac' --units samples`, and the status bar read `No IN / OUT set (I / O at the playhead): FLAC-Cho...`.
  - FLAC-Chop hidden: the command said `flac-chop` and stderr logged the not-found line, but the status bar looked the same as when it was found. Hence the "failed" wording above.
  - Re-checked on the AppImage from Forgejo run #11 (`dev-2026-12-20-ea4c3e8`). With FLAC-Chop hidden, the bar showed the whole line in red on its own row, readouts on a second row: `IN 2000000 - OUT 8000000 samples: command copied (CH A), but finding FLAC-Chop failed - install it, or set flac_chop_path in the settings`. With FLAC-Chop back, it showed the normal one-row `IN 2000000 - OUT 8000000 samples: FLAC-Cho...` again.

### Not yet confirmed by harrypm

- The copied command runs as pasted on Windows and macOS with FLAC-Chop installed the usual way (Linux checked above).
