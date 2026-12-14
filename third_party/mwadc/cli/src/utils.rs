//! mwadc-utils: list the cards, inspect one (probe, status, registers) and put a card back to
//! normal after an interrupted capture (reset).

use std::path::{Path, PathBuf};
use std::thread::sleep;
use std::time::Duration;

use anyhow::{Context, Result};
use clap::{Parser, Subcommand};

use mwadc_core::adv7842::{self, Map, CP_MOVED, IO_CP_ADDR};
use mwadc_core::bus::RegBus;
use mwadc_core::log::{self, Level};
use mwadc_core::parse::{parse_u32, parse_u8};
use mwadc_core::say;
use mwadc_core::util::hexdump;
use mwadc_core::win::device::describe_signal;
use mwadc_core::win::ks::KsDevice;
use mwadc_core::win::sdk::{self, api};
use mwadc_core::win::{self, Device};

use crate::{stopped, CardArgs};

#[derive(Parser)]
#[command(
    name = "mwadc-utils",
    version,
    about = "Card utilities for mwadc: list the Magewell Pro Capture cards, inspect one, put it back to normal"
)]
pub struct Cli {
    #[command(flatten)]
    pub card: CardArgs,
    #[command(subcommand)]
    pub cmd: Cmd,
}

#[derive(Subcommand)]
pub enum Cmd {
    /// List the Magewell cards found (a Dual DVI shows both channels)
    List,
    /// Read-only survey: SDK state, ADV7842 registers and map dumps, BAR0
    Probe {
        /// Skip the 256-byte ADV7842 map dumps
        #[arg(long)]
        no_dumps: bool,
        /// Directory for the map dumps
        #[arg(long, default_value = ".")]
        out: PathBuf,
    },
    /// Signal status and lock-related registers (every N seconds with --watch)
    Status {
        #[arg(long, value_name = "SECONDS", default_value_t = 0.0)]
        watch: f64,
    },
    /// ADV7842 register access
    I2c {
        #[command(subcommand)]
        op: I2cOp,
    },
    /// Read FPGA BAR0 registers (known-safe offsets only)
    Bar0 {
        #[arg(value_parser = |s: &str| parse_u32(s).map_err(|e| e.to_string()))]
        off: u32,
        #[arg(default_value_t = 1)]
        count: u32,
    },
    /// Put the card back to normal after an interrupted capture
    Reset,
}

#[derive(Subcommand)]
pub enum I2cOp {
    /// Read registers: i2c read cp 0xbf [count]
    Read {
        map: String,
        #[arg(value_parser = |s: &str| parse_u8(s).map_err(|e| e.to_string()))]
        reg: u8,
        #[arg(default_value_t = 1)]
        count: usize,
    },
    /// Write registers: i2c write cp 0xbf 0x01 [more bytes...]
    Write {
        map: String,
        #[arg(value_parser = |s: &str| parse_u8(s).map_err(|e| e.to_string()))]
        reg: u8,
        #[arg(value_parser = |s: &str| parse_u8(s).map_err(|e| e.to_string()), required = true)]
        vals: Vec<u8>,
    },
    /// Dump whole maps (default io cp afe hdmi) as .bin and .txt
    Dump {
        maps: Vec<String>,
        #[arg(long, default_value = ".")]
        out: PathBuf,
    },
}

/// Core log lines: info to stdout, warnings to stderr.
pub fn install_log() {
    log::set_sink(Some(Box::new(|level, s| {
        if level >= Level::Warn {
            eprintln!("{s}");
        } else if level >= Level::Info {
            println!("{s}");
        }
    })));
}

pub fn run(cli: Cli) -> Result<()> {
    let o = &cli.card;
    match cli.cmd {
        Cmd::List => list(),
        Cmd::Probe { no_dumps, out } => probe(o, no_dumps, &out),
        Cmd::Status { watch } => status(o, watch),
        Cmd::I2c { op } => i2c(o, op),
        Cmd::Bar0 { off, count } => bar0(o, off, count),
        Cmd::Reset => reset(o),
    }
}

// ---------------------------------------------------------------- list / probe / status

fn list() -> Result<()> {
    let devs = win::list(None)?;
    let (a, b, c) = sdk::version();
    say!("LibMWCapture {a}.{b}.{c} ({})", api().path.display());
    list_channels(&devs);
    Ok(())
}

fn list_channels(devs: &[win::DeviceInfo]) {
    say!("{} channel(s)", devs.len());
    for d in devs {
        say!(
            "  device {:X}{}: {} (product {:#x}{}), serial {}, firmware {:#x}, driver {:#x}",
            d.board,
            if d.model == Some(mwadc_core::board::Board::DualDvi) { format!(" --card-channel {}", d.channel) } else { String::new() },
            d.name(),
            d.product_id,
            match d.model.map(|m| m.revision(d.firmware)) {
                Some(Some(r)) => format!(", revision {r}"),
                Some(None) => String::new(),
                None => ", not supported".into(),
            },
            d.serial,
            d.firmware,
            d.driver
        );
    }
}

