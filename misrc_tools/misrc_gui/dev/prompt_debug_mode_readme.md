# Prompt log: debug mode (`--debug`, `--debug-log`) and the debugging guide (2026-12-21)

On main, from 179456c. User guide: `docs/DEBUGGING.md`.

## Input (harrypm)

- "do we have a --debug mode?"
- "okay make the debugging mode full scope add a small debugging guide, then lets commit and push the new
  release, only use GH action runners for the release use local git for testing"
- After the release, to "Shall I add the `--debug` and `--debug-log <file>` rows to README.md's options
  table, and load wiki commit 3753fae into the Forgejo wiki?": "yes, commmit and push"

## What there was

Two half switches and three traces, none of which did the whole job:

- `--debug-view`: raylib's log stays at INFO after start-up, and Windows gets a console.
- `MISRC_DEBUG=1` / `MISRC_GUI_DEBUG=1`: the verbose logs behind `misrc_debug_enabled()` (35 call sites in 10
  files). Each source file keeps the first answer it got.
- `MISRC_PAUSED_TRACE` (9 readers), `MISRC_STEP_TRACE` (3), `MISRC_AUDIO_TRACE` (1).

Three things made a complete log hard to get:

- macOS: the program restarts itself with administrator rights through `osascript`. The restarted program has
  a clean environment, so the variables are gone, and no terminal, so its output is lost.
- Windows: the console attach replaced stdout and stderr even when the shell had redirected them, so
  `MISRC.exe --debug-view > log.txt` left an empty file. Terminals that work through pipes (MSYS2) showed
  nothing (the 2026-11-03 report noted in `gui_win32_modal.c`).
- A Windows shortcut gets a console window that closes with the program.

## Output

- `core/gui_debug.c` / `.h` (new, no raylib: it includes `<windows.h>`):
  - `gui_debug_scan_args()` finds `--debug` and `--debug-log <file>` anywhere on the command line.
  - `gui_debug_enable_env()` sets `MISRC_GUI_DEBUG`, `MISRC_DEBUG`, `MISRC_PAUSED_TRACE`, `MISRC_STEP_TRACE`
    and `MISRC_AUDIO_TRACE` to 1. `MISRC_GUI_DEBUG` is the one read first, so a 0 left in the environment
    does not win over the flag.
  - `gui_debug_log_open()` sends stdout and stderr to the file. POSIX: `open(O_APPEND)` and `dup2`, stdout
    line-buffered. Windows: `_wopen` (UTF-8 path), each stream reopened on `NUL` and then `_dup2`'d to the
    log's descriptor, both unbuffered, and `SetStdHandle` so the Magewell driver's own output lands there too.
  - `gui_debug_print_header()`: version, time (UTC), system (`uname`; Windows by `RtlGetVersion`, since
    `GetVersionEx` answers by manifest), build architecture, process, command line, log file.
  - `gui_debug_run_continues()`: an instance the program started itself (`MISRC_GUI_ELEVATED=1`,
    `MISRC_GL_RESCUE_ACTIVE`) appends to the log; a run the user started begins it empty.
  - `gui_debug_strip_args()`: a copy of the command line without the two flags.
