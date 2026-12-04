#!/bin/bash
# Step 6 self-test: three copies start solo (mode=off), copy 1 hosts by dialing 2667 on its phone, copy 2 dials the
# room code with real key presses, copy 3 joins with the "dial" test command and no lobby (LAN only). Then copy 1 pauses (Esc) for 15 s to
# check nobody times out, and copy 3 leaves by dialing 53283. Needs bun (starts server/lobby.js on UDP 27950).
# The inis are backed up and put back at the end.
G="/f/SteamLibrary/steamapps/common/Grand Theft Auto IV/GTAIV"; T="$(cd "$(dirname "$0")" && pwd)"; TW="$(cd "$T" && pwd -W)"
powershell -NoProfile -Command "Get-Process GTAIV -ErrorAction SilentlyContinue | Stop-Process -Force; Start-Sleep 3"
for i in 1 2 3 4 5 6 7 8 9 10; do cp "$T/../plugin/bin/GTAIVCoop.asi" "$G/" 2>/dev/null && break; sleep 1; done
rm -f "$G"/GTAIVCoop_cmd*.txt
powershell -NoProfile -Command "
  \$g = 'F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV'
  if (-not (Test-Path \"\$g\GTAIVCoop_3.ini\")) { (Get-Content \"\$g\GTAIVCoop_2.ini\") -replace '^name=.*', 'name=Niko3' | Set-Content \"\$g\GTAIVCoop_3.ini\" -Encoding ascii }
  foreach (\$s in '', '_2', '_3') {
    \$f = \"\$g\GTAIVCoop\$s.ini\"; Copy-Item \$f \"\$f.phonetest\" -Force
    (Get-Content \$f) -replace '^mode=.*', 'mode=off' | Where-Object { \$_ -notmatch '^lobby=' } | Set-Content \$f -Encoding ascii
    if (\$s -eq '_3') { Add-Content \$f 'lobby=' -Encoding ascii } else { Add-Content \$f 'lobby=127.0.0.1:27950' -Encoding ascii }   # copy 3: LAN only
  }"
restore() {
  powershell -NoProfile -Command "\$g = 'F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV'; foreach (\$s in '', '_2', '_3') { \$f = \"\$g\GTAIVCoop\$s.ini\"; if (Test-Path \"\$f.phonetest\") { Move-Item \"\$f.phonetest\" \$f -Force } }"
}
trap restore EXIT
powershell -NoProfile -Command "Get-CimInstance Win32_Process -Filter \"Name='bun.exe'\" | Where-Object { \$_.CommandLine -match 'lobby.js' } | ForEach-Object { Stop-Process -Id \$_.ProcessId -Force }"
(cd "$T/.." && bun server/lobby.js > "$T/lobby-test.log" 2>&1 &)
powershell -NoProfile -File "$TW\\run-n.ps1" -Count 3 || exit 1
cd "$G" || exit 1
for f in GTAIVCoop.log GTAIVCoop_2.log GTAIVCoop_3.log; do until grep -q "^\[.*\] network:" $f 2>/dev/null; do sleep 3; done; done
sleep 12
say() { echo "--- $*"; }
key() { powershell -NoProfile -File "$TW\\click.ps1" "$1" -Key "$2" | grep -v "^pressed\|^typed"; }
say "host dials 2667"
key host up; sleep 1.5
key host 2667; key host enter
sleep 4
grep -a "phone:\|network:" GTAIVCoop.log | tail -4
CODE=$(grep -ao "Room code [0-9]\{6\}" GTAIVCoop.log | tail -1 | grep -o "[0-9]\{6\}")
[ -z "$CODE" ] && { echo "no room code"; exit 1; }
powershell -NoProfile -File "$TW\\shot.ps1" -Count 1 >/dev/null; cp "$T/shots/host.png" "$T/shots/phone_host.png"
say "copy 2 dials $CODE"
key 2 up; sleep 1.5
key 2 $CODE; key 2 enter
say "copy 3 joins with the dial command"
echo "dial $CODE" > GTAIVCoop_cmd_3.txt
sleep 15
for f in GTAIVCoop_2.log GTAIVCoop_3.log; do echo "[$f]"; grep -a "phone:\|join:\|joined\|missions: main\|network:" $f | tail -6; done
echo "[host]"; grep -a "joined (id\|phone:" GTAIVCoop.log | tail -4
powershell -NoProfile -File "$TW\\shot.ps1" -Count 3 >/dev/null
say "host pauses for 15 s"
key host esc; sleep 15
key host esc; sleep 3
for f in GTAIVCoop_2.log GTAIVCoop_3.log; do echo "[$f] $(grep -ac 'lost connection' $f) lost-connection lines"; done
say "copy 3 dials 53283"
echo "dial 53283" > GTAIVCoop_cmd_3.txt; sleep 8
grep -a "phone:\|missions: main" GTAIVCoop_3.log | tail -3; grep -a "left (id" GTAIVCoop.log | tail -2
echo "[lobby]"; cat "$T/lobby-test.log"
