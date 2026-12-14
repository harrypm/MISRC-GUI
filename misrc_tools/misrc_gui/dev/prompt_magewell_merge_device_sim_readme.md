# Magewell (mwadc) merge review + `--simulate-device`

Date: 2026-12-14. Request (harrypm): "lets merge the magewell additions and do a
quick pass on that too to check it (I dont have a physical card but we do need a
simulation load command to test UX for devices not avalible)".

The simulation flag is the requested UX/test tool, so it is signed off by that
request (`gui_ux_change_approval_rules.md`). It adds nothing to the GUI unless
the flag is given.

## What was merged

PR #34 (JonasCz, `mwadc-backend`): Magewell Pro Capture HDMI / DVI / Dual DVI /
AIO cards as raw ADCs (ADV7842 free-running, two of its three ADCs feed
channels A/B) through `mwadc_ffi.dll` (Rust, `third_party/mwadc`), the
Magewell settings dialog, the RF-locked line-in, and the record-path hooks.

`third_party/mwadc/**`, `input/gui_mwadc.[ch]` and `ui/gui_ui_mwadc.[ch]` are a
mirror of https://github.com/JonasCz/mwadc and are **not edited here** (see
`third_party/mwadc/CLAUDE.md`). Changes to them are listed under "For the mwadc
upstream" below.

## Fixed during the merge (MISRC-owned files)

| Problem | Fix |
|---|---|
| PR CI red: `third_party/mwadc/scripts/check.sh`, `publish-release.sh`, `tools/re/fn.sh` tracked 100644 (guard "shell script Git executable modes") | `git update-index --chmod=+x` (git mode only, contents untouched) |
| Merge conflict: the PR and 9bc9db1 both fixed the watchdog harness duplicate-symbol link (`GUI_PLAYBACK_STUB_NO_CAPTURE` vs `GUI_PLAYBACK_AUDIO_STUB_OMIT_CAPTURE_START`) | kept main's macro; the PR's name had no other users |
| Guard "audio record alignment contract" required timeout-0 boundary reads; the PR waits up to `AUDIO_RECORD_CURSOR_WAIT_MS` (500 ms) because the Magewell line-in trails its RF by up to a frame | guard now requires the named wait and caps it at 1000 ms. Other sources already have the data in the ring, so their reads return at once as before |
| **Reconnect re-match picked the wrong Magewell card**: `gui_find_reconnect_device` had no `DEVICE_TYPE_MWADC` branch and fell through to "first device of this type". Seen with the simulator: `--select-device 00-1` (Dual DVI channel 1) captured channel 0. The same would hit a second card in a two-card machine | match by the backend's unique serial (`MWADC_<serial>`, `_CH1`); no fallback to another Magewell card |
| `gui_app_poll_capture_start` used `localtime_s` outside a Windows block (Linux build error once `ENABLE_MWADC` is on) | `localtime_r` on non-Windows |

## `--simulate-device`

`input/gui_device_sim.[ch]`, `input/gui_mwadc_posix.c` (MISRC-owned).

```
misrc_gui --simulate-device magewell --select-device Magewell
misrc_gui --simulate-device magewell-dual-dvi --select-device 00-1
misrc_gui --simulate-device magewell+drops --select-device Magewell --auto-record 15
misrc_gui --simulate-device magewell-nosdk            # install-dialog path
```

Kinds: `magewell` (= `magewell-hdmi`), `magewell-dvi`, `magewell-aio`,
`magewell-dual-dvi`, `magewell-nosdk`. Modifiers: `+drops` (a lost frame about
every 10 s), `+armfail` (arming fails). Repeatable. Unknown kind or modifier:
prints the list, exits 1.

How: on Linux/macOS `ENABLE_MWADC` is now built (meson, not Android) and the
mirrored `gui_mwadc.c` is compiled **unmodified** through `gui_mwadc_posix.c`,
which defines `__declspec`/`__stdcall` away. `gui_device_sim.c` supplies the
Win32 calls it makes (`LoadLibraryW`, `GetProcAddress`, SRW locks, the cfgmgr32
PCI scan) and an implementation of the mwadc C API. `LoadLibraryW` returns
nothing without the flag, so a normal launch lists no Magewell device. So the
UX tested is the real backend: config keys, arming, hsdaoh packing into
BUF_CAPTURE_RF, the RF-locked line-in and its record cut, live level updates,
frame-loss logging, the SDK-missing dialog.

The simulated card follows the API contract: list/open/arm/start/stop/restore
order; a live re-arm may change only the front end (re-locking takes ~1.5 s,
opening ~0.3 s); Y16 / RG10 / RGB24 layouts and stream geometry as mwadc
reports them; frames in real time with the backend's frame pool (frames are
skipped only once a whole pool behind); two tones + noise per ADC, through
the analog gain, input offset, centre and CP gain formulas of `gui_mwadc.h`
(the level controls move the trace); line-in 1 kHz L / 440 Hz R, RF-locked,
never ahead of the RF. Windows builds refuse the flag (they load the real DLL).

### Verified (Linux, build-local, 2026-12-14)

| Run | Result |
|---|---|
| HDMI, RG10 40 MSPS, 2 ch, 8 s record | open → arm 1.5 s → stream → line-in; RF 7.94300 s, WAV 7.94296 s; FLAC finalized in place, `flac -t` OK |
| Y16 160 MSPS, CH B off | no loss; RF 5.89824 s / WAV 5.89823 s (FLAC drain 8.3 s after stop on this machine) |
| RGB24 120 MSPS, 2 ch | no loss; RF 5.89497 s / WAV 5.89496 s |
| RG10 40 MSPS, 6 s | RF 5.87203 s / WAV 5.87202 s |
| Dual DVI ch 1 | after the reconnect fix opens channel 1; CH B off (the default Pb input is not on a DVI card), no line-in |
| `+drops` | loss logged with capture and recording sample; stop-on-dropout ended the capture |
| `+armfail` | card closed again, status error, auto run exits "with errors" |
| `magewell-nosdk` | "MWCaptureRT not installed" entry; start shows the install dialog |
| no flag | no Magewell device listed |

Not checked here: the dialog by hand (level sliders, links, inputs per card) — that is what
the flag is for; Windows with a real card.

## For the mwadc upstream (not edited here)

1. With the SDK runtime missing, `gui_mwadc_enumerate` logs
   `[MWADC] list: ... LibMWCapture.dll ...` on every enumeration (12 lines in a
   30 s auto run). Log it once.
2. Auto-capture / reconnect retries call `gui_mwadc_start(-1)` repeatedly,
   each opening the install dialog again. A user click opens it once.
3. `gui_mwadc_apply_settings` assigns `s_info` while the frame callback reads
   it without a lock. The fields the callback uses (lsb, bits, format, cx, cy)
   do not change on a live update, so it is harmless today.
4. A Linux backend: the posix shim shows `gui_mwadc.c` needs only
   LoadLibrary/GetProcAddress, a lock and the PCI scan behind a small platform
   layer; a real Linux `mwadc_ffi` would plug into the same path.

## Also in the PR, worth knowing

- `ui/clay.h`: scroll-position lookup by element id instead of pointer
  (containers no longer jump to the top when an earlier element count changes).
  Applies to every scroll container, not only Magewell.
- `README.md` gains a "supported devices and setup" section from the PR
  author (README is hands-off for agents; merged as written).
