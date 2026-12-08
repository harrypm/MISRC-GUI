# Native macOS CXADC recording

The macOS backend can use the existing recording-time SoXR resampler and FLAC
writer. It still captures unsigned 8-bit RF from the native DriverKit client;
no driver, DMA, interrupt or ADC configuration changes are required.

## Build and launch

Keep this checkout next to `cxadc-macos`. From the driver checkout:

```sh
scripts/prepare-misrc-gui.sh ../MISRC-GUI
scripts/launch-misrc-clockgen.sh
```

This is the existing local development signing workflow, not a distributed
installer. The approved DriverKit extension and client library must already be
available. No system-security changes are part of this integration.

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
