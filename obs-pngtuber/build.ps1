# Збирає obs-pngtuber.dll і (опційно) встановлює в OBS.
#   .\build.ps1                 - тільки зібрати
#   .\build.ps1 -Install        - зібрати і скопіювати в OBS (OBS має бути закритий)
#   .\build.ps1 -ObsDir "D:\OBS" -Install
param(
    [string]$ObsDir = (Resolve-Path "$PSScriptRoot\..\..").Path,
    [string]$ObsSrc = (Join-Path $PSScriptRoot "..\obs-studio"),
    [switch]$Install
)
$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Не знайдено MSVC (Visual Studio Build Tools з C++)." }
$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"

$obsDll = Join-Path $ObsDir "bin\64bit\obs.dll"
if (-not (Test-Path $obsDll)) { throw "Не знайдено $obsDll" }
$inc = (Resolve-Path (Join-Path $ObsSrc "libobs")).Path

$build = Join-Path $PSScriptRoot "build"
New-Item -ItemType Directory -Force $build | Out-Null

# Імпорт-бібліотека obs.lib генерується прямо з obs.dll встановленого OBS,
# тож не треба збирати сам OBS.
function Invoke-Bat([string]$body) {
    $bat = Join-Path $build "_step.bat"
    Set-Content -Encoding Default $bat ("@echo off`r`n" + $body)
    cmd /c "`"$bat`""
}

$cmd = @"
call "$vcvars" >nul || exit /b 1
cd /d "$build"
dumpbin /nologo /exports "$obsDll" > obs_exports.txt || exit /b 1
"@
Invoke-Bat $cmd
if ($LASTEXITCODE -ne 0) { throw "dumpbin failed" }

$names = foreach ($line in Get-Content (Join-Path $build "obs_exports.txt")) {
    if ($line -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]+\s+(\S+)') { $Matches[1] }
}
Set-Content -Encoding ASCII (Join-Path $build "obs.def") (@("LIBRARY obs.dll", "EXPORTS") + $names)

$src = "`"$PSScriptRoot\src\plugin-main.c`" `"$PSScriptRoot\src\pngtuber-source.c`""
$cmd = @"
call "$vcvars" >nul || exit /b 1
cd /d "$build"
lib /nologo /def:obs.def /machine:x64 /out:obs.lib >nul || exit /b 1
cl /nologo /O2 /MD /W3 /utf-8 /std:c11 /D_CRT_SECURE_NO_WARNINGS /I"$PSScriptRoot\include" /I"$inc" $src /LD /Fe:obs-pngtuber.dll /link obs.lib user32.lib comdlg32.lib || exit /b 1
"@
Invoke-Bat $cmd
if ($LASTEXITCODE -ne 0) { throw "Збірка не вдалася" }
Write-Host "OK: $build\obs-pngtuber.dll" -ForegroundColor Green

# Оновлюємо папку dist/ для релізу (готові файли зі структурою папок OBS)
$distDir = Join-Path (Split-Path $PSScriptRoot -Parent) "dist"
if (Test-Path $distDir) { Remove-Item $distDir -Recurse -Force }
$distPluginDir = Join-Path $distDir "obs-plugins\64bit"
$distDataDir = Join-Path $distDir "data\obs-plugins\obs-pngtuber"
New-Item -ItemType Directory -Force $distPluginDir, $distDataDir | Out-Null
Copy-Item (Join-Path $build "obs-pngtuber.dll") $distPluginDir -Force
Copy-Item (Join-Path $PSScriptRoot "data\*") $distDataDir -Recurse -Force
Write-Host "Dist updated: $distDir" -ForegroundColor Green

if ($Install) {
    if (Get-Process obs64 -ErrorAction SilentlyContinue) { throw "Закрийте OBS перед встановленням." }
    $pluginDir = Join-Path $ObsDir "obs-plugins\64bit"
    $dataDir = Join-Path $ObsDir "data\obs-plugins\obs-pngtuber"
    Copy-Item (Join-Path $build "obs-pngtuber.dll") $pluginDir -Force
    New-Item -ItemType Directory -Force $dataDir | Out-Null
    Copy-Item (Join-Path $PSScriptRoot "data\*") $dataDir -Recurse -Force
    Write-Host "Встановлено в $ObsDir" -ForegroundColor Green
}
