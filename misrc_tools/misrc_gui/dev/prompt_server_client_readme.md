# MISRC-GUI Server/Client feature — prompt log

This file is the working log for the server/client networking feature task
(per the workflow rule to keep a prompt readme on the host). It records the
request, the design decisions, and the commands/changes made.

## Request (input)
Add the server/client features originally found in
`github.com/namazso/cxadc_vhs_server` so any MISRC-GUI instance can act as
either the host server or the client. A Server/Client control is added to the
info ("About MISRC Capture") page: a client/server switch + port number, with
stock mode running in client/local mode. Device selection and controls must be
mirrored as a proper master/slave control system based on the original HTTP
server — not a one-way data feed.

## Reference protocol (verified against local source)
Local source of truth: `/home/harry/cxadc-capture-server/src/{http.c,main.c}`.
HTTP/1.0, GET-only, socket→bind→listen→accept→per-client pthread. Endpoints:
`/`, `/version`, `/start`, `/stop`, `/cxadc?N`, `/baseband`, `/stats`.

## Design (approved plan, plan_id 1f0a4ede-...)
- 3-way mode: Local (default) / Server (master, owns HW) / Client (slave, mirrors + ingests).
- New module `misrc_gui/net/gui_net.{c,h}` (cross-platform sockets).
- HTTP control endpoints set atomic command flags on `gui_app_t`; the main loop
  in `misrc_gui.c` polls and executes them (reuses the `dropout_stop_requested`
  pattern) so no control mutation happens from worker threads.
- Server data tap: mutex-guarded broadcast queue fed from `gui_capture_callback`
  only while server mode active; per-client cursors stream via `/rf` + `/baseband`.
- Client ingests `/rf`+`/baseband` into `BUF_CAPTURE_RF`/`BUF_CAPTURE_AUDIO` via
  a virtual capture backend modeled on `gui_simulated_start`, reusing the
  extraction/display/record pipeline unchanged.
- Settings: `net_mode`, `net_server_port`, `net_client_host`, `net_client_port`
  (+ edit strings) persisted via the existing fprintf/find_value JSON.
- UI: new Network section in `render_version_info_window` (mode cycle, port
  field, host:port field, status line) + handlers in `gui_handle_interactions`.
- Build: add `gui_net.c` to `sources_gui`; `-lws2_32` on Windows.
- v1 LAN-only, no auth/encryption (mirrors reference warning).

## Change log

### Build wiring
- `misrc_tools/meson.build`: added `misrc_gui/net/gui_net.c` to `sources_gui`; added `-lws2_32` to the Windows `gui_ldflags` for winsock.

### Settings (`misrc_gui/core/gui_app.h`, `core/gui_settings.c`)
- Added `net_mode` (0/1/2), `net_server_port`, `net_server_port_str`, `net_client_host`, `net_client_port_str`, `net_client_port` to `gui_settings_t`.
- Defaults (Local, port 8080) in `gui_settings_init_defaults`; persisted in `gui_settings_save`; parsed in `gui_settings_load` via `find_value` (with string-mirror re-sync for older files).
- Added `net_state` + `net_cmd_*` + `net_peer_*` + `net_connected`/`net_error` atomics to `gui_app_t` for cross-thread control/mirror.

### Net module (`misrc_gui/net/gui_net.{c,h}`)
- Cross-platform sockets (POSIX + winsock) + portable mutex/condvar + `thrd_t`/`net_thread_detach`.
- Broadcast fanout (refcounted chunk list) for the RF/audio data tap.
- Server: listen thread -> per-client HTTP/1.0 threads. Endpoints `/`, `/version`, `/stats`, `/devices`, `/controls`, `/start`, `/stop`, `/record?on=`, `/device?N`, `/rf`, `/baseband`. Control endpoints set atomic `net_cmd_*` flags (main thread executes).
- Client: worker thread polls `/stats` `/devices` `/controls`, mirrors device list + controls + state; forwards queued `net_cmd_*` to the server. Ingest pump threads (RF 4-byte aligned, audio frame-aligned from `/stats audio_frame_bytes`) write into `BUF_CAPTURE_RF`/`BUF_CAPTURE_AUDIO`; main-thread `poll_mirror` starts/stops the ingest backend (extraction+display+audio) modeled on `gui_simulated_start`.

### Integration
- `input/gui_capture.c`: `gui_capture_callback` taps RF+audio into the server fanout after `bufmgr_write_end` (no-op when not server). `gui_app_init` inits net globals + resumes saved mode; `gui_app_cleanup` stops net + cleans globals. `gui_app_start_capture`/`stop_capture`/`start_recording`/`stop_recording` forward to the server in client mode.
- `ui/gui_dropdown.c`: device selection forwards to the server in client mode.
- `core/misrc_gui.c`: main loop calls `gui_net_poll_commands` + `gui_net_poll_mirror` each frame; device-timeout watchdog inhibited for client ingest.
- `ui/gui_ui.c`: new Network section in the "About MISRC Capture" info window (mode cycle, server port field, client host:port fields, status line) + click handlers + `UI_TEXT_FIELD_NET_*` text fields wired into the existing edit machinery.

