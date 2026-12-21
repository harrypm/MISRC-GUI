# Prompt log: debug mode (`--debug`, `--debug-log`) and the debugging guide (2026-12-21)

On main, from 179456c. User guide: `docs/DEBUGGING.md`.

## Input (harrypm)

- "do we have a --debug mode?"
- "okay make the debugging mode full scope add a small debugging guide, then lets commit and push the new
  release, only use GH action runners for the release use local git for testing"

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
  - `[DEBUG] settings file: <path>` after the settings load (GUI and headless server). New accessor
    `gui_settings_file_path()` in `core/gui_settings.c`.
  - `gui_enable_debug_console()` leaves a stream alone when the launcher gave it a file or a pipe. This
    also changes `--debug-view`: a redirection now gets the output.
  - `--help` lists `--debug`, `--debug-log <file>` and what `--debug-view` is.
- `assets/appimage/AppRun`: both flags count as a GUI launch (desktop integration as for `--debug-view`).
- `docs/DEBUGGING.md` (new) and its row in `docs/README.md`; `TECHNICAL.md`'s AppRun line names the new flags.
- `README.md` is not touched (hands-off rule). Its options table still lists only `--debug-view`; the row
  for `--debug` was proposed to harrypm.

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

## Tests

- `test/gui_debug_test.c` (`gui_debug`): the scan (flag anywhere, last file wins, missing value, a flag as
  value), the stripped copy, the five variables over a stale `MISRC_GUI_DEBUG=0`, the continued-run markers,
  the absolute path, and the log file itself: stdout and stderr lines in the order printed, a new run starts
  it empty, a continued run appends, the header lines, a folder that does not exist.
- `test/debug_cli_test.py` (`debug_cli`): the built `misrc_gui` with `--version`. `--debug` before and after
  another flag leaves stdout the version alone and puts the header first on stderr; with both streams
  sent to one file, as a shell does for `> log.txt 2>&1`, the header and the version are in it; `--debug-log` leaves
  both streams empty and the file complete; a relative name lands in the working folder; a restarted
  instance continues the file; capture options still reach the capture CLI, which never sees `--debug`;
  no file name exits 1; a file that cannot be opened does not stop the program.
- `ci_guard_tests.py`: new "debug mode contract" (the scan stands before the argument loop, the five
  variables, AppRun, the meson entries, the guide and its index row, the CI test lines). AppRun's runtime
  check launches with `--debug` and `--debug-log <file>` as well.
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

## Not verified

- Anything on real Windows or macOS before the CI run below: the Windows branches are compile-checked only.
- macOS with the administrator restart and `--debug-log` (it needs a person at the password prompt).
- Windows by hand: the console window from a shortcut, and `> log.txt 2>&1` in Command Prompt and PowerShell.
