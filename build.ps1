# Builds chalkline-cam.dll for OBS 33 (Windows x64). Run from a Visual Studio developer shell (cl and lib on PATH).
#   -ObsSrc    the obs-studio source at tag 33.0.0 (needs libobs and deps/w32-pthreads)
#   -FfmpegDev the FFmpeg 8.1 shared dev build (include + lib), the FFmpeg that OBS 33 ships
param([Parameter(Mandatory)][string]$ObsSrc, [Parameter(Mandatory)][string]$FfmpegDev)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$ObsSrc = (Resolve-Path $ObsSrc).Path
$FfmpegDev = (Resolve-Path $FfmpegDev).Path
$build = Join-Path $here 'build'
New-Item -ItemType Directory -Force $build | Out-Null

# libobs expects a generated obsconfig.h.
@'
#pragma once
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
#define OBS_DATA_PATH "../../data"
#define OBS_PLUGIN_PATH "../../obs-plugins/64bit"
#define OBS_PLUGIN_DESTINATION "obs-plugins/64bit"
#define OBS_INSTALL_PREFIX ""
'@ | Set-Content -Encoding ascii (Join-Path $ObsSrc 'libobs\obsconfig.h')

# Import library for obs.dll, from its export list (sdk/obs.def, read from OBS 33.0.0's obs.dll).
lib /nologo /def:"$here\sdk\obs.def" /out:"$build\obs.lib" /machine:x64
if ($LASTEXITCODE) { exit $LASTEXITCODE }

cl /nologo /O2 /W3 /MD /LD /DWIN32 /D_WIN32_WINNT=0x0A00 /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS `
  /I "$ObsSrc\libobs" /I "$ObsSrc\deps\w32-pthreads" /I "$FfmpegDev\include" `
  "$here\src\chalkline-cam.c" /Fo"$build\\" /Fe"$build\chalkline-cam.dll" `
  /link "$build\obs.lib" "$FfmpegDev\lib\avformat.lib" "$FfmpegDev\lib\avcodec.lib" "$FfmpegDev\lib\avutil.lib" `
  ws2_32.lib iphlpapi.lib
if ($LASTEXITCODE) { exit $LASTEXITCODE }
Write-Host "Built $build\chalkline-cam.dll"