fn sdk_state(dev: &Device) -> Result<()> {
    let ch = dev.channel();
    let ci = dev.info();
    say!("product {} ({:#x}), serial {}", ci.name(), ci.product_id, ci.serial);
    match ci.model {
        Some(m) => say!(
            "  {}{}; inputs: {}{}",
            m.name(),
            m.revision(ci.firmware).map(|r| format!(" revision {r}")).unwrap_or_default(),
            m.jacks().map(|j| j.name).collect::<Vec<_>>().join(", "),
            if m.has_line_in() { "; line-in" } else { " (no line-in)" }
        ),
        None => say!("  note: not supported by mwadc (needs a Pro Capture HDMI, DVI, Dual DVI or AIO)"),
    }
    let srcs: Vec<String> = ch.input_sources()?.into_iter().map(sdk::input_name).collect();
    say!("SDK inputs offered: {}", srcs.join(", "));
    say!("current input {}, input scan {}", sdk::input_name(ch.input_source()?), ch.input_scan()?);
    let sig = ch.signal()?;
    if sig.state > 0 {
        say!("signal: {}", describe_signal(&sig));
    } else {
        say!("signal: none");
    }
    say!("framestore: {} slots", { ch.buffer_info()?.max_frames });
    say!("custom timings stored: {}", ch.custom_timing_count()?);
    if let Ok(t) = ch.temperature() {
        say!("core temperature: {t:.1} C");
    }
    Ok(())
}

fn i2c_sanity(ks: &mut KsDevice) -> Result<()> {
    let mut b = [0u8; 14];
    ks.i2c_read(Map::Io.addr(), 0xF1, &mut b).context("reading IO 0xF1.. (hidden I2C property)")?;
    let mut ok = 0;
    let mut rows = Vec::new();
    for m in Map::ALL {
        if let Some(r) = m.io_addr_reg() {
            let got = b[(r - 0xF1) as usize];
            ok += (got == m.addr()) as u32;
            rows.push(format!("{}={:#04x}{}", m.name(), got, if got == m.addr() { "" } else { "(!)" }));
        }
    }
    say!("ADV7842 map addresses: {} [{ok}/11 at the defaults]", rows.join(" "));
    if b[(IO_CP_ADDR - 0xF1) as usize] == CP_MOVED {
        say!("  the CP map is moved: an interrupted capture left the card in capture mode; run `mwadc-utils reset`");
    }
    Ok(())
}

fn print_watch_regs(ks: &mut KsDevice) {
    say!("ADV7842 key registers:");
    for &(m, r, what) in adv7842::WATCH {
        match ks.rd(m, r) {
            Ok(v) => say!("  {:<4} {r:#04x} = {v:#04x}  {what}", m.name()),
            Err(e) => say!("  {:<4} {r:#04x} = ?  ({e:#})", m.name()),
        }
    }
}

fn read_map(ks: &mut KsDevice, dev8: u8) -> Result<Vec<u8>> {
    let mut v = vec![0u8; 256];
    for chunk in 0..4 {
        ks.i2c_read(dev8, (chunk * 64) as u8, &mut v[chunk * 64..chunk * 64 + 64])?;
    }
    Ok(v)
}

fn dump_maps(ks: &mut KsDevice, dir: &Path, maps: &[Map]) -> Result<()> {
    std::fs::create_dir_all(dir).with_context(|| format!("creating {}", dir.display()))?;
    for &m in maps {
        match read_map(ks, m.addr()) {
            Ok(v) => {
                let bin = dir.join(format!("adv7842_{}.bin", m.name()));
                std::fs::write(&bin, &v).with_context(|| format!("writing {}", bin.display()))?;
                let txt = dir.join(format!("adv7842_{}.txt", m.name()));
                std::fs::write(&txt, hexdump(0, &v)).with_context(|| format!("writing {}", txt.display()))?;
            }
            Err(e) => say!("  dump of {} failed: {e:#}", m.name()),
        }
    }
    say!("ADV7842 map dumps written to {}", dir.display());
    Ok(())
}

fn bar0_survey(ks: &mut KsDevice) {
    say!("BAR0:");
    let named: &[(u32, &str)] = &[
        (0x08, "product id (0x102 AIO, 0x103 DVI, 0x104 HDMI, 0x107 Dual DVI)"),
        (0x18, "PCIe link status"),
        (0x28, "on-board memory size"),
        (0x3C, "reference clock frequency"),
        (0x2020, "capture control (0 idle, 0x3 writing)"),
    ];
    for &(off, what) in named {
        match ks.bar0_read(off) {
            Ok(v) => say!("  {off:#06x} = {v:#010x}  {what}"),
            Err(e) => say!("  {off:#06x} = ?  ({e:#})"),
        }
    }
}

