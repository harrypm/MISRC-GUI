//! mwadc: raw ADC capture to files with the Magewell Pro Capture HDMI, DVI, Dual DVI and AIO.
//! `mwadc --help` for the options; docs/12-mwadc.md for the background.

use clap::Parser;

fn main() {
    let args = match mwadc_cli::args::CaptureArgs::try_parse() {
        Ok(a) => a,
        Err(e) => {
            let code = if e.use_stderr() { 1 } else { 0 }; // help and version are not errors
            let _ = e.print();
            std::process::exit(code);
        }
    };
    #[cfg(windows)]
    {
        mwadc_cli::install_ctrlc();
        std::process::exit(mwadc_cli::capture::run(args));
    }
    #[cfg(not(windows))]
    {
        let _ = args;
        eprintln!("mwadc talks to the card and runs on Windows only");
        std::process::exit(2);
    }
}
