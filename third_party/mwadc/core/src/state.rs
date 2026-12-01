//! Crash-recovery state: what `arm` changes that the hardware cannot tell us afterwards.
//!
//! While armed, the EDID RAM stands in for the CP at 0x44 and collects our fake STDI bytes and the
//! driver's CP writes (docs/11 §3); the original input and scan setting are replaced by the carrier
//! input. `arm` writes them, with the original 256 EDID bytes, to a small JSON file before it touches
//! the card; a clean restore puts them back and deletes the file.
//!
//! After a crash the next `arm` or `mwadc reset` uses the file, but only as a hint: the hardware
//! (the IO map's map-address registers) decides whether the card is still in capture mode, and the
//! file is used only when it is for this card and channel, from this boot, and the EDID RAM still
//! matches it outside the bytes a capture touches. Anything else falls back to the old behaviour
//! (current input re-selected, EDID left as it is).

use std::fs;
use std::io::ErrorKind;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result};
use serde::{Deserialize, Serialize};

use crate::adv7842::{edid_matches, Map, IO_CP_ADDR, IO_EDID_ADDR};
use crate::bus::RegBus;
use crate::warn;

pub const STATE_VERSION: u32 = 1;
/// Two boot ids within this many seconds are the same boot (they are rounded to 10 s).
pub const BOOT_ID_TOLERANCE_S: u64 = 30;

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SavedState {
    pub version: u32,
    pub serial: String,
    /// Channel on the board (1 = second channel of a Dual DVI, which may share the serial).
    pub channel: u8,
    /// `boot_id()` when the state was saved.
    pub boot_id: u64,
    /// Input source (SDK value) and input scan before arming.
    pub input: u32,
    pub scan: bool,
    /// The EDID RAM (256 bytes) before arming.
    pub edid: Vec<u8>,
}

impl SavedState {
    pub fn new(serial: &str, channel: u8, input: u32, scan: bool, edid: &[u8; 256]) -> SavedState {
        SavedState { version: STATE_VERSION, serial: serial.to_string(), channel, boot_id: boot_id(), input, scan, edid: edid.to_vec() }
    }

    pub fn edid(&self) -> Option<[u8; 256]> {
        self.edid.as_slice().try_into().ok()
    }
}

/// The state file of one channel: `state-<serial>-ch<channel>.json` in mwadc's data directory
/// (`%APPDATA%\mwadc`).
pub fn path(serial: &str, channel: u8) -> PathBuf {
    crate::util::data_dir().join(file_name(serial, channel))
}

pub fn file_name(serial: &str, channel: u8) -> String {
    let mut s: String = serial.chars().map(|c| if c.is_ascii_alphanumeric() || c == '-' || c == '_' { c } else { '_' }).collect();
    if s.is_empty() {
        s = "unknown".into();
    }
    format!("state-{s}-ch{channel}.json")
}

/// Write the state atomically (temp file, then rename over the old one).
pub fn save(p: &Path, s: &SavedState) -> Result<()> {
    if let Some(dir) = p.parent().filter(|d| !d.as_os_str().is_empty()) {
        fs::create_dir_all(dir).with_context(|| format!("creating {}", dir.display()))?;
    }
    let tmp = p.with_extension("json.tmp");
    let json = serde_json::to_vec(s)?;
    fs::write(&tmp, json).with_context(|| format!("writing {}", tmp.display()))?;
    fs::rename(&tmp, p).with_context(|| format!("renaming {} to {}", tmp.display(), p.display()))?;
    Ok(())
}

/// The saved state, if there is a readable one (a missing file is silent, a bad one warns).
pub fn load(p: &Path) -> Option<SavedState> {
    let bytes = match fs::read(p) {
        Ok(b) => b,
        Err(e) if e.kind() == ErrorKind::NotFound => return None,
        Err(e) => {
            warn!("!! cannot read the state file {}: {e}", p.display());
            return None;
        }
    };
    match serde_json::from_slice::<SavedState>(&bytes) {
        Ok(s) if s.version == STATE_VERSION => Some(s),
        Ok(s) => {
            warn!("!! ignoring the state file {}: version {}, expected {STATE_VERSION}", p.display(), s.version);
            None
        }
        Err(e) => {
            warn!("!! ignoring the unreadable state file {}: {e}", p.display());
            None
        }
    }
}

