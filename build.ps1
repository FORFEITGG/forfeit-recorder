# Builds the recorder: OBS (only the parts the helper uses), the helper itself, then dist/,
# the folder the FORFEIT app ships. Needs Visual Studio 2026 (C++ desktop, Windows 11 SDK
# 26100, ATL) and CMake 4.2 or newer. OBS's build downloads its own prebuilt dependencies.
param([string]$Config = "RelWithDebInfo")
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) { $cmake = "C:\Program Files\CMake\bin\cmake.exe" }
function Run { & $cmake @args; if ($LASTEXITCODE) { throw "cmake $args failed ($LASTEXITCODE)" } }

# Our changes to OBS, in patches/: applied once, skipped when already in the tree.
foreach ($patch in Get-ChildItem patches -Filter *.patch) {
  & { $ErrorActionPreference = "Continue"; git -C obs-studio apply --reverse --check $patch.FullName 2>$null }
  if ($LASTEXITCODE -eq 0) { continue }
  git -C obs-studio apply $patch.FullName
  if ($LASTEXITCODE) { throw "patch $($patch.Name) does not apply" }
}

# Everything the helper doesn't use stays off, including every feature that would reach the
# internet on its own (compatibility and service updates; patches/ makes win-capture honour
# COMPAT_UPDATES, which 33.0.1 ignores).
$off = "FRONTEND", "BROWSER", "WEBSOCKET", "SCRIPTING", "VST", "AJA", "DECKLINK", "WEBRTC",
  "NEW_MPEGTS_OUTPUT", "COMPAT_UPDATES", "NVAFX", "NVVFX", "VLC", "COREAUDIO_ENCODER", "FREETYPE",
  "SERVICE_UPDATES", "VIRTUALCAM"
Run --preset windows-x64 -S obs-studio -B build/obs ($off | ForEach-Object { "-DENABLE_$_=OFF" })
Run --build build/obs --config $Config --parallel --target libobs libobs-d3d11 libobs-winrt `
  win-capture win-wasapi obs-nvenc obs-nvenc-test obs-qsv11 obs-qsv-test obs-ffmpeg obs-amf-test `
  obs-x264 obs-outputs image-source

Run -S . -B build/helper -G "Visual Studio 18 2026" -A x64
Run --build build/helper --config $Config

# dist/: OBS's own layout (bin/64bit, core/<module>, data/libobs), plus FFmpeg's DLLs and
# ffmpeg.exe from OBS's prebuilt dependencies (the app cuts and exports clips with it).
$rundir = "build/obs/rundir/$Config"
$deps = Get-ChildItem obs-studio/.deps -Directory -Filter "obs-deps-*-x64" |
  Where-Object Name -NotMatch "qt6" | Select-Object -First 1
$depsTag = $deps.Name -replace "^obs-deps-(.+)-x64$", '$1'
$dist = "dist/forfeit-recorder"
$bin = "$dist/bin/64bit"
if (Test-Path $dist) { Remove-Item $dist -Recurse -Force }
New-Item $dist -ItemType Directory | Out-Null
Copy-Item "$rundir/*" $dist -Recurse -Exclude *.pdb
Get-ChildItem $dist -Recurse -Filter *.pdb | Remove-Item
# No game capture until the hook is signed and renamed (see README): its files stay out.
Get-ChildItem "$dist/core/win-capture/data" -Include graphics-hook*, inject-helper*, get-graphics-offsets*, obs-vulkan* -Recurse |
  Remove-Item
Copy-Item "$($deps.FullName)/bin/*.dll", "$($deps.FullName)/bin/ffmpeg.exe" $bin

# The Visual C++ runtime next to the exe, so a PC without the redistributable runs it too.
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -prerelease -products * -property installationPath
$redistVersion = (Get-Content "$vs/VC/Auxiliary/Build/Microsoft.VCRedistVersion.default.txt").Trim()
$crt = Get-ChildItem "$vs/VC/Redist/MSVC/$redistVersion/x64" -Directory -Filter "Microsoft.VC*.CRT" | Select-Object -First 1
if (-not $crt) { throw "Visual C++ runtime not found in $vs/VC/Redist/MSVC/$redistVersion/x64" }
Copy-Item "$($crt.FullName)/msvcp140.dll", "$($crt.FullName)/vcruntime140.dll", "$($crt.FullName)/vcruntime140_1.dll" $bin

# Licences: the helper and libobs (GPLv2 or later), FFmpeg and x264 as obs-deps builds them.
Copy-Item LICENSE, PROTOCOL.md, licenses/GPL-3.0.txt $dist
Copy-Item obs-studio/COPYING "$dist/COPYING"
New-Item "$dist/licenses" -ItemType Directory | Out-Null
Copy-Item "$($deps.FullName)/licenses" "$dist/licenses/obs-deps" -Recurse
@"
FORFEIT recorder: third-party software

OBS Studio 33.0.1 (libobs and its plugins)
  GPL-2.0-or-later, see COPYING. Source: https://github.com/obsproject/obs-studio/tree/33.0.1
  This build changes it with the patches in this project's patches/ folder.

FFmpeg (the avcodec, avformat, avutil, avfilter, avdevice, swresample, swscale DLLs, ffmpeg.exe)
  Built by obs-deps $depsTag with --enable-gpl --enable-version3: GPL-3.0-or-later, see
  GPL-3.0.txt. Source: https://ffmpeg.org/download.html (the version is in "ffmpeg -version").
  Build scripts: https://github.com/obsproject/obs-deps/tree/$depsTag

x264 (the libx264 DLL)
  GPL-2.0-or-later, see COPYING. Source: https://code.videolan.org/videolan/x264
  Build scripts: https://github.com/obsproject/obs-deps/tree/$depsTag

Microsoft Visual C++ runtime (msvcp140.dll, vcruntime140.dll, vcruntime140_1.dll)
  Redistributable files of Visual Studio, under Microsoft's licence terms for them.

The other DLLs from obs-deps carry their licences in licenses/obs-deps.
Prebuilt obs-deps: https://github.com/obsproject/obs-deps/releases/tag/$depsTag
"@ | Set-Content "$dist/THIRD-PARTY.txt" -Encoding utf8

$commit = git rev-parse --verify --quiet HEAD
if (-not $commit) {
  $source = "uncommitted: built before this project's first commit"
} elseif (git status --porcelain) {
  $source = "commit $commit, with uncommitted changes"
} else {
  $source = "commit $commit"
}
"Source: https://github.com/FORFEITGG/forfeit-recorder ($source)" |
  Set-Content "$dist/SOURCE.txt" -Encoding utf8
Write-Host "dist ready: $dist"
