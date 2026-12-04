# Publishes a new version for the launcher's auto update:
#   builds the plugin + launcher + setup, copies GTAIVCoop.asi and GTAIVCoopLauncher.exe into release\,
#   writes release\update.json (version + SHA-256 of each file), and with -Push commits and pushes it to GitHub.
# Players' launchers read https://raw.githubusercontent.com/crmntt/gta-iv-coop/main/release/update.json on start
# (GitHub's raw cache can take ~5 minutes to show a new push).
param([switch]$Push, [switch]$NoBuild, [string]$Notes = "")
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $NoBuild) {
    & "$root\plugin\build.ps1"; if ($LASTEXITCODE) { throw "plugin build failed" }
    & "$root\installer\build.ps1"; if ($LASTEXITCODE) { throw "installer build failed" }
}
$rel = Join-Path $root 'release'
New-Item -ItemType Directory -Force $rel | Out-Null
$files = @(
    @{ name = 'GTAIVCoop.asi';         src = "$root\plugin\bin\GTAIVCoop.asi" },
    @{ name = 'GTAIVCoopLauncher.exe'; src = "$root\installer\bin\GTAIVCoopLauncher.exe" }
)
$proto = [int]([regex]::Match((Get-Content "$root\plugin\source\protocol.h" -Raw), 'kProtocolVersion\s*=\s*(\d+)').Groups[1].Value)
$version = Get-Date -Format 'yyyy.MM.dd.HHmm'
$entries = foreach ($f in $files) {
    Copy-Item $f.src (Join-Path $rel $f.name) -Force
    $p = Join-Path $rel $f.name
    [ordered]@{ name = $f.name; sha256 = (Get-FileHash $p -Algorithm SHA256).Hash.ToLower(); size = (Get-Item $p).Length }
}
$manifest = [ordered]@{ version = $version; protocol = $proto; notes = $Notes; files = @($entries) }
[IO.File]::WriteAllText((Join-Path $rel 'update.json'), ($manifest | ConvertTo-Json -Depth 4), (New-Object Text.UTF8Encoding $false))
Copy-Item "$root\installer\bin\GTAIVCoopSetup.exe" (Join-Path $rel 'GTAIVCoopSetup.exe') -Force # for new players (not auto-updated)
"release $version (protocol $proto) written to $rel"
if ($Push) {
    git -C $root add release
    git -C $root commit -m "Release $version" -m $(if ($Notes) { $Notes } else { "Protocol $proto." }) -m "Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>"
    if ($LASTEXITCODE) { throw "commit failed" }
    $ErrorActionPreference = 'Continue' # git writes its normal push output to stderr
    git -C $root push
    if ($LASTEXITCODE) { throw "push failed" }
    "pushed: players get it next time they open the launcher"
    # GitHub release with the installer, for new players (Releases page)
    $gh = 'C:\Program Files\GitHub CLI\gh.exe'
    $relNotes = @"
GTA IV story mode co-op (game version 1.0.8.0).$(if ($Notes) { "`n`n$Notes" })

**New players:** download **GTAIVCoopSetup.exe** and run it. It downgrades the game if needed, installs the mod and the launcher, and puts a shortcut on your desktop.

**Already installed:** just open the launcher - it updates itself and the mod automatically.

Protocol ${proto}: everyone in a game needs this version.
"@
    Push-Location $root
    & $gh release create "v$version" (Join-Path $rel 'GTAIVCoopSetup.exe') --title "GTA IV Co-op $version" --notes $relNotes --latest
    $code = $LASTEXITCODE; Pop-Location
    if ($code) { throw "release create failed" }
}
