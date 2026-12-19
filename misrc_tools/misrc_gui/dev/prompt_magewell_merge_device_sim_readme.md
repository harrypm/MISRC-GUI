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

## `--simulate-device cxadc` (2026-12-15)

Prompt (harrypm): "launch the GUI in sim mode for CXADC to look at the new buttons" (the
Video8/Hi8 RF Preview controls). There was no CXADC kind, so one was added.

- `cxadc[+pal|+ntsc][+vhs|+svhs|+betamax|+video8|+hi8][+40m]`, Linux only, up to two cards.
- gui_device_sim.c builds `dev/cxadcN` (a FIFO) and `sys/class/cxadc/cxadcN/device/parameters/`
  (tenbit, level, sixdb, center_offset, tenxfsc, crystal at the driver defaults) in
  `$TMPDIR/misrc-sim-cxadc-XXXXXX`; `gui_cxadc_set_path_root()` points gui_cxadc.c at it. Detection,
  the rate probe, 8/10-bit, gain and capture are the backend's own code.
- A thread per card writes a seamless colour-frame loop of `gui_testgen_rf_frame` at the driver's
  rate (crystal / tenxfsc / tenbit), 8-bit unsigned or 10-bit words; level, sixdb and
  center_offset are re-read every 200 ms and act on the signal. A reader more than 250 ms behind
  loses the backlog, like the driver's ring.
- The threads start in `gui_device_sim_start()`, called in main() after the Linux GPU-rescue
  fork: started at argument parsing they were lost in the forked child and the capture start
  blocked opening the FIFO.

Verified (Linux, build-local): `--simulate-device cxadc+ntsc+hi8 --select-device CXADC
--auto-capture --panel-view a:video --video decoder=rf,system=ntsc,format=hi8` lists
`[CXADC] CXADC`, the rate check measures 28.636 MHz (agrees with sysfs), capture runs with Sync
OK at 28.6 MSPS, RF Preview decodes NTSC Hi8 bars, the auto gain moves `level` in the fake sysfs.
Known: the capture-start rate probe cannot time its drain phase on a FIFO (reads return at most
the pipe size at once) and keeps the sysfs rate, which is the right one here.

### CXADC sidebar DC:/Gain: rows (UX, harrypm sign-off 2026-12-15)

Prompt (harrypm, looking at the sim): "Cleanup the arrow icons, move DC value and Gain values
to the right side". Approved and done (ui/gui_ui.c, CXADC rows of the channel stats sidebar):

