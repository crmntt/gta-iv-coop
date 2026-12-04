#!/bin/bash
# Restarts both copies; the client sets the globals given as "index value" pairs, then walks into Roman's mission marker.
# Prints what the client's "main" script did and saves tools/shots/client.png 10 s later.
G="/f/SteamLibrary/steamapps/common/Grand Theft Auto IV/GTAIV"; T="$(cd "$(dirname "$0")" && pwd)"
powershell -NoProfile -Command "Get-Process GTAIV -ErrorAction SilentlyContinue | Stop-Process -Force; Start-Sleep 3"
for i in 1 2 3 4 5 6 7 8 9 10; do cp "$T/../plugin/bin/GTAIVCoop.asi" "$G/" 2>/dev/null && break; sleep 1; done && rm -f "$G/GTAIVCoop_cmd.txt" "$G/GTAIVCoop_cmd_2.txt"
powershell -NoProfile -File "$T/run-two.ps1" >/dev/null; cd "$G"
until grep -q "player 1 .* appeared" GTAIVCoop.log 2>/dev/null; do sleep 3; done; sleep 5
while [ $# -ge 2 ]; do echo "gset $1 $2" > GTAIVCoop_cmd_2.txt; sleep 0.6; shift 2; done
echo "tp 816.2 -253.3 14.5" > GTAIVCoop_cmd_2.txt; sleep 10
powershell -NoProfile -File "$T/shot.ps1" >/dev/null
grep -a "missions\|cmd: global" GTAIVCoop_2.log | tail -12
