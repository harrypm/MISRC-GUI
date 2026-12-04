# Prompt log - missed frames beside vrecord: output drive, FLAC output queue, core policy, rtkit priority (branch `perf/capture-cpu`)

2026-12-04, i9-7980XE workstation (18 cores / 36 threads, Linux 5.15), MS2130 in MISRC mode, vrecord
(DeckLink, FFV1) recording at the same time. Not user-verified on a tape capture yet.

## Requests (harrypm, 2026-12-04)

- "Somthing is going wrong with Vrecord's CPU usage or MISRC GUI, both should be able to work in tandam
  without issue"
- "MISRC GUI keeps getting "dropout missed frames" but the hardare connection is fine so this must be 100%
  load or system related"
- "MISRC GUI is pinned to four logical CPUs (2 physical cores), what... This is not how it should be on a
  18 core station..."
- "MISRC GUI should use 4-8 cores in standard practice, not allowing it's selft to get overloaded by outer
  apps"
- After the drive finding: "fix it and make notes the buffer should be big enough to always ensure safe
  captures on slower drives, same for cpu cores allow faster systems to use more cores and lower end ones
  to be tighter"
- On the core count (asked: half the fast cluster, at least 4, no cap?): "1, but ARM64 boards and low
  power systems that are not android should try and make use of all cores fast and slow diving up the
  tasks approparly"
- "Also would it not make sence to have the buffer budget go higher on lower end boards?"
- "commit and push these fixes to main assuming its updatdate with prior work I want it all merged into
  main" (see "Commit and push" below)

## What the logs showed

