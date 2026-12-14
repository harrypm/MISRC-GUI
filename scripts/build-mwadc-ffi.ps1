<#
  Build mwadc_ffi.dll (the Magewell raw-ADC driver, third_party/mwadc, a mirror of
  https://github.com/JonasCz/mwadc) for a Windows architecture, with the Rust MSVC
  toolchain and a static CRT (no VC++ redistributable needed next to MISRC.exe).

  Used by .github/workflows/mwadc-cache.yml (publishes the result to the
  harrypm/MISRC-ci-cache release mwadc-ffi-<tree>) and, only when that release has
  no build for the current third_party/mwadc tree, by the Windows jobs of build.yml.

  Usage: scripts/build-mwadc-ffi.ps1 -Arch x86_64|arm64 -Out <path\to\mwadc_ffi.dll>
  Installs a minimal Rust toolchain with rustup-init when cargo is missing.
#>
param(
    [Parameter(Mandatory = $true)][ValidateSet('x86_64', 'arm64')][string]$Arch,
    [Parameter(Mandatory = $true)][string]$Out
)
$ErrorActionPreference = 'Stop'

$target = if ($Arch -eq 'arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
$tmp = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [IO.Path]::GetTempPath() }

if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) {
    $cargoBin = Join-Path $env:USERPROFILE '.cargo\bin'
    if (-not (Test-Path (Join-Path $cargoBin 'cargo.exe'))) {
        $init = Join-Path $tmp 'rustup-init.exe'
        Write-Host "cargo not found: installing a minimal Rust toolchain ($target)"
        Invoke-WebRequest "https://static.rust-lang.org/rustup/dist/$target/rustup-init.exe" -OutFile $init
        & $init -y --profile minimal --default-toolchain stable --default-host $target
        if ($LASTEXITCODE -ne 0) { throw "rustup-init failed" }
    }
    $env:PATH = "$cargoBin;$env:PATH"
}
if (Get-Command rustup -ErrorAction SilentlyContinue) {
    rustup target add $target
    if ($LASTEXITCODE -ne 0) { throw "rustup target add $target failed" }
}

$root = (Resolve-Path (Join-Path $PSScriptRoot '..\third_party\mwadc')).Path
$targetDir = Join-Path $tmp "mwadc-target-$Arch"
$env:RUSTFLAGS = '-C target-feature=+crt-static'
cargo --version
cargo build --locked --release --package mwadc-ffi `
    --manifest-path (Join-Path $root 'Cargo.toml') `
    --target $target --target-dir $targetDir
if ($LASTEXITCODE -ne 0) { throw "cargo build failed" }

$built = Join-Path $targetDir "$target\release\mwadc_ffi.dll"
if (-not (Test-Path $built)) { throw "cargo did not produce $built" }
$outDir = Split-Path -Parent $Out
if ($outDir) { New-Item -ItemType Directory -Force $outDir | Out-Null }
Copy-Item $built $Out -Force
Write-Host "mwadc_ffi.dll ($Arch, $((Get-Item $Out).Length) bytes) -> $Out"
