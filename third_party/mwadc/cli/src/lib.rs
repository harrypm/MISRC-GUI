//! The command-line tools: `mwadc` (capture to files) and `mwadc-utils` (list, probe, status,
//! register access, reset). The card work lives in `mwadc-core`.
//!
//! - `args`: mwadc's options, checked and turned into a capture plan (input routing, files).
//! - `encode`, `audiofile`: the output file formats.
//! - `term`: messages and the one-line status display.
//! - `capture` (Windows): the capture run; `utils` (Windows): mwadc-utils' commands.

pub mod args;
pub mod audiofile;
pub mod encode;
pub mod term;

#[cfg(windows)]
pub mod capture;
#[cfg(windows)]
pub mod disk;
#[cfg(windows)]
pub mod utils;

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, OnceLock};

use clap::Args;
use mwadc_core::parse::parse_board;

/// Set by Ctrl-C; streams and waits check it and stop cleanly (files finished, card restored).
pub fn stop_flag() -> Arc<AtomicBool> {
    static STOP: OnceLock<Arc<AtomicBool>> = OnceLock::new();
    STOP.get_or_init(|| Arc::new(AtomicBool::new(false))).clone()
}

pub fn stopped() -> bool {
    stop_flag().load(Ordering::Relaxed)
}

/// Ctrl-C (and closing the console) sets the stop flag; a second one exits at once.
pub fn install_ctrlc() {
    let _ = ctrlc::set_handler(|| {
        if stop_flag().swap(true, Ordering::Relaxed) {
            std::process::exit(130);
        }
        term::message("stopping (Ctrl-C again to quit at once, leaving the files unfinished)");
    });
}

/// Which card (and which channel of a Dual DVI), shared by both tools.
#[derive(Args, Clone, Debug, Default)]
pub struct CardArgs {
    /// Card to use, by its rotary-switch number (0-F, as `mwadc-utils list` prints it). Needed only
    /// when more than one card is installed
    #[arg(long, value_name = "0-F", value_parser = |s: &str| parse_board(s).map_err(|e| e.to_string()))]
    pub device: Option<u8>,
    /// Pro Capture Dual DVI only: which of its two channels (0 or 1)
    #[arg(long, value_name = "0|1", value_parser = clap::value_parser!(u8).range(0..=1))]
    pub card_channel: Option<u8>,
}

#[cfg(windows)]
impl CardArgs {
    /// Open the chosen channel; `--card-channel` is refused on cards other than the Dual DVI.
    pub fn open(&self) -> anyhow::Result<mwadc_core::win::Device> {
        use mwadc_core::board::Board;
        let sel = mwadc_core::win::Selector { board: self.device, channel: self.card_channel.unwrap_or(0), device: None };
        let dev = mwadc_core::win::Device::open(&sel, None)?;
        if self.card_channel.is_some() && dev.info().model != Some(Board::DualDvi) {
            anyhow::bail!("--card-channel is for the Pro Capture Dual DVI; this card is a {}", dev.info().name());
        }
        Ok(dev)
    }
}
