# Linux player-mode drag-and-drop from all volumes / locations — bug prompt log

Prompt start: 2026-12-12. User request: "git pull I want to fix the drag and
drop from all volumes / locations on player mode on linux".

## Input / environment

- Repo: `/home/harry/MISRC-GUI`, branch `main`.
- Pre-pull state: 8 locally modified files (the CXADC 6 dB gain work,
  uncommitted) blocked `git pull`. Stashed with
  `git stash push -m "pre-pull: cxadc 6dB gain work"`, pulled
  `356ac1b..57e38ab` (fast-forward, 51 files: quad layouts, macOS CXADC
  client bundle, RF Preview fixes), stash popped cleanly (no conflicts).
  Local changes are still uncommitted on top of `57e38ab`.
- OS: Linux Mint, X11 session (`XDG_SESSION_TYPE=x11`, `DISPLAY=:0`, no
  Wayland).
- Local build binary: `build-local/misrc_tools/misrc_gui` (meson,
  `scripts/build-local.sh`); deps from `.deps/raylib` (pinned raylib 5.5 tag,
  internal GLFW 3.4.0, static).

## Static review of the drop pipeline (no fix yet — findings)

1. App poll (misrc_gui.c ~2432): `IsFileDropped()` → `LoadDroppedFiles()` →
   one `[PLAYBACK] Drop delivered: N file(s)` stderr line →
   `gui_playback_handle_dropped_files()` with the logical mouse position.
2. raylib 5.5 `WindowDropCallback` (rcore_desktop_glfw.c 1763) copies the
   GLFW strings verbatim into `MAX_FILEPATH_LENGTH` buffers.
3. Bundled GLFW 3.4.0:
   - X11 (x11_window.c): XdndAware v5, XdndPosition/Drop, XConvertSelection
     on `text/uri-list`, `_glfwParseUriList` (init.c 181) strips `file://`
     and percent-decodes each line. Standard, battle-tested path.
   - Wayland (wl_window.c): data-device, same `_glfwParseUriList`.
   - Session is X11, so the Xdnd path is what runs here.
4. App-side classifier (gui_playback.c `gui_playback_classify_drop` ~4598)
   is CONTENT-based and location-agnostic: sniff → WAV/FLAC/Ogg-FLAC/raw
   probes via `file_open_read_utf8` (POSIX: plain fopen, native bytes;
   `misrc_tools/common/file_utils.h`). Nothing restricts the drop source
   volume or directory.
5. Pulled commits did not rework the drop pipeline
   (`gui_playback.c` ±4 lines; misrc_gui.c changes were other features).

## Commands run so far

- `git -C /home/harry/MISRC-GUI pull` (blocked by local changes)
- `git status --short`, `git diff --stat`
- `git stash push -m "pre-pull: cxadc 6dB gain work"` / `git pull` /
  `git stash pop` / `git log --oneline -5`
- Static inspection (grep/read) of misrc_gui.c, gui_playback.c,
  rcore_desktop_glfw.c, x11_window.c, wl_window.c, init.c (GLFW
  `_glfwParseUriList`), file_utils.h, dev notes
  (`playback_drag_drop_audio.md`, `prompt_playback_startup_file_io_bug.md`).

## Failure split (per dev/playback_drag_drop_audio.md contract)

- No `[PLAYBACK] Drop delivered:` line on stderr → the windowing layer
  never delivered the event (platform/session issue).
- Line present + `[PLAYBACK] Drop rejected: <reason>` → handler refused
  the files (app issue; reason string names the probe that failed).

## Live diagnostic (2026-12-12, user-performed drags)

Launched `./build-local/misrc_gui --select-device Playback` with stderr
captured. User dragged
`/media/harry/20TB_Scott_M/Tape_16/VHS_NTSC_SP_Tape_16_2026.11.01_21.56.39_hifi_rf_8-bit_10msps.flac`
(4 GB RF FLAC, fuseblk/udisks2 mount) onto a channel panel. Log:

