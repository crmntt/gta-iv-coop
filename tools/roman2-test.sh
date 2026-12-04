#!/bin/bash
# Self-test of story sync in Roman's 2nd mission ("It's Your Call"), both copies on this PC.
# Starts both games with the built plugin, starts the mission on the host, skips the opening cutscene by vote,
# drives to the phone shop (the realtime scene where Roman hands over the phone) and takes screenshots.
#   $1 = stage to stop after: cut | drive | scene (default scene)
STOP=${1:-scene}
G="/f/SteamLibrary/steamapps/common/Grand Theft Auto IV/GTAIV"
T="$(cd "$(dirname "$0")" && pwd -W)"
powershell -NoProfile -Command "Get-Process GTAIV -ErrorAction SilentlyContinue | Stop-Process -Force; Start-Sleep 3"
for i in 1 2 3 4 5 6 7 8 9 10; do cp "$T/../plugin/bin/GTAIVCoop.asi" "$G/" 2>/dev/null && break; sleep 1; done
rm -f "$G/GTAIVCoop_cmd.txt" "$G/GTAIVCoop_cmd_2.txt"
powershell -NoProfile -File "$T/run-two.ps1" || exit 1
cd "$G" || exit 1
until grep -q "player 1 .* appeared" GTAIVCoop.log 2>/dev/null; do sleep 3; done
sleep 5
echo "tp 825.6 -255.2 15.4" > GTAIVCoop_cmd_2.txt; sleep 4
echo "tp 816.2 -253.3 14.5" > GTAIVCoop_cmd.txt; sleep 12
echo skipvote > GTAIVCoop_cmd.txt; echo skipvote > GTAIVCoop_cmd_2.txt; sleep 1
powershell -NoProfile -File "$T/click.ps1" host > /dev/null
until grep -q "cutscene: .* over" GTAIVCoop.log; do sleep 2; done
echo "cutscene over"
[ "$STOP" = cut ] && exit 0
sleep 35
echo enter > GTAIVCoop_cmd.txt; sleep 25
echo "drove off"
[ "$STOP" = drive ] && exit 0
echo "tp 1221.5 60 37.5" > GTAIVCoop_cmd.txt; echo "tp 1225.5 62 37.5" > GTAIVCoop_cmd_2.txt; sleep 8
echo "tp 1221.5 84.1 38.2" > GTAIVCoop_cmd.txt; echo "tp 1224.5 80.1 37.5" > GTAIVCoop_cmd_2.txt
until grep -q "realtime scene starts" GTAIVCoop.log; do sleep 1; done
sleep 9
powershell -NoProfile -File "$T/shot.ps1" > /dev/null
echo "scene shots taken"