/// Delete the state file (no error when there is none).
pub fn remove(p: &Path) -> Result<()> {
    match fs::remove_file(p) {
        Err(e) if e.kind() != ErrorKind::NotFound => Err(e).with_context(|| format!("removing {}", p.display())),
        _ => Ok(()),
    }
}

/// Approximate boot time (unix seconds, rounded to 10 s): tells a crash in this boot from a state
/// file left over from before a reboot or power loss (after which the card is back to normal).
pub fn boot_id() -> u64 {
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    (now.saturating_sub(uptime_s()) + 5) / 10 * 10
}

pub fn same_boot(a: u64, b: u64) -> bool {
    a.abs_diff(b) <= BOOT_ID_TOLERANCE_S
}

#[cfg(windows)]
fn uptime_s() -> u64 {
    unsafe { windows_sys::Win32::System::SystemInformation::GetTickCount64() / 1000 }
}

#[cfg(not(windows))]
fn uptime_s() -> u64 {
    fs::read_to_string("/proc/uptime").ok().and_then(|s| s.split('.').next().and_then(|t| t.trim().parse().ok())).unwrap_or(0)
}

/// Read the EDID RAM at `dev8` (0x6C normally, 0x44 while it stands in for the CP).
pub fn read_edid(bus: &mut dyn RegBus, dev8: u8) -> Result<[u8; 256]> {
    let mut e = [0u8; 256];
    for chunk in e.chunks_mut(64).enumerate() {
        bus.i2c_read(dev8, (chunk.0 * 64) as u8, chunk.1)?;
    }
    Ok(e)
}

/// Write the EDID RAM at its default address and read it back; false (with a warning) on mismatch.
pub fn write_edid(bus: &mut dyn RegBus, edid: &[u8; 256]) -> Result<bool> {
    let dev = Map::Edid.addr();
    for (i, chunk) in edid.chunks(64).enumerate() {
        bus.i2c_write(dev, (i * 64) as u8, chunk)?;
    }
    let back = read_edid(bus, dev)?;
    let bad: Vec<usize> = (0..256).filter(|&i| back[i] != edid[i]).collect();
    if !bad.is_empty() {
        warn!("!! EDID read-back differs at {} byte(s) (first at {:#04x}: {:#04x}, wrote {:#04x})", bad.len(), bad[0], back[bad[0]], edid[bad[0]]);
    }
    Ok(bad.is_empty())
}

/// True when the ADV7842 maps are not at their defaults (an armed or interrupted capture).
pub fn maps_moved(bus: &mut dyn RegBus) -> Result<bool> {
    Ok(bus.rd(Map::Io, IO_CP_ADDR)? != Map::Cp.addr() || bus.rd(Map::Io, IO_EDID_ADDR)? != Map::Edid.addr())
}

/// Maps back to their defaults (EDID first, so two maps never share an address), then the EDID RAM
/// contents, if known.
pub fn restore_maps(bus: &mut dyn RegBus, edid: Option<&[u8; 256]>) -> Result<()> {
    let io = Map::Io.addr();
    bus.i2c_write(io, IO_EDID_ADDR, &[Map::Edid.addr()])?;
    bus.i2c_write(io, IO_CP_ADDR, &[Map::Cp.addr()])?;
    if let Some(e) = edid {
        write_edid(bus, e)?;
    }
    Ok(())
}

/// What to do about a card that may have been left in capture mode.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Recovery {
    /// Maps at their defaults: the card is in normal mode; any state file was stale and is gone.
    NotMoved,
    /// Maps moved, and the state file belongs to the interrupted run: restore from it.
    Restore(SavedState),
    /// Maps moved, but the state file is missing or does not fit (why): original input/EDID unknown.
    Unknown(String),
}

