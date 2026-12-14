# CXADC gain level and 6 dB boost controls (2026-12-10)

## Request

harrypm 2026-12-10: "MISRC GUI add CXADC Gain Level control and add Sixdb
control for Linux/Win/MacOS".

## UX sign-off (gui_ux_change_approval_rules.md)

Approved by harrypm (Harry Munday) on 2026-12-10, before any UI code was written:

- Placement: two new rows in each channel's stats sidebar, under the existing
  `DC:` row, in the same button style. They show only while a CXADC device is selected:

  ```
  DC:    [\/] [/\]
  Gain:  [\/] 16 [/\]
  6dB:   [OFF]
  ```

- Persistence: the GUI saves each card's pick and writes it back to the card
  at every capture start (option "GUI saves & re-applies", not "driver holds it").

## Driver facts (checked in the driver sources)

| | Linux cxadc | cxadc-win | macOS DriverKit |
|---|---|---|---|
| Level | sysfs `level`, 0..31, default 16 | WMI `CxadcWin_Config.Level` (sint32), 0..31, default 16 | client `level` |
| 6 dB | sysfs `sixdb`, 0/1, default 0 | WMI `EnableSixDB` (boolean) | client `sixdb` |
| Live while capturing | yes: `cxadc_char_read` rewrites `MO_AGC_GAIN_ADJ4` from the sysfs values on every read | yes: `cx_ctrl_set_level` / `cx_ctrl_set_sixdb` write the register at once (and the registry) | no: `gui_cxadc_macos_set` refuses while active |
| Kept across reloads | no (module reload resets to 16 / 0) | yes (registry) | driver-held |

## What changed

- `input/gui_cxadc.[ch]`: `gui_cxadc_get_level/set_level/get_sixdb/set_sixdb`
  (+ `CXADC_LEVEL_MIN/MAX/DEFAULT`) for all three platforms. Windows uses
  generic `CxadcWin_Config` helpers with the same PutInstance + fresh
  GetObject readback as CenterOffset.
  `cxadc_apply_gain_settings()` runs at capture start after the tenbit
  step. A card already at the saved value gets no write, as on the tenbit
  path, so root-only sysfs still starts. A failed write warns and the
  capture continues. It logs `[CXADC] card N gain: level=X sixdb=Y`.
- Settings: `cxadc_level_a/b` (0..31) and `cxadc_sixdb_a/b` (0/1; `true`/`false` also load).
  -1 = never picked: the driver's value is shown and never overwritten (the
  user-pick rule of `gui_signal_default_rules.md`). Out-of-range values load as -1.
- `ui/gui_ui.c`: `GainRow` / `GainDown` / `GainValue` / `GainUp`, `SixdbRow` /
  `SixdbBtn` (active colour when on). A click writes the card live and saves
  the pick. On macOS during capture the pick is saved and applies at the next
  capture start (the status line says so). A refused write elsewhere is not
  saved, and the status line shows the permission fix. The driver value is
  read once per selected device and never per frame, because WMI is slow.
- Automation: the config keys are the launch triggers (inventory updated in
  `gui_automation_flags_rules.md`).
- Test: `test/gui_settings_paths_test.c` checks defaults, the save/load round trip,
  out-of-range values and JSON booleans.

## Verification (2026-12-10, Linux, this box)

- `ninja -C build-local`: everything builds, with no warnings in the touched files.
- `meson test`: 73/76 OK, including `gui_settings_paths` with the new checks.
  The same tests fail on clean main (`356ac1b`):
  `gui_capture_watchdog_test` (link: `gui_app_start_capture` defined twice
  by the test and `gui_playback_audio_stub.c`), `gui_rf_playback_start`
  (SIGABRT), `gui_audio_hifi_monitor` and `gui_cvbs_baseband` (timeouts).
  Not caused by this change.
- `ci_guard_tests.py --static-only`: 46/46 PASS. `misrc_gui --smoke-test`: OK.
- NOT verified: no CXADC card in this machine (`/sys/class/cxadc` is
  empty). Not checked: the Windows WMI path (no MinGW here; CI compiles it),
  the macOS build (CI), and the rows on screen with a real card.

## Open

- harrypm to check on a CXADC rig: the rows render under DC, gain steps
  change the signal live (Linux/Windows), and a saved pick is re-applied
  after a module reload.
- macOS F8 panel: it still writes `level`/`sixdb` directly. A saved sidebar pick
  overrides an F8 change at the next capture start.