### Verification
- `ninja misrc_gui` builds clean (no new warnings/errors in changed files).
- `misrc_tools/test/ci_guard_tests.py` -> all PASS (incl. settings persistence contract, Windows GUI link contract).
- `misrc_gui --smoke-test` and `--version` -> exit 0.
- Real-world GUI + end-to-end server<->client behavior: PENDING user confirmation (per workflow rule on user-interactable elements).

### Follow-up fixes (after user GUI test)
- **Mode-cycle freeze fixed**: the blocking `accept()`/`connect()`/`recv()` held worker
  threads, so `thrd_join()` from the UI thread hung the app during mode switches.
  Switched the listen loop to non-blocking `accept()` + `select()` (200ms), and
  `client_connect()` to non-blocking connect + `select()` (2s). All client/server
  sockets now get `SO_RCVTIMEO`/`SO_SNDTIMEO` so pump/worker threads wake to
  check their stop flags. `server_stop()` also `shutdown()`s the listen fd.
  Verified: SIGTERM shutdown now exits in ~300ms (was an indefinite hang).
- **Info window width fixed**: reverted the window back to the original 460/380
  max/min width (the 620/520 widen had shifted the "Download Latest" button and
  made the window too wide/long). Network fields use fixed widths so the window
  stays narrow.
- **Discovery selection added**: the Server now broadcasts a UDP beacon
  (`MISRC\n<tcpport>\n<hostname>` every 2s on port 8091); the Client runs a
  UDP listener that collects beacons into a discovered-server list. The Client
  section of the info window now shows a clickable "Discovered servers" list
  (with a compact manual host:port fallback) instead of requiring typed
  host:port. Clicking a discovered server sets it as the target and connects.
  Verified: beacon received from `192.168.8.245` (`MISRC\n8090\ndecode`) every
  ~2s by an external UDP listener.

### Follow-up fixes (round 3: discovery + width + connect)
- **Window width**: set to 560/460 (was 460 -> clipping, 620 -> too wide/shifted
  Download button). 560 fits the Network section without squishing/clipping.
- **Connect button added**: the Client manual host:port row now ends with a
  Connect/Reconnect button (was just a "manual" label).
- **Client discovery now always runs**: entering Client mode starts the UDP
  discovery listener even with no host selected, so the discovered-server list
  populates without needing a host typed first. The stats/ingest worker only
  starts once a host is selected (by clicking a discovered server or Connect).
- **SO_REUSEPORT** on the discovery UDP socket so multiple clients on the same
  host all receive broadcast beacons (without it the kernel delivers each
  datagram to only one bound socket).
- **Status string** now reflects Client mode even when not connected:
  "Client mode: scanning for servers on the LAN..." / "Client mode: N server(s)
  found - select one" (was showing "Local (no network)" because s_client was
  never created with an empty host).
- Verified end-to-end: server on :8095 broadcasts; client (no host) receives
  beacon `[NET] discovery: found server 192.168.8.245:8095 (decode)` within ~5s
  and does NOT auto-connect (settings host stays empty until the user clicks).

### Follow-up fixes (round 4: settings mirror + visual feed + CLI check)
- **Settings mirroring**: the client worker now mirrors ALL server controls from
  `/controls` (rf_bits_a/b, cxadc_tenbit_mode_card, enable_resample_a/b,
  resample_rate_a/b, use_flac, flac_level, misrc_mode) into the local
  in-memory settings, not just `misrc_mode`. Added a `json_bool` helper.
- **Visual data feed**: verified end-to-end with the server actively capturing:
  server `/start` -> state=1, total_samples flowing; client connects, sees
  `peer state -> 1`, starts ingest backend, RF pump streams (frame=4), audio
  pump streams (frame=12). Data flows pump -> BUF_CAPTURE_RF -> extraction ->
  BUF_DISPLAY -> display thread -> waveform. The client only ingests when the
  server is capturing (peer state >= 1) — correct master/slave behavior.
- **CLI sanity check**: `--smoke-test`, `--device-list`, and `--help` all exit 0
  and produce correct output. The headless CLI capture mode (GUI binary runs
  as the full `misrc_capture` CLI when capture args are passed) is intact.

### Follow-up fixes (round 5: stability + stock-local + compact discovery)
- **Connection stability**: the client worker no longer tears down ingest on
  a single transient /stats failure (which flapped the whole ingest
  start/stop cycle on every network blip). It now keeps a miss_streak
  counter and only marks disconnected / stops ingest after 5 consecutive
  misses (~5s of no contact). Poll interval raised from 500ms to 1s to
  halve TCP connection churn. Backoff capped at 2000ms.
- **Stock loadup = Local**: gui_app_init now forces net_mode=Local on every
  startup and saves it, so a restart never auto-resumes a saved server/client
  state (which could be stale/broken from a prior session). net_mode is a
  per-session setting; the user re-enables Server/Client from the info page.
  Verified: app with saved net_mode=2 starts in Local (net_mode rewritten to
  0, no NET log lines, no port listener).
- **Compact discovery rows**: the discovered-server list rows now use
  CLAY_SIZING_FIT(max 320) + CLAY_TEXT_WRAP_NONE instead of GROW-to-window,
  so each row is only as wide as the "ip:port (name)" text needs (capped at
  320) instead of stretching across the full 560 window width.

