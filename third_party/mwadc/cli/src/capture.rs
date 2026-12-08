//! mwadc's capture run: open and check the card, create the files, arm, settle, stream, then put
//! the card back and finish the files.
//!
//! ```text
//!   DMA thread (core)  ─► sink thread: split each frame per input, encode ─► writer thread per file
//!                                       (never waits: a full queue = the drive is behind)
//!   audio thread (core) ─► RF lock ─► audio files
//!   main thread: status line, free space, stop conditions
//! ```
//!
//! Losses keep every file's length: frames the card skipped (the computer did not read it in
//! time) and frames a writer could not take (the drive did not keep up) are written as the centre
//! code once the writer has room, so the inputs and the RF-locked audio stay in step.

use std::collections::BTreeMap;
use std::fs::File;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{self, Receiver, SyncSender, TrySendError};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use anyhow::{Context, Result};

use mwadc_core::fourcc::{Field, Format};
use mwadc_core::log::{self, Level};
use mwadc_core::win::{AudioBlock, AudioSink, AudioSummary, FrameRef, FrameSink, LockedSink, StreamOptions, Summary};

use crate::args::{self, AudioClockArg, CaptureArgs, Plan};
use crate::audiofile::{self, AudioFile};
use crate::encode::SampleFormat;
use crate::{disk, stop_flag, stopped, term};

pub const EXIT_OK: i32 = 0;
pub const EXIT_USAGE: i32 = 1;
pub const EXIT_DEVICE: i32 = 2;
pub const EXIT_LOST: i32 = 4;
pub const EXIT_CANCELLED: i32 = 130;

/// Stop when a drive holding output files gets down to this much free space.
const LOW_SPACE: u64 = 256 << 20;
/// Writer queues: about this much time per file, within `QUEUE_MAX_BYTES` for all files.
const QUEUE_SECONDS: f64 = 2.0;
const QUEUE_MAX_BYTES: usize = 1 << 30;
/// Frame pool between the card and the sink (as MISRC-GUI sizes it).
const POOL_SECONDS: f64 = 1.8;
const POOL_MAX_BYTES: usize = 512 << 20;
const POOL_MIN: usize = 8;
const AUDIO_HZ: f64 = 48_000.0;

/// Route core log lines: warnings and errors as messages; the info-level chatter is not shown.
/// Frame-skip lines from the stream are left out too: the sink reports each loss itself.
fn install_log() {
    log::set_sink(Some(Box::new(|level, s| {
        if level >= Level::Warn && !s.starts_with("  [") {
            term::message(s.trim_start());
        }
    })));
}

/// Counters shared by the threads and the status line.
#[derive(Default)]
struct Shared {
    /// RF frames delivered by the card (after any skipped ones).
    frames: AtomicU64,
    card_lost: AtomicU64,
    torn: AtomicU64,
    audio_bytes: AtomicU64,
    audio_lost: AtomicU64,
    /// Set (with the stop flag) when mwadc itself stops the capture: an error or a full drive.
    failed: AtomicBool,
    error: Mutex<Option<String>>,
}

impl Shared {
    fn fail(&self, msg: String) {
        term::message(&format!("!! {msg}"));
        let mut e = self.error.lock().unwrap_or_else(|e| e.into_inner());
        e.get_or_insert(msg);
        self.failed.store(true, Ordering::Relaxed);
        stop_flag().store(true, Ordering::Relaxed);
    }
}

/// Capture time of a sample position, for messages.
fn at(samples: u64, rate: f64) -> String {
    term::hms(samples as f64 / rate)
}

// ---------------------------------------------------------------- RF files

enum Msg {
    Data(Vec<u8>),
    /// Samples of the centre code (frames lost before this point).
    Fill(u64),
}

/// One RF file's writer thread.
struct Writer {
    path: PathBuf,
    format: SampleFormat,
    bytes: Arc<AtomicU64>,
    /// Frames this writer could not take.
    lost: Arc<AtomicU64>,
    th: JoinHandle<Result<()>>,
}