/// Decide from the hardware and the state file (`file`) how to recover. Reads registers only.
pub fn decide(bus: &mut dyn RegBus, file: Option<SavedState>, serial: &str, channel: u8, boot: u64) -> Result<Recovery> {
    if !maps_moved(bus)? {
        return Ok(Recovery::NotMoved);
    }
    let Some(f) = file else { return Ok(Recovery::Unknown("no state file".into())) };
    if f.serial != serial || f.channel != channel {
        return Ok(Recovery::Unknown(format!("the state file is for serial {} channel {}", f.serial, f.channel)));
    }
    if !same_boot(f.boot_id, boot) {
        return Ok(Recovery::Unknown("the state file is from another boot".into()));
    }
    let Some(saved) = f.edid() else { return Ok(Recovery::Unknown(format!("the state file holds {} EDID bytes, not 256", f.edid.len()))) };
    // The EDID map sits where IO 0xFA says: 0x44 while it stands in for the CP (0x6C if the run was
    // interrupted between the two address writes). Anything else is not ours to read.
    let at = bus.rd(Map::Io, IO_EDID_ADDR)?;
    if at != Map::Cp.addr() && at != Map::Edid.addr() {
        return Ok(Recovery::Unknown(format!("the EDID map is at {at:#04x}")));
    }
    let now = read_edid(bus, at)?;
    if !edid_matches(&saved, &now) {
        return Ok(Recovery::Unknown("the EDID RAM does not match the state file".into()));
    }
    Ok(Recovery::Restore(f))
}

