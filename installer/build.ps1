# Builds installer\bin\GTAIVCoopSetup.exe with the .NET Framework's own C# compiler (no SDK needed).
# The mod (plugin\bin\GTAIVCoop.asi) is embedded, so build the plugin first.
# -Test: bin\GTAIVCoopSetup-test.exe, which doesn't ask for admin (for testing on a folder you own).
param([switch]$Test)
$ErrorActionPreference = 'Stop'
$fw = "$env:WINDIR\Microsoft.NET\Framework\v4.0.30319"
$csc = "$fw\csc.exe"
$asi = Join-Path $PSScriptRoot '..\plugin\bin\GTAIVCoop.asi'
if (-not (Test-Path $asi)) { throw "build the plugin first ($asi missing)" }
$bin = Join-Path $PSScriptRoot 'bin'
New-Item -ItemType Directory -Force $bin | Out-Null
$man = Join-Path $PSScriptRoot 'app.manifest'
$out = Join-Path $bin 'GTAIVCoopSetup.exe'
if ($Test) {
    $out = Join-Path $bin 'GTAIVCoopSetup-test.exe'
    $testMan = Join-Path $bin 'test.manifest'
    (Get-Content $man) -replace 'requireAdministrator', 'asInvoker' | Set-Content $testMan -Encoding utf8
    $man = $testMan
}
$launcher = Join-Path $bin 'GTAIVCoopLauncher.exe'
& $csc /nologo /target:winexe /optimize+ /platform:anycpu "/out:$launcher" /r:System.Windows.Forms.dll /r:System.Drawing.dll (Join-Path $PSScriptRoot 'Launcher.cs')
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& $csc /nologo /target:winexe /optimize+ /platform:anycpu "/out:$out" "/win32manifest:$man" "/resource:$asi,GTAIVCoop.asi" "/resource:$launcher,GTAIVCoopLauncher.exe" `
    /r:System.Windows.Forms.dll /r:System.Drawing.dll "/r:$fw\System.IO.Compression.dll" "/r:$fw\System.IO.Compression.FileSystem.dll" `
    (Join-Path $PSScriptRoot 'Setup.cs')
if ($LASTEXITCODE) { exit $LASTEXITCODE }
"built $out ($([math]::Round((Get-Item $out).Length / 1KB)) KB)"
