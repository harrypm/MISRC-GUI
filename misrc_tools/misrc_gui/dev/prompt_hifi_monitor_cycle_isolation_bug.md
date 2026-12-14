# HiFi decode: monitor-cycle break + channel isolation — bug prompt log

Prompt start: 2026-12-12. User report: "When monitoring is cycled for
hifi-decoding it breaks the decoder, also the decoder is not channel
isolated."

## Architecture (as read)

- The "HiFi" panel (visualization/gui_hifi_panel.c) is a DISPLAY ONLY: it
  renders the GLOBAL gui_hifi34 state (status + `gui_hifi34_copy_recent`
  ring) and IGNORES its channel argument (`(void)channel` in hp_render).
- processing/gui_hifi34.c owns ONE decoder for the whole app: one
  `gui_rf_preview_worker_t` (`s_worker`), one channel pick
  (`s_worker_channel`), one PCM ring, one status. Source setting:
  Auto (carrier-probe scores) / RF A / RF B. The worker is created by
  `hifi34_start_worker` (audio enabled at creation) and only disabled +
  destroyed by `hifi34_stop_worker`. It is NOT registered in gui_cvbs.c's
  `s_rf_routes` table.
- Monitor selection: gui_cvbs.c `gui_video_update_rf_routes` runs every
  frame. `hifi34_monitor_override` supplies the hifi34 worker as THE audio
  source while it owns CH3/4 and CH3/4 is the picked monitor pair; with
  CH1/2 picked, `audio_source` becomes NULL (gui_cvbs.c ~9400).
- The hifi34 worker's audio path IS its decode path: `rf_audio_enqueue`
  drops all input while `audio_enabled` is false, and the panel's ring is
  fed from the audio callback — a disabled worker means NO decode at all
  (panel flat, "Acquiring", CH3/4 meters dead).

## Bug 1 — monitor cycle breaks the decoder (root cause, static analysis)

gui_cvbs.c ~9409:

```c
if (audio_source != s_rf_audio_source) {
    if (s_rf_audio_source) gui_rf_preview_worker_set_audio_enabled(s_rf_audio_source,false);
    s_rf_audio_source=audio_source;
}
```

Cycling the CH1/2 <-> CH3/4 monitor toggle OFF while the hifi34 worker is
the source: `audio_source` -> NULL, so the hifi34 worker (the OUTGOING
source) is audio-DISABLED and its queued input cut. Cycling back ON: the
override returns the worker and it becomes the source again — but the
re-enable loop at ~9424 only covers workers in `s_rf_routes` (the hifi34
worker never is), and `hifi34_start_worker` only runs when the
channel/format pick CHANGES. Nothing re-enables it: the decode stays dead
until a full worker restart (Decoder off/on, Source change, stop/start).

Fix (planned, pending user symptom confirmation): re-assert
`gui_rf_preview_worker_set_audio_enabled(w, true)` for the running worker
in `gui_hifi34_update` (misrc_gui.c:829 runs it every frame, before the
routes update). The call is a no-op when already enabled (no spurious
cut_input), and while the worker exists its decode must be enabled — the
module that owns the lifetime re-asserts the invariant.

## Bug 2 — the decoder is not channel isolated (confirmed structurally)

- Exactly ONE hifi34 decoder exists; both channels' HiFi panels (if more
  than one) render the SAME decode, and the panel does not even receive
  its channel.
- With Source: Auto, the carrier probe can pick channel A's 20 MSPS
  *video* RF (VHS HiFi carriers are inside a video RF capture's band) over
  channel B's dedicated 10 MSPS hifi RF — a HiFi panel placed on channel B
  then decodes/shows RF A.
- Fix options (UX sign-off required per dev/gui_ux_change_approval_rules.md):
  a. Per-channel hifi34 decoders + channel-bound panels (true isolation,
     largest change: two workers/rings/statuses, monitor picks one for CH3/4).
  b. Keep one decoder, but a HiFi panel binds its channel as the decode
     source (panel on B -> source B).
  c. Keep one decoder + Auto, but the pick prefers the channel that has a
     HiFi panel / a dedicated hifi-rate RF file.

## Fixes implemented (2026-12-12)

1. MONITOR-CYCLE INVARIANT (bug 1), two layers:
   - gui_hifi34.c `gui_hifi34_update`: while a channel's worker exists,
     re-assert `gui_rf_preview_worker_set_audio_enabled(w, true)` (no-op
     when enabled). The module that owns the lifetime re-asserts the
     invariant every frame.
   - gui_cvbs.c `gui_video_update_rf_routes`: the outgoing monitor source
     is now only audio-disabled when it is ROUTE-OWNED
     (`rf_routes_own_worker`); the hifi34 override worker is not in the
     routes table (its enable is owned by gui_hifi34.c).
2. PER-CHANNEL DECODERS (bug 2, option a - harrypm sign-off): gui_hifi34.c
   rewritten around `s_ch[2]` (worker + ring + peaks + status per channel).
   Decode candidates: a channel with a HiFi panel (the panel decodes the
   channel it is opened on) or the forced Source pick; with NO panel and
   Source Auto, the original single best-scoring decode continues (CH3/4
   monitoring without a panel). Per-channel format picks with per-channel
   format hysteresis; the CH3/4 MONITOR picks the forced Source channel,
   else the better-scoring running decode. CH3/4 meters follow the
   monitored decode. The panel (gui_hifi_panel.c) renders its own channel
   via the new `gui_hifi34_get_status_channel` /
   `gui_hifi34_copy_recent_channel`; the channel-less API forms remain as
   the legacy aggregate. Header doc updated.
3. Guard: new `check_hifi34_per_channel_contract` in ci_guard_tests.py pins
   the per-channel API, the panel-driven candidates, the audio-enable
   re-assert, the rf_routes_own_worker guard and the panel's per-channel
   ring call.

## Verification (2026-12-12)

- `./scripts/build-local.sh`: guard gate + build + smoke test OK.
- `meson test -C build-local`: 77/77 PASS (incl. hifi probe/narrow/beta/
  audio-monitor tests).
- `ci_guard_tests.py --static-only`: PASS incl. the new contract.
- LIVE (user, Tape_16 set: video RF 20 MSPS on A, hifi RF 10 MSPS on B,
  HiFi panel on B, MISRC_AUDIO_TRACE=1):
  1. Panel decoded RF B (its own channel) and locked - user confirmed.
  2. Audio Mon off -> on: decode stayed alive, audio resumed - confirmed.
  3. CH1/2 <-> CH3/4 cycles both directions: decode survived - confirmed.
  - Log hard data: ONE worker pointer (0x...d6a0) persisted through every
    cycle; `src=(nil) legacy=1` <-> `src=<worker> legacy=0` transitions with
    zero worker re-creations after the initial Auto PAL->NTSC format
    correction; `[HIFI34] RF B decoder input 10.000 MSPS` (native rate).

Not verified: a HiFi panel on BOTH channels decoding simultaneously (the
 per-channel machinery supports it; the user's current layout has one),
 capture-mode HiFi takeover, and the CI runner suite step for this change.

## Status

- [x] Architecture mapped (hifi34, rf routes, monitor source, audio queue)
- [x] Bug 1 root cause + fix (invariant re-assert + route-ownership guard)
- [x] Bug 2 fix (per-channel decoders, panel-bound; option a sign-off)
- [x] Guard contract added; suite 77/77; live verification passed
