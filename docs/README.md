# MISRC-GUI documentation

User-facing sub-documents live in this folder (`docs/`). The repository root
keeps only the primary entry documents (`README.md`, `CONTRIBUTING.md`,
`INSTALLATION.md`, `TECHNICAL.md`, `UPDATE.md`, `LICENSE*`); developer notes
and prompt logs live in `misrc_tools/misrc_gui/dev/`. See
`misrc_tools/misrc_gui/dev/docs_folder_rules.md` for the HARD rule that
enforces this layout.

## Contents

| Document | Description |
|---|---|
| [DECODER_MODES.md](DECODER_MODES.md) | Every decoder mode (Video panel decoders, RF Preview tape profiles, CVBS modes, Radio panel modes and regions, monitor video codecs) and the state of each |
| [RTL-SDR.md](RTL-SDR.md) | Compatible USB dongles, I/Q capture setup and VHS Hi-Fi preview |
| [STOP_CALLOUT.md](STOP_CALLOUT.md) | Stop callout: MISRC GUI's recording stops (with their reason) to other capture apps on the same computer such as vrecord-qt6, Follow external stop, and the protocol |
| [MONITOR_MODES.md](MONITOR_MODES.md) | Unified Server / Monitor & Remote network modes, endpoints and Local Save |
| [SLOW_STREAM.md](SLOW_STREAM.md) | Server → Client full-RF stream on a link slower than the capture: what the Client shows, the Server's spool folder, limits |
| [MONITOR_VIDEO_CODECS.md](MONITOR_VIDEO_CODECS.md) | Monitor video codec negotiation (H.264/AV1/VP9/HEVC) and per-platform build requirements |
| [MONITOR_VIDEO_STAGE1.md](MONITOR_VIDEO_STAGE1.md) | Monitor video stage 1: MVD1 wire framing and RGB-to-I420 conversion |
| [MONITOR_VIDEO_STAGE2.md](MONITOR_VIDEO_STAGE2.md) | Monitor video stage 2: decoded-frame handoff (framebox + sinks) |
| [MACOS-CXADC.md](MACOS-CXADC.md) | macOS integration guide for CXADC capture |
| [DEBUGGING.md](DEBUGGING.md) | Debug mode (`--debug`, `--debug-log <file>`) on Windows, macOS and Linux, what the log holds, what to send with a problem report |
