//! mwadc's command line: options, their checks, and the capture plan they give (which ADC
//! carries which input, the card settings, the files). Runs on any OS so it can be tested.

use std::path::{Path, PathBuf};

use anyhow::{bail, Context, Result};
use clap::{Parser, ValueEnum};

use mwadc_core::adv7842::{self, AA_FC_MHZ, CENTRE_MAX, GAIN_DEFAULT, GAIN_MAX, REACH};
use mwadc_core::board::{Board, JACKS};
use mwadc_core::config::CaptureConfig;
use mwadc_core::fourcc::Format;

use crate::audiofile::AudioFile;
use crate::encode::SampleFormat;
use crate::CardArgs;

/// Sample rates (MSPS) as MISRC-GUI offers them; above 100 (120 at 8 bits) only one input, on ADC0.
pub const RATES_MSPS: [u32; 9] = [20, 40, 50, 64, 80, 100, 120, 140, 160];
/// Highest rate with RG10 (all three ADCs); above it only Y16 (ADC0 alone), which one input on ADC0 uses at every rate.
pub const RG10_MAX_MSPS: u32 = 100;
/// Highest rate for two or three inputs at 8 bits (RGB24, 3 bytes per sample).
pub const RGB24_MAX_MSPS: u32 = 120;
pub const INPUT_OFFSETS: [i32; 4] = [120, 60, 0, -60];
pub const MAX_INPUTS: usize = 3;
/// Highest digital gain (1.0 = the ADC's own scale on every ADC).
pub const DIGITAL_GAIN_MAX: f64 = 4.0;

#[derive(Clone, Copy, Debug, PartialEq, Eq, ValueEnum)]
pub enum AudioClockArg {
    /// Resampled onto the RF sample clock: sample 0 at RF sample 0, exactly 48000 samples per
    /// second of RF samples, so audio and RF stay in step for any length
    Rf,
    /// The card's own audio clock (free-running: drifts ~65 ppm against the RF)
    Card,
}

const AFTER_HELP: &str = "\
Inputs: component-y component-pr component-pb svideo-y svideo-c composite (HDMI, AIO) and vga-r vga-g vga-b
(DVI, Dual DVI, AIO). Each input goes to one of the three ADCs; mwadc picks them: --in1 gets ADC0 when it
can (its full 10 bits; ADC1/ADC2 deliver 9), the others the ADCs that are left. --inN-adc overrides that.

RF files: the format comes from the extension: .s16 (signed 16-bit, vhs-decode's default), .u16, .u8
(rounded to 8 bits) or .lds (10-bit packed, Domesday Duplicator). Frames the card or the drive could not
deliver are filled with the centre code (no signal), so every file keeps its length and stays in step
with the others and the audio; each loss is reported on stderr.

Audio: --a1-file is the line-in's left channel, --a2-file the right. Give both the same path for one
stereo file. 24-bit PCM: .wav as WAV (RF64 past 4 GiB), any other extension raw little-endian s24.

Exit codes: 0 ok, 1 usage error, 2 device or set-up error, 4 the capture lost data or ended abnormally,
130 stopped with Ctrl-C (the files are finished first).

Example: mwadc --sample-rate 40 --in1 composite --in1-file vhs.u8 --a1-file audio.wav --a2-file audio.wav --stop-after 03:00:00";

#[derive(Parser, Clone, Debug)]
#[command(
    name = "mwadc",
    version,
    about = "Capture raw ADC samples from a Magewell Pro Capture HDMI, DVI, Dual DVI or AIO to files. Ctrl-C stops.",
    after_help = AFTER_HELP
)]
pub struct CaptureArgs {
    #[command(flatten)]
    pub card: CardArgs,

