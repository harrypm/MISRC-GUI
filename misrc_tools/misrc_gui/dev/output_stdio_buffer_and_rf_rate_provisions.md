# DEV NOTE (HARD): 8 MB capture-output stdio buffer + RF rate provisions — affects ALL capture devices and ALL output/network types

Status: merged (PR #9 + provisions commit); 2026-12-04 section below merged to main
from `perf/capture-cpu`, not user-verified on a tape capture yet. Read this
before touching ANY capture, record, output, resampler or worker rate/buffer path.

## 2026-12-04: the 8 MB buffer never applied on Linux; FLAC output queue (READ FIRST)

harrypm 2026-12-04, verbatim:
- "the buffer should be big enough to always ensure safe captures on slower drives, same for cpu cores
  allow faster systems to use more cores and lower end ones to be tighter"
- "Also would it not make sence to have the buffer budget go higher on lower end boards?"
- "ARM64 boards and low power systems that are not android should try and make use of all cores fast
  and slow diving up the tasks approparly"

Found while chasing missed frames on a 20 TB NTFS disk mounted through ntfs-3g (FUSE, one daemon thread
for the whole disk), with vrecord recording to the same disk (`prompt_capture_core_set_bug.md`).

- **What was wrong.** glibc ignores `size` when `setvbuf()` gets a NULL buffer and keeps st_blksize
  (4 KB). PR #9's `setvbuf(fp, NULL, _IOFBF, 8 MB)` did nothing on Linux: channel A made 22,383
  `write()` calls of 4096 bytes in 2 s. MSVC and the BSD libcs allocate the requested size, so Windows
  (where PR #9 was measured) and macOS were not affected.
- **Fix 1: a real buffer.** `gui_record_set_output_buffer(fp, channel)` passes a per-channel 8 MB
  buffer, allocated once and kept. That is safe because a file using it is closed before the next
  recording can start (`gui_record_is_finalizing()`).
- **Fix 2: the FLAC output queue** (`flac_writer_config_t.async_output_bytes`, `common/flac_writer.c`).
  libFLAC calls the write callback on the thread that encodes and verifies, so every stall of the target
  stalled the encoder. Now the callback copies into 8 MB chunks, and a writer thread of its own writes
  whole chunks.
  - The encoder waits only when the whole queue is in use.
  - Chunks are allocated as the backlog grows and freed as it drains, so memory follows the backlog.
  - libFLAC's metadata update at finish drains the queue first. The rewrites after it go through the
    same chunk: the seektable rewrite is 262,144 writes of 18 bytes, and they reach the file as one.
  - A failed write fails the next `process()` call ("FLAC output write failed: <reason>") and drops the
    rest of the queue, so the file has no gap.
  - Off for M-Client Local Save sinks (direct writes, as before) and in `misrc_capture`.
- **RULE: the queue is big enough to keep captures safe on slower drives**
  (`gui_record_output_queue_bytes()`, per channel):
  - desktops: memory budget / 16; low-power systems (the core rule below): budget / 4, because boards
    record to slower and stallier storage (SD cards, USB disks);
  - at least 64 MB, at most 1 GB (256 MB on 32-bit);
  - never more than an eighth of the RAM the budget leaves (a quarter for both channels), never below
    two chunks (16 MB);
  - examples: budget 4 GB -> 256 MB, 8 GB -> 512 MB; a 4 GB RockPro64 at 1 or 2 GB -> 256 MB; an 8 GB
    RK3588 at 4 GB -> 512 MB.
  - It costs nothing while the target keeps up: the measured peak was 8-16 MB.
- **RULE: cores scale with the machine** (`common/threading.h` core policy):
  - desktops: half the fast cluster's physical cores, at least 4 (all of them when the cluster has 4 or
    fewer), no upper limit: 8 cores -> 4, 18 -> 9, 32 -> 16. The whole process keeps to the set.
  - low-power systems (not x86, a system battery, or a hybrid CPU with 4 or fewer fast cores; Android
    excluded) use every core. The capture hot path runs on the fast cluster, FLAC's encoder workers on
    every core, and UI / render and the rest wherever the kernel puts them.
  - `MISRC_CPU_CORES=<n>` sets n cores for the whole process; `0` turns the policy off.
- **Capture log lines.** At start: "Channel A FLAC output queue: up to 512 MB (desktop system)". At
  stop: peak / limit, encoder wait and longest write, as WARN when the encoder had to wait.
- **What the queue does not do.** It absorbs stalls, not a throughput shortfall. Everything writing to
  the target together (both channels, WAVs, vrecord on the same disk) must stay under its sustained
  rate; use the byte-rate table below. ntfs-3g gave 107 MB/s with 1 MB writes, for all writers together.
- **Latency and crash window.** At stop, the queued backlog (up to the limit) is written before the
  STREAMINFO rewrite, so a slow target can lengthen "Finalizing recording..." by up to limit / target
  rate. A crash or kill loses whatever is still queued. Both only arise while the target is behind.

Measured 2026-12-04 on the i9-7980XE. The production writer ran on the real channel A recording: level 8,
verify, 12 threads, 12-bit, about 44 MB/s of output, on the core set 7,9,11-17,25,27,29-35. The target
was a WD Red Pro 20 TB, NTFS through ntfs-3g. Tool: a scratch benchmark around `common/flac_writer.c`.

| Output path | x real time | Encoder |
|---|---|---|
| 4 KB writes, no queue (MISRC before) | 0.58 | blocked in writes 41 % of the time |
| real 8 MB buffer, no queue | 1.02 | blocked in writes 33 % |
| real 8 MB buffer + 512 MB queue | 1.66 | never waited; queue peak 16 MB, longest write 156 ms |
| NVMe, real 8 MB buffer + 512 MB queue | 1.68 | never waited |
| fed at real time beside a 40 MiB/s second writer on the drive, queue | 1.00 | never waited; peak 8 MB, longest write 182 ms |
| the same, no queue | 0.96 | fell behind (the record ring would fill) |

## The change (PR #9, r3dfx080)

`gui_record_start_confirmed` now sets an 8 MB fully-buffered stdio buffer on EVERY
FLAC and RAW capture output file, right after the (UTF-8) open, for both channels.
(PR #9 wrote `setvbuf(fp, NULL, _IOFBF, 8 MB)`, which glibc ignores; since
2026-12-04 the buffer is passed in, see above.) Reason (measured on the PR):
libFLAC emits one small fwrite() per frame (often <1 KB); with the CRT default
4 KB buffer each flush becomes a separate synchronous write, which is
round-trip bound on SMB/NFS. Measured on Windows -> Samba over 1 GbE:
4 KB sync writes ~5.8 MB/s vs 256 KB ~26.4 MB/s. An 8-bit 20 MSPS FLAC capture
is ~13 MB/s, so default buffering backpressures the record path onto a share,
builds a spill backlog, and spends a long time writing it out after Stop.

## WHY THIS IS A HARD NOTE — it affects every capture device and every target

1. ALL capture devices: the buffer is set in `gui_record_start_confirmed` — the
   single path every recording goes through. That means hsdaoh/MISRC (A/B),
   CXADC cards (incl. direct native RAW taps), DdD, simple_capture/MF, the
   simulated device, and FLAC/RAW re-record from playback. No device bypasses
   it; any change to record-open must keep (or consciously revisit) the buffer.
2. ALL output/network types: the win is on high-latency targets (SMB, NFS,
   USB, network shares); on local NVMe it is neutral-to-positive. The buffer
   is 8 MB PER FILE (16 MB across A+B) of extra write-backlog latency:
   - Stop/write-out latency grows by up to one buffer per channel.
   - libFLAC's final STREAMINFO rewrite goes through fseek(), which flushes
     first, so finalization still happens — but a process KILLED during the
     write-out still leaves the file unfinalized (total_samples=0, zero MD5).
     The bigger the buffer, the wider that window. That risk exists on every
     device and every target; it is a latency trade, not a correctness change.
3. Sustained throughput is still the target's job: buffering only batches.
   The output target must still exceed the per-channel byte rate or the
   record path backpressures (spill file + backlog) exactly as before. Use the
   numbers below when qualifying an output target.

## RF rate provisions (this session's tweaks)

- **2x 40 MSPS dual-channel**: two per-channel preview workers, each on the
  40 MSPS exact halfband path (80 MSPS exact path exists for single streams).
  Two 40 MSPS workers need ~2.2 logical cores each at realtime (~4.5 total) —
  inside the 8.0-core shared preview budget ceiling.
- **Up to 200 MSPS single-stream**: the rate ceiling was raised 160 -> 200 MSPS
  in the resampler (`RF_MAX_INPUT_RATE_HZ`), the preview worker
  (`RF_MAX_RATE`), and the offline harnesses (`gui_rf_preview_file`,
  `gui_rf_preview_record_load`). Arbitrary rates between the exact paths go
  through soxr; the resampler contract test now rejects >200 MSPS and covers
  a 200 MSPS soxr case.

## Byte-rate table (qualify your output target against these)

RAW bytes/s = rate x bytes-per-sample; FLAC is compressed (grows with depth
and signal entropy; the 13 MB/s figure is a measured 8-bit 20 MSPS RF).

- 40 MSPS 16-bit RAW: 80 MB/s per channel, 160 MB/s for 2x40 dual.
- 40 MSPS FLAC: ~13-45 MB/s per channel (depth-dependent).
- 80 MSPS 16-bit RAW: 160 MB/s single stream.
- 200 MSPS 16-bit RAW: 400 MB/s single stream — 1 GbE SMB (~110 MB/s) CANNOT
  sustain it; local NVMe or 10 GbE+ only.
- 200 MSPS 8-bit FLAC: ~130 MB/s estimated (10x the measured 8-bit 20 MSPS).

1 GbE SMB sustains ~26 MB/s even with large buffered writes: fine for
compressed FLAC at 20-40 MSPS, NOT fine for 2x40 16-bit RAW or anything at
200 MSPS. The 8 MB buffer delays backpressure; it does not remove it.

## Files touched by the provisions

- `misrc_tools/misrc_gui/signal/gui_rf_resampler.c` — input-rate window
  16..200 MSPS (exact 20/40/80 + soxr arbitrary).
- `misrc_tools/misrc_gui/processing/gui_rf_preview_worker.c` — submit/config
  rate window 16..200 MSPS.
- `misrc_tools/test/gui_rf_preview_file.c`, `gui_rf_preview_record_load.c` —
  harness rate windows.
- `misrc_tools/test/gui_rf_resampler_test.c` — contract now rejects >200 MSPS
  and adds a 200 MSPS soxr continuity/gain case.
