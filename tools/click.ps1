# Brings one GTA IV copy to the front and clicks the middle of its window once (a real mouse click through
# Windows, like a player would), then puts the mouse back. Used to test that a click can't skip a co-op cutscene.
#   -Which host|client   (found by the pid each copy writes to its log)
param([string]$Which = "host", [string]$Key = "", [int]$HoldMs = 120)   # Which: host | client | <copy number>
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class Clk {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint x, uint y, uint d, IntPtr e);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint f, IntPtr e);
}
"@
$procs = Get-Process GTAIV -ErrorAction SilentlyContinue | Sort-Object StartTime
if (-not $procs) { "no game running"; exit 1 }
# which process is which: each copy logs its pid at start
$game = "F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV"
$suffix = switch ($Which) { "host" { "" } "client" { "_2" } "1" { "" } default { "_$Which" } }
$log = "$game\GTAIVCoop$suffix.log"
$wantPid = [int]((Select-String $log -Pattern "plugin started, pid (\d+)" | Select -First 1).Matches[0].Groups[1].Value)
$p = $procs | Where-Object Id -eq $wantPid
if (-not $p) { "pid $wantPid from $log is not running"; exit 1 }
$h = $p.MainWindowHandle
# Windows only lets a process take the foreground in some cases; a tap of Alt first makes it allowed.
# The plugin reads keys only while its own window is in front, so check it really is.
for ($try = 0; $try -lt 6 -and [Clk]::GetForegroundWindow() -ne $h; $try++) {
    [Clk]::keybd_event(0x12, 0x38, 0, [IntPtr]::Zero); [Clk]::keybd_event(0x12, 0x38, 2, [IntPtr]::Zero)
    [void][Clk]::ShowWindow($h, 9); [void][Clk]::SetForegroundWindow($h); Start-Sleep -Milliseconds 400
}
if ([Clk]::GetForegroundWindow() -ne $h) { "could not bring $Which (pid $($p.Id)) to the front"; exit 2 }
Start-Sleep -Milliseconds 300
$r = New-Object Clk+RECT; [void][Clk]::GetWindowRect($h, [ref]$r)
$old = New-Object Clk+POINT; [void][Clk]::GetCursorPos([ref]$old)
if ($Key) {
    # -Key can also be a string of digits ("2667"): typed one after another
    if ($Key -match '^\d+$') {
        foreach ($ch in $Key.ToCharArray()) {
            $d = [int]::Parse([string]$ch); $vk = 0x30 + $d; $scan = if ($d -eq 0) { 0x0B } else { 0x01 + $d }
            [Clk]::keybd_event($vk, $scan, 0, [IntPtr]::Zero); Start-Sleep -Milliseconds $HoldMs; [Clk]::keybd_event($vk, $scan, 2, [IntPtr]::Zero); Start-Sleep -Milliseconds 250
        }
        "typed $Key in $Which (pid $($p.Id))"; Start-Sleep -Milliseconds 300; [void][Clk]::SetCursorPos($old.X, $old.Y); exit 0
    }
    $vk = @{ space = 0x20; enter = 0x0D; up = 0x26; down = 0x28; back = 0x08; esc = 0x1B }[$Key]
    # the game reads the keyboard through DirectInput (scan codes), so send the scan code too; arrows are "extended" keys
    $scan = @{ space = 0x39; enter = 0x1C; up = 0x48; down = 0x50; back = 0x0E; esc = 0x01 }[$Key]
    $ext = if ($Key -in @('up', 'down')) { 1 } else { 0 }
    [Clk]::keybd_event($vk, $scan, $ext, [IntPtr]::Zero); Start-Sleep -Milliseconds $HoldMs; [Clk]::keybd_event($vk, $scan, 2 -bor $ext, [IntPtr]::Zero)
    "pressed $Key in $Which (pid $($p.Id))"
} else {
    [void][Clk]::SetCursorPos([int](($r.L + $r.R) / 2), [int](($r.T + $r.B) / 2)); Start-Sleep -Milliseconds 100
    [Clk]::mouse_event(0x2, 0, 0, 0, [IntPtr]::Zero); Start-Sleep -Milliseconds 120; [Clk]::mouse_event(0x4, 0, 0, 0, [IntPtr]::Zero)
    "clicked $Which (pid $($p.Id))"
}
Start-Sleep -Milliseconds 300
[void][Clk]::SetCursorPos($old.X, $old.Y)