    /// Sample rate in MSPS [possible values: 20, 40, 50, 64, 80, 100, 120, 140, 160]; above 100 (120 with --bit-depth 8)
    /// only one input, on ADC0
    #[arg(long, value_name = "MSPS", default_value_t = 40)]
    pub sample_rate: u32,
    /// Bits per sample on the card's PCIe link with two or more inputs: 10, or 8 (the top 8 bits, 3 bytes per sample
    /// instead of 4: up to 120 MSPS, and more headroom at 80-100 MSPS). One input on ADC0 always travels at 10 bits
    /// (Y16, read as fast as 8 bits would be)
    #[arg(long, value_name = "BITS", default_value_t = 10, value_parser = clap::value_parser!(u8).range(8..=10))]
    pub bit_depth: u8,
    /// Analog low-pass before the ADCs, shared for all ADCs, corner in MHz: 0 (off) or one of 10 12 14 16 27 32 36 41 59 69 80 91 95 109 126 145.
    /// Weak, and introduces a small amount of noise: an external LPF is recommended instead. See docs/16
    #[arg(long, value_name = "MHZ", default_value_t = 0)]
    pub low_pass: u32,
    /// Analog gain shared by all ADCs, 0-31 (31 = normal input range, 0 = about 1.9x wider)
    #[arg(long, value_name = "0-31", default_value_t = 31, value_parser = clap::value_parser!(u8).range(0..=31))]
    pub analog_gain: u8,
    /// Analog input offset shared by all ADCs, in ADC codes: 120, 60, 0 or -60
    #[arg(long, value_name = "CODES", default_value_t = 120, allow_negative_numbers = true)]
    pub input_offset: i32,
    /// Stop after this much has been captured; without it, capture until Ctrl-C. Accepts HH:MM:SS (01:30:00),
    /// units (1h30m, 1h2m3s, 90m, 80s) or bare seconds (80). Ends at the end of the card frame that reaches it
    /// (frames are about 0.03-0.2 s)
    #[arg(long, value_name = "DURATION", value_parser = parse_duration)]
    pub stop_after: Option<u64>,
    /// Seconds to wait after setting the card up before recording (inputs drift for 1-2 minutes after a change)
    #[arg(long, value_name = "SECONDS", default_value_t = 0.0)]
    pub settle: f64,
    /// Give up when the card delivers no new frame for this many seconds. A shorter pause is survived:
    /// the frames it skipped are filled with the centre code and reported as lost at the card. At a
    /// stall the card's state is printed (docs/09 Q14)
    #[arg(long, value_name = "SECONDS", default_value_t = 3.0)]
    pub stall_timeout: f64,
    /// Clock of the audio files
    #[arg(long, value_enum, default_value_t = AudioClockArg::Rf)]
    pub audio_clock: AudioClockArg,
    /// Replace output files that already exist (without it, mwadc refuses to start)
    #[arg(long)]
    pub overwrite: bool,

    /// Input 1, e.g. component-y (see below)
    #[arg(long, value_name = "INPUT", help_heading = "Input 1")]
    pub in1: Option<String>,
    /// ADC for input 1 (ADC0, ADC1 or ADC2) instead of the automatic choice
    #[arg(long, value_name = "ADCn", help_heading = "Input 1", value_parser = parse_adc)]
    pub in1_adc: Option<usize>,
    /// Offset in ADC codes, -511..512: the ADC level shown at the centre of the output is 512 - offset
    #[arg(long, value_name = "CODES", default_value_t = 0, allow_negative_numbers = true, help_heading = "Input 1")]
    pub in1_offset: i32,
    /// Digital gain around the centre, 0-4 (1 = the ADC's own scale)
    #[arg(long, value_name = "GAIN", default_value_t = 1.0, help_heading = "Input 1")]
    pub in1_digital_gain: f64,
    /// Output file for input 1 (.s16, .u16, .u8 or .lds)
    #[arg(long, value_name = "PATH", help_heading = "Input 1")]
    pub in1_file: Option<PathBuf>,

    /// Input 2
    #[arg(long, value_name = "INPUT", help_heading = "Input 2")]
    pub in2: Option<String>,
    /// ADC for input 2
    #[arg(long, value_name = "ADCn", help_heading = "Input 2", value_parser = parse_adc)]
    pub in2_adc: Option<usize>,
    /// Offset for input 2
    #[arg(long, value_name = "CODES", default_value_t = 0, allow_negative_numbers = true, help_heading = "Input 2")]
    pub in2_offset: i32,
    /// Digital gain for input 2
    #[arg(long, value_name = "GAIN", default_value_t = 1.0, help_heading = "Input 2")]
    pub in2_digital_gain: f64,
    /// Output file for input 2
    #[arg(long, value_name = "PATH", help_heading = "Input 2")]
    pub in2_file: Option<PathBuf>,