- `core/misrc_gui.c`:
  - The mode is set up first thing in `main()`, straight after the UTF-8 argv conversion and before the
    argument loop. The loop takes both flags as GUI flags (they set `debug_view`, so raylib's log stays on).
  - A relative log name is made absolute on POSIX and put back into `argv`, so the macOS restart, which
    begins in `/`, and the Linux re-exec write the same file.
  - macOS: one line just before the restart says where the output goes from there.
  - With capture options the launch still becomes the capture CLI. It gets the stripped copy, so
    `MISRC.exe --debug -a out.flac ...` shows the CLI's output in a console on Windows, where the release
    has no separate `misrc_capture.exe`.
  - `misrc_capture/misrc_capture.c`: built into the GUI (`-DMISRC_CAPTURE_EMBEDDED=1` in `meson.build`) its
    `main` uses the command line it is given and leaves `file_init_utf8_argv()` out. See "Found on the
    way" for why.
  - `[DEBUG] settings file: <path>` after the settings load (GUI and headless server). New accessor
    `gui_settings_file_path()` in `core/gui_settings.c`.
  - `gui_enable_debug_console()` leaves a stream alone when the launcher gave it a file or a pipe. This
    also changes `--debug-view`: a redirection now gets the output.
  - `--help` lists `--debug`, `--debug-log <file>` and what `--debug-view` is.
- `assets/appimage/AppRun`: both flags count as a GUI launch (desktop integration as for `--debug-view`).
- `docs/DEBUGGING.md` (new) and its row in `docs/README.md`; `TECHNICAL.md`'s AppRun line names the new flags.
- `README.md`: left alone for the release (hands-off rule). On harrypm's yes after it, the GUI flags table
  got two rows, `--debug` (with a link to the guide) and `--debug-log <file>`. Nothing else in the file was
  changed; the `--debug-view` row keeps its text.

## Decisions (mine, not yet confirmed by harrypm)

- `--debug-view` turns on what it did before. `--debug` is the documented switch.
- The log file is explicit. No default location: nothing is written unasked, and no file grows in a profile
  folder.
- File or terminal, not both. A tee needs a pipe and a reader thread, and a crash loses what is still in the
  pipe: the last lines, which are the ones a debug log is for. With the file as the direct target a line is
  in the file when `fprintf` returns.
- Windows streams are unbuffered because its C runtime has no line buffering (`_IOLBF` is full buffering).
- A `--debug-log` value that starts with `-` is refused, so a forgotten file name cannot swallow the next
  flag and create a file named after it.
- The test-automation switches (`MISRC_DEBUG_VIEW_SWITCH`, `MISRC_DEBUG_AUTOSTEP`, `MISRC_DEBUG_RECONNECT`
  and the rest) are not part of the mode: they change what the program does.

## Found on the way

- `common/utf8_argv.c` frees every argument by index at exit on Windows. Putting the absolute log path (a
  static buffer) into `argv`, or closing the gaps in `argv` in place, would have freed a static buffer or
  the same string twice there. So Windows keeps `argv` as it is, and the capture CLI gets a copy.
- With no GLX at all (`Xvfb -extension GLX`) the software-rendering retry fails as well and the second
  instance ends with a segmentation fault inside raylib. The same happens without `--debug`. Not changed here.
- Found by the Windows runner (Forgejo run #15, a2a47c7): `debug_cli` failed on "capture CLI launch: it
  never sees --debug". The capture CLI built into the GUI began with its own `file_init_utf8_argv()`. On
  Windows that call hands back the whole process command line, so the copy without the flags was dropped and
  getopt stopped on `--debug`: `MISRC.exe --debug -a out.flac` would have ended with "unknown option --
  debug". On POSIX the call changes nothing, which is why Linux and macOS passed.
  - Fix: built into the GUI, that `main` uses the command line it is given (`MISRC_CAPTURE_EMBEDDED`). The
    GUI's own `main` has converted it to UTF-8 already.
  - The test's first version had a second check that could not fail: it looked for the unknown option's name
    in all of stderr, and the header's command line always has it. Both checks now read only the CLI's own
    complaint line.

## Tests

- `test/gui_debug_test.c` (`gui_debug`): the scan (flag anywhere, last file wins, missing value, a flag as
  value), the stripped copy, the five variables over a stale `MISRC_GUI_DEBUG=0`, the continued-run markers,
  the absolute path, and the log file itself: stdout and stderr lines in the order printed, a new run starts
  it empty, a continued run appends, the header lines, a folder that does not exist.
- `test/debug_cli_test.py` (`debug_cli`): the built `misrc_gui` with `--version`. `--debug` before and after
  another flag leaves stdout the version alone and puts the header first on stderr; with both streams
  sent to one file, as a shell does for `> log.txt 2>&1`, the header and the version are in it; `--debug-log` leaves
  both streams empty and the file complete; a relative name lands in the working folder; a restarted
  instance continues the file; started with no stdout and no stderr at all the file still gets everything
  (Windows: no console and no standard handles, the way a shortcut starts it; POSIX: both descriptors
  closed, so the log's own descriptor is 1); capture options still reach the capture CLI, whose one
  complaint is about its own unknown option and not about `--debug`, on the terminal and with `--debug-log`
  in the file; no file name exits 1; a file that cannot be opened does not stop the program.
- `ci_guard_tests.py`: new "debug mode contract" (the scan stands before the argument loop, the five
  variables, AppRun, the meson entries, the built-in capture CLI's guarded `file_init_utf8_argv()`, the
  guide and its index row, the CI test lines). AppRun's runtime check launches with `--debug` and
  `--debug-log <file>` as well.
- CI: both Windows jobs and the macOS build job now run `gui_debug` and `debug_cli`. The log file's
  Windows branch only runs there.
- Local gate on Linux: 80/80 tests, guard tests 59 PASS (54 static).
- Compile checks: `gui_debug.c` and its test with clang 14, with gcc under `-D__APPLE__`, and with
  MinGW gcc for UCRT and for MSVCRT (Fedora 44 container); the Windows console function compiled alone
  under the same `NOGDI` / `NOUSER` defines as `misrc_gui.c`. No warnings.
- Live on Linux (the local build under Xvfb in an Ubuntu 22.04 container, `tape_20msps.flac`):
  - `--debug`: header, `[THREAD]`, `[AUTO]`, the settings line, raylib's log, `[BUFMGR]`, `[PLAYBACK]`,
    `[TRACE] audio pump`, and after a pause and four arrow-key steps `[TRACE] wave ch0 request` lines.
    About 4 lines a second while playing.
  - `--debug-log ../w/session.log` from `/tmp`: the file started empty, held 194 lines after 8 s, and the
    process's own stdout and stderr stayed at 0 bytes.
  - Forced retry (`Xvfb -extension GLX`): the log shows the first header, GLFW's error, "retrying with
    software rendering" and the second header marked "continued".

## On the runners

Run numbers are Forgejo's own (`harrypm/MISRC-GUI-ci`). Run #14 (a299bbd) was cut off after 3 minutes by the
push of a2a47c7.

Run #15 (a2a47c7):

- Windows x64 (windows-pc, MSYS2 UCRT64, Windows 10 build 19045): `gui_debug` passed, the first run of the
  log file's Windows branch. `debug_cli` passed every check but one, the capture CLI launch (see "Found on
  the way"). Passed there: `--debug` with pipes and with both streams sent to one file (the console leaves
  them alone), `--debug-log` (streams empty, header first, a new run starts the file empty, a restarted
  instance continues it), a relative name, no file name, a file that cannot be opened.
- macOS Intel (macmini-intel) and Apple Silicon (mbp-m1): `gui_debug` and `debug_cli` passed on both.
- Linux x86_64: 78 tests passed and 2 were skipped, the same two as before (`gui_polyline_ab`,
  `thread_rtkit`). Linux arm64 and Android built. The guard-test jobs on Linux, macOS and Windows passed
  with the new contract.
- No compiler warning from a new or changed file on any system, and no `::warning` / `::error` line in any
  log. Warning counts against run #13: Linux x86_64 225 and 225, Linux arm64 112 and 112. Android 45 and
  49: the same soxr `_Bool` warnings; in the older log parallel compilers printed some of them on shared
  lines.
- Live on the run's Linux AppImage (`dev-2026-12-21-a2a47c7`, through AppRun, Ubuntu 22.04 container, Xvfb):
  `--debug-log ../w/appimage-session.log` from `/tmp` with `tape_20msps.flac` wrote 205 lines in 10 s, and
  the AppImage's own stdout and stderr stayed at 0 bytes.

Run #16 (dd72545, the fix): every core job passed.

- Windows x64: `gui_debug` and `debug_cli` passed, now with the capture CLI launch (on the terminal and with
  a log file) and the start with no console and no standard handles.
- macOS Intel and Apple Silicon: both tests passed, now with the start on closed descriptors.
- Linux x86_64: 78 tests passed, 2 skipped as before. Linux arm64 and Android built. The guard-test jobs on
  Linux, macOS and Windows passed.
- No `::warning` / `::error` line in any of the 13 logs. Compiler warning counts are those of run #15 on
  every system; Windows has 40, as in run #13.

Release v1.3.1 is tagged on dd72545, the commit run #16 tested. GitHub builds it once, for the tag: the
commit on top of it holds these notes only and carries `[skip ci]`.

## Not verified

- macOS with the administrator restart and `--debug-log` (it needs a person at the password prompt).
- Windows by hand: the console window `--debug` opens from a shortcut, and `> log.txt 2>&1` typed in Command
  Prompt and PowerShell (the tests hand the program pipes and a file the way those shells do).
- Windows arm64: no local runner. It runs both tests for the first time in the GitHub release run.
