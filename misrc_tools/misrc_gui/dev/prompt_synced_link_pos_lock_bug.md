# Link: Synced does not lock the player position of both channels — bug prompt log

Prompt start: 2026-12-12. User report: "link synced does not lock the player
pos of both channels".

## Analysis (as read)

- Link mode (`app->playback_link_separate`, session state): Synced = ONE
  shared transport, Separate = per-channel. Pause and Loop already honor
  Synced (`gui_playback_toggle_pause_channel` groups both channels;
  `gui_playback_set_channel_loop` drives the shared loop), and the playback
  thread's EOF/loop path handles the linked rewind
  (`linked_end = !separate && eof_a && eof_b`).
- Arrow-key field steps ALREADY lock: `gui_field_step` (misrc_gui.c) loops
  both channels and steps each by the same field time on its own rate.
- The SEEKS do not: every user scrub path calls the per-channel primitive
  `gui_playback_seek_sample_channel` (sets only that channel's
  `pending_seek`):
  - timeline drag scrub: `gui_ui_seek_playback_from_track` (gui_ui.c ~1815)
  - timeline wheel scrub (gui_ui.c ~10537)
  - cut-marker Go to IN/OUT (gui_ui.c ~8071)
  So scrubbing one channel's timeline leaves the peer channel's playhead
  where it was — positions unlock, and in mixed-rate sets (A 20 MSPS video +
  B 10 MSPS hifi, same 830.89 s tape) the two rows visibly diverge.
- `gui_playback_seek_normalized` (per-file fraction, both channels) has no
  external callers; the per-channel primitive is also used directly by the
  regression harnesses, so its semantics must not change.

## Fix

New link-aware user seek `gui_playback_seek_linked_channel(app, channel,
sample)` in gui_playback.c: seeks `channel` via the existing primitive, then
- Link: Separate → done (per-channel, unchanged).
- Link: Synced → map the target through STREAM TIME onto the peer file
  (seconds = sample / channel_rate_hz[channel]; peer_sample = seconds *
  channel_rate_hz[peer], rounded, clamped to the peer's total-1) and seek
  the peer too. Rates are the resolved real rates, so mixed-rate pairs map
  correctly (20 MSPS <-> 10 MSPS).

The three UI paths (timeline drag, timeline wheel, cut-marker goto) call the
new function. The raw per-channel setter, the field steps, the loop path and
every harness stay untouched.

Consequential behavior (for harrypm's sign-off): in Synced, cut-marker
Go to IN/OUT on one channel now also moves the peer to the same TIME (the
marks themselves stay per-file). If per-channel cut-goto is wanted, use
Link: Separate.

## Verification plan

- build-local.sh gate + meson test suite green.
- Live: Tape_16 set (A 20 MSPS video + B 10 MSPS hifi, same duration →
  Synced default): scrub A's timeline → B's playhead follows at the same
  time; wheel-scrub B → A follows; toggle Link: Separate → scrubs per-channel
  again.

## Status

- [x] Analysis: pause/loop/steps already linked; seeks are the gap
- [x] Fix: gui_playback_seek_linked_channel + the three UI call sites
- [x] Build + suite (2026-12-14): 77/77 PASS after two fixes:
  - `gui_rf_playback_timeline` harness: the UI's timeline seek now calls
    `gui_playback_seek_linked_channel`; the extracted-code harness stubs it
    (forwards to its recording `gui_playback_seek_sample_channel` stub).
  - `gui_rf_preview_record_load` link: missing `common/file_utils.c`
    (threading.h's sysfs readers now use `file_open_read_utf8`, from the
    2026-12-12 drag-drop session's Fix 2; this target was missed).
  - New regression `start_test_linked_seek` (gui_rf_playback_start_test.c):
    Synced A->B and B->A at the same time on a 20/10 MSPS pair, peer clamped
    to its end, Separate leaves the peer untouched.
  - `ci_guard_tests.py --static-only` PASS; `--smoke-test` OK.
- [ ] Live verification (harrypm: scrub / wheel / cut-goto on a Synced set)