    /// Input 3
    #[arg(long, value_name = "INPUT", help_heading = "Input 3")]
    pub in3: Option<String>,
    /// ADC for input 3
    #[arg(long, value_name = "ADCn", help_heading = "Input 3", value_parser = parse_adc)]
    pub in3_adc: Option<usize>,
    /// Offset for input 3
    #[arg(long, value_name = "CODES", default_value_t = 0, allow_negative_numbers = true, help_heading = "Input 3")]
    pub in3_offset: i32,
    /// Digital gain for input 3
    #[arg(long, value_name = "GAIN", default_value_t = 1.0, help_heading = "Input 3")]
    pub in3_digital_gain: f64,
    /// Output file for input 3
    #[arg(long, value_name = "PATH", help_heading = "Input 3")]
    pub in3_file: Option<PathBuf>,

    /// Line-in left channel: .wav or raw s24 file (the same path as --a2-file: one stereo file)
    #[arg(long, value_name = "PATH", help_heading = "Audio")]
    pub a1_file: Option<PathBuf>,
    /// Line-in right channel
    #[arg(long, value_name = "PATH", help_heading = "Audio")]
    pub a2_file: Option<PathBuf>,
}

/// A duration to seconds: `HH:MM:SS` (MarvinCapture's format, minutes and seconds 0-59), `1h2m3s` /
/// `90m` / `80s` (each of h, m, s at most once, in that order, any size), or a bare number of seconds.
pub fn parse_duration(s: &str) -> Result<u64, String> {
    let t = s.trim();
    let bad = || format!("expected a duration like 01:30:00, 1h30m, 80s or 80 (seconds), got '{s}'");
    let big = || format!("duration '{s}' is too large");
    let digits = |x: &str| !x.is_empty() && x.bytes().all(|b| b.is_ascii_digit());
    let total = if t.contains(':') {
        let p: Vec<&str> = t.split(':').collect();
        if p.len() != 3 || !p.iter().all(|x| digits(x)) {
            return Err(bad());
        }
        let n = |x: &str| x.parse::<u64>().map_err(|_| big());
        let (h, m, sec) = (n(p[0])?, n(p[1])?, n(p[2])?);
        let total = h.checked_mul(3600).and_then(|v| v.checked_add(m * 60)).and_then(|v| v.checked_add(sec)).ok_or_else(big)?;
        let hint = format!("did you mean {:02}:{:02}:{:02}?", total / 3600, total / 60 % 60, total % 60);
        if m > 59 {
            return Err(format!("minutes must be 0-59; {hint}"));
        }
        if sec > 59 {
            return Err(format!("seconds must be 0-59; {hint}"));
        }
        total
    } else if digits(t) {
        t.parse::<u64>().map_err(|_| big())?
    } else {
        // 1h2m3s: digits then a unit letter, units in decreasing order, each once.
        let mut rest = t.to_ascii_lowercase();
        let mut total = 0u64;
        let mut last: Option<u8> = None;
        while !rest.is_empty() {
            let d = rest.bytes().take_while(u8::is_ascii_digit).count();
            let unit = rest.as_bytes().get(d).copied();
            let (rank, mul) = match unit {
                Some(b'h') => (0, 3600),
                Some(b'm') => (1, 60),
                Some(b's') => (2, 1),
                _ => return Err(bad()),
            };
            if d == 0 || last.is_some_and(|l| rank <= l) {
                return Err(bad());
            }
            let v: u64 = rest[..d].parse().map_err(|_| big())?;
            total = v.checked_mul(mul).and_then(|x| total.checked_add(x)).ok_or_else(big)?;
            last = Some(rank);
            rest = rest[d + 1..].to_string();
        }
        total
    };
    if total == 0 {
        return Err(format!("the duration must be longer than zero, got '{s}'"));
    }
    Ok(total)
}

fn parse_adc(s: &str) -> Result<usize, String> {
    let l = s.trim().to_ascii_lowercase();
    match l.strip_prefix("adc").unwrap_or(&l) {
        "0" => Ok(0),
        "1" => Ok(1),
        "2" => Ok(2),
        _ => Err(format!("expected ADC0, ADC1 or ADC2, got '{s}'")),
    }
}

/// One RF input as given on the command line.
#[derive(Clone, Debug)]
pub struct InputArg {
    /// 1-based, as on the command line.
    pub n: usize,
    pub jack: &'static str,
    pub pin: u8,
    pub adc: Option<usize>,
    pub offset: i32,
    pub gain: f64,
    pub file: PathBuf,
    pub format: SampleFormat,
}

