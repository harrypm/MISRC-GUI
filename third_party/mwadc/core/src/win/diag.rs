//! State dump when the card stops delivering frames (docs/09 Q14). It is read the moment the stream
//! gives up, before anything puts the card back, and logged as warnings: the CLI shows them, and the
//! C API forwards them to the host's log.
//!
//! Read-only: SDK queries, I2C reads through a second handle on the driver's hidden KS property
//! (as `mwadc-utils status` does from another process), and BAR0 reads in the known-safe ranges.

use std::thread::sleep;
use std::time::Duration;

use anyhow::Result;

use super::device::describe_signal;
use super::ks::KsDevice;
use super::sdk::Channel;
use crate::adv7842::{Map, Op, Recipe, CP_MOVED, IO_CP_ADDR, IO_EDID_ADDR};
use crate::alias::FakeSync;
use crate::bus::RegBus;
use crate::warn;

/// Where an expected register is read.
#[derive(Clone, Copy, Debug)]
enum At {
    Map(Map),
    /// The real CP, wherever IO 0xFD says it is now.
    RealCp,
    /// The EDID RAM standing in for the CP at 0x44 (the fake STDI bytes).
    StandIn,
}

/// The registers as `arm` left them, to compare the chip with after a stall.
#[derive(Clone, Debug, Default)]
pub struct Expected {
    regs: Vec<(At, u8, u8, u8, String)>,
}

impl Expected {
    /// From the arm recipe (CP writes went to the CP before it was moved) and the fake STDI bytes.
    /// Front-end changes made later while armed are not included.
    pub fn new(recipe: &Recipe, fake: Option<&FakeSync>) -> Expected {
        let at = |m: Map| if m == Map::Cp { At::RealCp } else { At::Map(m) };
        let mut regs = Vec::new();
        for s in recipe.steps() {
            match s.op {
                Op::Write { map, reg, val } => regs.push((at(map), reg, 0xFF, val, s.why)),
                Op::Rmw { map, reg, mask, val } => regs.push((at(map), reg, mask, val & mask, s.why)),
                Op::Seq { map, reg, vals } => {
                    for (i, v) in vals.iter().enumerate() {
                        regs.push((at(map), reg.wrapping_add(i as u8), 0xFF, *v, s.why.clone()));
                    }
                }
            }
        }
        if let Some(Ok(f)) = fake.map(|f| f.regs()) {
            for (reg, val) in f {
                regs.push((At::StandIn, reg, 0xFF, val, "fake STDI readback".into()));
            }
        }
        // A later step may overwrite an earlier one: keep the last of each register.
        let mut seen = std::collections::HashSet::new();
        let mut keep: Vec<_> = regs.into_iter().rev().filter(|(a, r, ..)| seen.insert((format!("{a:?}"), *r))).collect();
        keep.reverse();
        Expected { regs: keep }
    }
}

/// Log the card's state after a stall. Never fails: what cannot be read is reported as such.
pub fn dump(ch: &Channel, exp: Option<&Expected>) {
    let mut out = Vec::new();
    sdk_state(ch, &mut out);
    match KsDevice::open(&ch.path) {
        Ok(mut ks) => {
            if let Err(e) = chip_state(&mut ks, exp, &mut out) {
                out.push(format!("register read failed: {e:#}"));
            }
            fpga_state(&mut ks, &mut out);
        }
        Err(e) => out.push(format!("no register access: {e:#}")),
    }
    warn!("state at the stall (read before the card is put back; docs/09 Q14):");
    for l in out {
        warn!("  stall: {l}");
    }
}

fn sdk_state(ch: &Channel, out: &mut Vec<String>) {
    match ch.signal() {
        Ok(s) => out.push(format!("driver signal: {}", describe_signal(&s))),
        Err(e) => out.push(format!("driver signal: unknown ({e:#})")),
    }
    if let Ok(t) = ch.temperature() {
        out.push(format!("FPGA {t:.1} C"));
    }
    // Is the card still writing frames? Two looks at the framestore, 200 ms apart.
    let look = || -> Result<(u8, u8, i64, u32)> {
        let bi = ch.buffer_info()?;
        let fi = ch.frame_info(bi.newest_buffered)?;
        Ok((bi.newest_buffered, bi.newest_buffering, { fi.field_start_times }[0], { bi.buffered_full_frames }))
    };
    let a = look();
    sleep(Duration::from_millis(200));
    let b = look();
    match (a, b) {
        (Ok(a), Ok(b)) => out.push(format!(
            "framestore: newest buffered slot {} (start {}), buffering {}, full frames {}; 200 ms later: slot {} (start {}), buffering {}, full frames {}{}",
            a.0,
            a.2,
            a.1,
            a.3,
            b.0,
            b.2,
            b.1,
            b.3,
            if (a.0, a.2) == (b.0, b.2) { " (no new frame)" } else { " (frames are arriving: the stall was not at the card)" }
        )),
        (Err(e), _) | (_, Err(e)) => out.push(format!("framestore: unknown ({e:#})")),
    }
}

