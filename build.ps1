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
# Game capture's hook: OBS Project's own signed files from the official 33.0.1 release (anti-cheat
# lets a signed hook into the game; one built here would be unsigned). Without the Vulkan layer's
# json, win-capture never copies them to ProgramData nor touches the Vulkan registry: the hook
# loads from this folder and OBS Studio's own files are left alone.
$hookFiles = "graphics-hook32.dll", "graphics-hook64.dll", "inject-helper32.exe", "inject-helper64.exe",
  "get-graphics-offsets32.exe", "get-graphics-offsets64.exe"
$obsZip = "build/obs-release/OBS-Studio-33.0.1-Windows-x64.zip"
$obsZipSha = "0D9436451C2D772B33428E3FDAE9776F071895C335DE17283176306FB72651D3"
if (-not (Test-Path $obsZip) -or (Get-FileHash $obsZip -Algorithm SHA256).Hash -ne $obsZipSha) {
  New-Item (Split-Path $obsZip) -ItemType Directory -Force | Out-Null
  Invoke-WebRequest "https://github.com/obsproject/obs-studio/releases/download/33.0.1/OBS-Studio-33.0.1-Windows-x64.zip" -OutFile $obsZip
  if ((Get-FileHash $obsZip -Algorithm SHA256).Hash -ne $obsZipSha) { throw "$obsZip is not OBS 33.0.1's release" }
}
$winCapture = (Resolve-Path "$dist/core/win-capture/data").Path
Get-ChildItem $winCapture -Include graphics-hook*, inject-helper*, get-graphics-offsets*, obs-vulkan* -Recurse |
  Remove-Item
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path $obsZip).Path)
try {
  foreach ($name in $hookFiles) {
    $entry = $zip.GetEntry("core/win-capture/data/$name")
    if (-not $entry) { throw "$name is missing from $obsZip" }
    [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $winCapture $name), $true)
    $sig = Get-AuthenticodeSignature (Join-Path $winCapture $name)
    if ($sig.Status -ne "Valid" -or $sig.SignerCertificate.Subject -notmatch '^CN="OBS Project, LLC"') {
      throw "$name is not signed by OBS Project ($($sig.Status))"
    }
  }
} finally { $zip.Dispose() }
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
  Game capture's hook (core/win-capture/data: graphics-hook, inject-helper and
  get-graphics-offsets, 32 and 64 bit) is OBS Project's own signed build, unchanged, from
  https://github.com/obsproject/obs-studio/releases/tag/33.0.1 (same source and licence).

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
# obs-studio's own edits are this repository's patches/, applied above: not uncommitted work.
} elseif (git status --porcelain --ignore-submodules=dirty) {
  $source = "commit $commit, with uncommitted changes"
} else {
  $source = "commit $commit"
}
"Source: https://github.com/FORFEITGG/forfeit-recorder ($source)" |
  Set-Content "$dist/SOURCE.txt" -Encoding utf8
Write-Host "dist ready: $dist"