/// One RF input with its ADC.
#[derive(Clone, Debug)]
pub struct Input {
    pub arg: InputArg,
    pub adc: usize,
}

/// One audio file and the line-in channels it holds (0 = left, 1 = right).
#[derive(Clone, Debug)]
pub struct AudioOut {
    pub file: PathBuf,
    pub channels: Vec<usize>,
}

/// Everything the capture needs, checked.
#[derive(Clone, Debug)]
pub struct Plan {
    pub inputs: Vec<Input>,
    pub audio: Vec<AudioOut>,
    pub rate_hz: f64,
    pub format: Format,
    pub config: CaptureConfig,
}

impl Plan {
    pub fn all_files(&self) -> Vec<&Path> {
        self.inputs.iter().map(|i| i.arg.file.as_path()).chain(self.audio.iter().map(|a| a.file.as_path())).collect()
    }
}

/// Same file? Compared as absolute paths, ignoring case (Windows).
fn same_file(a: &Path, b: &Path) -> bool {
    let abs = |p: &Path| std::path::absolute(p).unwrap_or_else(|_| p.to_path_buf()).to_string_lossy().to_ascii_lowercase().replace('/', "\\");
    abs(a) == abs(b)
}

fn jack(s: &str, n: usize) -> Result<&'static mwadc_core::board::Jack> {
    let l = s.trim().to_ascii_lowercase();
    JACKS
        .iter()
        .find(|j| j.name == l)
        .with_context(|| format!("--in{n}: unknown input '{s}'; inputs: {}", JACKS.iter().map(|j| j.name).collect::<Vec<_>>().join(", ")))
}

/// ADC for each input: fixed ones as given, then the rest so that the earliest input gets the
/// lowest ADC it can reach (ADC0 is the full-resolution one). `adc0_only`: Y16, one input on ADC0.
pub fn route(inputs: &[InputArg], adc0_only: bool) -> Result<Vec<usize>> {
    for i in inputs {
        if let Some(a) = i.adc {
            if !REACH[a].contains(&i.pin) {
                bail!("--in{} {} cannot go to ADC{a}; it reaches {}", i.n, i.jack, reach_list(i.pin));
            }
        }
    }
    // At most 3 inputs: try every assignment, keep the first in lexicographic order.
    let mut best: Option<Vec<usize>> = None;
    let mut cur = Vec::new();
    fn go(inputs: &[InputArg], adc0_only: bool, cur: &mut Vec<usize>, best: &mut Option<Vec<usize>>) {
        if best.is_some() {
            return;
        }
        let k = cur.len();
        if k == inputs.len() {
            *best = Some(cur.clone());
            return;
        }
        #[allow(clippy::needless_range_loop)]
        for a in 0..3 {
            let i = &inputs[k];
            if cur.contains(&a) || !REACH[a].contains(&i.pin) || i.adc.is_some_and(|f| f != a) || (adc0_only && a != 0) {
                continue;
            }
            cur.push(a);
            go(inputs, adc0_only, cur, best);
            cur.pop();
        }
    }
    go(inputs, adc0_only, &mut cur, &mut best);
    best.with_context(|| {
        let each: Vec<String> = inputs.iter().map(|i| format!("--in{} {} reaches {}", i.n, i.jack, reach_list(i.pin))).collect();
        format!("these inputs cannot each get an ADC of their own: {}", each.join("; "))
    })
}

fn reach_list(pin: u8) -> String {
    (0..3).filter(|&a| REACH[a].contains(&pin)).map(|a| format!("ADC{a}")).collect::<Vec<_>>().join(", ")
}

impl CaptureArgs {
    fn input_args(&self) -> Result<Vec<InputArg>> {
        let raw = [
            (1, &self.in1, self.in1_adc, self.in1_offset, self.in1_digital_gain, &self.in1_file),
            (2, &self.in2, self.in2_adc, self.in2_offset, self.in2_digital_gain, &self.in2_file),
            (3, &self.in3, self.in3_adc, self.in3_offset, self.in3_digital_gain, &self.in3_file),
        ];
        let mut v = Vec::new();
        for (n, name, adc, offset, gain, file) in raw {
            let (name, file) = match (name, file) {
                (Some(i), Some(f)) => (i, f),
                (None, None) => {
                    if adc.is_some() || offset != 0 || gain != 1.0 {
                        bail!("--in{n}-* options given without --in{n}");
                    }
                    continue;
                }
                (Some(_), None) => bail!("--in{n} needs --in{n}-file"),
                (None, Some(_)) => bail!("--in{n}-file needs --in{n}"),
            };
            let j = jack(name, n)?;
            if !(-511..=512).contains(&offset) {
                bail!("--in{n}-offset must be -511..512, got {offset}");
            }
            if !(0.0..=DIGITAL_GAIN_MAX).contains(&gain) || gain.is_nan() {
                bail!("--in{n}-digital-gain must be 0..{DIGITAL_GAIN_MAX}, got {gain}");
            }
            v.push(InputArg { n, jack: j.name, pin: j.pin, adc, offset, gain, file: file.clone(), format: SampleFormat::from_path(file)? });
        }
        Ok(v)
    }