- Two captures (19:02:59 and 19:06:40), FLAC level 8, verify on, 12 threads, channel A 12-bit at 40 MSPS.
  Both: about 70 s in, "Record buffer backpressure on channel A ... Enabling temp spill file"; the spill
  backlog grew about 60 MB/s; then "Persistent missed-frame burst detected" and stop_on_dropout ended the
  capture ("Recording incomplete"; the FLAC's STREAMINFO was left unfinished).
- The whole process ran on CPUs 8, 10, 26 and 28.

## Correction (2026-12-04, later): the output drive is the main cause

- **Earlier captures in the same folder.** Two were made with v1.2.7, which has no core pinning: `test 2/` (18:28:36, threads 20) and `Test Pass/` (02:22:40). Both failed the same way: backpressure on channel A 73-77 s in, a spill backlog growing about 26 MB/s, then a missed-frame burst. Every capture overlapped a vrecord recording to the same folder.
- **The drive.** The output folder is on a 20 TB WD Red Pro (WD202KFGX), NTFS, mounted through ntfs-3g 2021.8.22. That is FUSE, with one daemon thread for the whole drive. The spill file goes to the same folder.
- **MISRC's 8 MB output buffer is not in effect on Linux.**
  - glibc ignores `size` in `setvbuf(fp, NULL, _IOFBF, size)` when the buffer pointer is NULL, and keeps its default (st_blksize, 4 KB here).
  - strace over 2 s of channel A: 22,383 `write()` calls of 4096 bytes. With a buffer passed in: 16 calls (8 MB).
  - Windows (where PR #9 was measured) and the BSD-derived libcs allocate the requested size, so they are not affected.
- **Measurements.** The production writer (`common/flac_writer.c`) ran on 20 s of the real channel A recording: level 8, verify, 12 threads, 12-bit, 2 MiB blocks. The tool was a scratch benchmark, `flac_sink_bench.c`.

| Target | Output buffer | CPUs | x real time | Writer blocked in writes |
|---|---|---|---|---|
| /dev/null | 4 KB | all | 1.77 | 2 % |
| NVMe ext4 | 8 MB | all | 1.66 | 6 % |
| 20 TB ntfs-3g | 4 KB (as MISRC today) | all | 0.52-0.54 | 39-40 % |
| 20 TB ntfs-3g | 8 MB | all | 1.05 | 33 % |
| 20 TB ntfs-3g | 8 MB | new core set | 1.02 | 33 % |
| 20 TB ntfs-3g | 8 MB | old pin 8,10,26,28 | 0.83 | 25 % |

- **Mechanism.**
  - A write to a FUSE file blocks until ntfs-3g has handled it. It blocks the thread that also runs libFLAC's serial verify.
  - With 4 KB writes, the writer reaches about half of real time on that drive.
  - The 3.25 GB record buffer (memory budget 8 GB) hides the deficit for about 70 s.
  - Then the spill file adds raw writes to the same drive, and the capture collapses.
- **The core pinning was not the cause.** It made the dev-build runs worse: the spill grew about 57 MB/s, against 26 MB/s for v1.2.7.
- **Plain write speed to that drive** (dd, 1 MB writes, fsync): 107 MB/s, with ntfs-3g at 63 % of one core. Three writers together also gave 107 MB/s in total. The NVMe gave 870 MB/s.
- **Decided:** fix the buffer (Change 3). **Still open for harrypm:** where to record and spill - the NVMe,
  or the 20 TB drive through the kernel ntfs3 driver instead of ntfs-3g. The spill file still goes to the
  output folder, so a target that falls behind by more than the queue and the record buffer also takes
  the spill's raw writes.

## Cause 1 - favoured cores taken for a big cluster (since afd25c1, shipped in v1.2.8)

- afd25c1 (2026-11-30, the RockPro64 patch) pinned capture work to "the CPUs with the highest
  `cpuinfo_max_freq`", meant for big.LITTLE. On this CPU Turbo Boost Max 3.0 gives cores 8 and 10 a 4.4 GHz
  max against 4.2 GHz for the other 16. All of MISRC GUI ran on 2 of 18 cores: the two that ITMT
  (`sched_itmt_enabled=1`) also steers every other program's busiest threads onto.
- FLAC alone did not fit there. On 5 s of the real channel A recording (a FLAC-Chop cut), `flac` 1.5.0
  `-8 -V -j 12` pinned to 8,10,26,28 took 4.74 s: 1.05x real time. Any other load on those two cores
  (vrecord's ffmpeg, ITMT) made the writer fall behind.

## Cause 2 - capture threads never got their priority

- `thrd_set_priority()` asks for SCHED_FIFO, then a negative nice. This account has RLIMIT_RTPRIO 0,
  RLIMIT_NICE 0 and no CAP_SYS_NICE. Both requests fail, so the capture threads ran at nice 0 beside
  everything else. The one-time warning goes to stderr, which is /dev/null when the GUI starts from the
  desktop.

## Change 1 - core set (`common/threading.h`)

- `thrd_core_set_pick()` is a pure function, tested on its own:
  - **Cluster:** cores within 15 % of the fastest max clock. TBM3 / CPPC favoured cores are a few percent
    apart and stay in. RK3399 A72 / A53 and Alder Lake P / E still split, as before.
  - **Size:** half the cluster's physical cores, at least 4 (all when the cluster has 4 or fewer), no upper
    limit (the 4-8 clamp was dropped on harrypm's answer above: 18 cores -> 9, 32 -> 16).
  - **Order:** CPU 0's core last, then least favoured (lowest max clock) first, then highest core number.
    A core's SMT siblings come with it.
  - **Limits kept:** only CPUs the process may already use, so a taskset / cgroup limit stands.
- `main()` calls `thrd_apply_process_core_set()` first thing, so the whole process keeps to the set: every
  thread created later, libusb's event thread and the FLAC workers included. This machine logs
  `[THREAD] Core set: 18 CPUs (7,9,11-17,25,27,29-35)` (16 CPUs under the old 8-core cap).
- One policy per process: the state is a weak global that the linker merges, so a translation unit that
  asks after the main thread was pinned does not take that pin for the process's limit.
- `thrd_create_with_priority()` and `thrd_set_priority()` pin ABOVE+ threads to the same set. This also
  covers `misrc_capture`, which shares the header but has no process-wide step.
- `MISRC_CPU_CORES=<n>` sets the number of physical cores; `MISRC_CPU_CORES=0` turns the core set off.

## Change 2 - rtkit fallback (`common/thread_rtkit.c`, misrc_gui only)

- When `setpriority()` is refused (EPERM / EACCES) for a negative nice, the thread asks rtkit
  (`org.freedesktop.RealtimeKit1.MakeThreadHighPriority`), the desktop's priority broker. polkit allows it
  for the active local session. rtkit's floor here is nice -15, the level CRITICAL asks for.
- Nice only, no realtime grant: that needs RLIMIT_RTTIME and risks SIGXCPU, and whole-process SCHED_FIFO
  broke sync on 2026-11-29.
- libsystemd is loaded with `dlopen("libsystemd.so.0")`, so there is no new build dependency. Without
  libsystemd or rtkit, behaviour is as before.
- The request runs on a detached helper thread, so a USB callback never waits on D-Bus. One request per
  thread per target per second.
- `thrd_set_nice_target()` returns success when the thread is already at the target, so later
  `thrd_set_priority()` calls do not ask again.
- rtkit sets SCHED_RESET_ON_FORK: threads that a raised thread creates (libFLAC's workers) start at nice 0.

## Change 3 - real stdio buffer + FLAC output queue (`gui_record.c`, `common/flac_writer.c`)

- `gui_record_set_output_buffer(fp, channel)` passes a per-channel 8 MB buffer (kept for the process),
  so the 8 MB buffer applies on Linux.
- `flac_writer_config_t.async_output_bytes`: the write callback copies into 8 MB chunks and a writer
  thread of its own writes them, so the target's stalls no longer stall the encoder and its verify.
  Sized per channel by `gui_record_output_queue_bytes()`: budget/16 on desktops, budget/4 on low-power
  systems, 64 MB-1 GB, capped by RAM. Budget 8 GB here: 512 MB. Off for Local Save sinks.
- Capture log: the queue size at start; peak, encoder wait and longest write at stop (WARN if the encoder
  waited).
- Rules, design and the measurement table: `output_stdio_buffer_and_rf_rate_provisions.md`. In short, on
  the 20 TB ntfs-3g disk: 0.58x real time before, 1.02x with the real buffer, 1.66x with the queue (NVMe
  1.68x). Fed at real time beside a 40 MiB/s second writer: 1.00x with the queue, 0.96x without.

## Change 4 - low-power systems use every core (`common/threading.h`, `common/flac_writer.c`)

- Low-power: not x86 (ARM64 boards), a system battery (power_supply type Battery, scope not Device), or a
  hybrid CPU with 4 or fewer fast cores. Android is excluded (no core policy there).
- There, the process is not restricted, and the work is divided as follows.
  - ABOVE+ threads (the capture hot path) keep to the fast cluster: the A72 pair on the RockPro64, the
    four A76 on an RK3588. They are not pinned at all when every core is fast (Pi 5).
  - libFLAC starts its encoder workers inside the first `process()` calls, and they inherit the caller's
    affinity. `flac_writer_process()` therefore widens the writer thread to every core for those calls,
    until (threads + 2) x 65536 samples, then restores it. The workers run on all cores; the writer
    stays on the fast cluster. A user's FLAC affinity setting is left alone.
  - The UI / render thread is not pinned. Capture start calls `thrd_set_priority(CRITICAL)` on it
    (`gui_app_start_capture`, for the threads a device library creates); `thrd_set_main_is_ui()`
    marks it, so it is not pinned where the set is not process-wide.
- rtkit is no longer asked to raise misrc_gui's UI thread on any system. Before this change, capture
  start put the render loop at nice -15. rtkit's SCHED_RESET_ON_FORK starts the library's threads at
  nice 0 anyway, so the request gave them nothing.
- Log: `[THREAD] Low-power system (not x86): every CPU; capture threads on 4-5, FLAC workers on 0-5`
  (RockPro64, from the test), or `[THREAD] Low-power system (not x86): every CPU` when symmetric.

## Tests (Linux, this workstation)

- **New `thread_core_set`** covers:
  - i9-7980XE TBM3 (expects 7,9,11-17,25,27,29-35), re-exec, override 2 / 0 / 64, taskset, the whole
    policy and its log line;
  - symmetric 4, 6 (floor 4), 8 and 32 cores (16, no cap), AMD CPPC, no cpufreq;
  - RK3399 (the A72 pair), Alder Lake (4 P-cores, no E-core, not favoured), an E-cores-only taskset;
  - the low-power test: not x86, battery, i5-1235U (2 fast of 10), i5-12600K and N100 (not low-power);
  - low-power policies: RockPro64 (4-5 / 0-5), RK3588 (4-7 / 0-7), Pi 5 (nothing pinned), an 8-core laptop,
    i5-1235U (0-3 / 0-11), `MISRC_CPU_CORES=1` on the RockPro64, an A53-only taskset;
  - this machine's sysfs and the shared policy.
  - Also built for ARM64 and run under qemu: this machine's sysfs reads as "Low-power system (not x86):
    every CPU".
- **New `flac_writer_async`** (all platforms with libFLAC): files byte-identical to direct writes
  (seektable and STREAMINFO rewrites included). On a stalling target the encoder waits only when the
  queue is full, which is never over its limit. A full target fails the encode with "No space left on
  device" and leaves no gap. Abort and the smallest queue work, and the result decodes with a good MD5.
  Clean under ThreadSanitizer and AddressSanitizer.
- **New `flac_writer_spread`** (Linux): with a synthetic low-power policy, libFLAC's 3 workers get every
  CPU and the writer stays on its 2; with a desktop policy the workers stay with the writer.
- **`gui_record_paths`:** the queue size rule (desktop, low-power, floors, caps, RAM cap).
- **New `thread_rtkit`:** a thread without CAP_SYS_NICE reaches nice -15 through
  `thrd_set_priority(CRITICAL)`. It skips (77) where the account may set nice itself or rtkit is
  unavailable (CI).
- **`misrc_gui --smoke-test`:** "Core set: 18 CPUs (7,9,11-17,25,27,29-35)". `MISRC_CPU_CORES=4` gives 8
  CPUs (14-17,32-35); `MISRC_CPU_CORES=0` logs "No core set: every CPU".
- **Static guards:** 51 pass. The FLAC large-file guard finds `stream_tell_callback()`'s end at the first
  `static void report_error(`, so the queue code forward-declares its own helper instead.
- **Suite:** 72 / 75 pass at normal priority. `gui_rf_playback_start` (its fclose hook asserts) and
  `gui_cvbs_baseband` fail, and `gui_capture_watchdog_test` does not link (`gui_app_start_capture` is
  defined twice), all as before this branch. `gui_audio_hifi_monitor` runs about 30.0 s against its 30 s
  limit and passes or times out run to run, with or without the core policy.
- **Under `nice -n 19`:** `gui_rf_preview_worker` fails, because its worker cannot set nice 5 from 19, and
  `gui_audio_hifi_monitor` times out. Both come from the low priority, not from this change.

## FLAC on the core set (5 s of channel A, `flac` 1.5.0, `-j 12`; the 8-core set, before the cap was dropped)

| CPUs | Run | Settings | Wall | x real time |
|---|---|---|---|---|
| 8,10,26,28 (old) | A | -8 -V | 4.74 s | 1.05 |
| 9,11-17,27,29-35 | A | -8 -V | 3.26-3.64 s | 1.37-1.53 |
| 9,11-17,27,29-35 | A and B at once | -8 -V | 3.79 s each | 1.32 |
| 9,11-17,27,29-35 | A and B at once | -8 | 1.44 s each | 3.5 |

Verify sets the limit: its decode runs on one thread per channel. Levels 6 and 5 with verify are barely
faster (1.39x, 1.41x) and about 1 % larger.

## Commit and push (2026-12-04)

On harrypm's instruction (Requests), `perf/capture-cpu` was committed and `main` fast-forwarded to it:
`main` had no commits the branch lacked, so the branch's earlier commits (capture CPU work, Player /
Spectro / RF Preview field view) went in with this fix. CI builds `misrc_gui`, `misrc_capture` and
`misrc_extract` on every platform, not the new tests, and is the compiler of record for Windows and macOS.
Checked here before the push:

- Android (NDK 25.2, aarch64-linux-android24): `common/flac_writer.c` and `common/threading.h`
  syntax-check clean.
- The non-GNU POSIX branch (macOS's): the same files without `_GNU_SOURCE`, clean.
- Windows: the queue code (SRWLOCK, CONDITION_VARIABLE, `_beginthreadex` with a `__stdcall` start
  routine, QueryPerformanceCounter) and `GlobalMemoryStatusEx` (dwLength set) read against the Win32
  signatures; there is no MinGW here to compile them.
- The new log lines go to the recording's `<name>_misrc_capture.log` only, not to the GUI, so HARD
  RULE 0 does not apply.

## Open

- harrypm to confirm with a real capture beside a vrecord recording. The capture log
  (`<name>_misrc_capture.log` next to the recording) now shows the queue (size at start, peak and encoder
  waits at stop).
- Where to record and spill (see the correction above).
- Low-power policy and the output queue not run on a board (RockPro64 / RK3588 / Pi). The Windows branch
  of the queue (SRWLOCK / `_beginthreadex`) is compiled only by CI: no MinGW on this machine. macOS not run.
- The spill file's `setvbuf(fp, NULL, _IOFBF, 1 MB)` has the same glibc behaviour. Its writes are whole
  frames (about 1.3 MB at 40 MSPS) with a seek between, so a buffer would not change its I/O; left as is.
- FLAC verify: with it, A+B has about 30 % headroom on 8 cores; without it, 3.5x. This is a settings
  decision and was left unchanged.
- `proc_set_priority()` (process-wide) still fails without permission. It is not routed through rtkit,
  which would raise every thread, render included.
- Not run: Linux desktops without rtkit; the core policy is Linux-only (Windows / macOS untouched).
- `usbfs_memory_mb` is the default 16 here; not investigated.
