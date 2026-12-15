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
- Stereo matrix: L = (main + sub) / 2, R = (main - sub) / 2, as
  hifi-decode's "ms" mix. Each carrier is gated on its own lock before the
  matrix. A mono tape (main only) plays the whole main carrier on both
  channels, faded in with the sub carrier's lock (hifi-decode fills a missing
  sub from the main and leaves R silent). Corrected 2026-12-15, see below.
- Noise reduction (vhs-decode `hifi/constants.py`, `expander_8mm_worker`):
  - de-emphasis 75/27 µs;
  - NR emphasis 75/19 µs;
  - weighting 75/27 µs, detected before de-emphasis;
  - 2:1 expander: attack 3 ms, hold 15 ms, release 40 ms, gain 0.7 per unit
    of envelope (VHS 3.0).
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

No real Video8/Hi8 RF capture was used at first, so the AFM decoder was
verified on synthetic RF only. Real tape since: see the AFM level fix below.

## Hi-Fi decoder: 8mm formats (2026-12-15)

Request (harrypm): "add hifi-decoder profile for 8mm". UX record: the HiFi
panel Decoder button gains two entries after Beta, `8mm PAL` and `8mm NTSC`
(Off -> Auto -> VHS PAL -> VHS NTSC -> Beta -> 8mm PAL -> 8mm NTSC -> Off);
nothing else on the panel changes. Requested by harrypm in the line above.

- Settings `hifi34_format` 4 / 5; `--hifi decode=8mm-pal|8mm-ntsc` and
  `fmt=8mm-pal|8mm-ntsc` (gui_automation_flags_rules.md, `--help`).
- processing/gui_hifi34.c maps them to the PAL / NTSC Video8 RF profiles,
  whose audio path is the 8mm AFM decoder (Hi8 records the same AFM). Like
  Beta Hi-Fi it shares the video RF, so the Hi-Fi worker also runs the
  picture decode (CPU about 1.6-1.8 cores in the panel's status).
- Probe (signal/gui_hifi_probe.c): `GUI_HIFI_FMT_8MM_PAL` / `_NTSC`, 1.5 and
  1.7 MHz windows; only the main carrier is required (mono tapes). PAL and
  NTSC score the same, so Auto stays VHS PAL / NTSC only and 8mm is picked by
  hand, as Beta is.
- Tests: gui_hifi_probe_test finds 8mm stereo and mono AFM (score 0.999) and
  keeps it apart from VHS / Beta pairs.

### 8mm AFM level fix

The first real-tape check showed the AFM decoder running hot: an NTSC Video8
mono tape (`8mm-rf-test-set/Video8_NTSC_1min_testing_2025-05-14_08-15-53`)
decoded at -5.8 dBFS RMS with 8% of samples clipped. Compared with vhs-decode
hifi-decode `--8mm` on the same 5 s of RF (local checkout 15970dab):

- hifi-decode halves the main/sub matrix and fills a missing sub carrier
  from the main one; its expander makeup is 6 dB for 8mm against 30 dB for VHS.
- Fix (signal/gui_vhs_hifi.c): halved matrix, mono plays the whole main
  carrier, per-profile expander gain (VHS 3.0 unchanged, 8mm 0.7).

| 5 s of RF | GUI before | GUI now | hifi-decode |
|---|---|---|---|
| NTSC Video8, mono | -5.8 dBFS RMS, 8% clipped | -12.2 dBFS, peak 0.94 | -12.2 dBFS, peak 0.96 |
| PAL Hi8, stereo (`PAL_Hi8_2025-05-08_22-25-12`, 10-15 s) | -29.8 dBFS | -42.4 dBFS, peak 0.055 | -42.2 dBFS, peak 0.063 |

The GUI and hifi-decode outputs of the Hi8 clip correlate at 0.994 with the
same spectrum shape. Both captures lock video and colour in RF Preview, and
the HiFi panel shows `8mm NTSC` / `8mm PAL` Locked on them live.

### HiFi panel Source label (bug fix, 2026-12-15)

harrypm: "fix the labeling of A/B issue". With Source Auto and CH3/4 not
being listened to, a lone decode on RF A showed `Source: Auto (B)`: the
label assumed "the other channel" whenever this one was not monitored.
gui_hifi34 now publishes the CH3/4 monitor pick itself
(`gui_hifi34_status_t.monitor_source`, set whether or not CH3/4 is
selected) and the label shows that channel. Checked live on the PAL Hi8
capture: `Source: Auto (A)`, 8mm PAL Locked.

## Open

- In the same Test Gen harness, S-VHS decodes its 75% white bar at 0.75
  (VHS 0.91-0.96). This is outside the 8mm work and has not been
  investigated.
- The monitor-video network protocol (`net/gui_monitor_video_options.h`)
  has no 8mm family bits. Remote clients cannot select 8mm yet.