fn writer_thread(mut f: File, path: PathBuf, format: SampleFormat, rx: Receiver<Msg>, back: SyncSender<Vec<u8>>, bytes: Arc<AtomicU64>, shared: Arc<Shared>) -> Result<()> {
    let mut fill = Vec::new();
    let mut res: Result<()> = Ok(());
    for m in rx {
        if res.is_err() {
            continue; // drain, so the sink never blocks on a dead writer
        }
        let r = match m {
            Msg::Data(b) => {
                let r = f.write_all(&b).map(|_| b.len());
                let _ = back.try_send(b);
                r
            }
            Msg::Fill(n) => {
                let mut left = n as usize;
                let mut r = Ok(0);
                while left > 0 && r.is_ok() {
                    let k = left.min(1 << 20);
                    fill.clear();
                    format.fill(k, &mut fill);
                    r = f.write_all(&fill).map(|_| fill.len());
                    left -= k;
                }
                r.map(|_| format.bytes(n as usize))
            }
        };
        match r {
            Ok(n) => {
                bytes.fetch_add(n as u64, Ordering::Relaxed);
            }
            Err(e) => {
                shared.fail(format!("writing {}: {e}", path.display()));
                res = Err(e.into());
            }
        }
    }
    res?;
    f.sync_all().with_context(|| format!("closing {}", path.display()))
}

/// The sink's end of one writer.
struct Out {
    field: Field,
    format: SampleFormat,
    path: PathBuf,
    tx: SyncSender<Msg>,
    back: Receiver<Vec<u8>>,
    /// Fill samples owed to the file (sent once the queue has room).
    owed: u64,
    lost: Arc<AtomicU64>,
    /// Losses not yet reported, and when the last report went out.
    unreported: u64,
    last_report: Option<Instant>,
}

struct Sink {
    outs: Vec<Out>,
    codes: Vec<u16>,
    spf: u64,
    rate: f64,
    /// RF samples so far, lost frames included.
    position: u64,
    shared: Arc<Shared>,
}

/// The 10-bit codes of `field` in a frame, line by line.
fn extract(f: &FrameRef, field: &Field, out: &mut Vec<u16>) {
    let g = f.geometry;
    out.clear();
    out.reserve(g.cx * g.cy);
    for y in 0..g.cy {
        let line = &f.data[y * g.stride..];
        match g.format {
            Format::Rgb10 => {
                for px in line[..g.cx * 4].chunks_exact(4) {
                    let w = u32::from_le_bytes([px[0], px[1], px[2], px[3]]);
                    out.push(((w >> field.lsb) & 0x3FF) as u16);
                }
            }
            Format::Y16 => {
                for px in line[..g.cx * 2].chunks_exact(2) {
                    out.push((u16::from_le_bytes([px[0], px[1]]) >> field.lsb) & 0x3FF);
                }
            }
            Format::Rgb24 => {
                // The top 8 bits of the 10-bit code: back on the 10-bit scale (low 2 bits 0).
                let byte = (field.lsb / 8) as usize;
                for px in line[..g.cx * 3].chunks_exact(3) {
                    out.push((px[byte] as u16) << 2);
                }
            }
        }
    }
}

impl Sink {
    fn report_disk(o: &mut Out, at: &str, force: bool) {
        if o.unreported == 0 {
            return;
        }
        if force || o.last_report.is_none_or(|t| t.elapsed() >= Duration::from_secs(1)) {
            term::message(&format!(
                "!! {at} disk: {} frame(s) lost for {}: the drive did not keep up (filled with silence)",
                o.unreported,
                o.path.display()
            ));
            o.unreported = 0;
            o.last_report = Some(Instant::now());
        }
    }
}

