# Saves a picture of each running GTA IV window (even when covered by other windows) as
# tools\shots\gtaiv_<pid>.png. Used for testing two copies without touching the desktop.
param([string]$Out = "$PSScriptRoot\shots")
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class Win {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
}
"@
New-Item -ItemType Directory -Force $Out | Out-Null
Remove-Item "$Out\gtaiv_*.png" -ErrorAction SilentlyContinue
foreach ($p in Get-Process GTAIV -ErrorAction SilentlyContinue) {
    $h = $p.MainWindowHandle
    if ($h -eq [IntPtr]::Zero) { "pid $($p.Id): no window"; continue }
    if ([Win]::IsIconic($h)) {
        # restore without focus, behind everything else (the game keeps running either way)
        [void][Win]::ShowWindow($h, 4)
        [void][Win]::SetWindowPos($h, [IntPtr]1, 0, 0, 0, 0, 0x13)
        Start-Sleep -Milliseconds 1500
    }
    $r = New-Object Win+RECT
    [void][Win]::GetClientRect($h, [ref]$r)
    $w = $r.R - $r.L; $hgt = $r.B - $r.T
    if ($w -le 0 -or $hgt -le 0) { "pid $($p.Id): minimized"; continue }
    $bmp = New-Object System.Drawing.Bitmap $w, $hgt
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][Win]::PrintWindow($h, $hdc, 3)   # client area + full content (works for DirectX)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $file = Join-Path $Out "gtaiv_$($p.Id).png"
    $bmp.Save($file, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
    "pid $($p.Id) started $($p.StartTime.ToString('HH:mm:ss')): $file"
}
