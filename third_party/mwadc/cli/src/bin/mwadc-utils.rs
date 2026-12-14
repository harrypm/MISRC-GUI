//! mwadc-utils: list, probe, status, register access and reset for the cards mwadc captures from.

#[cfg(windows)]
fn main() {
    use clap::Parser;
    let cli = mwadc_cli::utils::Cli::parse();
    mwadc_cli::utils::install_log();
    mwadc_cli::install_ctrlc();
    if let Err(e) = mwadc_cli::utils::run(cli) {
        eprintln!("error: {e:#}");
        std::process::exit(1);
    }
}

#[cfg(not(windows))]
fn main() {
    eprintln!("mwadc-utils talks to the card and runs on Windows only");
    std::process::exit(2);
}
