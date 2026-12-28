# Stop callout: stop other capture apps with MISRC GUI

When a MISRC GUI recording stops, MISRC GUI tells the other capture and control apps on the same computer, and says why. Each app decides which of those stops end its own recording. vrecord-qt6, for example, can stop its video recording when MISRC GUI's level autostop finds the end of the tape, and keep recording when you press Stop in MISRC GUI by hand.

It works the other way too: when **Follow external stop** is on, another app's stop ends MISRC GUI's recording.

This works the same on Windows, macOS and Linux. Android and the browser build do not have it.

## In MISRC GUI

Open the timer button (clock icon) on the toolbar. In the **Record Control** window:

- **Follow external stop** is the chain-link button at the right end of the top row (after Arm / Disarm and the timer state), lit when ON. When ON, a stop from another app ends this recording. Off by default. The setting is saved (`stop_callout_follow` in the settings file).
- At the bottom of the window, a status line: `No other app linked`, `Linked: vrecord-qt6`, `Linked through another MISRC GUI` (a second MISRC GUI on the same computer), or `Port 28092 is used by another program`.
- `Last: <app> stopped (<reason>)`: the last stop another app sent, and `followed` when it stopped this recording.

MISRC GUI always sends its own stops; there is nothing to switch on for that. It does not depend on the network mode (Local, Server, Client).

When MISRC GUI follows a stop, the status bar shows `Recording stopped with <app> (<reason>)`, and the capture log has the line `Stop callout: <app> stopped (reason <reason>)`. Every recording stop writes `Recording stopped (reason: <reason>)` to the capture log.

## Reasons

| Reason | MISRC GUI stopped because |
|---|---|
| `level` | Level autostop: the signal stayed below the trigger level (tape end) |
| `dropout` | Stop on dropout: frame errors, missed frames or a device error |
| `timer` | The record time limit was reached (also `--auto-record`) |
| `manual` | The Record / Stop button, the R key |
| `remote` | A Server or Monitor & Remote command (`/record?on=0`) or the server ending a Client's stream |
| `external` | It followed another app's stop |
| `capture` | Capture or the device was stopped while recording |
| `disk` | The disk space guard |
| `error` | A writer or input failure (Local Save receiver lost, RTL-SDR input lost, Client stream interrupted) |
| `exit` | MISRC GUI was closed while recording |

vrecord-qt6 sends `manual` (Stop Recording, or the player window closed), `timer` (its recording time ran out), `error` (the session failed), `external` (it followed MISRC GUI) and `exit` (vrecord closed while recording).

## In vrecord-qt6

**Config > MISRC GUI**:

- **Link with MISRC GUI**: connect to MISRC GUI on this computer. vrecord's own stops are sent over the link.
- **Stop this recording when MISRC GUI's recording stops because of:** Level autostop, Dropout stop, Record time limit, Stop button (on by default), and Other stops (remote, device, disk, error, MISRC GUI closed; off by default).

The command line has the same settings: `MISRC_STOP_LINK_CHOICE`, `MISRC_STOP_ON_LEVEL`, `MISRC_STOP_ON_DROPOUT`, `MISRC_STOP_ON_TIMER`, `MISRC_STOP_ON_MANUAL`, `MISRC_STOP_ON_OTHER` (`true` / `false`).

## How it connects

- TCP on `127.0.0.1` port **28092**. Nothing leaves the computer: the port listens on the loopback address only, so the firewall has nothing to allow.
- The first MISRC GUI that starts listens on the port (the hub). Other apps, and a second MISRC GUI, connect to it. When the hub closes, a second MISRC GUI takes over; other apps reconnect by themselves (vrecord-qt6 every 2 s).
- The hub passes every stop it receives on to its other clients, so two apps that both connect to MISRC GUI can follow each other.
- `MISRC_STOP_CALLOUT_PORT=<port>` (environment variable) uses another port; set it the same for every app. `MISRC_STOP_CALLOUT_PORT=0` turns the stop callout off in MISRC GUI and vrecord-qt6.
- If another program already uses port 28092, the Record Control window says so, and MISRC GUI tries again every 10 s.

## Protocol (for other apps)

Text lines ending in LF (CR LF is accepted), at most 255 bytes. The first word is the message, then `key=value` words. Values use letters, digits, `.`, `_` and `-`, at most 31 characters. Unknown messages and keys are ignored, so later versions can add to it.

```
hello app=<id> proto=1          sent by each side when it connects
stop app=<id> reason=<reason>   <id> stopped recording because <reason>
```

A client connects to `127.0.0.1:28092`, sends `hello app=<its id> proto=1`, and gets `hello app=misrc-gui proto=1` back. A connection that gets no hello within 3 s is not a MISRC GUI hub.

A stop is only news about something that has already happened: an app that is not recording ignores it. That is why two apps that follow each other cannot loop.

Trying it from a shell:

```
# Linux / macOS: watch MISRC GUI's stops
nc 127.0.0.1 28092
hello app=shell proto=1

# stop MISRC GUI's recording (Follow external stop on)
printf 'hello app=shell proto=1\nstop app=shell reason=manual\n' | nc -q1 127.0.0.1 28092
```

On Windows, any TCP client does the same (for example `ncat` from Nmap, or a few lines of PowerShell with `System.Net.Sockets.TcpClient`).

The implementation is `misrc_tools/misrc_gui/net/gui_stop_callout.c`; its test is `misrc_tools/test/gui_stop_callout_test.c` (`meson test gui_stop_callout`).
