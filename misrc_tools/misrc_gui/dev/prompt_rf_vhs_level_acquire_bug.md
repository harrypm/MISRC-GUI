# RF Preview: no lock on a VHS tape with an off-nominal FM carrier

## Symptom

An NTSC VHS SP commercial tape (*Star Wars Episode I: The Phantom Menace*)
never locked in the RF Preview (`Decoder: RF Preview`, `Format: VHS`,
`System: NTSC`). The OSD stayed at `H:SCAN V:SCAN Color:OFF`, `V candidates 0`,
`Fields 0`, `waiting for NTSC VHS SP RF sync`, live (CXADC + clockgen, 40 MSPS
8-bit) and in FLAC playback of the same RF. Another NTSC VHS SP tape, played
on the same deck through the same card, decoded normally in the same session.
vhs-decode decoded the failing RF without options
(`--tape_format VHS --system NTSC -f 40`).

## Measurements

FM demodulation of the raw card output (`cat /dev/cxadc0`, no MISRC code in the
path), median per line:

| Capture | Sync tip | Blanking (back porch) | Tip to porch | 99th pct peak | Line rate |
|---|---|---|---|---|---|
| Spec, NTSC VHS SP (profile) | 3.400 MHz | 3.686 MHz | 286 kHz | 4.4 MHz white | 15734.3 Hz |
| Tape that decodes | 3.328 MHz | 3.664 MHz | 336 kHz | 4.440 MHz | 15735.6 Hz |
| Failing tape | 3.892 MHz | 4.196 MHz | 304 kHz | 4.638 MHz | 15735.6 Hz |

The failing recording's whole FM scale sits about 0.5 MHz high, with a normal
tip-to-porch span. The line rate is exact, so neither the ADC clock nor the
tape speed is off: a clock error would scale the line rate with the carrier.
Shifting the same RF down by 0.5 MHz offline made the unmodified decoder lock
in colour.

## Root cause

The H slicer starts at `(sync_est+blank_est)/2` from the profile's nominal
levels, 3.543 MHz for NTSC VHS. A 3.89 MHz sync tip never crosses it, so no H
pulse is ever classified and H-based level tracking never starts.

`rf_acquire_beta_levels()` already recovers exactly this case (bounded
quantile brackets, `rf_level_measure` pulse-width and line-cadence validation,
`rf_reacquire_sync`), but it was gated to Beta and SECAM FM. Its own comment
describes the failure: a mismatched profile "can put the initial slicer below
every sync tip". VHS / S-VHS never reached it.

Why most VHS tapes decode anyway: a cold start needs the initial slicer to
fall between the recording's real tip and porch. The ordinary H tracking then
follows the real levels, and once locked it follows slow drift well beyond
that (the stop/resume contract walks a locked signal +/-250 kHz). The tape
that decodes (3.328 / 3.664 MHz) is inside the window; this one (3.892 /
4.196 MHz) is entirely above it. For NTSC VHS the cold-start window is about
+/-0.14 MHz around nominal, less a noise margin, and PAL's is about the same.

## Fix

- The acquisition (renamed `rf_acquire_levels`) also runs for PAL / NTSC VHS
  and S-VHS. LaserDisc stays excluded.
- VHS / S-VHS first test the current slicer with `rf_level_measure`: if it
  still yields a dense, regular H grid, the fixed profile levels stay and
  nothing is reset. Only a slicer that sees no valid H grid triggers the
  bracket search. Beta and SECAM behaviour is unchanged.
- Status text: `VHS RF levels acquired; waiting for field sync` (Beta and
  SECAM already print their own prefix). This wording is a visible change and
  needs maintainer sign-off (HARD RULE 0); it can fall back to an existing
  string if declined.
- Signed off by harrypm 2026-12-15 ("merge and mark fixed"); merged as #36
  (c149934), closing #35. Follow-up on main: the PR predates the Video8 / Hi8
  profiles (e0c28d7), which its gate also covers, so those print `8mm RF levels
  acquired; waiting for field sync` instead of `VHS …`. The full
  `gui_rf_preview_test` run, Video8 / Hi8 contracts included, passes merged.
  The issue's 1 s sample locks in colour in FLAC playback on the merged build.

## Verification

- `gui_rf_preview_test --vhs-acquire-only` (new, also in the default run):
  cold decoders on physical synthetic RF, NTSC VHS +500 / -400 kHz, PAL VHS
  +500 / -400 kHz, NTSC and PAL S-VHS +600 kHz. Each locks H/V/colour, keeps
  publishing frames, and `check_bars` passes (max error 0.017-0.024).
  Carrier-only and random RF stay unlocked with no frames. On the unmodified
  decoder the first case fails: `frames=0 H=0 V=0`.
- The default `gui_rf_preview_test` run is otherwise byte-identical to the
  unmodified decoder's output (every measurement line).
- Instrumented once (not committed): across the whole default run the VHS
  acquisition fired only in the six new cases; the "current slicer still valid"
  check returned early 38 times in the existing PAL/NTSC stall cases.
- Real tape, live CXADC and FLAC playback: `H:LOCK V:LOCK Color:LOCK`, about
  30 fps, no field rejections; the tape that already decoded is unchanged.
