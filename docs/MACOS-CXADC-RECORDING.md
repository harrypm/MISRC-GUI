# Native macOS CXADC recording

The macOS backend can use the existing recording-time SoXR resampler and FLAC
writer. It still captures unsigned 8-bit RF from the native DriverKit client;
no driver, DMA, interrupt or ADC configuration changes are required.

## Build and launch

The native backend is already in upstream MISRC-GUI. The additional packaging
and recording fixes here are based on upstream `7de8e42` (v1.2.9, 2026-12-08).
An older official download does not acquire these fixes by installing a driver.

From this GUI checkout, using the prerequisites in INSTALLATION.md:

```sh
MISRC_CXADC_ENTITLEMENT=1 scripts/build-local.sh --all
MISRC_CXADC_ENTITLEMENT=1 scripts/package-macos-app.sh build-local dist/MISRC.app
open dist/MISRC.app
```

`MISRC_CXADC_ENTITLEMENT=1` is needed for CXADC access and only works with SIP
off; see [the entitlement is opt-in](#the-driverkit-entitlement-is-opt-in).

The macOS build downloads the optional cxadc-macos client at pinned public
commit `464cf587c8399df95368ec097032fbd4810e944e`, builds it for the target
architecture, and places it beside the executable. The client ABI headers must
match. An existing source checkout can be supplied with `CXADC_MACOS_SOURCE_DIR`;
its client/common sources must match that pin. The package includes corresponding
source, license and provenance under Contents/Resources. No entire driver checkout
is embedded. This is a user-space dependency, not an installed DriverKit extension.

The CI architecture jobs use the same packager, and the universal merge includes
both client architectures. Default signing is ad hoc.

### The DriverKit entitlement is opt-in

Opening the CXADC driver needs the DriverKit user-client entitlement
(`assets/macos/CXADC.entitlements`). Apple restricts it: an app that claims it
without a matching provisioning profile is killed the moment it starts
(`Killed: 9`) on any Mac with System Integrity Protection (SIP) on. Release
downloads are ad-hoc signed, so they are signed **without** it and start
normally on every Mac. In that build the other devices work, and choosing a
macOS CXADC card reports that the entitlement is missing.

To use CXADC on a Mac set up for DriverKit development (SIP off), either build
with the entitlement:

```sh
MISRC_CXADC_ENTITLEMENT=1 scripts/build-local.sh --all
MISRC_CXADC_ENTITLEMENT=1 scripts/package-macos-app.sh build-local dist/MISRC.app
```

or add it to a downloaded app (run from a MISRC-GUI checkout):

```sh
codesign --force --sign - --timestamp=none \
  --entitlements assets/macos/CXADC.entitlements /Applications/MISRC.app
```

Do not do this on a Mac with SIP on: the app will no longer start. Re-download
or re-sign without `--entitlements` to undo it. GitHub's macOS runners do not
enforce the restriction, which is why CI passed with the entitlement on; real
Macs (the local Forgejo runners) killed the app. Notarization and a provisioned
Developer ID build have not been established. The driver identifier currently
authorized is `com.example.CXADC.Driver`; changing that identifier requires
updating the entitlement and driver together.

Install and approve the cxadc-macos DriverKit extension separately, following its
README. This package never installs a driver or changes security settings. Once
the native driver is attached, ordinary GUI launch does not request the unrelated
legacy USB administrator relaunch. Explicit non-CXADC device selectors retain
that existing behavior. Permit microphone access for ClockGen audio when asked.
No `CXADC_CLIENT_LIBRARY` or `MISRC_GUI_NO_ADMIN` override is required for this app.
The macOS client requires macOS13 or newer; real-hardware verification is on the
M3 Max/macOS26.7.1 only, not Intel or older macOS releases.

The driver's older prepare/launch scripts remain useful development conveniences.
They are not needed to launch this packaged app. Before this change reaches an
official release, use a build containing these commits and avoid replacing it
with an older download through the updater.

Select **[CXADC] CXADC Clockgen**, set the recording directory to an existing
folder on the intended mounted disk, and keep both RF output widths at 8 bits.
Both physical RF clocks remain nominally 40 MHz. After identifying which card
carries which signal, enable per-channel software resampling if desired:

| Signal | Example output rate | GUI kHz value |
| --- | ---: | ---: |
| PAL VHS video | 20 MSPS | 20000 |
| Separate Hi-Fi RF | 10 MSPS | 10000 |
| S-VHS video, not hardware-validated in this change | 28 MSPS | 28000 |

Use SoXR HQ (quality3), zero resampling gain, FLAC level8, encoder verification
on, and four encoder threads per channel for the tested configuration. The
single FLAC thread setting applies to each channel (4 means about8 encoder
threads across two channels). Click the rate box next to each resampling toggle:
on ClockGen it cycles40(native) →28 →24 →20 →10 →40(native) MSPS. Intermediate
choices enable software resampling; returning to native disables it. Select20
for the verified video channel and10 for Hi-Fi. Rate clicks are blocked while
recording/finalizing and do not change physical clocks or bit mode. Disable
both resamplers for original-rate lossless FLAC. Stop capture before changing
settings. The existing native 8-bit restriction remains; this does not add
10-bit hardware support. Input settings such as VMUX and gain are independent
of the recording resampler.

Start Capture for monitoring; select RF Preview and the appropriate system/tape
format on the video channel. Record starts saving, and Record stop drains the
writer/resampler/encoder pipeline. Wait for finalization before disconnecting
or closing the application. Preview runs from the original capture stream,
independently of the recording output rates. This change does not add processing
to the driver or make a finished video file during acquisition.

## File interpretation

- Unresampled native RAW is unchanged unsigned `.u8`, suitable for the existing
  capture workflow.
- Resampled RAW uses the existing cross-platform converted writer: signed
  `.s8`. The decoder supports this format. Do not rename it to `.u8` without
  converting signedness.
- RF FLAC is signed internally. Native unsigned byte `u` maps to signed `u-128`
  with no resampling; every code is preserved. Downsampling includes filtering
  and requantization, so it is not lossless preservation of the 40 MSPS source.
- The FLAC header rate is kHz-scaled (20000 for 20 MSPS). The actual rate is in
  `RF_SAMPLE_RATE`, with exact count in `RF_TOTAL_SAMPLES` and RF playback
  duration in `DURATION_SECONDS`. Always supply the actual rate to the decoder.
- Native macOS output preserves the real STREAMINFO sample count, or zero
  (FLAC's unknown-length value) when the 36-bit field cannot hold it. Scaling
  the count down by 1000 makes standard readers truncate the RF stream; the
  native path deliberately avoids the legacy duration-scaled header behavior.
  Ordinary audio players may show a duration 1000 times RF playback time.
- Existing GUI `rawA/rawB` counters for converted recording count internal
  signed16 input bytes. They are not compressed sizes or original native-u8
  byte counts. Use encoder RF tags and actual file sizes when estimating space.
- PCM WAV and head-switch outputs retain their native audio rate. The VCR's
  analog output selection (NORM versus Hi-Fi) must be verified independently;
  successful PCM capture alone cannot establish what the VCR is outputting.

For example, after installing the separate decode tools:

```sh
vhs-decode --frequency 20 --system PAL --tape_format VHS \
  --use_saved_levels --threads 2 --disable_right_hsync video_20msps.flac video
hifi-decode --frequency 10 --pal --threads 2 --normalize hifi_10msps.flac hifi.wav
```

These rates are examples for the tested PAL VHS profile. Use the actual file's
RF rate and tape format. The right-hsync option is the tested local workaround,
not a universal requirement. Alignment and final video/audio export remain
offline tasks; a successful process exit does not replace checking durations,
field counts and the resulting picture/audio.

## Verification and limits

The focused native/recording test suite covers all 256 input codes, FLAC8 sample
roundtrip/order across ring/spill boundaries, partial final blocks, resampled RAW
and FLAC tails, writer fault propagation, and independent 10/20/24/28 MSPS
resampling. The production recording resampler is tested for input partitioning,
expected output counts, in-band amplitude and rejection of an out-of-band tone.
Metadata tests cover real native counts, 36-bit overflow to unknown, and the
unchanged legacy behavior for other paths.

Automated real-device GUI tests are described in the driver repository's
TESTING.md. These use normal GUI command-line automation, not computer-use
control. Simulated input tests are not hardware capture evidence.

Long-duration archival runs, physical unplug, sleep/wake and actual disk-full
recovery are not established by short tests. Controlled write/close/resampler
failure tests do verify error propagation. CPU load and storage stalls can still
cause capture failure: bounded buffering and fail-visible behavior are retained.
No authoritative lost-sample count is claimed. No push or release is performed
by the local build/launch workflow.

On 2026-12-08 the real M3 Max/two CX23880/ClockGen setup passed three-second
native40 MSPS FLAC, RAW20/10 MSPS and FLAC20/10 MSPS recordings. After fixing the
sample-count compatibility issue, a10-second PAL VHS capture decoded directly
from FLAC to497 video fields and9.98s of stereo Hi-Fi output; a test-pattern
video export was visually inspected. A corrected-build60-second FLAC20/10 MSPS
run produced equal59.9785472s RF outputs, with full decoded counts matching tags
and STREAMINFO. Both driver stops were verified with PCI command0 restored,
no quarantine and no reported DMA/queue overruns or recording drops. PCM and
head-switch WAVs finalized; NORM versus Hi-Fi analog-output selection was not
confirmed. Picture preview was not enabled in these automated writer tests.

### Latest-upstream standalone app verification (2026-12-08)

The v1.2.9-based app passed signature/deep verification, smoke/help checks and
nine focused tests, including production startup routing. Pinned-source download
and both arm64/x86_64 client compilation passed; Intel hardware and hosted
universal CI were not tested locally. A real10-second GUI recording without
launcher overrides produced199,360,512 video samples at20MSPS and99,680,256
Hi-Fi samples at10MSPS (9.9680256s each). Full FLAC decoding/MD5/count checks
passed, alongside stereo48kHz PCM and498 head-switch edges at20ms median spacing.
Both driver stops were verified, PCI command0 restored, with no reported errors,
overruns or recording drops. Video decoded to496 PAL fields; Hi-Fi decode passed.
These counters do not establish sample-exact start or authoritative zero loss.

The full test-suite build was attempted but stopped at the upstream
`gui_capture_watchdog_test` linker error: duplicate `gui_app_start_capture` and
`gui_app_stop_capture` symbols between its test and playback-audio stub. Those
sources and that target definition are unchanged by this integration. The focused
nine-test suite passes. No unrelated watchdog/test refactor is included.
