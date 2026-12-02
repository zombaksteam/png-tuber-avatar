# Збирає obs-pngtuber.dll під OBS 32 та OBS 33, оновлює dist\obs-32 і dist\obs-33.
#   .\build.ps1                 - зібрати всі доступні версії в dist\
#   .\build.ps1 -Install        - зібрати й встановити у локальний OBS (OBS має бути закритий)
#   .\build.ps1 -ObsDir "D:\OBS" -ObsSrc "..\obs-studio-33" -Install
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

$repoRoot = Split-Path $PSScriptRoot -Parent
$distRoot = Join-Path $repoRoot "dist"

function Get-LibobsMajor([string]$obsSrcRoot) {
    $cfg = Join-Path $obsSrcRoot "libobs\obs-config.h"
    if (Test-Path $cfg) {
        $m = Select-String -Path $cfg -Pattern '#define\s+LIBOBS_API_MAJOR_VER\s+(\d+)' | Select-Object -First 1
        if ($m) { return [int]$m.Matches[0].Groups[1].Value }
    }
    return 0
}

function Invoke-Bat([string]$batPath, [string]$body) {
    Set-Content -Encoding Default $batPath ("@echo off`r`n" + $body)
    cmd /c "`"$batPath`"" | Out-Host
}

function Build-Target([string]$targetName, [string]$targetObsDir, [string]$targetObsSrc) {
    $obsDll = Join-Path $targetObsDir "bin\64bit\obs.dll"
    if (-not (Test-Path $obsDll)) { throw "Не знайдено $obsDll" }
    $inc = (Resolve-Path (Join-Path $targetObsSrc "libobs")).Path

    $build = Join-Path $PSScriptRoot "build\$targetName"
    New-Item -ItemType Directory -Force $build | Out-Null
    $bat = Join-Path $build "_step.bat"

    Invoke-Bat $bat @"
call "$vcvars" >nul || exit /b 1
cd /d "$build"
dumpbin /nologo /exports "$obsDll" > obs_exports.txt || exit /b 1
"@
    if ($LASTEXITCODE -ne 0) { throw "dumpbin failed ($targetName)" }

    $names = foreach ($line in Get-Content (Join-Path $build "obs_exports.txt")) {
        if ($line -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]+\s+(\S+)') { $Matches[1] }
    }
    Set-Content -Encoding ASCII (Join-Path $build "obs.def") (@("LIBRARY obs.dll", "EXPORTS") + $names)

    $src = "`"$PSScriptRoot\src\plugin-main.c`" `"$PSScriptRoot\src\pngtuber-source.c`""
    Invoke-Bat $bat @"
call "$vcvars" >nul || exit /b 1
cd /d "$build"
lib /nologo /def:obs.def /machine:x64 /out:obs.lib >nul || exit /b 1
cl /nologo /O2 /MD /W3 /utf-8 /std:c11 /D_CRT_SECURE_NO_WARNINGS /I"$PSScriptRoot\include" /I"$inc" $src /LD /Fe:obs-pngtuber.dll /link obs.lib user32.lib comdlg32.lib || exit /b 1
"@
    if ($LASTEXITCODE -ne 0) { throw "Збірка не вдалася ($targetName)" }

    $dllOut = Join-Path $build "obs-pngtuber.dll"
    Write-Host "OK ($targetName): $dllOut" -ForegroundColor Green

    $distDir = Join-Path $distRoot $targetName
    if (Test-Path $distDir) { Remove-Item $distDir -Recurse -Force }
    $distPluginDir = Join-Path $distDir "obs-plugins\64bit"
    $distDataDir = Join-Path $distDir "data\obs-plugins\obs-pngtuber"
    New-Item -ItemType Directory -Force $distPluginDir, $distDataDir | Out-Null
    Copy-Item $dllOut $distPluginDir -Force
    Copy-Item (Join-Path $PSScriptRoot "data\*") $distDataDir -Recurse -Force
    Write-Host "Dist updated: $distDir" -ForegroundColor Green
}

$major = Get-LibobsMajor $ObsSrc
if ($major -le 0) { throw "Не вдалося визначити LIBOBS_API_MAJOR_VER у $ObsSrc" }
$primaryName = "obs-$major"
Build-Target $primaryName $ObsDir $ObsSrc

# Якщо поруч є підготовлений SDK для OBS 33 (obs-33 + obs-studio-33), збираємо і його в dist\obs-33
$obs33Dir = Join-Path $repoRoot "obs-33"
$obs33Src = Join-Path $repoRoot "obs-studio-33"
if ($primaryName -ne "obs-33" -and (Test-Path (Join-Path $obs33Dir "bin\64bit\obs.dll")) -and (Test-Path (Join-Path $obs33Src "libobs"))) {
    Build-Target "obs-33" $obs33Dir $obs33Src
}

if ($Install) {
    if (Get-Process obs64 -ErrorAction SilentlyContinue) { throw "Закрийте OBS перед встановленням." }
    $primaryDll = Join-Path $PSScriptRoot "build\$primaryName\obs-pngtuber.dll"
    $pluginDir = Join-Path $ObsDir "obs-plugins\64bit"
    $dataDir = Join-Path $ObsDir "data\obs-plugins\obs-pngtuber"
    Copy-Item $primaryDll $pluginDir -Force
    New-Item -ItemType Directory -Force $dataDir | Out-Null
    Copy-Item (Join-Path $PSScriptRoot "data\*") $dataDir -Recurse -Force
    Write-Host "Встановлено ($primaryName) в $ObsDir" -ForegroundColor Green
}
