# Debugging MISRC GUI

How to get a debug log from MISRC GUI on Windows, macOS and Linux, and what to
send with a problem report. The Android and iOS apps have no command line and
no debug mode.

## Debug mode

Start MISRC GUI with `--debug-log <file>`. It runs as usual and writes
everything it has to say to that file:

| System | Command |
|---|---|
| Windows (PowerShell, in the folder that holds `MISRC.exe`) | `.\MISRC.exe --debug-log misrc-debug.log` |
| Windows (Command Prompt, same folder) | `MISRC.exe --debug-log misrc-debug.log` |
| macOS (Terminal) | `/Applications/MISRC.app/Contents/MacOS/MISRC --debug-log ~/Desktop/misrc-debug.log` |
| Linux (terminal, in the folder that holds the AppImage) | `./Linux_MISRC_GUI_*.AppImage --debug-log ~/misrc-debug.log` |

Reproduce the problem, close the program, and the log is in the file: next to
`MISRC.exe` on Windows, on the Desktop on macOS, in the home folder on Linux.
Any other file name or full path works the same way.

- The file starts empty on each run, so it holds one session.
- Each line is written as it is printed. If the program crashes or hangs, the
  file ends at the last thing it did.
- Other options and files go on the same line, in any order, for example
  `--debug-log run.log --select-device CXADC` or `--debug-log run.log tape.flac`.
- Debug mode is for finding problems. Make real captures without it.

`--debug` is the same mode with the output in the terminal instead of a file:

| System | Where `--debug` prints |
|---|---|
| Windows | The terminal it was started from. Started from a shortcut, it opens its own console window, which closes with the program. Output sent to a file or a pipe (`> log.txt 2>&1`) goes there. |
| macOS | Only the first lines. MISRC GUI restarts itself with administrator rights for USB capture, and macOS gives the restarted program no terminal. Use `--debug-log`. |
| Linux | The terminal. |

## What the mode turns on

- The program's verbose logs: device messages, buffers, drops, sync changes.
- The paused-view, step and audio traces.
- raylib's log: the window, the graphics driver, the OpenGL renderer and version.
- A header with the version, the time (UTC), the system and the command line,
  then the settings file in use.

The header looks like this:

```
[DEBUG] MISRC GUI v1.3.1 debug log
[DEBUG] started 2026-12-21 11:58:08 UTC on Linux 5.15.0-198-generic x86_64 (x86_64 build), process 708
[DEBUG] command: ./Linux_MISRC_GUI_v1.3.1_x86.AppImage --debug-log /home/me/misrc-debug.log
[DEBUG] log file: /home/me/misrc-debug.log
[DEBUG] settings file: /home/me/.config/misrc_gui_settings.json
```

Most lines start with a tag that says where they come from:

| Tag | Source |
|---|---|
| `[DEBUG]` | Debug mode itself |
| `INFO:` `WARNING:` | raylib: window and graphics |
| `[GUI]` | Device list, connect and disconnect |
| `[CB]` | Capture: sync, frame errors, drops |
| `[BUFMGR]` `[EXTRACT]` `[DISPLAY]` | Buffers, sample extraction, the display thread |
| `[REC]` `[FLAC]` `[RAW]` | Recording |
| `[PLAYBACK]` | Player mode |
| `[TRACE]` `[STEP]` | Paused views and field stepping |
| `[CXADC]` `[FX3]` `[MWADC]` `[RTL-SDR]` | That capture device |
| `[NET]` `[M-SERVER]` `[M-CLIENT]` `[M-VIDEO]` | Network modes and the monitor |
| `[AUTO]` | Launch options as they were applied |

On Linux the log can show two headers when the first try at hardware OpenGL
fails: the program restarts itself with software rendering and continues the
same file. On macOS the administrator restart continues it in the same way.

## Reporting a problem

Send these with the report (<https://github.com/harrypm/MISRC-GUI/issues>):

1. The debug log of a run that shows the problem.
2. What you did, what you expected and what happened instead.
3. The capture device, and for a player problem a short file that shows it.
4. The settings file, if the problem depends on your settings. The log's
   `[DEBUG] settings file:` line names it:

| System | Settings file |
|---|---|
| Windows | `%APPDATA%\MISRC\misrc_gui_settings.json` |
| macOS | `~/Library/Preferences/com.misrc.gui.json` |
| Linux | `~/.config/misrc_gui_settings.json` |

The log and the settings file hold file paths, which include your user name,
and the settings file holds the network addresses you entered. Read them
before posting them in public.

## Narrower switches

For development. Debug mode turns all of these on; each also works alone.

| Switch | Effect |
|---|---|
| `MISRC_DEBUG=1` | The verbose logs only. Also read by the `misrc_capture` and `misrc_extract` command-line tools. |
| `MISRC_PAUSED_TRACE=1` | Window requests and analysis timing of the paused views. |
| `MISRC_STEP_TRACE=1` | Field stepping: the look-ahead, the decoder's frames, the Spectro window shown. |
| `MISRC_AUDIO_TRACE=1` | The audio monitor's state, printed when it changes. |
| `--debug-view` | raylib's log after start-up and the Windows console only. Kept for existing scripts. |

The first four are environment variables:

| System | Setting one |
|---|---|
| Windows (PowerShell) | `$env:MISRC_STEP_TRACE = "1"`, then start the program from the same window |
| Windows (Command Prompt) | `set MISRC_STEP_TRACE=1`, then start the program from the same window |
| macOS, Linux | In front of the command: `MISRC_STEP_TRACE=1 ./Linux_MISRC_GUI_*.AppImage` |

On macOS the administrator restart drops environment variables, so a
variable reaches the GUI only when it does not restart (for example when it
runs as root, or with the native CXADC driver). `--debug` and `--debug-log`
always reach it.