impl FrameSink for Sink {
    fn frame(&mut self, f: &FrameRef) -> Result<()> {
        if f.gap_frames > 0 {
            let n = f.gap_frames as u64;
            term::message(&format!(
                "!! {} card: {n} frame(s) ({:.0} ms) lost: the computer did not read the card in time (filled with silence)",
                at(self.position, self.rate),
                (n * self.spf) as f64 / self.rate * 1e3
            ));
            self.shared.card_lost.fetch_add(n, Ordering::Relaxed);
            for o in &mut self.outs {
                o.owed += n * self.spf;
            }
            self.position += n * self.spf;
        }
        if f.torn {
            term::message(&format!("!! {} card: a frame was overwritten while it was read (torn)", at(self.position, self.rate)));
            self.shared.torn.fetch_add(1, Ordering::Relaxed);
        }
        let when = at(self.position, self.rate);
        for o in &mut self.outs {
            if o.owed > 0 {
                match o.tx.try_send(Msg::Fill(o.owed)) {
                    Ok(()) => o.owed = 0,
                    Err(TrySendError::Full(_)) => {}
                    Err(TrySendError::Disconnected(_)) => anyhow::bail!("writer for {} ended", o.path.display()),
                }
            }
            extract(f, &o.field, &mut self.codes);
            let mut buf = o.back.try_recv().unwrap_or_default();
            buf.clear();
            o.format.encode(&self.codes, &mut buf);
            let sent = o.owed == 0
                && match o.tx.try_send(Msg::Data(buf)) {
                    Ok(()) => true,
                    Err(TrySendError::Full(_)) => false,
                    Err(TrySendError::Disconnected(_)) => anyhow::bail!("writer for {} ended", o.path.display()),
                };
            if !sent {
                o.owed += self.spf;
                o.lost.fetch_add(1, Ordering::Relaxed);
                o.unreported += 1;
            }
            Self::report_disk(o, &when, false);
        }
        self.position += self.spf;
        self.shared.frames.fetch_add(1, Ordering::Relaxed);
        Ok(())
    }

    fn finish(&mut self, _s: &Summary) -> Result<()> {
        let when = at(self.position, self.rate);
        for o in &mut self.outs {
            Self::report_disk(o, &when, true);
            if o.owed > 0 {
                let _ = o.tx.send(Msg::Fill(o.owed)); // blocking: the capture is over
                o.owed = 0;
            }
        }
        // Dropping the senders (with the sink) lets the writers finish.
        Ok(())
    }
}

// ---------------------------------------------------------------- audio files

struct AudioFiles {
    files: Vec<(AudioFile, Vec<usize>)>,
    buf: Vec<i32>,
    /// The RF-locked audio covers the end of the RF stream.
    complete: Arc<AtomicBool>,
    shared: Arc<Shared>,
    rate: f64,
    position: u64,
}

impl AudioSink for AudioFiles {
    fn block(&mut self, b: &AudioBlock) -> Result<()> {
        if b.missed > 0 {
            let ms = b.missed as f64 * mwadc_core::win::audio::BLOCK_FRAMES as f64 / AUDIO_HZ * 1e3;
            term::message(&format!(
                "!! {} audio: {} block(s) ({ms:.0} ms) lost: the computer did not read the line-in in time",
                term::hms(self.position as f64 / self.rate),
                b.missed
            ));
            self.shared.audio_lost.fetch_add(b.missed as u64, Ordering::Relaxed);
        }
        let frames = b.samples.len() / 2;
        for (file, chans) in &mut self.files {
            self.buf.clear();
            for i in 0..frames {
                for &c in chans.iter() {
                    self.buf.push(b.samples[i * 2 + c]);
                }
            }
            file.write(&self.buf).with_context(|| format!("writing {}", file.path.display()))?;
            self.shared.audio_bytes.fetch_add(self.buf.len() as u64 * 3, Ordering::Relaxed);
        }
        self.position += frames as u64;
        if b.lock.is_some_and(|l| l.last) {
            self.complete.store(true, Ordering::Relaxed);
        }
        Ok(())
    }

    fn finish(&mut self, s: &AudioSummary) -> Result<()> {
        let mut res = Ok(());
        for (f, _) in self.files.drain(..) {
            let p = f.path.clone();
            if let Err(e) = f.finish(s.sample_rate.max(1)) {
                self.shared.fail(format!("{}: {e:#}", p.display()));
                res = Err(e);
            }
        }
        res
    }
}

// ---------------------------------------------------------------- the run

pub fn run(a: CaptureArgs) -> i32 {
    install_log();
    let plan = match a.plan() {
        Ok(p) => p,
        Err(e) => {
            term::message(&format!("error: {e:#}"));
            return EXIT_USAGE;
        }
    };
    if !a.overwrite {
        if let Some(p) = plan.all_files().into_iter().find(|p| p.exists()) {
            term::message(&format!("error: {} already exists (--overwrite replaces it)", p.display()));
            return EXIT_USAGE;
        }
    }
    let mut dev = match a.card.open() {
        Ok(d) => d,
        Err(e) => {
            term::message(&format!("error: {e:#}"));
            return EXIT_DEVICE;
        }
    };
    if let Err(e) = args::check_card(&plan, dev.info().model) {
        term::message(&format!("error: {e:#}"));
        return EXIT_USAGE;
    }
    let code = capture(&a, &plan, &mut dev);
    if let Err(e) = dev.restore() {
        term::message(&format!("!! putting the card back failed: {e:#} (mwadc-utils reset)"));
    }
    code
}

