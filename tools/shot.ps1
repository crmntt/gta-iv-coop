# Asks both running copies for an in-game screenshot ("shot" test command) and converts them to
# tools\shots\host.png / client.png. The game draws them itself, so covered windows are fine
# (minimized ones don't draw).
# -Count 3: also copy 3 (player3.png), etc.
param([string]$Game = "F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV", [string]$Out = "$PSScriptRoot\shots", [int]$Count = 2)
Add-Type -AssemblyName System.Drawing
New-Item -ItemType Directory -Force $Out | Out-Null
$pairs = @(@{ cmd = "GTAIVCoop_cmd.txt"; bmp = "GTAIVCoop_shot.bmp"; png = "host.png" },
           @{ cmd = "GTAIVCoop_cmd_2.txt"; bmp = "GTAIVCoop_shot_2.bmp"; png = "client.png" })
for ($k = 3; $k -le $Count; $k++) { $pairs += @{ cmd = "GTAIVCoop_cmd_$k.txt"; bmp = "GTAIVCoop_shot_$k.bmp"; png = "player$k.png" } }
foreach ($p in $pairs) { Remove-Item (Join-Path $Game $p.bmp) -ErrorAction SilentlyContinue; Add-Content (Join-Path $Game $p.cmd) "shot" }
$deadline = (Get-Date).AddSeconds(8)
foreach ($p in $pairs) {
    $bmp = Join-Path $Game $p.bmp
    while (-not (Test-Path $bmp) -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 200 }
    if (-not (Test-Path $bmp)) { "$($p.png): no picture (game not running or minimized?)"; continue }
    Start-Sleep -Milliseconds 300
    $img = [System.Drawing.Image]::FromFile($bmp)
    $img.Save((Join-Path $Out $p.png), [System.Drawing.Imaging.ImageFormat]::Png); $img.Dispose()
    "$($p.png): saved"
}
