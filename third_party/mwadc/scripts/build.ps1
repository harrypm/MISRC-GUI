<#
.SYNOPSIS
  Build mwadc.exe and mwadc-utils.exe (release) into dist\.

.DESCRIPTION
  Needs the Rust MSVC toolchain (rustup default stable-x86_64-pc-windows-msvc, which needs the
  "Desktop development with C++" build tools). Nothing from the Magewell SDK is needed at build
  time: the tools load LibMWCapture.dll at run time from next to themselves or from System32,
  where the Magewell runtime (MWCaptureRT.exe) installs it.

  dist\ is emptied of earlier build output first (old executables, DLLs, symbols and headers), so
  it holds exactly the two tools afterwards. Anything else in it (such as old capture folders) is
  left alone and listed.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\build.ps1
#>
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) {
    throw "cargo not found. Install Rust from https://rustup.rs (MSVC toolchain)."
}

# The CLI package only (both tools). mwadc_ffi.dll is built by MISRC-GUI's meson build (scripts\meson-cargo.py).
$cargoArgs = @("build", "--locked", "--release", "--package", "mwadc")
Write-Host "cargo $($cargoArgs -join ' ')"
& cargo @cargoArgs
if ($LASTEXITCODE -ne 0) { throw "cargo build failed" }

$dist = Join-Path $root "dist"
New-Item -ItemType Directory -Force -Path $dist | Out-Null
Get-ChildItem -LiteralPath $dist -File |
    Where-Object { $_.Extension -in ".exe", ".dll", ".pdb", ".lib", ".h" } |
    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force }
$tools = @("mwadc.exe", "mwadc-utils.exe")
foreach ($t in $tools) {
    Copy-Item (Join-Path $root "target\release\$t") $dist -Force
}

$other = @(Get-ChildItem -LiteralPath $dist | Where-Object { $tools -notcontains $_.Name })
Write-Host ""
Write-Host "built $dist\mwadc.exe and $dist\mwadc-utils.exe"
if ($other.Count -gt 0) {
    Write-Host "also in dist\ (not from this build, left alone): $(($other | ForEach-Object Name) -join ', ')"
}
Write-Host "first run:  $dist\mwadc-utils.exe list"
Write-Host "then:       $dist\mwadc.exe --help"