fn capture(a: &CaptureArgs, plan: &Plan, dev: &mut mwadc_core::win::Device) -> i32 {
    let shared = Arc::new(Shared::default());
    let stop = stop_flag();

    // Files first: a path that cannot be written stops mwadc before the card is touched.
    let mut rf_files = Vec::new();
    for i in &plan.inputs {
        match File::create(&i.arg.file) {
            Ok(f) => rf_files.push(f),
            Err(e) => {
                term::message(&format!("error: creating {}: {e}", i.arg.file.display()));
                return EXIT_USAGE;
            }
        }
    }
    let mut audio_files = Vec::new();
    for o in &plan.audio {
        match AudioFile::create(&o.file, o.channels.len() as u16) {
            Ok(f) => audio_files.push((f, o.channels.clone())),
            Err(e) => {
                term::message(&format!("error: {e:#}"));
                return EXIT_USAGE;
            }
        }
    }

    let armed = match dev.arm(&plan.config) {
        Ok(x) => x.clone(),
        Err(e) => {
            term::message(&format!("error: setting the card up: {e:#}"));
            return EXIT_DEVICE;
        }
    };
    let geo = armed.geometry.clone();
    let rate = geo.sample_rate_hz;
    let spf = geo.samples_per_frame() as u64;
    let fps = armed.plan.frame_rate_hz;
    term::message(&format!(
        "{} (device {:X}{}): {:.6} MSPS, {} ({} bit, {:.0}% of the card's PCIe link), low-pass {}, analog gain {}, input offset {:+}",
        dev.info().name(),
        dev.info().board,
        if dev.info().channel > 0 { format!(", channel {}", dev.info().channel) } else { String::new() },
        rate / 1e6,
        geo.format.name(),
        geo.format.bits(),
        geo.format.link_load(rate) * 100.0,
        if a.low_pass == 0 { "off".to_string() } else { format!("{} MHz", a.low_pass) },
        a.analog_gain,
        a.input_offset
    ));
    for i in &plan.inputs {
        term::message(&format!(
            "  in{}: {} on ADC{}, offset {:+}, digital gain {} -> {}",
            i.arg.n,
            i.arg.jack,
            i.adc,
            i.arg.offset,
            i.arg.gain,
            i.arg.file.display()
        ));
    }
    for o in &plan.audio {
        let ch = match o.channels.as_slice() {
            [0, 1] => "line-in L+R",
            [0] => "line-in L",
            _ => "line-in R",
        };
        let clock = if a.audio_clock == AudioClockArg::Rf { "locked to the RF clock" } else { "card clock" };
        term::message(&format!("  {ch} ({clock}) -> {}", o.file.display()));
    }

    // Writers.
    let frame_bytes: usize = plan.inputs.iter().map(|i| i.arg.format.bytes(spf as usize)).sum();
    let depth = ((QUEUE_SECONDS * fps).ceil() as usize).min(QUEUE_MAX_BYTES / frame_bytes.max(1)).max(2);
    let mut writers = Vec::new();
    let mut outs = Vec::new();
    let fields = geo.format.fields();
    for (i, f) in plan.inputs.iter().zip(rf_files) {
        let (tx, rx) = mpsc::sync_channel::<Msg>(depth);
        let (back_tx, back_rx) = mpsc::sync_channel::<Vec<u8>>(depth + 2);
        let bytes = Arc::new(AtomicU64::new(0));
        let lost = Arc::new(AtomicU64::new(0));
        let (path, format, b2, sh) = (i.arg.file.clone(), i.arg.format, bytes.clone(), shared.clone());
        let th = thread::Builder::new()
            .name(format!("mwadc-writer-{}", i.arg.n))
            .spawn(move || writer_thread(f, path, format, rx, back_tx, b2, sh))
            .expect("spawning a writer thread");
        writers.push(Writer { path: i.arg.file.clone(), format, bytes, lost: lost.clone(), th });
        let field = *fields.iter().find(|fl| fl.name == ["adc0", "adc1", "adc2"][i.adc]).expect("routed ADC is in the format");
        outs.push(Out { field, format, path: i.arg.file.clone(), tx, back: back_rx, owed: 0, lost, unreported: 0, last_report: None });
    }

    // Settle.
    if a.settle > 0.0 {
        let t0 = Instant::now();
        while t0.elapsed().as_secs_f64() < a.settle && !stopped() {
            term::status(&format!("settling: {:.0} s left", (a.settle - t0.elapsed().as_secs_f64()).max(0.0)));
            thread::sleep(Duration::from_millis(200));
        }
        term::status("");
    }
    if stopped() {
        drop(outs);
        finish_writers(writers);
        term::end_status();
        return EXIT_CANCELLED;
    }

    // Audio, then RF.
    let complete = Arc::new(AtomicBool::new(false));
    let audio = if audio_files.is_empty() {
        None
    } else {
        let files = AudioFiles { files: audio_files, buf: Vec::new(), complete: complete.clone(), shared: shared.clone(), rate: AUDIO_HZ, position: 0 };
        let sink: Box<dyn AudioSink> = match a.audio_clock {
            AudioClockArg::Rf => Box::new(LockedSink::new(dev.rf_clock(), Box::new(files))),
            AudioClockArg::Card => Box::new(files),
        };
        match mwadc_core::win::AudioStream::start(dev.channel().index, sink) {
            Ok(s) => Some(s),
            Err(e) => {
                term::message(&format!("error: starting the line-in: {e:#}"));
                drop(outs);
                finish_writers(writers);
                return EXIT_DEVICE;
            }
        }
    };
    let pool = ((POOL_SECONDS * fps).ceil() as usize).min(POOL_MAX_BYTES / geo.frame_bytes.max(1)).max(POOL_MIN);
    let frames = a.stop_after.map(|s| (s as f64 * fps).ceil().max(1.0) as u64);
    let sink = Sink { outs, codes: Vec::new(), spf, rate, position: 0, shared: shared.clone() };
    let opts = StreamOptions { frames, pool, stall: Duration::from_secs_f64(a.stall_timeout), stop: stop.clone(), ..Default::default() };
    let stream = match dev.stream(Box::new(sink), opts) {
        Ok(s) => s,
        Err(e) => {
            term::message(&format!("error: starting the capture: {e:#}"));
            if let Some(s) = audio {
                let _ = s.stop();
            }
            finish_writers(writers);
            return EXIT_DEVICE;
        }
    };

    // Status line until the stream ends.
    let mut volumes: BTreeMap<PathBuf, f64> = BTreeMap::new();
    for w in &writers {
        *volumes.entry(disk::volume_of(&w.path)).or_default() += rate * w.format.bytes_per_sample();
    }
    for o in &plan.audio {
        *volumes.entry(disk::volume_of(&o.file)).or_default() += AUDIO_HZ * (audiofile::BITS / 8) as f64 * o.channels.len() as f64;
    }
    let mut low_space_reported = false;
    while stream.is_running() {
        let (mut line, low) = status_line(&shared, &writers, &volumes, spf, rate, a.stop_after);
        if let Ok(t) = dev.temperature() {
            line += &format!("  FPGA {t:.0} C");
        }
        term::status(&line);
        if let Some(v) = low.filter(|_| !low_space_reported) {
            low_space_reported = true;
            shared.fail(format!("{} is nearly full: stopping", v.display()));
        }
        thread::sleep(Duration::from_millis(500));
    }
    let sum = stream.wait();

    // Audio: let the part covering the last RF frame in, then stop.
    if let Some(s) = audio {
        if a.audio_clock == AudioClockArg::Rf && !shared.failed.load(Ordering::Relaxed) {
            let t0 = Instant::now();
            while !complete.load(Ordering::Relaxed) && t0.elapsed() < Duration::from_secs(2) && s.is_running() {
                thread::sleep(Duration::from_millis(10));
            }
            if !complete.load(Ordering::Relaxed) {
                term::message("!! audio: the line-in did not reach the end of the RF capture; the audio files end early");
            }
        }
        if let Err(e) = s.stop() {
            shared.fail(format!("audio: {e:#}"));
        }
    }
    let sum = match sum {
        Ok(s) => s,
        Err(e) => {
            shared.fail(format!("capture: {e:#}"));
            Summary::default()
        }
    };
    if sum.stalled {
        shared.fail(format!("the card stopped delivering frames (none for {:.0} s, --stall-timeout)", a.stall_timeout));
    }

    // Writers drain what they still hold.
    let bytes: u64 = writers.iter().map(|w| w.bytes.load(Ordering::Relaxed)).sum::<u64>() + shared.audio_bytes.load(Ordering::Relaxed);
    let disk_lost: u64 = writers.iter().map(|w| w.lost.load(Ordering::Relaxed)).sum();
    term::status(&format!("finishing the files ({} written so far)", term::size(bytes)));
    finish_writers(writers);
    let (line, _) = (final_line(&shared, disk_lost, spf, rate), ());
    term::status(&line);
    term::end_status();

    let card_lost = shared.card_lost.load(Ordering::Relaxed) + shared.torn.load(Ordering::Relaxed);
    let audio_lost = shared.audio_lost.load(Ordering::Relaxed);
    if shared.failed.load(Ordering::Relaxed) || card_lost + disk_lost + audio_lost > 0 {
        EXIT_LOST
    } else if stopped() {
        EXIT_CANCELLED
    } else {
        EXIT_OK
    }
}

