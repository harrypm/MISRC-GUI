# Monitor Video codec selection (feature/monitor-h264-video-20261101)

The Monitor Client sends the bitmask of codecs it can **decode** in
`GET /monitor/video?...&codecs=N`. The headless server chooses a matching
**working** encoder (not merely a compiled-in name); the MVD1 video frame header
identifies the actual codec for each frame. A different codec always begins
with a fresh decoder and a keyframe. Older clients which omit `codecs` receive
H.264, preserving backward compatibility. H.264 is always built via OpenH264.

The server first probes available hardware encoders in codec order
**AV1 > VP9 > HEVC > H.264**, then software backends in the same order.
It tests encoder creation on the actual stream frame size, and falls back
when a device cannot be opened or encoding fails. No hardware-capability
flag is trusted without creating an encoder. The client decodes using
the available GPU decoder when it opens successfully, otherwise FFmpeg
software decoding. If only OpenH264 is installed the existing stream works
unchanged.

## Build and runtime requirements

For Linux/Debian/Ubuntu, install the optional modern codec development
libraries **before configuring the build**:

```bash
sudo apt install libavcodec-dev libavutil-dev libswscale-dev
pkg-config --modversion libavcodec libavutil libswscale
./scripts/build-local.sh
```

FFmpeg must be built with the relevant AV1 (SVT-AV1/libaom), VP9 (libvpx)
and/or HEVC (libx265) encoders. These are optional and determined at runtime;
not every FFmpeg distribution includes all of them. Supported hardware
encoders include NVENC, AMD AMF, macOS VideoToolbox, VAAPI and Intel QSV,
subject to platform drivers, encoder support and physical GPU availability.
FFmpeg licensing and HEVC patent/license terms depend on the chosen
packages/platform. Do not distribute additional codec binaries without
reviewing their license and redistribution requirements.

Android builds and the existing Windows single-EXE builds negotiate H.264
unless a separately packaged modern-codec backend is provided. The MSYS2
all-codec static FFmpeg distribution does not link as a self-contained EXE
because it pulls in unrelated transitive modules (e.g. JPEG XL, librsvg,
Rust runtime object collisions). Do not silently ship non-system runtime
DLLs to work around the release's one-EXE constraint. Linux builds with
the FFmpeg development libraries enabled negotiate AV1/VP9/HEVC. The
CPU budget and codec selection are independent of upstream CVBS/VHS DSP.

## Tests

```bash
sh scripts/test-monitor-video-stage1.sh
sh scripts/test-monitor-video-ffmpeg.sh
```

The second test compiles the **real** FFmpeg backend and performs VP9/HEVC/AV1
encoder/decoder smoke checks when those codec implementations are installed.
The GitHub Linux CI codec job installs FFmpeg development packages explicitly.

## Minimal FFmpeg builds (Windows, Android, macOS Intel)

`scripts/build-monitor-ffmpeg-minimal.sh windows|android|macos` builds pinned
FFmpeg n7.1.3 as static libavcodec/libavutil/libswscale. Its native VP9 and
HEVC decoders serve Monitor Video. The same build enables FFmpeg's native
DCA decoder for [LaserDisc DTS](DECODER_MODES.md#laserdisc-audio-and-digital-chains).
Meson `-Dmodern_monitor_codecs=enabled` fails early when these libraries are
not linked. No additional runtime libraries are required.

- **Windows** (MSYS2 UCRT64/CLANGARM64) and **Android** (NDK arm64 API 30):
  the decoders above. FFmpeg's own AV1 decoder decodes only through a
  hardware accelerator, which these builds do not have, so these clients do
  not offer AV1 (`av1_decodable` in `net/gui_monitor_video_ffmpeg.c`; until
  2026-12-19 they offered it and could not decode it). A server sends them
  VP9, HEVC or H.264.
- **macOS Intel** (x86_64, the CI job's `macos` mode, linked with
  `-Dffmpeg_static=true`): the decoders above plus libdav1d (AV1 software
  decode) and VideoToolbox (HEVC hardware encode, HEVC/VP9 hardware decode).
  Homebrew has no Intel bottles, so `brew install ffmpeg` built its whole
  dependency tree from source on every cold Intel CI job (73-94 min); this
  build takes minutes and is cached. **macOS Apple Silicon** keeps Homebrew's
  FFmpeg, bundled as dylibs.
- **Linux** uses the distribution's FFmpeg.

LaserDisc DTS is optional and uses FFmpeg 5.1 or newer `libavcodec` and
`libavutil` with DCA enabled. It works independently of `libswscale` and
the `modern_monitor_codecs` option.

Server encoding with a minimal build: no software AV1/VP9/HEVC encoders (the
lean FFmpeg omits libaom/SVT-AV1/libvpx/libx265). Windows and Android servers
encode H.264 via OpenH264. A macOS Intel server encodes HEVC through
VideoToolbox where the Mac's hardware has it, else H.264. Linux and macOS
Apple Silicon servers keep the host FFmpeg's software and hardware encoders.
