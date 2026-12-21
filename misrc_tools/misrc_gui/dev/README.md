# Dev Notes & Prompt Logs

This directory (`misrc_tools/misrc_gui/dev/`) is the single home for all
developer notes, prompt logs, and lock-step tracking documents for the
MISRC GUI project.

## Rule

**All prompt readmes, prompt logs, bug-tracking notes, and lock-step dev
notes must live in this folder.** Do not leave `PROMPT_*.md` or similar
tracking files in the repository root — the root is for user-facing docs
(`README.md`, `INSTALLATION.md`, `TECHNICAL.md`, `LICENSE*`) only.

### Naming convention

Use lowercase with underscores:

- `prompt_<feature>_readme.md` — prompt log for a feature task
- `prompt_<feature>_bug.md` — prompt log for a bug fix
- `<feature>_lockstep_notes.md` — lock-step tracking for ongoing work
- `dev_notes_README.md` — general dev notes (this folder's index)

### Current contents

| File | Description |
|------|-------------|
| `dev_notes_README.md` | General dev notes and capture-path constraints |
| [`prompt_cvbs_50ohms_readme.md`](prompt_cvbs_50ohms_readme.md) | DdD 50 Ω CVBS preview, NTSC temporal separation, field statistics and verification |
| `prompt_server_client_readme.md` | Server/client networking feature prompt log |
| `prompt_statusbar_readme.md` | Status bar compaction / toolbar scaling prompt log |
| `prompt_waveform_readout_bug.md` | Waveform readout bug prompt log |
| [`prompt_windows_flac_affinity_readme.md`](prompt_windows_flac_affinity_readme.md) | Windows FLAC writer and compression worker affinity |
| [`prompt_rf_vhs_level_acquire_bug.md`](prompt_rf_vhs_level_acquire_bug.md) | RF Preview never locked on a VHS tape whose FM carrier sits ~0.5 MHz above nominal: VHS / S-VHS join the Beta / SECAM sync-level acquisition; real-tape measurements and the synthetic regression |
| [`prompt_rf_pal_ntsc_lock_readme.md`](prompt_rf_pal_ntsc_lock_readme.md) | RF Preview PAL / NTSC sync and colour lock made SECAM-robust (guarded H edge, colour flywheel, tape-speed cadence), measured on real tapes; meter + debug patch in `rf_lock_meter/` |
| [`prompt_settings_overlay_input_bug.md`](prompt_settings_overlay_input_bug.md) | Settings overlay click, scroll, and drag isolation |
| [`prompt_playback_startup_file_io_bug.md`](prompt_playback_startup_file_io_bug.md) | Playback startup file I/O, background loading, and cancellation |
| `prompt_raw_readout_cxadc_single_flacwarn_bug.md` | RAW readout fix + CXADC single-card mode + FLAC-off startup warning prompt log |
| `prompt_appimage_taskbar_desktop_icon_readme.md` | AppImage Desktop-icon cleanup + stable WM_CLASS / taskbar identity prompt log |
| `prompt_cxadc_direct_native_raw_stream_readme.md` | CXADC direct native RAW stream (byte-exact `.u8`/`.u16`, converted `.s8`/`.s16`) prompt log |
| [`prompt_cxadc_gain_sixdb_readme.md`](prompt_cxadc_gain_sixdb_readme.md) | CXADC gain level + 6 dB boost sidebar rows (Linux/Windows/macOS), UX sign-off record |
| [`prompt_smb_share_write_read_bug.md`](prompt_smb_share_write_read_bug.md) | SMB share recording/playback: in-place FLAC metadata finalize (GVfs refuses the reopen), write/read throughput findings |
| [`prompt_magewell_merge_device_sim_readme.md`](prompt_magewell_merge_device_sim_readme.md) | Magewell (mwadc, PR #34) merge review, `--simulate-device` (Magewell on Linux/macOS through the unmodified backend; CXADC and CXADC Clockgen on Linux through a fake /dev and sysfs; stand-ins for MISRC, MISRC Clockgen, FX3ADC, DdD, DdD Clockgen, RTL-SDR), playback "Verifying dur" status move, reconnect-match fix, items for the mwadc upstream |
| [`prompt_rf_preview_video8_hi8_readme.md`](prompt_rf_preview_video8_hi8_readme.md) | RF Preview Video8 / Hi8 profiles (PAL/NTSC), 8mm AFM Hi-Fi decode (main/sub matrix, 8mm NR), 8mm Format/Preset controls and flags, Test Gen Hi8 FM ceiling fix; HiFi panel Decoder 8mm PAL / NTSC, AFM level fix checked against hifi-decode on real tape |
| `cxadc_win_lockstep_notes.md` | CXADC-Win (Windows driver) lock-step dev notes |
| `gui_automation_flags_rules.md` | HARD rule: every GUI element carries a CLI flag / config key for automated testing (inventory + gaps) |
| `gui_output_verification_rules.md` | HARD rule: headless verification must read what the GUI displays (render-path conversion contracts) |
| `gui_uniform_border_rules.md` | HARD rule: visible Clay containers derive width from content (uniform borders) — AudioLevelBars incident |
| `gui_signal_default_rules.md` | HARD rule: mode-scoped default configs — device defaults (test-gen triggers etc.) never leak across modes; user picks never overwritten |
| `gui_ux_change_approval_rules.md` | HARD rule: no UX/GUI layout changes of any kind without direct sign-off from harrypm (Harry Munday) |
| `readme_hands_off_rules.md` | HARD rule: root `README.md` is hands-off — no edits of any kind without a direct instruction from harrypm |
| `self_contained_deps_rules.md` | HARD rule: all build deps self-contained from committed pinned `third_party/` trees; no build-time downloads; dep changes only via human-approved commits |
| `prompt_vectorscope_smpte_readme.md` | Composite vectorscope panel + NTSC SMPTE SD bars Test Gen prompt log (UX sign-off record) |
| `prompt_waveform_monitor_readme.md` | Composite waveform monitor panel (tbc-analyse WFM port): design, accuracy contract, CPU, open UX sign-off |
| `prompt_vectorscope_advanced_readme.md` | Advanced (decode-orc composite measurement) vectorscope + beam renderer: both PAL phases, readouts, `--vector`, CPU vs baseline, open UX sign-off |
| `prompt_spectro_direction_readme.md` | Waterfall merged into Spectro: Dir (Horizontal / Vertical) dropdown, `--spectro`, legacy `waterfall` alias; open UX sign-off |
| `prompt_spectro_player_quickwins_readme.md` | Spectro player mode: frames / fields span dropdown, field lock to the active Video decoder mode (`signal/gui_field_locate.c`), boundary markers, line scale, hover readout, Heat default, arrow-key field step |
| [`prompt_debug_mode_readme.md`](prompt_debug_mode_readme.md) | Debug mode: `--debug` (verbose logs, traces, raylib's log, Windows console in one flag), `--debug-log <file>`, the header, the Windows console and redirection, the macOS restart, `docs/DEBUGGING.md` |
| `prompt_cut_markers_readme.md` | Playback cut markers for FLAC-Chop ([ | ] button, menu, I / O keys, `--markers`), repeat-glyph loop icon, paused field-step cue fix |
| `prompt_video_field_view_readme.md` | Video panel View: Frame / Split / Field (tbc-analyse style; CVBS, Tape Decode, RF Preview), `--video-fields` |
| [`prompt_capture_cpu_readme.md`](prompt_capture_cpu_readme.md) | Capture path CPU optimisation (branch `perf/capture-cpu`): perf recipe, line CRC by PCLMULQDQ / PMULL, vectorised clip / peak statistics, before / after profile, next candidates |
| [`prompt_capture_core_set_bug.md`](prompt_capture_core_set_bug.md) | Missed frames beside vrecord: ntfs-3g output drive and 4 KB writes (glibc ignores setvbuf's size with a NULL buffer), the FLAC output queue, Turbo Boost Max 3.0 favoured cores taken for a big cluster (v1.2.8), the core policy (desktops half the fast cluster, low-power systems every core; `MISRC_CPU_CORES`), rtkit nice fallback, FLAC verify throughput |
| [`output_stdio_buffer_and_rf_rate_provisions.md`](output_stdio_buffer_and_rf_rate_provisions.md) | HARD note: capture output buffering for every device and target (8 MB stdio buffer, FLAC output queue and its size rule, core rule), RF rate provisions, byte-rate table for qualifying an output target |
| `docs_folder_rules.md` | HARD rule: user-facing sub-docs live in docs/ (root keeps only README/CONTRIBUTING/INSTALLATION/TECHNICAL/UPDATE/LICENSE*); enforced by the docs layout CI guard |
| `prompt_linux_player_dragdrop_bug.md` | Linux player drag-and-drop: stale saved channel file vetoed every drop (kept-slot self-heal), threading.h sysfs open convention, suite/CI repairs, 77/77 |
| `prompt_hifi_monitor_cycle_isolation_bug.md` | HiFi decode: monitor-cycle kill (audio-enable invariant + route-ownership guard) and per-channel decoders (panel decodes its own channel); live-verified |
| [`prompt_cvbs_pal_secam_realtime_bug.md`](prompt_cvbs_pal_secam_realtime_bug.md) | CVBS decoder unstable after 5-10 s in PAL / SECAM (v1.3.0): panel decode slower than real time since v1.2.8; vector pixel loop, polyphase panel resampler, SECAM chroma stages; before / after profile lines for all three standards; quality check of the fix (capture-rate decode, slow inputs, SECAM carrier table, branch placement) and the older weaknesses it turned up; follow-up on the user's answers: Tape Decode at 20 / 24 MSPS, branch padding build option, Levels: Fixed latched after lock (hard rule 11), the suite under clang |

### When starting a new prompt

Create the tracking file here, not in the repo root:

```
misrc_tools/misrc_gui/dev/prompt_<feature>_<readme|bug>.md
```