fn chip_state(ks: &mut KsDevice, exp: Option<&Expected>, out: &mut Vec<String>) -> Result<()> {
    let io = Map::Io.addr();
    let mut maps = [0u8; 14];
    ks.i2c_read(io, 0xF1, &mut maps)?;
    let (cp, edid) = (maps[(IO_CP_ADDR - 0xF1) as usize], maps[(IO_EDID_ADDR - 0xF1) as usize]);
    let armed = cp == CP_MOVED && edid == Map::Cp.addr();
    out.push(format!(
        "ADV7842 maps IO 0xF1..0xFE: {}; {}",
        hex(&maps),
        if armed {
            format!("as armed (CP at {CP_MOVED:#04x}, EDID RAM at {:#04x})", Map::Cp.addr())
        } else {
            format!("NOT as armed: CP at {cp:#04x}, EDID RAM at {edid:#04x} (the ADV7842 was reset or re-initialised)")
        }
    ));

    let rd = |ks: &mut KsDevice, dev8: u8, reg: u8| ks.rd_raw(dev8, reg).map(|v| format!("{v:#04x}")).unwrap_or_else(|_| "??".into());
    let pll = [rd(ks, io, 0x16), rd(ks, io, 0x17)];
    out.push(format!(
        "IO 0x42 CP status raw {} (armed: 0x88, free-run, unlocked), 0x43 latched {}, 0x84 lib interrupt group {}, 0x16/0x17 PLL_DIV {} {}, 0x00/0x01 {} {}",
        rd(ks, io, 0x42),
        rd(ks, io, 0x43),
        rd(ks, io, 0x84),
        pll[0],
        pll[1],
        rd(ks, io, 0x00),
        rd(ks, io, 0x01)
    ));
    let mut stdi = [0u8; 9];
    ks.i2c_read(cp, 0xB1, &mut stdi)?;
    out.push(format!(
        "real CP at {cp:#04x}: 0xBF {} (FORCE_FREERUN[0]), 0xFF {} (CP_FREE_RUN[4]), STDI 0xB1..0xB9 {} (what the real sync detector sees)",
        rd(ks, cp, 0xBF),
        rd(ks, cp, 0xFF),
        hex(&stdi)
    ));
    let afe = Map::Afe.addr();
    out.push(format!("AFE 0x15 sync stripper {}, 0x01 {}", rd(ks, afe, 0x15), rd(ks, afe, 0x01)));

    let Some(exp) = exp else { return Ok(()) };
    let mut diff = Vec::new();
    for (at, reg, mask, val, why) in &exp.regs {
        let (dev8, name) = match at {
            At::Map(m) => (m.addr(), m.name()),
            At::RealCp => (cp, "cp"),
            At::StandIn if armed => (Map::Cp.addr(), "cp@0x44 (EDID RAM)"),
            At::StandIn => continue,
        };
        match ks.rd_raw(dev8, *reg) {
            Ok(v) if v & mask == *val => {}
            Ok(v) => diff.push(format!("{name} {reg:#04x} = {v:#04x}, armed {val:#04x}{} ({why})", if *mask == 0xFF { String::new() } else { format!(" in mask {mask:#04x}") })),
            Err(e) => diff.push(format!("{name} {reg:#04x}: {e:#}")),
        }
    }
    if diff.is_empty() {
        out.push(format!("all {} registers written at arm still hold their values", exp.regs.len()));
    } else {
        out.push(format!("{} of {} registers written at arm differ (a live front-end change also shows here):", diff.len(), exp.regs.len()));
        out.extend(diff.into_iter().take(40).map(|d| format!("  {d}")));
    }
    Ok(())
}

fn fpga_state(ks: &mut KsDevice, out: &mut Vec<String>) {
    let mut rd = |off: u32| ks.bar0_read(off).map(|v| format!("{v:#010x}")).unwrap_or_else(|_| "??".into());
    let ctl = rd(0x2020);
    let link = rd(0x0018);
    let meter: Vec<String> = (0..4).map(|i| rd(0x0200 + 4 * i)).collect();
    out.push(format!("FPGA: capture control (BAR0+0x2020; 0 idle, 0x3 writing) {ctl}, PCIe link status {link}, sync meter +0x200 {}", meter.join(" ")));
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|v| format!("{v:02x}")).collect::<Vec<_>>().join(" ")
}
