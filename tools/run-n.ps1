# Starts N GTA IV copies on this PC for co-op testing (like run-two.ps1, any number).
#   copy 1 uses GTAIVCoop.ini, copy k uses GTAIVCoop_k.ini (GTAIVCOOP_INSTANCE=k lets it start next to the others).
#   A missing GTAIVCoop_k.ini is made from GTAIVCoop_2.ini with name=Niko<k>.
param([int]$Count = 3, [int]$Gap = 25)
$game = "F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV"
if (Get-Process GTAIV -ErrorAction SilentlyContinue) { "GTA IV is already running; close it first."; exit 1 }
for ($k = 1; $k -le $Count; $k++) {
    if ($k -ge 3 -and -not (Test-Path "$game\GTAIVCoop_$k.ini")) {
        (Get-Content "$game\GTAIVCoop_2.ini") -replace '^name=.*', "name=Niko$k" | Set-Content "$game\GTAIVCoop_$k.ini" -Encoding ascii
    }
    if ($k -ge 2) { $env:GTAIVCOOP_INSTANCE = "$k" }
    Start-Process -FilePath "$game\GTAIV.exe" -WorkingDirectory $game
    Remove-Item Env:GTAIVCOOP_INSTANCE -ErrorAction SilentlyContinue
    if ($k -lt $Count) { Start-Sleep -Seconds $Gap }
}
"started $Count copies (logs GTAIVCoop.log, GTAIVCoop_2.log, ...)"
