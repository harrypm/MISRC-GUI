<#
.SYNOPSIS
  Build the Windows x86_64 release zip: build\package\mwadc-<version>-windows-x86_64.zip.

.DESCRIPTION
  Builds the command-line tools (package mwadc) and the C API (package mwadc-ffi) in release mode
  and zips them with the header, the README and the licence:

    mwadc-<version>-windows-x86_64\
      mwadc.exe, mwadc-utils.exe       the tools
      mwadc_ffi.dll, mwadc_ffi.dll.lib the C API and its import library
      mwadc.h                          the C API's header
      README.md, COPYING

  <version> is the workspace version from Cargo.toml. Magewell's runtime (MWCaptureRT.exe, which
  installs LibMWCapture.dll) is not in the zip: it is a release asset of its own (CI fetches it,
  see docs/ci.md). MISRC-GUI is not built here.

  With -SkipTests the workspace's unit tests (cargo test) are not run first.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\package.ps1
#>
param(
    [switch]$SkipTests
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) {
    throw "cargo not found. Install Rust from https://rustup.rs (MSVC toolchain)."
}

function Invoke-Cargo([string[]]$cargoArgs) {
    Write-Host "cargo $($cargoArgs -join ' ')"
    & cargo @cargoArgs
    if ($LASTEXITCODE -ne 0) { throw "cargo $($cargoArgs[0]) failed" }
}

$meta = (& cargo metadata --locked --no-deps --format-version 1) | ConvertFrom-Json
if ($LASTEXITCODE -ne 0) { throw "cargo metadata failed" }
$version = ($meta.packages | Where-Object name -eq "mwadc").version
if (-not $version) { throw "no version for package mwadc in cargo metadata" }

if (-not $SkipTests) {
    Invoke-Cargo @("test", "--locked", "--workspace")
}
Invoke-Cargo @("build", "--locked", "--release", "--package", "mwadc", "--package", "mwadc-ffi")

$name = "mwadc-$version-windows-x86_64"
$out = Join-Path $root "build\package"
$stage = Join-Path $out $name
$zip = Join-Path $out "$name.zip"
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
New-Item -ItemType Directory -Force -Path $stage | Out-Null

$release = Join-Path $root "target\release"
$files = @(
    (Join-Path $release "mwadc.exe"),
    (Join-Path $release "mwadc-utils.exe"),
    (Join-Path $release "mwadc_ffi.dll"),
    (Join-Path $release "mwadc_ffi.dll.lib"),
    (Join-Path $root "ffi\include\mwadc.h"),
    (Join-Path $root "README.md"),
    (Join-Path $root "COPYING")
)
foreach ($f in $files) {
    if (-not (Test-Path -LiteralPath $f)) { throw "missing $f" }
    Copy-Item -LiteralPath $f -Destination $stage
}

# Entries written one by one: Windows PowerShell 5's Compress-Archive and ZipFile.CreateFromDirectory
# store "dir\file" (backslash) names, which unzip tools elsewhere don't read as folders.
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($f in Get-ChildItem -LiteralPath $stage -File) {
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $f.FullName, "$name/$($f.Name)",
            [IO.Compression.CompressionLevel]::Optimal) | Out-Null
    }
} finally {
    $archive.Dispose()
}
Write-Host ""
Write-Host "built $zip"
