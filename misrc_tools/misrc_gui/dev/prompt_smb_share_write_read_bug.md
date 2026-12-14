# SMB share recording and playback — bug prompt log

Prompt start: 2026-12-14. User report: "a new snag of SMB share connection
writing reported by users but might affect reading too"; then "test local
smb (numbers server) capture to, and read from".

## Setup

- Share: Numbers server (Unraid) `smb://numbers-server.local/main`, mounted
  by the Linux Mint file manager through GVfs:
  `/run/user/1000/gvfs/smb-share:server=numbers-server.local,share=main`
  (FUSE, `gvfsd-fuse`). Test folder `misrc-smb-test-2026-12-14`.
- Runs: `--config <scratch copy of the user's settings, output_path changed,
  overwrite_files true> --select-device "Test Signal"|"MS2130"
  --auto-record 20|30`, local NVMe baseline with the same config.
  Settings: FLAC level 8, A video RF 12-bit 40 MSPS, B Hi-Fi RF 8-bit 10 MSPS.
- No GitHub issue covers it; the user reports came in elsewhere.

## Bug 1 (FIXED): files recorded to a GVfs share have a 1000x duration header and no duration tags

- Symptom: SMB files kept the encoder's raw STREAMINFO count under the kHz
  rate header (Hi-Fi: 64,880,640 samples at "10000 Hz" = 6,488 s for 6.5 s
  of RF), and no DURATION_SECONDS / RF_TOTAL_SAMPLES tags. `flac -t` still
  passes, which hides it. The capture log has
  `[WARN] Failed to open FLAC metadata iterator for CH A/B`.
- Cause, measured on the mount:
  - `gui_record_finalize_flac_metadata` reopens the closed file read-write
    (libFLAC simple iterator, `r+b`). GVfs returns ENOTSUP for O_RDWR.
  - Also: ANY second open of a file being written there (even read-only)
    makes the still-open write handle's next seek + write fail with ENOTSUP.
    Without a second open, seek-back writes on the write handle work (that is
    how libFLAC's own STREAMINFO update at finish succeeds).
- Fix:
  - `common/flac_writer.[ch]`: the stream writer tracks its logical position
    and keeps a copy of every byte before the first audio frame, with
    libFLAC's finish-time rewrites applied to it. New
    `flac_writer_finish_with_metadata(writer, edit, user, &written)`: finish,
    parse the metadata chain from that copy, edit each block, edit(NULL)
    to confirm, then rewrite the chain in place through the writer's own
    handle (seek + write only).
  - Layout is STREAMINFO, VORBIS_COMMENT, PADDING, SEEKTABLE. libFLAC's chain
    write only absorbs size changes into a LAST padding block, so the writer
    resizes the PADDING block itself; otherwise nothing is written.
  - `gui_record.c`: `gui_record_finish_flac` uses it with the same edits as
    before, via the shared `gui_record_flac_final_values` /
    `gui_record_flac_append_final_tags`. The post-close reopen
    (`gui_record_finalize_flac_metadata`) stays as the fallback. Log line:
    `[REC] FLAC metadata finalized in place (A:yes B:yes)`.
  - Test: `test/flac_writer_metadata_test.c` (meson `flac_writer_metadata`),
    run with the output queue off and on. The edits land, the file size and
    every audio byte match a plain finish, and a cancelled edit leaves the
    file byte-identical.
- Verified 2026-12-14:
  - Suite 78/78, guards PASS, smoke test OK.
  - Test Signal to SMB: hifi 73,384 at 10000 (7.34 s) + tags, video 293,536 at
    40000 + tags, `flac -t` OK, no WARN in the capture log.
  - Local: same in-place path, correct.
  - MS2130 30 s to SMB: finalized in place, waits 0, drops 0.

## Finding 2 (OPEN): write throughput to a GVfs share

- GVfs SMB sustained about 60 MB/s here (gigabit). MS2130 with no input
  connected (noise, barely compresses: 3.3 GB FLAC for channel A in 30 s,
  about 110 MB/s needed): A's output queue peaked at 512 of 512 MB, the
  encoder waited 1.9 s (34 times), and the drain ran 22.5 s after capture
  stopped (local: peak 8 MB, 5.6 s CPU-bound drain). A long capture of
  hard-to-compress RF would fill the record buffers and drop.
- hsdaoh "Missed at least one frame": 4 on the SMB run, 0 on the local run
  (one run each, so not yet conclusive).
- Options: a kernel CIFS mount (`mount -t cifs`, multi-threaded, no FUSE),
  record locally and copy, or lower rates/resample for share targets.
  Not tested yet: a CIFS mount (needs sudo), and Windows UNC paths or mapped
  drives.

## Finding 3 (OPEN): playback from a GVfs share runs below real time

- Read speed through GVfs: 57-61 MB/s for 4 KB, 64 KB and 1 MB blocks alike.
- Player read rate (sampled from `/proc/<pid>/io` rchar over 20 s):
  - MS2130 noise file, needs 55.7 MB/s: 27.0 MB/s (48 %). The same file from
    local NVMe: 108 %.
  - Test Signal A+B pair from SMB, needs 24.1 MB/s: 21.9 MB/s (91 %). It
    loops every 7.3 s, so the rewind seeks may cost part of that.
- One file handle per channel, so no second reader. Likely: the reader thread
  reads and decodes in turn, so on a slow source the read time and the
  decode time add up.
- Proposed fix (needs harrypm's go-ahead): a read-ahead thread per channel
  that fills a buffer ahead of the decoder (the read-side counterpart of
  the FLAC output queue).
- The user's real Tape_16 pair (20 MSPS 8-bit video + 10 MSPS Hi-Fi) needs
  about 17 MB/s, so it is likely fine; not measured from the share.

## Side finding (not SMB): MS2130 record sample count is 2x

- MS2130 30 s capture (local and SMB alike): channel A FLAC holds
  2.39e9 samples under a 40 MSPS header (59.9 s for a 29.9 s capture), while
  hsdaoh DIAG reports `srate=40000000Hz`. Not investigated yet. Possibly
  related to harrypm's priority note (MISRC vs HSDAOH mode under load).

## Status

- [x] Write test to the share (Test Signal + MS2130), local baselines
- [x] Bug 1 fixed + test + verified on the share
- [x] Read test from the share (throughput measured)
- [ ] Finding 2: CIFS mount comparison, Windows UNC / mapped drive
- [ ] Finding 3: read-ahead (awaiting go-ahead)
- [ ] MS2130 2x sample count