    fn audio_outs(&self) -> Vec<AudioOut> {
        match (&self.a1_file, &self.a2_file) {
            (Some(a), Some(b)) if same_file(a, b) => vec![AudioOut { file: a.clone(), channels: vec![0, 1] }],
            (a, b) => [(a, 0), (b, 1)].into_iter().filter_map(|(f, c)| f.as_ref().map(|f| AudioOut { file: f.clone(), channels: vec![c] })).collect(),
        }
    }

    /// Check everything that does not need the card.
    pub fn plan(&self) -> Result<Plan> {
        if !RATES_MSPS.contains(&self.sample_rate) {
            bail!("--sample-rate must be one of {} (MSPS), got {}", RATES_MSPS.map(|r| r.to_string()).join(", "), self.sample_rate);
        }
        if self.low_pass != 0 && !AA_FC_MHZ.contains(&(self.low_pass as u16)) {
            bail!("--low-pass must be 0 (off) or one of {} (MHz), got {}", AA_FC_MHZ.map(|r| r.to_string()).join(", "), self.low_pass);
        }
        let io = adv7842::input_offset_field(self.input_offset)
            .with_context(|| format!("--input-offset must be one of {}, got {}", INPUT_OFFSETS.map(|r| r.to_string()).join(", "), self.input_offset))?;
        if !(self.settle >= 0.0 && self.settle.is_finite()) {
            bail!("--settle must be 0 or more seconds");
        }
        if !(self.stall_timeout >= 1.0 && self.stall_timeout <= 3600.0) {
            bail!("--stall-timeout must be 1 to 3600 seconds");
        }
        let args = self.input_args()?;
        if args.is_empty() {
            bail!("nothing to capture: give at least --in1 and --in1-file (mwadc --help)");
        }
        if self.bit_depth != 8 && self.bit_depth != 10 {
            bail!("--bit-depth must be 10 or 8, got {}", self.bit_depth);
        }
        let bits8 = self.bit_depth == 8;
        let wide_max = if bits8 { RGB24_MAX_MSPS } else { RG10_MAX_MSPS };
        let fast = self.sample_rate > wide_max;
        if fast && args.len() > 1 {
            let hint = if bits8 { "" } else { " (--bit-depth 8 allows two or three inputs up to 120 MSPS)" };
            bail!("above {wide_max} MSPS the card carries one input (on ADC0): give only --in1{hint}");
        }
        let adcs = route(&args, fast).map_err(|e| if fast { e.context(format!("above {wide_max} MSPS the input must reach ADC0")) } else { e })?;
        // One input on ADC0 travels as Y16 at every rate: half the bytes of RG10, so the card is
        // read in about half the frame period and catches up after a stall far sooner (docs/11 §4).
        let y16 = adcs == [0];
        if bits8 && y16 {
            bail!("--bit-depth 8 is for two or more inputs: one input on ADC0 travels as Y16, which the card reads as fast as 8 bits; for 8-bit files use a .u8 file");
        }
        let inputs: Vec<Input> = args.into_iter().zip(adcs).map(|(arg, adc)| Input { arg, adc }).collect();
        let audio = self.audio_outs();

        // No file twice (two RF inputs never share one: one file holds one input).
        let files: Vec<(&Path, String)> = inputs
            .iter()
            .map(|i| (i.arg.file.as_path(), format!("--in{}-file", i.arg.n)))
            .chain(audio.iter().map(|a| (a.file.as_path(), if a.channels.len() == 2 { "--a1-file/--a2-file".into() } else { format!("--a{}-file", a.channels[0] + 1) })))
            .collect();
        for (k, (a, na)) in files.iter().enumerate() {
            for (b, nb) in &files[k + 1..] {
                if same_file(a, b) {
                    bail!("{na} and {nb} name the same file ({}); every input needs a file of its own", a.display());
                }
            }
            if AudioFile::is_wav(a) && na.starts_with("--in") {
                bail!("{na}: RF files are .s16, .u16, .u8 or .lds, not .wav");
            }
        }

        let mut c = CaptureConfig { adc: [0; 3], ..CaptureConfig::default() };
        c.rate_hz = self.sample_rate as f64 * 1e6;
        c.format = if y16 {
            Format::Y16
        } else if bits8 {
            Format::Rgb24
        } else {
            Format::Rgb10
        };
        c.aa_enable = [self.low_pass != 0; 3];
        if self.low_pass != 0 {
            c.aa_bw = adv7842::aa_index_for_mhz(self.low_pass as f64);
        }
        c.afe_gain = self.analog_gain;
        c.input_offset = io;
        c.audio = !audio.is_empty();
        for i in &inputs {
            c.adc[i.adc] = i.arg.pin;
            // The digital gain is normalised per ADC: 1.0 = the ADC's own scale (ADC1/ADC2 arrive
            // with 2x scale, so their register value is half).
            let g = (i.arg.gain * GAIN_DEFAULT[i.adc] as f64).round().min(GAIN_MAX as f64);
            c.gain[i.adc] = Some(g as u16);
            c.centre[i.adc] = Some(((512 - i.arg.offset) * 4).clamp(0, CENTRE_MAX as i32) as u16);
        }
        c.validate()?;
        Ok(Plan { inputs, audio, rate_hz: c.rate_hz, format: c.format, config: c })
    }
}