/// Load the state file at `p`, decide, and delete the file when it is stale (maps at their defaults).
/// The caller carries out `Restore`/`Unknown` (and deletes the file after restoring).
pub fn plan_recovery(bus: &mut dyn RegBus, p: &Path, serial: &str, channel: u8, boot: u64) -> Result<Recovery> {
    let r = decide(bus, load(p), serial, channel, boot)?;
    if r == Recovery::NotMoved {
        if let Err(e) = remove(p) {
            warn!("!! {e:#}");
        }
    }
    Ok(r)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::adv7842::{CP_MOVED, EDID_TOUCHED};
    use crate::bus::mock::MockBus;

    fn tmp_dir(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("mwadc-state-test-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn edid() -> [u8; 256] {
        std::array::from_fn(|i| (i as u8).wrapping_mul(7).wrapping_add(3))
    }

    fn state(boot: u64) -> SavedState {
        SavedState { version: STATE_VERSION, serial: "A104170630142".into(), channel: 0, boot_id: boot, input: 0x100, scan: true, edid: edid().to_vec() }
    }

    /// A card left in capture mode: CP at 0x46, EDID at 0x44 with the touched bytes overwritten.
    fn moved_bus(e: &[u8; 256]) -> MockBus {
        let mut bus = MockBus::default();
        bus.i2c.insert((0x40, IO_CP_ADDR), CP_MOVED);
        bus.i2c.insert((0x40, IO_EDID_ADDR), 0x44);
        for (i, &b) in e.iter().enumerate() {
            bus.i2c.insert((0x44, i as u8), b);
        }
        for &r in EDID_TOUCHED {
            bus.i2c.insert((0x44, r), 0xEE);
        }
        bus
    }

    fn default_bus() -> MockBus {
        let mut bus = MockBus::default();
        bus.i2c.insert((0x40, IO_CP_ADDR), 0x44);
        bus.i2c.insert((0x40, IO_EDID_ADDR), 0x6C);
        bus
    }

    #[test]
    fn round_trip_and_corrupt() {
        let d = tmp_dir("rt");
        let p = d.join(file_name("A1/04:x", 1));
        assert_eq!(p.file_name().unwrap(), "state-A1_04_x-ch1.json");
        assert_eq!(load(&p), None, "missing file");
        let s = state(1_700_000_000);
        save(&p, &s).unwrap();
        assert_eq!(load(&p), Some(s.clone()));
        assert!(!p.with_extension("json.tmp").exists());
        save(&p, &SavedState { input: 0x800, ..s.clone() }).unwrap();
        assert_eq!(load(&p).unwrap().input, 0x800, "save replaces");
        fs::write(&p, b"{ not json").unwrap();
        assert_eq!(load(&p), None, "corrupt file");
        fs::write(&p, serde_json::to_vec(&SavedState { version: 99, ..s }).unwrap()).unwrap();
        assert_eq!(load(&p), None, "other version");
        remove(&p).unwrap();
        remove(&p).unwrap();
        assert!(!p.exists());
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn boot_ids() {
        let b = boot_id();
        assert_eq!(b % 10, 0);
        assert!(same_boot(b, b + 30) && same_boot(b + 30, b));
        assert!(!same_boot(b, b + 40));
    }

    #[test]
    fn maps_default_removes_stale_file_without_writes() {
        let d = tmp_dir("stale");
        let p = d.join("s.json");
        save(&p, &state(1000)).unwrap();
        let mut bus = default_bus();
        let r = plan_recovery(&mut bus, &p, "A104170630142", 0, 1000).unwrap();
        assert_eq!(r, Recovery::NotMoved);
        assert!(!p.exists(), "stale file removed");
        assert!(bus.writes.is_empty(), "no register writes");
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn maps_moved_valid_file_restores_edid_and_input() {
        let d = tmp_dir("valid");
        let p = d.join("s.json");
        save(&p, &state(1000)).unwrap();
        let mut bus = moved_bus(&edid());
        let r = plan_recovery(&mut bus, &p, "A104170630142", 0, 1020).unwrap();
        let Recovery::Restore(s) = r else { panic!("expected Restore, got {r:?}") };
        assert_eq!((s.input, s.scan), (0x100, true), "the file's input is used");
        assert!(bus.writes.is_empty(), "decide only reads");
        restore_maps(&mut bus, s.edid().as_ref()).unwrap();
        assert_eq!(bus.writes[0], (0x40, IO_EDID_ADDR, vec![0x6C]), "EDID map back first");
        assert_eq!(bus.writes[1], (0x40, IO_CP_ADDR, vec![0x44]));
        assert_eq!(read_edid(&mut bus, 0x6C).unwrap(), edid(), "EDID written back at 0x6C");
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn maps_moved_bad_file_falls_back() {
        let d = tmp_dir("bad");
        let p = d.join("s.json");
        let check = |s: Option<SavedState>, bus: &mut MockBus, what: &str| {
            match s {
                Some(s) => save(&p, &s).unwrap(),
                None => remove(&p).unwrap(),
            }
            let r = plan_recovery(bus, &p, "A104170630142", 0, 1000).unwrap();
            assert!(matches!(r, Recovery::Unknown(_)), "{what}: {r:?}");
            assert!(bus.writes.is_empty(), "{what}: no writes");
        };
        check(None, &mut moved_bus(&edid()), "missing");
        check(Some(state(1000 + 60)), &mut moved_bus(&edid()), "wrong boot id");
        check(Some(SavedState { serial: "OTHER".into(), ..state(1000) }), &mut moved_bus(&edid()), "wrong serial");
        check(Some(SavedState { channel: 1, ..state(1000) }), &mut moved_bus(&edid()), "wrong channel");
        check(Some(SavedState { edid: vec![0; 128], ..state(1000) }), &mut moved_bus(&edid()), "short EDID");
        let mut other = edid();
        other[0x10] ^= 0xFF;
        check(Some(state(1000)), &mut moved_bus(&other), "EDID differs");
        let mut bus = moved_bus(&edid());
        bus.i2c.insert((0x40, IO_EDID_ADDR), 0x20);
        check(Some(state(1000)), &mut bus, "EDID map elsewhere");
        assert!(p.exists(), "the fallback leaves the file to restore_to");
        let _ = fs::remove_dir_all(&d);
    }
}