fn finish_writers(writers: Vec<Writer>) {
    for w in writers {
        match w.th.join() {
            Ok(Ok(())) => {}
            Ok(Err(_)) => {} // reported by the writer
            Err(_) => term::message(&format!("!! the writer for {} crashed", w.path.display())),
        }
    }
}

/// The status line, and the volume that is nearly full (if one is).
fn status_line(shared: &Shared, writers: &[Writer], volumes: &BTreeMap<PathBuf, f64>, spf: u64, rate: f64, stop_after: Option<u64>) -> (String, Option<PathBuf>) {
    let frames = shared.frames.load(Ordering::Relaxed) + shared.card_lost.load(Ordering::Relaxed);
    let t = (frames * spf) as f64 / rate;
    let bytes: u64 = writers.iter().map(|w| w.bytes.load(Ordering::Relaxed)).sum::<u64>() + shared.audio_bytes.load(Ordering::Relaxed);
    let card = shared.card_lost.load(Ordering::Relaxed) + shared.torn.load(Ordering::Relaxed);
    let disk_lost: u64 = writers.iter().map(|w| w.lost.load(Ordering::Relaxed)).sum();
    let audio = shared.audio_lost.load(Ordering::Relaxed);
    let mut s = term::hms(t);
    if let Some(total) = stop_after {
        s += &format!(" / {}", term::hms(total as f64));
    }
    s += &format!("  {}  lost: card {card}, disk {disk_lost}", term::size(bytes));
    if audio > 0 {
        s += &format!(", audio {audio}");
    }
    // The drive that fills first.
    let mut worst: Option<(f64, &Path, u64)> = None;
    let mut low = None;
    for (v, &bps) in volumes {
        let Some(free) = disk::free_bytes(v) else { continue };
        if free < LOW_SPACE {
            low = Some(v.clone());
        }
        let left = free as f64 / bps.max(1.0);
        if worst.is_none_or(|(l, _, _)| left < l) {
            worst = Some((left, v, free));
        }
    }
    if let Some((left, v, free)) = worst {
        s += &format!("  {} free on {}, {} left", term::size(free), v.display().to_string().trim_end_matches('\\'), term::hms(left));
    }
    (s, low)
}

fn final_line(shared: &Shared, disk_lost: u64, spf: u64, rate: f64) -> String {
    let frames = shared.frames.load(Ordering::Relaxed);
    let card = shared.card_lost.load(Ordering::Relaxed);
    let torn = shared.torn.load(Ordering::Relaxed);
    let audio = shared.audio_lost.load(Ordering::Relaxed);
    let mut s = format!("captured {} ({} frames)", term::hms(((frames + card) * spf) as f64 / rate), frames + card);
    if card + torn + disk_lost + audio == 0 {
        s += ", nothing lost";
    } else {
        s += &format!("; lost: {card} frame(s) at the card, {torn} torn, {disk_lost} at the drive, {audio} audio block(s)");
    }
    s
}
