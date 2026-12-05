# Starts two GTA IV copies on this PC for co-op testing:
#   copy 1 uses GTAIVCoop.ini   (mode=host)
#   copy 2 uses GTAIVCoop_2.ini (mode=client, GTAIVCOOP_INSTANCE=2 lets it start next to copy 1)
# -Build: rebuild and deploy the plugin first (closes running copies).
param([switch]$Build, [int]$Gap = 25)
$game = "F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV"

if ($Build) {
    Get-Process GTAIV -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
    & "$PSScriptRoot\..\plugin\build.ps1" -Deploy $game
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
} elseif (Get-Process GTAIV -ErrorAction SilentlyContinue) {
    "GTA IV is already running; close it first (or use -Build to close and rebuild)."; exit 1
}

# always windowed, whatever commandline.txt says (setup only adds -windowed when asked)
Start-Process -FilePath "$game\GTAIV.exe" -WorkingDirectory $game -ArgumentList '-windowed'
Start-Sleep -Seconds $Gap
$env:GTAIVCOOP_INSTANCE = '2'
Start-Process -FilePath "$game\GTAIV.exe" -WorkingDirectory $game -ArgumentList '-windowed'
Remove-Item Env:GTAIVCOOP_INSTANCE
"started host (GTAIVCoop.log) and client (GTAIVCoop_2.log)"