### Follow-up fixes (round 6: constant connection/feed)
- **Pump threads reconnect on stream drop**: the /rf and /baseband pump
  threads no longer exit permanently when recv returns 0 (stream closed) or
  a real error. They now close the socket, log "stream dropped,
  reconnecting...", back off, and re-connect + re-send GET in an outer loop.
  Only pump_stop (set on real disconnect / mode change) exits the thread.
  This keeps the data feed alive across transient drops.
- **Ingest runs continuously while connected**: ingest_want is now driven by
  the connection state (cli->connected), NOT peer capture state (st >= 1).
  Previously every server capture start/stop flapped the entire client ingest
  (tear down pump + extraction + display, then rebuild) - unstable. Now the
  pump streams stay open continuously while connected: they just see no data
  (recv timeout) while the server is idle, and data flows immediately when the
  server captures again - no teardown/rebuild per capture state change. Ingest
  is only torn down on real disconnect (5 consecutive /stats misses) or mode
  change.

### Follow-up fixes (round 7: stop messing with the bottom status bar)
- **Dedicated net status line**: added `gui_net_set_status()` which writes to
  `app->net_status` (shown ONLY in the info window's Network status row).
  Replaced ALL `gui_app_set_status()` calls in the net module + the 5
  client-mode control-forwarding calls (start/stop/record/device) with
  `gui_net_set_status()`. Server/client activity (listening, connecting,
  scanning, "Requested ... on server", ingest running/stopped) now never
  touches `app->status_message` — the bottom status bar is owned solely by
  the capture/record/device path as before. Verified: grep for net status
  calls hitting the bottom bar returns empty.

### Follow-up fixes (round 8: full readouts at standard scaling)
- **Status bar compact breakpoint**: the compact (short-label) readouts were
  kicking in below 1450px, but the default window is 1425px — so at standard
  (100%) UI scaling the status bar fell into COMPACT mode and showed short
  readouts ("Samp:", "F:", ...) instead of the full ones ("Samples:",
  "Frames:", ...). Lowered `GUI_UI_STATUS_COMPACT_BREAKPOINT` from 1450 to
  1400 so the default 1425px window at 100% scale shows FULL readouts
  (1425 >= 1400). This was a pre-existing breakpoint (set in commit d00f4db,
  not by the server/client work) but violated the rule that standard scaling =
  full readouts. Smoke + CI pass.

### Follow-up fixes (round 9: connect visibility + status clarity)
- **Info window widened moderately again**: updated the About panel sizing to
  max/min 680/560 so Network controls are readable without clipping while
  keeping the modal bounded by screen margins.
- **Discovery list capped for usability**: in Client mode, render at most 6
  discovered server rows and show a compact `N more server(s) not shown`
  indicator when additional beacons exist. This prevents the list from pushing
  key controls out of view.
- **Connect action made explicit and always visible**: moved the
  `VersionInfoNetConnectButton` to its own `Action:` row below the host:port
  fields so it remains visible even when discovery entries are present.
- **Status fallback hardened**: `gui_net_status_string()` now falls back by
  configured mode (`Server mode: not active` / `Client mode: starting
  discovery...`) before the final Local fallback, and `gui_net_apply_mode()`
  explicitly sets `Local (no network)` when Local mode is selected.
- **Debug noise cleanup**: removed temporary first-contact `/devices` and
  staged-device mirror debug prints from `gui_net.c` after the body-read fix
  was validated.

### Verification (round 9)
- `bash /home/harry/MISRC-GUI/scripts/build-local.sh`  
  PASS: build completed and smoke test passed, output binary
  `/home/harry/MISRC-GUI/build-local/misrc_gui`.
- `python3 /home/harry/MISRC-GUI/misrc_tools/test/ci_guard_tests.py --static-only`  
  PASS: all static guard checks passed.

### Auto-load visual hold test session (round 10)
- Rebuilt against the rebased branch before launch:
  - `meson compile -C /home/harry/MISRC-GUI/build-local`
  - `/home/harry/MISRC-GUI/build-local/misrc_gui --smoke-test`
- Created temporary auto-load configs:
  - `/tmp/misrc-net-tests/server_config.json` (net_mode=1, port=8095)
  - `/tmp/misrc-net-tests/client_config.json` (net_mode=2, host=127.0.0.1, port=8095)
- Launched held GUI sessions with `nohup`:
  - server pid file: `/tmp/misrc-net-tests/server.pid` -> `62726`
  - client pid file: `/tmp/misrc-net-tests/client.pid` -> `62749`
  - server logs: `/tmp/misrc-net-tests/server.stdout.log`, `/tmp/misrc-net-tests/server.stderr.log`
  - client logs: `/tmp/misrc-net-tests/client.stdout.log`, `/tmp/misrc-net-tests/client.stderr.log`
- Runtime checks:
  - process check: both `misrc_gui --config ...server_config.json` and `...client_config.json` running
  - socket check: `LISTEN 0.0.0.0:8095` present
  - server stderr highlights: `[NET] server listening on :8095`
  - client stderr highlights:
    - `[NET] client worker started -> 127.0.0.1:8095`
    - `[NET] client pump /rf streaming (frame=4)`
    - `[NET] client pump /baseband streaming (frame=12)`
    - `[NET] discovery: found server 192.168.8.245:8095 (decode)`

### Follow-up fixes (round 11: connect/disconnect cycle + live status)
- **Action button cycle logic corrected**:
  - previous behavior toggled based on worker-running state, which could leave
    the button stuck showing `Disconnect`.
  - updated behavior now toggles by real connection state:
    - if connected -> disconnect (stop worker + ingest, keep discovery active)
    - if disconnected -> connect/reconnect using current host:port
- **Live status behavior corrected**:
  - `gui_net_status_string()` now prioritizes computed runtime state for
    server/client and shows real-time `Connecting...` / `Connected...` /
    `Client idle ... (press Connect)` transitions instead of sticking on a
    stale cached status message.
- **UI labeling corrected**:
  - Action button label is now driven by `gui_net_active(app)` so it reflects
    actual connection state in real time (`Connect` vs `Disconnect`).
- **Build validation**:
  - `meson compile -C /home/harry/MISRC-GUI/build-local`
  - `/home/harry/MISRC-GUI/build-local/misrc_gui --smoke-test`
  - both completed successfully.

### Launch-hold refresh (round 12)
- Relaunched clean held instances for continued manual GUI testing:
  - server: `/home/harry/MISRC-GUI/build-local/misrc_gui --config /tmp/misrc-net-tests/server_config.json`
  - client: `/home/harry/MISRC-GUI/build-local/misrc_gui --config /tmp/misrc-net-tests/client_config.json`
- Current PIDs:
  - server: `72412`
  - client: `72426`
- Verification:
  - both processes present via `pgrep -af`
  - server listen socket present on `0.0.0.0:8095`

### Follow-up fixes (round 13: toolbar reflect/set server capture state)
- Root cause for \"Disconnect stuck\" in the top toolbar: that button was using
  `app->is_capturing`, which in client mode tracks local ingest runtime rather
  than the peer server's capture state.
- Fixes:
  - added `gui_net_client_peer_capturing()` in `gui_net.{h,c}` to expose
    whether the connected peer reports `/stats state >= 1`.
  - toolbar `ConnectButton` label/color now uses peer capture state in client
    mode (still uses local capture state for non-client mode).
  - toolbar click handler now decides start/stop by peer capture state in
    client mode, so clicking the toolbar button sends `/start` or `/stop`
    against the actual server state.
  - hardened stale-state cleanup by forcing `peer_state=0` when the client
    worker disconnects or reaches failure cutoff.
- Validation:
  - `meson compile -C /home/harry/MISRC-GUI/build-local`
  - `/home/harry/MISRC-GUI/build-local/misrc_gui --smoke-test`
  - relaunch held server/client instances and verify:
    - both processes present (`79279`, `79296`)
    - server listening on `0.0.0.0:8095`

### Quick fix (round 14: About tab Download Latest alignment)
- Request: move `Download Latest` left so it is visually uniform under the
  update controls.
- Change made in `render_version_info_window`:
  - in `VersionInfoUpdateRow`, moved `VersionInfoDownloadButton` to render
    immediately after `VersionInfoUpdateLabel` and before
    `VersionInfoUpdateStatus`.
  - this removes the prior right-shift caused by status-first grow layout and
    keeps the button left-aligned with the update control cluster.
- Verification:
  - `meson compile -C /home/harry/MISRC-GUI/build-local`
  - `/home/harry/MISRC-GUI/build-local/misrc_gui --smoke-test`

### Quick fix (round 15: align with status, not left-offset)
- Follow-up request: aligned, not offset left of the `Available` message.
- Adjustment:
  - in `VersionInfoUpdateRow`, restored order to:
    - `VersionInfoUpdateLabel`
    - `VersionInfoUpdateStatus`
    - `VersionInfoDownloadButton`
  - constrained status width to a bounded fit
    (`CLAY_SIZING_FIT(.min = 0, .max = 260)`) so the button sits to the right
    of the availability text without drifting to the far edge.
- Rebuild verification:
  - `bash /home/harry/MISRC-GUI/scripts/build-local.sh`
  - pass: build + smoke test succeeded.

### Known v1 limits
- LAN-only, no auth/encryption (mirrors the reference cxadc-capture-server warning).
- Client audio ingest uses the server-reported `audio_frame_bytes` for re-framing; correct for the common 24-bit/4ch (12-byte) case.
- Mirrored device list replaces the local dropdown in client mode (intended master/slave); switching back to Local re-enumerates local devices.
- Client-side local recording of the ingested stream is not wired in v1 (the record control forwards to the server, master/slave).

### Follow-up to pick up: stream loaded files in player mode (2026-12-04, not started)

- **Input (harrypm):** "make one quick dev note about streaming loaded files in player mode which I will
  follow up on later for server --> client modes". Scope and design to come from harrypm; nothing built.
- **Where it stands (code read, 2026-12-04):**
  - The server's data tap (`gui_net_tap_rf` / `gui_net_tap_audio`) sits only at the end of
    `gui_capture_callback` (`input/gui_capture.c`), the live-hardware path.
  - Player mode (`input/gui_playback.c`) writes decoded FLAC samples straight into `BUF_CAPTURE_RF`,
    `BUF_CAPTURE_RF_A` / `_B` and `BUF_CAPTURE_AUDIO` from its own thread and never calls the tap, so a
    server playing a file sends clients nothing today.
  - Clients ingest `/rf` + `/baseband` as a live capture; there is no notion of a file position, pause,
    seek or paused step on the wire.
- **Direction (harrypm, 2026-12-04):** "should stream like a live capture does on start/stop with
  play/pause and seak actions calling data on demand".
  - Start / Stop behave as they do for a live capture: the server streams the playing file to clients
    over the existing `/rf` + `/baseband` feed.
  - Play / pause and seek are transport actions forwarded to the server; the server reads and sends
    the file's data on demand for the new position, rather than the client buffering the whole file.
- **Answers (harrypm, 2026-12-04):** "buffers, A/B files are seperate they both are prsented and
  streamed on demand, file picking remotly should be noted but would need some UX consideration when
  in client mode".
  - Field steps: buffers (read as: served from buffered data around the playhead, as the local player's
    kept frames / look-ahead do, not a new on-demand fetch per step; to confirm at follow-up).
  - A / B files are separate: each is presented and streamed on demand on its own.
  - Remote file picking: wanted, noted here; it needs its own UX pass for client mode before any build
    (hard rule 0). `net/gui_remote_fs.c` already browses server paths read-only.

### RF stream on a link slower than the capture: slow stream (2026-12-05, built; committed 2026-12-06 on branch `net/rf-slow-stream`)

User page: `docs/SLOW_STREAM.md`. Wire format: the comment at the top of `net/gui_net.h`.

- **Input (harrypm):** "I want to improve the RF stream network transmission".
- **Direction (harrypm, 2026-12-05, verbatim):**
  - "if duel link, 2.5/5/10gbe not avalible it should slow stream the full raw data to keep within a
    1GbE ceiling"
  - "I dont think it needs compresson but tab this idea for later"
- **Decisions (harrypm, 2026-12-05, two questions with options; behaviour sign-off, hard rule 0):**
  - Where the backlog goes: "Spool to the server's disk (Recommended)". The option read: temporary files
    on a fast local disk of the server, deleted as the client catches up; it stops with the reason shown
    before the disk fills; default is the app's cache folder on the system disk, with an override.
  - What Stop does on a client that is behind: "Finish receiving first (Recommended)". The option read:
    the server stops capturing at once; the client keeps receiving and recording until the last byte has
    arrived, then finalizes; its status shows how much is left.
- **Before (code read 2026-12-05):**
  - `/rf` sends the raw words the capture callback writes to `BUF_CAPTURE_RF`: 4 bytes per sample pair,
    160 MB/s at 40 MSPS, 80 MB/s at 20 MSPS. 1 GbE carries about 117 MB/s.
  - The fanout queue was 256 MiB of RAM, fixed. A subscriber more than that behind was cut; at 40 MSPS on
    1 GbE that is after about 6 s. The client reconnected and its recording was flagged as having lost
    data. The stream carried no position, so the gap was not measured.
  - Measured with the old version on both sides (run `xv-old-old-*` below): on a saturated link the
    client was cut after 4.0 s and its WAV started 1.16 s away from its RF. On a link that keeps up, a
    recording that ran to the server's Stop was still flagged "Recording incomplete" and its WAV ended
    1707 frames (22 ms) short.

#### What was built

- **`net/gui_net_fanout.{c,h}` (new), test `test/gui_net_fanout_test.c` (meson test `gui_net_fanout`).**
  The fanout moved out of `gui_net.c` and is position based: every subscriber reads the same absolute
  byte range at its own pace. No GUI types, unit tested on its own.
  - A subscriber that asked for it (`/rf?spool=1`) is not cut at the queue limit. Once the memory backlog
    passes 128 MiB a thread of the fanout, never the capture callback, moves the oldest blocks into spool
    files of 256 MiB and the subscriber reads them back from there. A file is released when every
    subscriber has passed it.
  - Spool files have no names: `O_TMPFILE`, else `mkstemp` + `unlink`; `FILE_FLAG_DELETE_ON_CLOSE` on
    Windows. A crashed or killed server leaves nothing behind.
  - Memory ceiling while spooling: 1 GiB (4 x the queue limit; 2 x on 32-bit). A subscriber is cut only
    when memory is full as well, with the reason: `spool full` (size cap or free-space floor),
    `spool disk too slow`, `spool failed`.
  - Fault state (found by the spool-full run, see below): one fault lasts from the first refusal until
    nothing waits for the disk and it has refused nothing for 5 s. One good write does not end it: a
    spool at its cap takes a file's worth each time the reader frees a file and is full again at once.
  - A subscriber without `spool=1` (an older client) keeps the 256 MiB queue and the old cut.
- **Audio held back with its RF.** `gui_net_tap_audio` stamps each audio block with the RF write
  position. `/baseband?rf=<RF stream id>` is released only up to 16 MiB of RF ahead of what that RF
  subscriber has been sent, so both streams are equally late.
- **Audio as records, let in by the client against its own RF** (found by measurement, see below). The
  paced stream is records: 8 bytes RF byte position within the capture, 4 bytes length, payload. The
  client holds each record and lets it into its audio ring while its RF ring moves from the previous
  record's position to this one. The recorder takes its RF and audio start and stop points from the ring
  positions at that moment (`s_record_start_byte`, `s_audio_record_start_tail`), so both rings have to
  hold the same stretch of the capture whatever the link did to the two streams.
- **RF waits for its audio as well** (found by measurement, see below). On a link that keeps up, an
  audio record can reach the client after the RF it belongs to (21.3 ms later through the test relay),
  and the records only cover audio that comes early. The client now lets RF into its ring only up to the
  RF position of the newest audio record that has arrived (`client_rf_audio_gate`). The wait is bounded:
  once audio has held RF back for 250 ms on end (`NET_RF_AUDIO_WAIT_MS`), RF passes and does not wait
  again until audio is back in front of it. No gate without records (an older server, a device without
  audio, the audio stream not open yet). On a slow link audio arrives up to 16 MiB of RF early, so RF
  does not wait there.
- **`TCP_NODELAY` on the server's audio socket.** A record leaves at once instead of waiting for the
  peer's delayed ACK.
- **Clean end of a capture.** Stream answers carry `X-MISRC-Capture-Id`, `X-MISRC-Stream-Id`,
  `X-MISRC-Stream-Offset`; `/stats` carries the byte counts of the running and of the last ended capture.
  The client counts a closed stream as complete only when offset + received bytes equals the ended
  count. Then the recording ends at exactly that byte and is not flagged; any other end is a loss, as
  before.
- **Client back-pressure.** When the server answers `X-MISRC-Spool: 1` (RF) or `X-MISRC-Paced: 1`
  (audio), a full ring on the client pauses the socket instead of dropping the block.
- **Server sender.** Non-blocking socket. A stream that takes no byte for 5 s is closed, 30 s for a
  stream with the spool (its data is safe meanwhile), 15 s more for paced audio. Log line:
  `[NET] server: /rf client took no data for 30 s; stream closed`.
- **Other files:** `core/gui_app.h` + `input/gui_capture.c` (seven atomics for the status lines),
  `meson.build` (module, test), `net/gui_net.h` (protocol comment).

#### Defaults and overrides (environment of the server)

| | RF | Audio |
|---|---|---|
| Queue limit without the spool | 256 MiB | 64 MiB |
| Memory backlog that starts the spool | 128 MiB | 32 MiB |
| Memory ceiling while spooling | 1 GiB | 256 MiB |
| Spool file | 256 MiB | 16 MiB |

- Spool folder: `$XDG_CACHE_HOME/MISRC/net-spool`, else `~/.cache/MISRC/net-spool`; Windows
  `%LOCALAPPDATA%\MISRC\net-spool`. Android: no spool.
- `MISRC_NET_SPOOL_DIR` (empty value: slow stream off), `MISRC_NET_SPOOL_MAX_GB` (default: no cap),
  `MISRC_NET_SPOOL_KEEP_FREE_GB` (default 5), `MISRC_NET_RF_LIMIT_MBIT` (ceiling for one RF stream;
  default none).

#### Status lines (hard rule 0: signed off by harrypm, 2026-12-06)

- Behaviour (harrypm, 2026-12-05): "its status shows how much is left", "it stops with the reason
  shown" (the two decisions above).
- Wording (harrypm, 2026-12-06): the agent listed the lines in the table below and asked "Tell me
  whether the wording is right, or what to change, and whether I should then commit and push the
  branch." harrypm answered, verbatim: "commit and push". Approved with it: the lines as built in the
  table, the reasons `spool full`, `spool disk too slow` and `spool failed`, and the changed meaning of
  the server's `network queues RF:n%/256MiB` (next paragraph).

| Side | Line as built |
|---|---|
| Server | `Listening :8080; RF slow stream: client 1.0 GiB behind; spool 1.1 GiB on disk; drops 0` |
| Server | `RF slow stream at risk (spool full): client 1.4 GiB behind` |
| Server | `RF slow stream stopped (spool full): dropped RF:1 Audio:1` |
| Client | `Connected to <host>:<port>; RF slow stream: 1.3 GiB (8 s) behind` |
| Client | `Server stopped; receiving the rest: 947 MiB left, about 9 s` |
| Client | `Still receiving the previous capture: 84 MiB left, about 1 s; the start of the new one will be missing here` |
| Client | `RF SLOW STREAM AT RISK: server spool full; 1.2 GiB behind` |
| Client | `SERVER RF SPOOL: spool full; stream dropped, drops:1; local RF interruptions:1` |

- Unchanged lines stay as they were (queue percent, `RF STREAM AT RISK`, `SERVER RF OVERFLOW`). One
  number in an old line changed meaning: the server's `network queues RF:n%/256MiB` now also counts a
  client with the spool, so the line does not read 0 % while such a client is up to 256 MiB behind.
- The two numbers in the first server line are separate facts: spool space is released one 256 MiB file
  at a time, so "on disk" can be larger than "behind".

#### Measured (2026-12-05)

One machine, loopback. Source: the simulated device with a test-only patch in a scratch copy of the
tree (never in the repo) that feeds the server tap at 160 MB/s with counters in RF and audio, so the
client's files can be checked sample by sample. "Link": a user-space relay with a byte-rate limit, which
makes the server's socket back up like a saturated cable. Client: the GUI on a nested X display, raw
16-bit output, both RF channels and the 4-channel WAV. "Complete" means: every sample follows its
predecessor in all three files, the files end on the capture's last sample and frame, and the capture
log ends with "Session complete". Every row is from the final code. The harness (scripts, relay,
checker, the test-only patch) is kept outside git in `.tmp/slow-stream-e2e/` on harrypm's machine.

| Run | Link | Result | WAV start against RF |
|---|---|---|---|
| real time | no limit | complete | 0.000 ms |
| server ceiling | `MISRC_NET_RF_LIMIT_MBIT=940` | complete; client finished 12.1 s after Stop; peak backlog 1.11 GiB | 0.410 ms |
| saturated link | 940 Mbit | complete; 14.6 s after Stop; peak backlog 1.34 GiB | -0.012 ms |
| client joins 6 s into the capture | 940 Mbit | complete | -0.012 ms |
| deep spool | 400 Mbit, 30 s | complete; peak backlog 3.36 GiB, 3.43 GiB on disk; 74.9 s after Stop | -0.012 ms |
| two captures, pause between, second recorded | 940 Mbit | complete | -0.012 ms |
| Record stopped by hand while 951 MiB (6 s) behind | 940 Mbit | "Session complete"; end at 0.000 ms; RF and WAV the same length | -0.012 ms |
| FLAC output (level 5, 12-bit) | 940 Mbit | complete; 12.6 s after Stop; both files pass `flac -t` and decode to 1,052,737,550 samples each, continuous, ending on the capture's last sample | -0.012 ms |
| client takes 100 MB/s of the 160 MB/s (its extraction thread slowed by the test patch) | no limit | complete; 15.6 s after Stop; the client's ring filled first, then the server held 0.30 GiB | 0.000 ms |
| audio reaches the client after its RF | 8000 Mbit | complete | -0.012 ms |
| audio made 50 ms late by the relay | 8000 Mbit | complete | -0.012 ms |
| audio made 400 ms late by the relay | 8000 Mbit | complete; past the 250 ms bound RF did not wait | -430.9 ms |
| link down for 5 s | 940 Mbit | complete; 19.1 s after Stop; peak backlog 1.89 GiB | 0.397 ms |
| link down for 10 s | 940 Mbit | the client gave up 6 to 7 s into the outage (five status requests without an answer, its unchanged rule); "Recording incomplete"; the 6.46 s recorded before are continuous, RF and WAV the same length | -0.012 ms |
| link down for 40 s | 940 Mbit | the same on the client; the server held 4.97 GiB until its 30 s limit, then freed it | -0.012 ms |
| streams stall for 10 s, status requests pass | 940 Mbit | complete; 24.6 s after Stop; peak backlog 2.43 GiB | -0.012 ms |
| streams stall for 40 s, status requests pass | 940 Mbit | the server closed the stream after 30 s (log line above) and freed 4.97 GiB; "Recording incomplete"; the 6.50 s recorded before are continuous, RF and WAV the same length | -0.012 ms |
| spool cap 1 GiB (`MISRC_NET_SPOOL_MAX_GB=1`) | 400 Mbit | "at risk (spool full)" on both sides, then cut after 1.73 GiB of backlog; the client showed `SERVER RF SPOOL: spool full; stream dropped, ...`; "Recording incomplete"; the 4.29 s recorded before are continuous, RF and WAV the same length | -0.012 ms |
| server killed (SIGKILL) with 0.99 GB in 4 spool files | 940 Mbit | process gone, spool folder empty, 0.99 GB of free space back; "Recording incomplete"; the 14.79 s recorded before are continuous, RF and WAV the same length | 0.000 ms |

- Why 0.4 ms in three of the runs: the recorder reads its RF start point and its audio start point one
  after the other (`gui_extract_set_recording`, then `gui_audio_start` and `gui_audio_begin_recording`
  in `output/gui_record.c`; existing code). A pump block that lands between the two readings moves the
  WAV start by that block: 64 KiB of RF is 0.41 ms. -0.012 ms is one audio frame.
- Three defects showed in these runs and were fixed before the table:
  - Audio only paced by the server: 52.8 ms between WAV and RF at the start on the saturated link.
    Fix: the records.
  - Audio that reaches the client after its RF: the WAV started 21.3 ms early on the 8000 Mbit relay.
    Fix: RF waits for its audio, and `TCP_NODELAY`.
  - The spool fault state flapped at the size cap and could stay set after the backlog had drained.
    Fix: the fault state above; unit test `test_spool_fault_state`.
- Script client on the wire (every byte and every record stamp checked, totals compared with `/stats`):
  160 MB/s through a 940 Mbit ceiling, Stop after 20 s: complete, 0 content errors, 12,461 records with
  0 wrong stamps; a client that does not ask for the spool is cut at 256 MiB with the old log and status
  line; `MISRC_NET_SPOOL_DIR=` (empty) gives "slow stream off (no spool folder)" and the old cut.
- Old and new versions mixed (old = `65fa2b2`). Nothing lines audio up with RF unless both sides are
  new, so the WAV start varies from run to run there:

| Client | Server | Link keeps up | 940 Mbit |
|---|---|---|---|
| old | old | data continuous; flagged "Recording incomplete"; WAV ends 22 ms short; WAV start 0.55 ms | cut; RF 2.89 s, WAV 4.05 s |
| old | new | data complete; flagged "Recording incomplete" (the old client's own rule); WAV start 1.6 ms, 26.6 ms in a run before `TCP_NODELAY` | cut; RF 2.95 s, WAV 4.13 s |
| new | old | data complete; flagged "Recording incomplete" (an old server gives no byte counts); WAV start -4.9 ms and 54.3 ms in two runs | cut; RF 2.80 s, WAV 3.98 s |
| new | new | "Session complete"; 0.000 ms | "Session complete"; -0.012 to 0.410 ms |

- Unit test `gui_net_fanout` (memory and spool paths, limits, fault state, boundaries, pacing, record
  reads, shutdown, stress): passes; clean under ThreadSanitizer and AddressSanitizer + UBSan.
- `scripts/build-local.sh` (build + smoke test) passes; `gui_net.c` compiles with the same 14 warnings
  as before the change (9 `-Wcast-function-type`, 5 `-Wformat-truncation`).
- `python misrc_tools/test/ci_guard_tests.py --static-only`: 46 PASS.

#### Limits (in `docs/SLOW_STREAM.md` for users)

- **Next capture while a client still receives the previous one.** The client finishes the previous
  capture, then joins the new one late: the start of the new capture never reaches it. Run: the second
  capture started while 398 MiB of the first were still to come; the client joined about 3 s in. A
  recording started on the client in that time holds the tail of the previous capture (0.44 s here,
  exact and aligned) and ends with it as "Session complete". The status line says so (table above).
- Closing the server, or switching its network mode, discards the backlog.
- The client's waveform, Audio Mon and recording run late by the backlog. Record on the client records
  what the client shows.
- An older client or an older server gives the old behaviour (table above).
- A stream that is cut ends its paced audio stream with it; both reconnect.
- **A link that is down, as opposed to slow.** The client's rule is unchanged: five status requests in
  a row without an answer and it counts the server as lost, ends its streams and flags the recording.
  That took 6 to 9 s in the runs; a 5 s outage is made up. The server would have kept the data for 30 s.
- **A client that takes no data for 30 s** while its status requests still pass is cut by the server,
  which frees its backlog; the recording is flagged.
- **Audio that reaches the client more than 250 ms after its RF** is not waited for. The WAV then
  starts that much early, as before the gate (400 ms of delay gave 431 ms).

#### Not tested

- Two machines and a real 1 GbE link; real capture hardware (MISRC over MS2130). Everything above is
  loopback with the simulated source.
- Windows at run time (the spool's `FILE_FLAG_DELETE_ON_CLOSE` path, `SleepConditionVariableCS`), macOS,
  Android, 32-bit: not built or run here. CI compiles them on a push.
- A client disk or encoder slower than the stream. The recorder's own spill takes that, as in a local
  capture; the stream only backs up when the client's capture ring is full (the slowed-extraction run).
- Spool on a slow disk (the `spool disk too slow` reason is covered by the unit test only).

#### Open for harrypm

- Next capture while a client is behind. Two ways, neither built:
  1. Refuse the client's Start while it still receives the previous capture, with the reason in the
     status line. Small. The server's own Start stays free: a capture must not wait for a client.
  2. Carry the stream on across captures: the server keeps the next capture from its first byte for a
     client that is still behind. Needs a rule for when the client records that capture (for example
     Record stays armed and each capture becomes its own recording).
- The simulated device and player mode do not feed the server tap, so server and client cannot be
  tested end to end without capture hardware except with the scratch patch. See the player-mode note
  above.
- A settings entry for the spool folder, besides the environment variable.
- A link outage longer than five status requests: the client gives up although the server keeps the
  data for 30 s. Letting the client hold on for as long as the server does is a possible follow-up; it
  changes when the connection counts as lost, so it needs a decision.
- The last 0.4 ms of the WAV start (see Measured). Holding the client's two pumps between the
  recorder's two readings would remove it. Not done: it changes the recorder's start path, which the
  "audio record alignment contract" guard test covers.
- Whether the harness (now in `.tmp/`, outside git) should become part of the repo's tests. It needs
  the simulated device to feed the server tap, which is the product change asked about above.

#### Parked for later (harrypm): lossless compression on the wire

- Packing the two 12-bit samples of each word gives 120 MB/s at 40 MSPS: still above 1 GbE.
- An LPC coder (FLAC, as the recorder uses) gets well under the ceiling, but costs several desktop
  cores at 40 MSPS and is out of reach for a RockPro64-class server.
- M-Server / M-Client Local Save already writes the server's encoded capture files to the client's
  disk (`net/monitor_local_save_proxy.h`); that is the compressed route today.
