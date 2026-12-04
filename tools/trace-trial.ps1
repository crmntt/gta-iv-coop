# Research helper: starts only the host copy with natives [Lo, Hi) also traced, starts Roman's 2nd mission,
# skips its cutscene and reports whether the game crashed plus which extra natives roman2 called.
param([int]$Lo, [int]$Hi, [int]$Wait = 25, [string]$Pre = "")
$game = "F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV"
Get-Process GTAIV -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep 3
$ini = "$game\GTAIVCoop.ini"
$t = Get-Content $ini | Where-Object { $_ -notmatch '^trace_(lo|hi)=' }
$t += "trace_lo=$Lo"; $t += "trace_hi=$Hi"
Set-Content $ini $t -Encoding ascii
Remove-Item "$game\GTAIVCoop_cmd*.txt" -ErrorAction SilentlyContinue
Start-Process -FilePath "$game\GTAIV.exe" -WorkingDirectory $game
$log = "$game\GTAIVCoop.log"
Start-Sleep 15
for ($i = 0; $i -lt 60; $i++) { if ((Get-Content $log -ErrorAction SilentlyContinue) -match 'natives: hooked') { break }; Start-Sleep 2 }
Start-Sleep 8
if ($Pre) { Set-Content "$game\GTAIVCoop_cmd.txt" $Pre -Encoding ascii; Start-Sleep 2 }
Set-Content "$game\GTAIVCoop_cmd.txt" "tp 816.2 -253.3 14.5" -Encoding ascii
Start-Sleep 12
Set-Content "$game\GTAIVCoop_cmd.txt" "skipvote" -Encoding ascii
Start-Sleep 1
& "$PSScriptRoot\click.ps1" host | Out-Null   # the injected skip press lands more reliably with the window in front
Start-Sleep $Wait
Set-Content "$game\GTAIVCoop_cmd.txt" "tracecount" -Encoding ascii
Start-Sleep 3
$l = Get-Content $log
"range $Lo-$Hi : " + (($l -match 'natives: hooked') -join ' ')
$l -match 'EXCEPTION|WATCHDOG: no frame' | Select-Object -First 3
$l -match 'cmd: tracecount' | ForEach-Object { $_.Substring(12) }
