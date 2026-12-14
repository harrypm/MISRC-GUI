//! Console output for mwadc: messages (one per line, on stderr) and a status line that is
//! redrawn in place under them. A message first clears the status line, then the status line is
//! drawn again, so the two never mix. Plain `\r` and spaces: no escape sequences needed.

use std::io::Write;
use std::sync::Mutex;

struct State {
    /// The status line as last drawn ("" = none shown).
    status: String,
}

static STATE: Mutex<State> = Mutex::new(State { status: String::new() });

fn lock() -> std::sync::MutexGuard<'static, State> {
    STATE.lock().unwrap_or_else(|e| e.into_inner())
}

fn clear(e: &mut impl Write, st: &State) {
    if !st.status.is_empty() {
        let _ = write!(e, "\r{}\r", " ".repeat(st.status.chars().count()));
    }
}

/// Print a message line (stderr), keeping the status line below it.
pub fn message(s: &str) {
    let st = lock();
    let mut e = std::io::stderr().lock();
    clear(&mut e, &st);
    let _ = writeln!(e, "{s}");
    if !st.status.is_empty() {
        let _ = write!(e, "{}", st.status);
    }
    let _ = e.flush();
}

/// Replace the status line.
pub fn status(s: &str) {
    let mut st = lock();
    let mut e = std::io::stderr().lock();
    let old = st.status.chars().count();
    let new = s.chars().count();
    let _ = write!(e, "\r{s}{}", " ".repeat(old.saturating_sub(new)));
    if old > new {
        let _ = write!(e, "\r{s}");
    }
    let _ = e.flush();
    st.status = s.to_string();
}

/// End the status line (leave it on screen) so that normal output can follow.
pub fn end_status() {
    let mut st = lock();
    if !st.status.is_empty() {
        let mut e = std::io::stderr().lock();
        let _ = writeln!(e);
        let _ = e.flush();
        st.status.clear();
    }
}

/// `HH:MM:SS` for a duration in seconds.
pub fn hms(secs: f64) -> String {
    let s = secs.max(0.0).floor() as u64;
    format!("{:02}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
}

/// Bytes in the unit that reads best (decimal units: what Explorer's free space uses is
/// binary, but the difference does not matter for a status line).
pub fn size(b: u64) -> String {
    let b = b as f64;
    if b >= 1e12 {
        format!("{:.2} TB", b / 1e12)
    } else if b >= 1e9 {
        format!("{:.1} GB", b / 1e9)
    } else if b >= 1e6 {
        format!("{:.0} MB", b / 1e6)
    } else {
        format!("{:.0} kB", b / 1e3)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn formats() {
        assert_eq!(hms(0.0), "00:00:00");
        assert_eq!(hms(3725.9), "01:02:05");
        assert_eq!(hms(100.0 * 3600.0), "100:00:00");
        assert_eq!(size(42_100_000_000), "42.1 GB");
        assert_eq!(size(812_000_000), "812 MB");
    }
}