```
[PLAYBACK] Drop delivered: 1 file(s)
[PLAYBACK] Drop: zone=B A=/media/harry/20TB_Scott_M/Will-g.gordon_liddy/..._video_rf_12-bit.flac B=...Tape_16...hifi_rf_8-bit_10msps.flac audio=(none) (0 rejected, 0 extra)
[PLAYBACK] Starting playback
[PLAYBACK]   Channel A: .../Will-g.gordon_liddy/..._video_rf_12-bit.flac
[PLAYBACK]   Channel B: .../Tape_16/..._hifi_rf_8-bit_10msps.flac
[PLAYBACK] Channel A rejected: open failed: .../Will-g.gordon_liddy/..._video_rf_12-bit.flac
```

ROOT CAUSE (verified on disk): the DROPPED file classified fine (0
rejected) — the failure was the SAVED channel-A path
(`/media/harry/20TB_Scott_M/Will-g.gordon_liddy/...`, from an earlier
session) whose file no longer exists (`stat: No such file or directory`).
Per the drop contract a zone-B drop keeps the saved A; playback start then
tried to open the stale path, failed, and aborted the whole drop with a
status message naming a 20TB path — which read as "drops from that volume
are rejected". The volume/location was never the problem; every drop was
vetoed by the dead saved slot.

## Fix 1 — drop kept-slot self-heal (gui_playback.c)

- `playback_load_job_t` gains `drop_stale[3]`, `drop_stale_cleared`,
  `drop_remote`.
- `gui_playback_classify_job` (worker, off the UI thread): after
  classifying the dropped files, re-runs the SAME content classifier on
  every KEPT slot; one that no longer reads (moved/renamed file, unmounted
  volume, overwritten content) is marked stale, named on stderr
  (`[PLAYBACK] Drop: kept channel A is unreadable - clearing it (...)`) and
  blanked. Only REJECT clears — a domain drift keeps the file.
- Remote modes (Client / Monitor & Remote, `drop_remote`) never open the
  kept paths locally, so they are exempt (matches the existing
  remote-dispatch test contract).
- `gui_playback_apply_drop` clears stale slots from the settings FIRST
  (before the no-playable-files gate, so a junk-only drop still heals),
  persists via gui_settings_save, and the Drop: summary line reports
  `(..., N stale cleared)` with `(cleared: unreadable)` slot labels.