- The `\/` `/\` text on the four step buttons is replaced by drawn filled triangles
  (`CUSTOM_LAYOUT_ELEMENT_TYPE_STEP_ARROW_ICON`, clay_renderer_raylib.c), dimmed with the buttons when no card maps to the channel.
- Follow-up (harrypm, same session): "center the buttons make them a bit bigger move the text
  next to them I wanted right aligned to them not the window". Layout per row: label, then the
  two step buttons (28x20, 11 px triangles) filling the 60 px column of the RST / 6dB buttons so
  they sit centred over them, then the value directly to their right. Gain's value moved out
  from between its buttons; DC: shows a value for the first time, the driver's
  `center_offset` (read with the gain values once per selected device, updated on each step).
- Element ids unchanged (DcOffsetDown/Up, GainDown/Up, GainValue; new DcOffsetValue), so the
  click handling and its automation are untouched.
- Follow-up (harrypm, same session): "make text editable into a control value so up/down
  buttons are not the only control this can be also mouse wheel interacted with". The value is
  now a 36x20 field (UI_TEXT_FIELD_CXADC_DC_A/B, _GAIN_A/B on the shared text-edit path):
  click selects it for typing (digits), Enter or a click elsewhere applies it, Esc cancels; the
  typed value goes through the same code as a step (clamped: Gain 0..31, DC 0..driver max).
  The wheel over a DC:/Gain: row steps it by one per notch (not with Ctrl/Cmd, which stays UI
  zoom; not while the settings panel or a window is open), and gui_ui_cxadc_wheel_hover() keeps
  that wheel from also scrolling the sidebar. The DC step code moved into
  gui_ui_cxadc_dc_change(), shared by the buttons, the wheel and typing.
- Follow-up (harrypm, same session): "middle mouse click resets". Middle click on a DC:/Gain:
  row: Gain back to the driver default 16 (saved like a step); DC back to the card's value
  before this session's first DC change (the zero of the "DC: +N (raw M)" status), not the
  driver's 0, since a card's centre is tuned per card. DC unchanged this session: status only.
- Not verified here: typing and wheel by hand. xdotool clicks, wheel and keys did not reach the
  GLFW window on this X session (the unchanged 6dB button ignored them too); the layout was
  checked by screenshot, the code paths by review, tests and guards pass.

## `--simulate-device` for every Mode (2026-12-15)

Prompt (harrypm): "Add CXADC Clockgen simulation and simulation for outher hardware modes".
Asked how deep: "1 but tab 2 for later evolution development". Option 1 (done): stand-ins,
listed under the real type and Mode with the real settings rows, fed by the Test Gen
generator, USB protocol not exercised. Option 2 (later, see below): fakes of the real backends.

- `cxadc-clockgen` (Linux): adds cxadc cards until there are two (cxadc modifiers apply) and a
  simulated CXADC ADC ClockGen. Mode CXADC Clockgen runs the real two-card path: rate probe,
  sync-start, the ALSA audio code in gui_cxadc.c.
- Stand-ins (input/gui_device_sim_standin.c, `device_info_t.sim_standin`):
  `misrc` / `hsdaoh` "MISRC (simulated)" (HSDAOH, CVBS + RF, 40 MSPS); `fx3` "[FX3] FX3ADC
  (simulated)" and `ddd` "[DdD] Domesday Duplicator (simulated)" (10-bit tape RF on A);
  `rtlsdr` "[RTL-SDR] Generic RTL2832U (simulated)" (an FM station 300 kHz above the tuned
  frequency, 1 kHz tone, at `rtlsdr_sample_rate_hz`). gui_capture.c routes a stand-in to
  `gui_device_sim_standin_start()` (gui_simulated.c feeds, paced to the wall clock) before
  the real backends; MISRC Clockgen prefers a stand-in HSDAOH over an attached one.
- Clockgen audio (Linux): `misrc-clockgen`, `ddd-clockgen` and `cxadc-clockgen` open ALSA's
  "null" PCM and the backend's own read loop takes paced frames from
  `gui_device_sim_audio_read()` instead of `snd_pcm_readi()`: CH1 1 kHz, CH2 440 Hz at
  -12 dBFS, CXADC CH3 a head-switch square at half the field rate. Formats and rates are the
  real cards' (S24_3LE; 46875 Hz 3 ch CXADC/MISRC, 78125 Hz 2 ch Clockgen Lite).
- Two-card start took about 15 s: a FIFO streams smoothly, so the rate probe's drain (3 s cap)
  and the sync-start (4 s cap) never saw the driver's 2 MiB release steps and ran to their
  caps. The FIFO writer now releases whole 2 MiB steps on the wall clock (backlog drops are
  whole steps too), and with a simulated root `cxadc_read_card()` fills a read up to the next
  2 MiB boundary of that fd, as the driver hands over released pages. Now: rate probe reaches
  the live stream, sync-start measures both crossings within about 0.45 s.

Verified (Linux, build-local, screenshots): every Mode starts and shows data. MISRC (CVBS+RF,
40 MSPS), FX3ADC (Hi8 decode on A), DdD Clockgen (PAL VHS decode, CH1/CH2 meters), RTL-SDR
(station at 99.7 MHz, WFM 1 kHz), MISRC Clockgen (stand-in RF + sim audio), CXADC Clockgen
(two cards, Video8 decode, CH1-CH3 meters, sync-start exact). Single-card cxadc unchanged.

### Later: real-backend simulation (option 2, not started)

Fake the transport under each backend so its own code runs end to end: a libusb fake for FX3
and DdD (endpoints, firmware/bcd checks, transfer callbacks, drops and stalls), an hsdaoh fake
(MS2130 frames with the MISRC packing, CRC and sync errors), a librtlsdr fake (tuner, gain
table, async read). Stand-ins stay for the UX checks; the fakes would cover the protocol and
error paths the stand-ins skip.

### Playback "Verifying dur" status (UX, harrypm sign-off 2026-12-15)

Prompt (harrypm): "the 'verifying duration' mode on reading older files it makes too small
yellow text above the playback bar this should be moved to the right side 'verifying dur XX%'".
Done (ui/gui_ui.c `render_playback_timeline_row`): the length status ("Verifying dur 42%",
"Verify waiting", "Verify queued", red "Length unavailable") is drawn at status-bar size in
the row's fixed right pad, so the scrub track and the info line never move and the row keeps
its normal height. Rows without a right pad (window under 900 px) show it in the fileinfo
slot (else the readout slot) while it is up. Verified by screenshot with a 2025 Hi8 capture
(PROVISIONAL_TAIL_ENDPOINT); the narrow-window fallback was not checked on screen.

### Lossless synthetic sources (2026-12-16)

Prompt (harrypm): "there should be zero drops this is synthetic... do a cleanup pass of the
simulator mode". Supersedes the wall-clock-only pacing above (the cxadc "reader more than
250 ms behind loses the backlog", the Magewell frame thread skipping frames when late, the
clockgen audio dropping a stalled reader's backlog, Test Gen's fixed 2 ms batch sleep).

- One pacer for every synthetic producer (`gui_sim_pacer_t`, input/gui_simulated.h): the
  Test Gen / stand-in generator thread, each cxadc FIFO writer, the Magewell frame thread.
  The nominal rate against the wall clock is the upper bound; before each batch the producer
  waits while any stage downstream of BUF_CAPTURE_RF is above its low-water mark
  (`gui_simulated_downstream_busy`): capture + display queue (6 blocks; a batch may not take
  it past 24, under CVBS shedding's 32), RF Preview input queue (40 ms of signal or slot age,
  the worker rejects at 200 ms), Radio feed ring (1 Mi samples of 4 Mi), record FIFOs and the
  spill while recording (64 MiB), BUF_CAPTURE_AUDIO (16 MiB) and the simulated clockgen
  reader (250 ms). Behind the clock by more than 50 ms, the clock re-bases (no catch-up
  burst). The stream may run slower than real time; nothing is dropped.
- While a synthetic producer runs (`gui_rf_preview_worker_note_lossless_source`, per batch,
  0.5 s hold) the RF Preview worker does not discard queued input for age: a stalled worker
  then delays the stream instead of losing blocks (seen once under load as `preview lost`).
- The generator writes the same batch until it fits (the "BUF_CAPTURE_RF full, frame
  dropped" branch is gone). Test Gen runs at the stand-ins' 40 MSPS nominal rate (it was a
  fixed 2 ms sleep, ~13 MSPS).
- The clockgen audio is locked to the master producer's sample clock
  (`gui_simulated_rf_clock`), as a clockgen shares the ADC clock; frames are due as RF is
  produced. Its lag counts only once the reader has started (CXADC opens the card before the
  two-card sync-start; counting it earlier held the RF and the sync-start never finished).
- CXADC cards share one clock that stops while the pipeline holds the stream, so both
  cards slip together and the two-card sync-start alignment holds. A card the reader stops
  reading altogether (the backend's rate probe and sync-start read one card at a time) still
  loses whole 2 MiB releases past 250 ms like the driver's ring: the probe measures that
  live edge (letting card 1's time base slip instead made the capture-start probe read
  27.000 MHz). Logged as `[SIM] cxadc<N>: reader away, driver ring overwrote ...`; not seen
  in the runs below.
- Magewell keeps `+drops` (one frame about every 10 s, gap_frames) and `+armfail` as they were.
- `MISRC_DEBUG`: the master producer logs `[SIMPACE] <name> <rate> MSPS (avg, nominal)
  throttled N% by <stage> | RF drops, DISP drops, display cuts, CVBS shed frames, RF Preview
  lost blocks, Radio dropped samples, record drops, audio drops, Missed, Errors` every 2 s,
  and `[SIMPACE] <name> held for N s by <stage>` while a stage stops draining.
- CVBS shedding level 1 (gui_cvbs.c) now also needs the display FIFO to have gone 250 ms
  without draining to 4 blocks: a Magewell 2048x2048 frame lands as 64 blocks at once every
  105 ms and is not an overload. Level 2 (128 blocks) is unchanged.

## mwadc_ffi.dll in the Windows release (2026-12-14)

Request (harrypm): "just pre-compile and cache and bundle the dll"; "MISRC-Cache repo
should have already been built at this point to cut down on build times and external
calls dependencys wise".

The first CI runs after the merge built the backend on Windows but had no cargo, so no
`mwadc_ffi.dll` shipped: the Magewell device could never appear in a release.

- **Prebuilt, cached:** `.github/workflows/mwadc-cache.yml` (manual) builds the DLL on
  windows-2022 (x86_64) and windows-11-arm (arm64) with `scripts/build-mwadc-ffi.ps1`
  (Rust MSVC, `+crt-static`: no VC++ runtime) and publishes it to the
  `harrypm/MISRC-ci-cache` release `mwadc-ffi-<first 12 of git rev-parse HEAD:third_party/mwadc>`
  (`mwadc_ffi-windows-<arch>.dll` + `.sha256`). No CI_CACHE_PAT secret exists in this repo,
  so the run's artifacts are published with a local `gh release upload`. The tree hash
  in the tag means a new mwadc sync can never pick up a stale DLL: run the workflow
  after each sync.
- **Consumed:** both Windows jobs of build.yml download it (sha256-checked) before
  building; only a tree with no published DLL falls back to cargo (warning annotation).
- **Bundled inside MISRC.exe, not next to it:** the in-app updater installs the *first
  file* of the release zip, so a second file in the zip could be installed as MISRC.exe
  by any updater already in the field. meson `-Dmwadc_dll=<path>` embeds the DLL as an
  RCDATA resource; `input/gui_mwadc_bundle.c` extracts it on first launch to
  `%LOCALAPPDATA%\MISRC-GUI\mwadc\<content hash>\mwadc_ffi.dll` (temp file + rename) and
  preloads it, so the mirrored `gui_mwadc.c`'s `LoadLibraryW(L"mwadc_ffi.dll")` gets that
  module. A `mwadc_ffi.dll` next to the exe (developer builds) takes precedence.
- **Checked in CI:** the DLL exports `mwadc_api_version` and imports no VCRUNTIME/MSVCP;
  the x86_64 job's `MISRC_SMOKE_REQUIRE_MWADC=1 MISRC.exe --smoke-test` extracts, loads
  and checks the API version (the arm64 job has no smoke run). Static guard
  "Windows mwadc_ffi.dll bundle policy" keeps both jobs wired.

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
