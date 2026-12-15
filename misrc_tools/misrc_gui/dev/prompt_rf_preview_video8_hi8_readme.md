# RF Preview: Video8 / Hi8 profiles (video and AFM Hi-Fi)

Date: 2026-12-14. Request (harrypm): "lets add Video8/Hi8 profiles both video
and hifi" / "For the RF Preview deocer".

UX record (`gui_ux_change_approval_rules.md`): the profiles were requested by
harrypm in the request above. The only visible change follows the existing
RF Preview controls exactly. The Format dropdown gets a fourth entry, `8mm`,
after VHS / Betamax / LaserDisc. Its Preset button cycles `Video8` / `Hi8`,
as the VHS and Betamax preset buttons do. The System button offers PAL and
NTSC only (no SECAM 8mm profile). No other control, font or layout changed.
harrypm should review this layout before release.

## Profiles

Four profile IDs are appended after the VHS Hi-Fi pair, so the persisted and
network IDs 0-14 never move. The tests pin 15-18:
`GUI_RF_PROFILE_PAL_VIDEO8`, `NTSC_VIDEO8`, `PAL_HI8`, `NTSC_HI8`. The picture
table now uses designated initializers. The audio-only VHS Hi-Fi IDs (13, 14)
have no picture entry.

Video (`signal/gui_rf_preview.c`). The values come from IEC 60843-1 and
vhs-decode `format_defs/video8.py`, and match the Test Gen table:

| | Video8 | Hi8 |
|---|---|---|
| Sync / white | 4.2 / 5.4 MHz | 5.7 / 7.7 MHz |
| Hz/IRE, 0 IRE (NTSC) | 8571.43, 4.542857 MHz | 14285.71, 6.271429 MHz |
| Hz/IRE, 0 IRE (PAL, -300 mV sync) | 8400, 4.56 MHz | 14000, 6.3 MHz |
| FM centre / RF band | 4.8 MHz, 3.3-7.15 MHz | 6.7 MHz, 2.5-9.3 MHz |
| Shelf de-emphasis | 11.58 dB, 273.76 kHz, Q .461 | 11.58 dB, 760 kHz, Q .5 |
| Wideband (needs >= 20 MSPS) | no | yes, as S-VHS |

Color-under:
- PAL: 46.875 fH (732.42 kHz), VHS-style 0/-90 track rotation.
- NTSC: 47.25 fH (743.44 kHz), 0/180 per line.

The new `track_180` profile flag gives NTSC 8mm Beta's 0/180 burst-cadence
track step. It does not bring in Beta's level calibration or active-picture
transfer, so display levels follow the VHS rule (measured porch, nominal
Hz/IRE).

The Video8 RF high-pass sits 0.9 MHz under sync, as PAL VHS does. It keeps
the 1.5/1.7 MHz AFM carriers out of the 5 MSPS luma window.

## AFM Hi-Fi

8mm AFM is recorded inside the video RF, so every 8mm profile has audio:
`gui_rf_profile_has_hifi`, Audio Mon. The worker routes it to the VHS Hi-Fi
carrier-pair decoder, which now takes per-profile DSP:
`gui_vhs_hifi_create_8mm(format, rate)` accepts 20 or 10 MSPS.

- Carriers: 1.5 MHz main (±100 kHz) and 1.7 MHz sub (±50 kHz). Each is
  normalized to its own deviation.
- Stereo matrix: L = main + sub, R = main - sub. Each carrier is gated on its
  own lock before the matrix, so a mono tape (main only) plays on both
  channels.
- Noise reduction (vhs-decode `hifi/constants.py`, `expander_8mm_worker`):
  - de-emphasis 75/27 µs;
  - NR emphasis 75/19 µs;
  - weighting 75/27 µs, detected before de-emphasis;
  - 2:1 expander: attack 3 ms, hold 15 ms, release 40 ms.
- Band filters: the carriers are only 200 kHz apart, so the filters are
  narrower than VHS's. Main half-width is 125 kHz, sub 70 kHz, using Kaiser
  beta 5 and 201 taps at the 5 MSPS equivalent.
- Lock threshold: 0.0005 of the RF power, against 0.004 for the VHS Hi-Fi
  heads. In-video AFM is a small part of the RF, and the envelope test still
  rejects filtered video.
- Front end: 20 -> 10 MSPS half-band, not VHS's 20 -> 5. Video8 luma lower
  sidebands at 3.3-3.5 MHz would fold onto the carriers through the 5 MSPS
  filter's transition band. The half-band folds only 8.3 MHz and up.

The VHS Hi-Fi path is unchanged: same constants, same per-channel lock
gating. Its IQ ring grew from 256 to 512 to hold the longer 8mm filters,
which does not change its output.

## Test Gen fix

The Test Gen clamped tape FM at 6.8 MHz, a VHS-band limit for pre-emphasis
overshoot. Hi8 white is 7.7 MHz (75% bars about 7.3 MHz), so the generator
flattened Hi8's bright bars: decoded white 0.38, yellow 0.47. Hi8 now keeps
9.5 MHz, under the 20 MSPS Nyquist. Every other format keeps its old ceiling
and is byte-identical.

## Automation (`gui_automation_flags_rules.md`)

- `--video ...,format=video8|hi8|8mm`: `video8` and `hi8` also set the
  Preset; `8mm` keeps it.
- Saved panel spec: the family is stored as `video8` or `hi8`, so the Preset
  persists. `rf:pal:8mm` is accepted.
- Filename hints: `video8`, `8mm` and `hi8` tokens select RF Preview 8mm with
  that preset.
- Headless probe: `gui_rf_preview_file ... pal-video8|ntsc-video8|pal-hi8|ntsc-hi8`.

## Verification

| Check | Result |
|---|---|
| `gui_testgen_rf` | PAL/NTSC Video8 and Hi8 from Test Gen RF: H/V/colour lock, correct bar hues, white bar >= 0.85 (Video8 0.93, Hi8 0.96) |
| `gui_rf_preview_worker_test` (8mm AFM) | 20 MSPS RF, video FM swept 4.2-5.4 MHz at line rate, AFM main/sub with separate L/R tones: locks, 48 kHz, L/R separation > 20x; mono tape gives equal L/R |
| `gui_rf_routes_test` | 8mm profile mapping, PAL/NTSC limit, preset cycle, saved-spec round trip, `--video`, name hints, overlay label counts in normal and short panes |
| ID pinning | `gui_rf_preview_test` and `gui_rf_routes_test` static asserts: 0-14 unchanged, 15-18 new, COUNT 19, family 8mm = 3 |
| Full suite / guards | `meson test` 78/78, `ci_guard_tests.py` all PASS |
| Live GUI | Test Gen NTSC Hi8 and PAL Video8, `--video decoder=rf,format=hi8|video8`: Format 8mm / Preset / System shown, correct bars |

No real Video8/Hi8 RF capture was available, so the AFM decoder is verified
on synthetic RF only.

## Open

- In the same Test Gen harness, S-VHS decodes its 75% white bar at 0.75
  (VHS 0.91-0.96). This is outside the 8mm work and has not been
  investigated.
- The monitor-video network protocol (`net/gui_monitor_video_options.h`)
  has no 8mm family bits. Remote clients cannot select 8mm yet.