/// Checks that need the card: its jacks and its line-in.
pub fn check_card(plan: &Plan, board: Option<Board>) -> Result<()> {
    let Some(b) = board else { return Ok(()) };
    for i in &plan.inputs {
        if !b.pins().contains(&i.arg.pin) {
            bail!("--in{}: the {} has no {} input; it has {}", i.arg.n, b.name(), i.arg.jack, b.jacks().map(|j| j.name).collect::<Vec<_>>().join(", "));
        }
    }
    if !plan.audio.is_empty() && !b.has_line_in() {
        bail!("the {} has no analog line-in (its audio comes over HDMI only): drop --a1-file/--a2-file", b.name());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parse(a: &[&str]) -> Result<Plan> {
        let mut v = vec!["mwadc"];
        v.extend_from_slice(a);
        CaptureArgs::try_parse_from(v).map_err(|e| anyhow::anyhow!("{e}"))?.plan()
    }

    #[test]
    fn cli_definition() {
        use clap::CommandFactory;
        CaptureArgs::command().debug_assert();
    }

    #[test]
    fn durations() {
        assert_eq!(parse_duration("01:02:03"), Ok(3723));
        assert_eq!(parse_duration("100:00:00"), Ok(360_000));
        for bad in ["1:2", "00:60:00", "00:00:00", "aa:00:00", "00:00:01:00", "-1:00:00", "", "0", "0s", "s", "1x", "1s2m", "1m1m", "1h 2m", "1.5s", "99999999999999999999s"] {
            assert!(parse_duration(bad).is_err(), "{bad}");
        }
        assert_eq!(parse_duration("80s"), Ok(80));
        assert_eq!(parse_duration("80"), Ok(80));
        assert_eq!(parse_duration("1m30s"), Ok(90));
        assert_eq!(parse_duration("2h"), Ok(7200));
        assert_eq!(parse_duration("1h2m3s"), Ok(3723));
        assert_eq!(parse_duration("90M"), Ok(5400));
        assert_eq!(parse_duration(" 00:00:10 "), Ok(10));
        assert_eq!(parse_duration("00:00:60").unwrap_err(), "seconds must be 0-59; did you mean 00:01:00?");
        assert_eq!(parse_duration("00:60:00").unwrap_err(), "minutes must be 0-59; did you mean 01:00:00?");
        assert_eq!(parse_duration("01:75:10").unwrap_err(), "minutes must be 0-59; did you mean 02:15:10?");
    }

    #[test]
    fn duration_errors_name_the_forms() {
        let e = parse_duration("abc").unwrap_err();
        assert!(e.contains("01:30:00") && e.contains("80s"), "{e}");
    }

    #[test]
    fn single_input_gets_adc0() {
        let p = parse(&["--in1", "component-y", "--in1-file", "y.s16"]).unwrap();
        assert_eq!(p.inputs[0].adc, 0);
        assert_eq!(p.config.adc, [4, 0, 0]);
        assert_eq!(p.format, Format::Y16, "one input on ADC0: Y16 at every rate");
        assert_eq!(p.config.input_offset, 0, "+120 is field 0");
        assert_eq!(p.config.afe_gain, 31);
        assert_eq!(p.config.gain[0], Some(0x100));
        assert_eq!(p.config.centre[0], Some(2048));
    }

    #[test]
    fn routing() {
        // S-video C reaches ADC2 only; composite ADC0/ADC1.
        let p = parse(&["--in1", "svideo-c", "--in1-file", "c.s16", "--in2", "svideo-y", "--in2-file", "y.s16"]).unwrap();
        assert_eq!((p.inputs[0].adc, p.inputs[1].adc), (2, 0));
        let p = parse(&["--in1", "composite", "--in1-file", "a.u8", "--in2", "component-y", "--in2-file", "b.u8", "--in3", "component-pb", "--in3-file", "c.lds"]).unwrap();
        assert_eq!(p.inputs.iter().map(|i| i.adc).collect::<Vec<_>>(), vec![0, 1, 2]);
        // Component Y reaches all three; with ADC0 fixed for in2, in1 takes ADC1.
        let p = parse(&["--in1", "component-y", "--in1-file", "a.s16", "--in2", "composite", "--in2-adc", "ADC0", "--in2-file", "b.s16"]).unwrap();
        assert_eq!((p.inputs[0].adc, p.inputs[1].adc), (1, 0));
        // Pb and S-video C both need ADC2.
        let e = parse(&["--in1", "component-pb", "--in1-file", "a.s16", "--in2", "svideo-c", "--in2-file", "b.s16"]).unwrap_err();
        assert!(e.to_string().contains("cannot each get an ADC"), "{e}");
        assert!(parse(&["--in1", "svideo-c", "--in1-adc", "0", "--in1-file", "a.s16"]).is_err());
    }

    #[test]
    fn levels() {
        let p = parse(&["--in1", "svideo-c", "--in1-file", "c.s16", "--in1-offset", "-100", "--in1-digital-gain", "2.5", "--input-offset", "-60", "--analog-gain", "0", "--low-pass", "41"]).unwrap();
        assert_eq!(p.inputs[0].adc, 2);
        assert_eq!(p.config.gain[2], Some((2.5 * 128.0) as u16), "normalised: ADC2's 1.0 is 0x80");
        assert_eq!(p.config.centre[2], Some(612 * 4));
        assert_eq!(p.config.input_offset, 3);
        assert_eq!(p.config.afe_gain, 0);
        assert_eq!(p.config.aa_enable, [true; 3]);
        assert_eq!(AA_FC_MHZ[p.config.aa_bw as usize], 41);
        let p = parse(&["--in1", "component-y", "--in1-file", "y.s16", "--in1-digital-gain", "4"]).unwrap();
        assert_eq!(p.config.gain[0], Some(GAIN_MAX), "ADC0 tops out at 3.996");
        assert!(parse(&["--in1", "component-y", "--in1-file", "y.s16", "--in1-offset", "513"]).is_err());
        assert!(parse(&["--in1", "component-y", "--in1-file", "y.s16", "--in1-digital-gain", "4.5"]).is_err());
        assert!(parse(&["--in1", "component-y", "--in1-file", "y.s16", "--in1-offset", "1.5"]).is_err());
        assert!(parse(&["--in1", "component-y", "--in1-file", "y.s16", "--low-pass", "40"]).is_err());
        assert!(parse(&["--in1", "component-y", "--in1-file", "y.s16", "--input-offset", "30"]).is_err());
    }

    #[test]
    fn rates() {
        let p = parse(&["--sample-rate", "160", "--in1", "composite", "--in1-file", "a.s16"]).unwrap();
        assert_eq!(p.format, Format::Y16);
        assert_eq!(p.config.adc, [11, 0, 0]);
        assert!(parse(&["--sample-rate", "120", "--in1", "component-pb", "--in1-file", "a.s16"]).is_err(), "Pb cannot reach ADC0");
        assert!(parse(&["--sample-rate", "120", "--in1", "composite", "--in1-file", "a.s16", "--in2", "component-pb", "--in2-file", "b.s16"]).is_err());
        assert!(parse(&["--sample-rate", "28", "--in1", "composite", "--in1-file", "a.s16"]).is_err());
        assert_eq!(parse(&["--sample-rate", "100", "--in1", "composite", "--in1-file", "a.s16"]).unwrap().format, Format::Y16);
        // One input that does not end up on ADC0, or two inputs: RG10.
        assert_eq!(parse(&["--in1", "svideo-c", "--in1-file", "a.s16"]).unwrap().format, Format::Rgb10);
        assert_eq!(parse(&["--in1", "component-y", "--in1-adc", "ADC1", "--in1-file", "a.s16"]).unwrap().format, Format::Rgb10);
        assert_eq!(parse(&["--in1", "composite", "--in1-file", "a.s16", "--in2", "svideo-c", "--in2-file", "b.s16"]).unwrap().format, Format::Rgb10);
    }

    #[test]
    fn eight_bit() {
        let two = ["--in1", "composite", "--in1-file", "a.s16", "--in2", "svideo-c", "--in2-file", "b.s16"];
        let with = |extra: &[&str]| {
            let mut v: Vec<&str> = extra.to_vec();
            v.extend_from_slice(&two);
            parse(&v)
        };
        assert_eq!(with(&["--bit-depth", "8"]).unwrap().format, Format::Rgb24);
        assert_eq!(with(&["--bit-depth", "8", "--sample-rate", "120"]).unwrap().format, Format::Rgb24);
        assert!(with(&["--sample-rate", "120"]).unwrap_err().to_string().contains("--bit-depth 8"));
        assert!(with(&["--bit-depth", "8", "--sample-rate", "140"]).is_err());
        assert!(with(&["--bit-depth", "9"]).is_err());
        // One input on ADC0: Y16 already; 8 bits refused. One input on ADC1: RGB24.
        assert!(parse(&["--bit-depth", "8", "--in1", "composite", "--in1-file", "a.s16"]).is_err());
        assert_eq!(parse(&["--bit-depth", "8", "--in1", "svideo-c", "--in1-file", "a.s16"]).unwrap().format, Format::Rgb24);
    }

    #[test]
    fn files() {
        assert!(parse(&["--in1", "composite"]).is_err());
        assert!(parse(&["--in1-file", "a.s16"]).is_err());
        assert!(parse(&["--in2-offset", "5", "--in1", "composite", "--in1-file", "a.s16"]).is_err());
        assert!(parse(&[]).is_err());
        assert!(parse(&["--in1", "composite", "--in1-file", "a.wav"]).is_err());
        let e = parse(&["--in1", "composite", "--in1-file", "a.s16", "--in2", "component-pb", "--in2-file", "./A.s16"]).unwrap_err();
        assert!(e.to_string().contains("same file"), "{e}");
        let p = parse(&["--in1", "composite", "--in1-file", "a.s16", "--a1-file", "x.wav", "--a2-file", "X.WAV"]).unwrap();
        assert_eq!(p.audio.len(), 1);
        assert_eq!(p.audio[0].channels, vec![0, 1]);
        let p = parse(&["--in1", "composite", "--in1-file", "a.s16", "--a2-file", "r.s24"]).unwrap();
        assert_eq!(p.audio[0].channels, vec![1]);
        assert!(p.config.audio);
        assert!(parse(&["--in1", "composite", "--in1-file", "a.s16", "--a1-file", "a.s16"]).is_err());
        assert!(parse(&["--in1", "vga-r", "--in1-file", "a.s16"]).is_ok());
        assert!(parse(&["--in1", "comp-y", "--in1-file", "a.s16"]).is_err(), "old names are gone");
    }

    #[test]
    fn card_checks() {
        let p = parse(&["--in1", "composite", "--in1-file", "a.s16", "--a1-file", "l.wav"]).unwrap();
        assert!(check_card(&p, Some(Board::Hdmi)).is_ok());
        assert!(check_card(&p, Some(Board::Dvi)).is_err(), "no composite on the DVI");
        let p = parse(&["--in1", "vga-g", "--in1-file", "a.s16", "--a1-file", "l.wav"]).unwrap();
        assert!(check_card(&p, Some(Board::DualDvi)).is_err(), "no line-in");
        assert!(check_card(&p, Some(Board::Aio)).is_ok());
    }
}
