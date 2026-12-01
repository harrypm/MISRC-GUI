# Windows integration check: app-drawn title bar buttons (min / max / close).
#
# Regression for v1.2.8 (harrypm 2026-12-01: "minimise/expand/close buttons at
# the top bar are broken"). Needs a desktop session, so it is not part of the
# meson suite (the decision logic is: test/gui_caption_logic_test.c).
#
# It starts its OWN misrc_gui instance (fresh config in %TEMP%, Test Gen device)
# and posts WM_MOUSEMOVE / WM_LBUTTONDOWN / WM_LBUTTONUP to that window handle
# only. No SendInput, no global cursor move: nothing reaches any other window,
# and a GUI you already have open is not touched.
#
# Usage (after building build-ucrt):
#   pwsh -File misrc_tools/test/win_caption_buttons_check.ps1 [-Exe build-ucrt\misrc_gui.exe]
# Exit code 0 = all buttons behaved.
param([string]$Exe = (Join-Path $PSScriptRoot '..\..\build-ucrt\misrc_gui.exe'))

$ErrorActionPreference = 'Stop'
Add-Type @"
using System; using System.Runtime.InteropServices;
public class CaptionCheck {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool IsZoomed(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
"@
[CaptionCheck]::SetProcessDPIAware() | Out-Null
$Exe = (Resolve-Path $Exe).Path
$work = Join-Path $env:TEMP ('misrc_caption_check_' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
$failures = 0

function Start-Gui {
    $cfg = Join-Path $work 'cfg.json'
    Remove-Item $cfg -ErrorAction SilentlyContinue
    $p = Start-Process -FilePath $Exe -WorkingDirectory (Split-Path $Exe) -PassThru `
        -ArgumentList @('--config', "`"$cfg`"", '--select-device', 'Simulated', '--titlebar', 'app') `
        -RedirectStandardOutput (Join-Path $work 'out.log') -RedirectStandardError (Join-Path $work 'err.log')
    for ($i = 0; $i -lt 40 -and $p.MainWindowHandle -eq 0; $i++) { Start-Sleep -Milliseconds 250; $p.Refresh() }
    Start-Sleep -Seconds 2   # first layout publishes the strip to the hit test
    return $p
}

function Get-ButtonPoint([IntPtr]$h, [string]$button) {
    $r = New-Object CaptionCheck+RECT
    [CaptionCheck]::GetClientRect($h, [ref]$r) | Out-Null
    $x = switch ($button) { 'close' { $r.R - 23 } 'max' { $r.R - 69 } default { $r.R - 115 } }
    return @($x, 15)
}

function Send-Click([IntPtr]$h, [string]$button) {
    $pt = Get-ButtonPoint $h $button
    $l = [IntPtr](($pt[1] -shl 16) -bor $pt[0])
    [CaptionCheck]::PostMessageW($h, 0x0200, [IntPtr]0, $l) | Out-Null   # WM_MOUSEMOVE
    Start-Sleep -Milliseconds 120
    [CaptionCheck]::PostMessageW($h, 0x0201, [IntPtr]1, $l) | Out-Null   # WM_LBUTTONDOWN
    Start-Sleep -Milliseconds 60
    [CaptionCheck]::PostMessageW($h, 0x0202, [IntPtr]0, $l) | Out-Null   # WM_LBUTTONUP
    Start-Sleep -Milliseconds 1500
}

function Check([bool]$ok, [string]$what) {
    if ($ok) { "PASS: $what" } else { "FAIL: $what"; $script:failures++ }
}

function Get-Hit([IntPtr]$h, [int]$x, [int]$y) {
    $p = New-Object CaptionCheck+POINT; $p.X = $x; $p.Y = $y
    [CaptionCheck]::ClientToScreen($h, [ref]$p) | Out-Null
    $l = [IntPtr]((($p.Y -band 0xFFFF) -shl 16) -bor ($p.X -band 0xFFFF))
    return [int][CaptionCheck]::SendMessageW($h, 0x0084, [IntPtr]0, $l)   # WM_NCHITTEST
}

try {
    $g = Start-Gui
    $h = $g.MainWindowHandle
    $close = Get-ButtonPoint $h 'close'
    Check ((Get-Hit $h $close[0] 15) -eq 1) 'close button area is client (HTCLIENT)'
    Check ((Get-Hit $h 400 15) -eq 2) 'title strip drags (HTCAPTION)'
    Check ((Get-Hit $h 400 2) -eq 12) 'top edge resizes (HTTOP)'

    Send-Click $h 'max'
    Check ([CaptionCheck]::IsZoomed($h)) 'maximise button maximises'
    Send-Click $h 'max'
    Check (-not [CaptionCheck]::IsZoomed($h)) 'maximise button restores when maximised'
    Send-Click $h 'min'
    Check ([CaptionCheck]::IsIconic($h)) 'minimise button minimises'
    Stop-Process -Id $g.Id -Force
    Start-Sleep -Seconds 1

    $g = Start-Gui
    $h = $g.MainWindowHandle
    Send-Click $h 'close'
    Start-Sleep -Seconds 2
    $g.Refresh()
    Check ($g.HasExited -and $g.ExitCode -eq 0) 'close button exits cleanly'
} finally {
    Get-Process -Id $g.Id -ErrorAction SilentlyContinue | Stop-Process -Force
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}

if ($failures) { "win_caption_buttons_check: $failures failure(s)"; exit 1 }
"win_caption_buttons_check: all checks passed"
exit 0
