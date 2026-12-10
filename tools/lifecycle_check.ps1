# Lifecycle check (Windows): start an app, resize it through several sizes
# (down to 120x51), minimize and restore it, close it with WM_CLOSE, then
# report its exit code, how many times the swapchain was rebuilt, and any
# validation messages or errors in its log. The render tests don't cover
# this, so run it on each app after changing swapchain or lifecycle code.
#
# From a PowerShell prompt in the repo root (not `powershell -File`, which
# passes a comma list as one string):
#   & tools\lifecycle_check.ps1 -Exe build\Debug\model_viewer.exe -WorkDir build\Debug `
#       -Log $env:TEMP\mv.log -AppArgs @('--material-grid', '--env', 'sky')
#
# Expect: exit=0, swapchain_recreated=7, validation_or_errors=0 (Debug builds
# run the validation layers). It moves a real window, so leave the desktop alone
# while it runs (about 8 seconds).
param([string]$Exe, [string]$WorkDir, [string]$Log, [string[]]$AppArgs)

Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class Win {
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
}
"@

$startArgs = @{ FilePath = $Exe; WorkingDirectory = $WorkDir; PassThru = $true
                RedirectStandardOutput = $Log; RedirectStandardError = "$Log.err" }
if ($AppArgs -and $AppArgs.Count -gt 0) { $startArgs.ArgumentList = $AppArgs }   # an empty list is rejected
$p = Start-Process @startArgs
$null = $p.Handle   # PowerShell 5.1 only reports ExitCode if the handle was opened while running
$deadline = (Get-Date).AddSeconds(20)
while ($p.MainWindowHandle -eq 0 -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 200; $p.Refresh() }
$h = $p.MainWindowHandle
if ($h -eq 0) { "no window"; Stop-Process -Id $p.Id; exit 1 }
Start-Sleep -Milliseconds 1500

foreach ($size in @(@(800, 600), @(320, 200), @(120, 51), @(1600, 900), @(1000, 700))) {
    [void][Win]::SetWindowPos($h, [IntPtr]::Zero, 100, 100, $size[0], $size[1], 0x0014)  # NOZORDER | NOACTIVATE
    Start-Sleep -Milliseconds 700
}
[void][Win]::ShowWindow($h, 6)   # minimize
Start-Sleep -Milliseconds 1500
[void][Win]::ShowWindow($h, 9)   # restore
Start-Sleep -Milliseconds 1000
[void][Win]::PostMessage($h, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)   # WM_CLOSE

if (-not $p.WaitForExit(15000)) { "did not exit"; Stop-Process -Id $p.Id; exit 1 }
$text = (Get-Content $Log -Raw) + (Get-Content "$Log.err" -Raw)
$bad = ([regex]::Matches($text, 'Validation:|\[ERROR|\[CRIT')).Count
$recreated = ([regex]::Matches($text, 'SwapChain recreated')).Count
"exit=$($p.ExitCode) swapchain_recreated=$recreated validation_or_errors=$bad"
