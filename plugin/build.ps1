# Builds plugin\bin\GTAIVCoop.asi (Release|Win32). Optional: -Deploy "<game folder>" copies the .asi there.
param([string]$Deploy)
$msbuild = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe"
& $msbuild "$PSScriptRoot\build\GTAIVCoop.vcxproj" -p:Configuration=Release -p:Platform=Win32 -m -nologo -v:minimal
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($Deploy) { Copy-Item "$PSScriptRoot\bin\GTAIVCoop.asi" $Deploy -Force; "deployed to $Deploy" }