fn probe(o: &CardArgs, no_dumps: bool, out: &Path) -> Result<()> {
    let mut dev = o.open()?;
    let (a, b, v) = sdk::version();
    say!("LibMWCapture {a}.{b}.{v} ({})", api().path.display());
    list_channels(&win::list(None)?);
    say!("");
    sdk_state(&dev)?;
    say!("");
    i2c_sanity(&mut dev.ks)?;
    print_watch_regs(&mut dev.ks);
    if !no_dumps {
        dump_maps(&mut dev.ks, out, &[Map::Io, Map::Cp, Map::Afe, Map::Hdmi, Map::Sdp, Map::Edid])?;
    }
    say!("");
    bar0_survey(&mut dev.ks);
    Ok(())
}

fn status_line(dev: &mut Device) -> String {
    let st = dev.signal().map(|s| sdk::state_name(s.state)).unwrap_or("?");
    let temp = dev.temperature().map(|t| format!("{t:.1} C")).unwrap_or_else(|_| "?".into());
    let ks = &mut dev.ks;
    let r = |ks: &mut KsDevice, d: u8, reg: u8| ks.rd_raw(d, reg).map(|v| format!("{v:02x}")).unwrap_or_else(|_| "??".into());
    let cp = ks.rd_raw(Map::Io.addr(), IO_CP_ADDR).unwrap_or(Map::Cp.addr());
    let ff = r(ks, cp, 0xFF);
    let io30 = r(ks, Map::Io.addr(), 0x30);
    let ctrl = ks.bar0_read(0x2020).map(|v| format!("{v:#x}")).unwrap_or_else(|_| "?".into());
    format!("state {st} | CP at {cp:#04x}, CP FF {ff} (free-run = bit 4) | IO 30 {io30} (voltage clamp = bit 7) | capture ctrl {ctrl} | FPGA {temp}")
}

fn status(o: &CardArgs, watch: f64) -> Result<()> {
    let mut dev = o.open()?;
    sdk_state(&dev)?;
    loop {
        say!("{}", status_line(&mut dev));
        if watch <= 0.0 || stopped() {
            return Ok(());
        }
        sleep(Duration::from_secs_f64(watch));
    }
}

// ---------------------------------------------------------------- raw register access

fn i2c(o: &CardArgs, op: I2cOp) -> Result<()> {
    let mut dev = o.open()?;
    let ks = &mut dev.ks;
    match op {
        I2cOp::Read { map, reg, count } => {
            let d = adv7842::parse_dev(&map)?;
            let mut b = vec![0u8; count];
            ks.i2c_read(d, reg, &mut b)?;
            say!("{} ({d:#04x})", adv7842::dev_name(d));
            say!("{}", hexdump(reg as u32, &b).trim_end());
        }
        I2cOp::Write { map, reg, vals } => {
            let d = adv7842::parse_dev(&map)?;
            let mut before = vec![0u8; vals.len()];
            ks.i2c_read(d, reg, &mut before)?;
            ks.i2c_write(d, reg, &vals)?;
            say!("{} {reg:#04x}: {before:02x?} -> {vals:02x?}", adv7842::dev_name(d));
        }
        I2cOp::Dump { maps, out } => {
            let maps: Vec<Map> = if maps.is_empty() {
                vec![Map::Io, Map::Cp, Map::Afe, Map::Hdmi]
            } else {
                maps.iter()
                    .map(|m| adv7842::parse_dev(m).and_then(|d| Map::from_addr(d).context("dump takes map names")))
                    .collect::<Result<_>>()?
            };
            dump_maps(ks, &out, &maps)?;
        }
    }
    Ok(())
}

fn bar0(o: &CardArgs, off: u32, count: u32) -> Result<()> {
    let mut dev = o.open()?;
    for i in 0..count {
        let a = off + 4 * i;
        say!("{a:#06x} = {:#010x}", dev.ks.bar0_read(a)?);
    }
    Ok(())
}

// ---------------------------------------------------------------- reset

fn reset(o: &CardArgs) -> Result<()> {
    let mut dev = o.open()?;
    if dev.recover()? {
        return Ok(());
    }
    // Maps at their defaults (any state file was stale and is gone): still re-do the register side
    // of a restore (clamp on, input offset, our custom timings removed) on the current input.
    say!("the maps are at their defaults; re-selecting the current input");
    let input = dev.channel().input_source()?;
    dev.restore_to(input, None, None)
}