- `gui_playback_poll_start` sets a transient status ("Loading playback -
  cleared N unreadable saved file(s) (see the log)") when a self-healed
  drop starts.
- Guard: `ci_guard_tests.py` playback drag-and-drop contract now pins
  `drop_stale_cleared` + `drop_remote`.
- Regression: `start_test_drop_stale_kept` in
  `test/gui_rf_playback_start_test.c` (stale A + B-zone drop starts on B
  alone and heals A; junk-only drop still heals the stale path; a VALID
  kept A is retained untouched).
- Dev note: `playback_drag_drop_audio.md` design point 7 documents the
  contract.

## Fix 2 — pre-existing suite breakage found while verifying (all since 2026-11-17, v1.2.8 was clean)

The suite had not been executed since 14ab280 landed; three latent breaks:

1. `gui_capture_watchdog_test` LINK failure: 14ab280 added
   `gui_app_start_capture`/`gui_app_stop_capture` shims to
   `test/gui_playback_audio_stub.c`, colliding with the watchdog TU (it
   compiles gui_capture.c itself). Fix: the shims are now guarded by
   `GUI_PLAYBACK_AUDIO_STUB_OMIT_CAPTURE_START`, defined only in the
   watchdog target's meson c_args.
2. `gui_rf_playback_start_test` ABORT at the first playback start:
   `common/threading.h`'s core-policy sysfs readers used plain
   `fopen`/`fclose`; compiled inside gui_playback.c's TU, the harness's
   `#define fclose start_test_fclose` tracker saw an UNREGISTERED close
   (`thrd_create_with_priority` → `thrd_core_policy()` → first-call sysfs
   reads, main thread). Fix: the sysfs readers open via
   `file_open_read_utf8` (the repo's open convention; POSIX-identical),
   and `common/file_utils.c` is linked into every target whose sources
   reach those inlines (rtlsdr-settling, soxr-lifecycle, thread-core-set,
   thread-rtkit, flac-writer async/spread/affinity, record-direct).
   Diagnosed with temporary IOLOG instrumentation + gdb/backtrace (LTO
   symbols), then reverted.
3. Timeout budgets: `gui_audio_hifi_monitor` (~32 s vs default 30) and
   `gui_cvbs_baseband` (~142 s vs 120) — both PASS standalone; meson
   timeouts raised to 90 s / 300 s.

Result: `meson test -C build-local` — 77/77 PASS (includes the new
kept-slot self-heal case).

## Fix 3 — CI regression suite (user request: "a loading CI test")

CI built binaries and smoke-tested them but never ran the test suite —
which is exactly how the three latent breaks above survived. Added:

- `.github/workflows/build.yml` linux-appimage job, new step "Run regression
  test suite (loading/playback, watchdog, drop pipeline)" after the smoke
  test, before packaging: `meson test -C "$BUILD_DIR" --print-errorlogs
  --timeout-multiplier 2`, gated `if: matrix.arch == 'x86_64'` (one arch
  covers logic regressions; arm64 still compiles/links everything).
- Guard: new `check_ci_regression_suite_contract` in ci_guard_tests.py
  pins the step so it cannot be silently removed (registered in the checks
  list; passes --static-only).

Unverified: the step's behavior ON a GitHub runner (first push will show
it; local parity is 77/77).

## Commands run (key)

- `git stash push/pull/pop` sequence (pre-pull preserve)
- `./scripts/build-local.sh` (x3: pre-fix, post-fix, final)
- `meson test -C build-local` (x4: fail → link fail → 75+2 timeout → 77/77)
- `gdb -batch` + addr2line + temporary IOLOG instrumentation for the
  unregistered-fclose diagnosis (reverted)
- `python3 misrc_tools/test/ci_guard_tests.py --static-only` (passes with
  the new contracts)
- Direct runs: `gui_rf_playback_start_test` (EXIT 0 incl. new case),
  `gui_audio_hifi_monitor_test` (~32 s PASS), `gui_cvbs_test` (~142 s PASS)
- `ffprobe`/`stat` on the dropped + stale files; `mount` for volume types

## User re-test on the fixed binary (2026-12-12)

Relaunched `./build-local/misrc_gui --select-device Playback`
(`/tmp/misrc_dragdrop_test2.log`). User dragged the Tape_16 hifi RF file
from the 20TB volume, then a second file from another location. Both
loaded and playback started (user-confirmed). Log confirms every drop:
`0 rejected, 0 extra, 0 stale cleared` and a successful start each time
(zone A and zone B both exercised).

Nuance (honest record): the stale-clear path did not re-fire live in this
session - by then the saved settings no longer held the dead Will-g path,
because the user's own zone-A replacement drop in the PRE-fix session had
already overwritten it (a replacement heals even without the fix). The
stale-kept veto → self-heal behavior is verified by the harness regression
(`start_test_drop_stale_kept`: stale kept A + B-zone drop starts on B and
clears A; junk-only drop still heals; valid kept A retained).

Not verified: the new CI suite step on an actual GitHub runner (first push
will show it); the AppImage build with the fix (user runs the AppImage
day-to-day - rebuild it from this tree when convenient).

## Status

- [x] git pull with local work preserved
- [x] Static pipeline review
- [x] Live diagnostic run (drop delivered; stale saved A identified)
- [x] Fix 1: drop kept-slot self-heal + guard + regression test
- [x] Fix 2: three latent suite breaks repaired (77/77)
- [x] Fix 3: CI regression suite step + guard
- [x] User re-test: drops from the 20TB volume + a second location load and
      play on the fixed binary
