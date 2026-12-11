<h1 align="center">mwadc</h1>
<p align="center"><b>Use Magewell Pro Capture PCIe capture cards as a high speed ADC, with up to 160MSPS sampling rate, for SDR, software-defined videotape decoding, and similar.</b></p>

<p align="center">
<img src="docs/images/pro-capture-hdmi.avif" alt="Pro Capture HDMI stock photo" width="321" height="194">
</p>

Similar in function to [cxadc](https://github.com/happycube/cxadc-linux3), but on newer and better hardware. 

**Features:**

* 160 MSPS on one channel
* 100 MSPS (120MSPS 8-bit) on three channels (clock-sync-locked to each other)
* Somewhere around 8-9 bits of effective resolution (theoretically 10 bits, limited by the card's noise floor and introduced DC offset)
* software programmable anti-alias / low-pass filter, 10/16/27/41+ Mhz
* software programmable (limited) analog gain, attenuation only
* sensible-ish analog input circuitry (apart from the introduced DC offset), however with most sources it requires external amplification
* software programmable analog offset, partially mitigates the DC offset introduced by the circuitry
* 24bit 2ch audio (not RF sample clock locked, mwadc resamples it to keep in sync with RF)
* works with the manufacturer's driver, no need install or flash anything, no need to disable driver signature enforcement, and it can still be used as a normal video capture card when not using it with mwadc. Windows only for now, although it'd theoretically work on Linux also (not built, not tested)

**Supported hardware:**

Tested on:
* [Magewell Pro Capture HDMI](https://www.magewell.com/products/pro-capture-hdmi) Rev. A (Part no. 11040)

Might work, not tested:
* [Magewell Pro Capture AIO](https://www.magewell.com/products/pro-capture-aio) (Part no. 11020)
* [Magewell Pro Capture  DVI](https://www.magewell.com/products/pro-capture-dvi) (Part no. 11030)
* [Magewell Pro Capture Dual DVI](https://www.magewell.com/products/pro-capture-dual-dvi) (Part no. 11070): each channel shows up as a card of its own ("… Ch 1" is the second); no audio line-in

Theoretically possible, maybe, but definitely won't work yet:
* USB capture devices with analog in from Magewell: the driver of the newer ones works quite similarly to the PCIE ones
* Other USB, thunderbolt ADV78xx or 74xx devices from BlackMagic, Avermedia: these chips all theoretically support raw ADC mode, but whether the driver might expose access to these features is unknown.

**Input amplification and filtering**:

Amplification is probably needed. Most usual amplifiers used for vhs-decode will probably work. I used a OPA657, modified as per [this guide](https://github.com/tandersn/cxadc-hw-mod/wiki/OPA657-Amp-board-modification), but with 10uF and 1k resistors, which so far works well for VHS and DV RF capture.


An external low-pass filter is also useful, as the internal one introduces extra noise. The "7th LC filter" modules on AliExpress are decent:

<img src="docs/images/7th-lc-filter.avif" width="256"></img>

I use a 10Mhz one for VHS (capture at 40Msps), for other uses the 30Mhz one (and capture at 80Msps, then resample to e.g. 40Msps for SVHS) would likely be a good option.


**How it works:**


Magewell's driver offers hidden features that any user-space process can access. One of which is reading/writing to the ADV7842's i2c registers to reconfigure it.

With this, it's possible to reconfigure the ADV7842 into raw mode, bypassing its component video processor. (force free-run, set a defined line-length and line count, turn off blaking, turn off processing = every sample from the ADC goes to the output, and is gapless and unchanged, and given to us encoded in RG10 or Y16 video frames)

Next, we need to get that data out via the FPGA & driver. For this, we need two things:

1. The driver only gives us the the video data if it thinks there is a signal lock, which the free-run mode doesn't do. 
2. and the driver needs to be configured to give us a full frame video, i.e. also with blanking turned off and the line length and count we defined earlier

For the first step, the driver checks if there is an input signal, by reading the ADV7842's i2c component processor's registers. Helpfully, the ADV7842 lets us _reassign_ registers. So we:

* Move the real CP (component processor) map somewhere else. The CP map is what the driver polls for "is there an input signal".
* Move the EDID map, to where the CP map was. 
* The EDID map is plain RAM, that we can write anything we want to. The driver is completely unaware of this, and keeps polling the same place which now has our RAM with arbitrary contents. So we put some bytes there, which indicate to the driver "yes there's a stable progressive signal". Any writes the driver makes, now also land in that remapped EDID ram, so it won't interfere. Side effect of this: this EDID ram is also served to sources connected to the HDMI port, disconnect or turn them off  before use otherwise they'll get confused.

Finally: now we are close getting a "video" signal consisting of raw ADC data, being sent via the FPGA to the host, last step is to get the driver to give it to us:

* store a custom timing with width = full line, height = all lines
* briefly blank the "fake" signal (write to EDID ram), then restore it, so that the driver locks on to the custom, gapless timing.

Now we have raw ADC samples, packed into video frames for us. The card has 256MB of onboard RAM, used as buffer, and we configure it to maximize the use of it (at 40MSPS, this results in needing about 15 transfers per second). The driver uses DMA, so is much more reliable than USB devices since there's only 15 transfers per second needed, and they go straight to system RAM.

Finally, on close / capture stop, we need to put everything back: EDID ram, custom timing, restore the original input... This does mean that if mwadc crashes, the card is left in a state that will output garbage if used with the standard driver. Run `mwadc-utils reset`, reopen and then close mwadc, or reboot to reset it.

# How to use:

* Install Magewell's driver if you don't have it already. Tested against 1.3.0.4076 but should also work on later versions.
* Install MWCaptureRT.exe from [the releases page](https://github.com/JonasCz/mwadc/releases) - this is Magewell's "SDK runtime" that we use to talk to the driver.
* Then:
    * for command line use, download `mwadc` from the same releases page.
    * or [MISRC-GIU](https://github.com/harrypm/MISRC-GUI/) might soon also include support, for GUI use & additional features. Limited to 2ch + audio, use mwadc CLI if you need all 3.

* `./mwadc.exe -h` to see help, the same info is also exposed in misrc-gui. `mwadc.exe` only captures; `mwadc-utils.exe` lists the cards and has the debugging and reset commands.
* Example: `mwadc --sample-rate 40 --in1 composite --in1-file vhs.u8 --a1-file audio.wav --a2-file audio.wav --stop-after 03:00:00`

Development: written using AI tools, but throroughly tested by me. The above readme is written by me, too. Further text below was written by an LLM, primarily for LLMs.

## Layout

Rust workspace (Windows), GPL-3.0-or-later (`COPYING`):

| Crate | Output |
|---|---|
| `core/` (`mwadc-core`) | library: recipe, `CaptureConfig`, `Device` (open/arm/restore), threaded `Stream` |
| `cli/` (`mwadc`) | `mwadc.exe` (capture to files) and `mwadc-utils.exe` (list, probe, status, registers, reset) |
| `ffi/` (`mwadc-ffi`) | `mwadc_ffi.dll` + `ffi/include/mwadc.h` (C API, used by MISRC-GUI); `ffi/tests/c_smoke.c` hardware smoke test |

`docs/` is the hardware and tool documentation (below), `tools/` has the WAV/label exporter, the interactive capture
viewer and the reverse-engineering scripts.

## Build

Needs Rust with the MSVC toolchain (<https://rustup.rs>).

```
scripts\build.cmd                         # Windows: dist\mwadc.exe and dist\mwadc-utils.exe (nothing else)
dist\mwadc-utils.exe list
dist\mwadc-utils.exe --device 0 probe     # read-only survey
dist\mwadc.exe --device 0 --in1 component-y --in1-file y.s16 --stop-after 00:00:10
scripts/check.sh                          # macOS/Linux: Windows type-check + unit tests
```

At run time the Magewell driver and the Capture SDK runtime (`LibMWCapture.dll`, found next to the tools or in
System32, where `MWCaptureRT.exe` installs it) are needed; nothing from the SDK is needed to build. The tools are built
to `dist\` only: MISRC-GUI's build makes `mwadc_ffi.dll`, never the tools.

### MISRC-GUI

This repository is developed here and copied into MISRC-GUI, where these files are never edited: everything as
`third_party/mwadc`, except `misrc-gui/`, which holds the GUI's own Magewell files (`input/gui_mwadc.c/.h`, the
capture backend; `ui/gui_ui_mwadc.c/.h`, the Magewell settings dialog with all its texts) and goes to `misrc_tools/misrc_gui/`.
The `ENABLE_MWADC` hooks in other GUI files and the meson options stay MISRC-GUI's. With a MISRC-GUI checkout next to
this one:

```
powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1
```

builds `dist\mwadc.exe` and `dist\mwadc-utils.exe`, copies this working tree (committed or not) into `..\MISRC-GUI` (adding an
`AGENTS.md`/`CLAUDE.md` to `third_party/mwadc` that points back here), and builds the GUI with `mwadc_ffi.dll` (MSYS2
UCRT64 meson, `-Dmwadc=enabled`; meson runs `scripts/meson-cargo.py`, which builds only the C API crate). Nothing is
committed in MISRC-GUI. If a file there was changed since the last copy (an upstream merge, a maintainer's edit), the
script copies nothing, shows the diff and stops: bring the change in here first, or pass `-Force` to overwrite it.
`-MisrcGui <path>`, `-SkipCli`, `-SkipSync`, `-SkipGui` adjust it (see the script header).

Working on the GUI side:

- Upstream rules (`misrc_gui/dev/*.md` in MISRC-GUI): UI changes need the maintainer's sign-off, no new build
  dependencies, the README is left alone, and every UI control needs a `--config` key or CLI flag.
- The GUI's own settings fields (`mwadc_rate_hz`, `mwadc_bits`, …) live in MISRC-GUI's `core/gui_app.h` and
  `core/gui_settings.c` and are edited there directly (not mirrored from here).
- MSYS2 UCRT64 needs meson, fftw, flac, soxr, opus and openh264; the other dependencies go to `.deps/install`.
  With gcc 16, hsdaoh needs `-DCMAKE_C_FLAGS="-mpclmul -msse4.1"`.
- The relink fails while `misrc_gui.exe` runs from `.deps/build-gui` (exe and DLL locked): close it first.
- Unattended test, from `.deps/build-gui`: `misrc_gui.exe --config cfg.json --select-device "00 Pro Capture" --auto-record 3`
  (the config needs a valid `output_path`). Decode the 40 MSPS FLACs with ffmpeg; Python's soundfile cannot read them.
- Repository files use LF line endings; Python text-mode writes on Windows turn them into CRLF.

## Documentation (`docs/`)

| # | File | Contents |
|---|---|---|
| 01 | `01-goal-and-requirements.md` | What vhs-decode needs, what the card delivers |
| 02 | `02-hardware-overview.md` | Card family, components, measured basics |
| 03 | `03-adv7842-raw-adc-path.md` | The ADV7842 CP as a free-running raw digitizer |
| 06 | `06-driver-and-register-map.md` | Driver structure, FPGA BAR0 blocks, DMA |
| 07 | `07-userspace-adv7842-access.md` | Hidden KS properties (Windows) and private ioctls (Linux) for I2C/BAR0 access |
| 09 | `09-open-questions.md` | What is still unknown and how to find out |
| 10 | `10-references.md` | Source material and external links |
| 11 | `11-stock-driver-raw-capture.md` | How the stock driver works and the capture sequence; rates, frame sizes, sample format |
| 12 | `12-mwadc.md` | The `mwadc` tool: build, commands, what it writes, output files, helpers |
| 13 | `13-analog-inputs.md` | Analog clamp, usable swing, one vs. two RF channels, board options, bandwidth |
| 14 | `14-front-end-gain.md` | Measured data path: CP gain (12-bit), analog range (AFE 0x0C), centre (manual clamp), anti-alias filters, calibration math |

## Conventions

- Register notation follows ADI UG-214: `NAME, Addr <map> (<block>), Address 0xRR[bits]`, with 8-bit I2C addresses
  (IO 0x40, CP 0x44, AFE 0x4C, …).
- "Verified" means read from a datasheet, driver source or decompiled binary; "measured" means observed on the card.
