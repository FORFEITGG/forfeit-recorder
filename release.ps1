# Packs dist/forfeit-recorder (built by build.ps1) into dist/forfeit-recorder-<version>.zip, the
# file a GitHub release v<version> carries. Rewind's tools/get-recorder.ps1 downloads it and checks
# it against the SHA256 printed here, which goes on line 2 of Rewind's recorder.lock.
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$dist = "dist/forfeit-recorder"
if (-not (Test-Path "$dist/bin/64bit/forfeit-recorder.exe")) { throw "no ${dist}: run build.ps1 first" }
# A release is built from a commit anyone can rebuild it from (the GPL's source offer).
$source = Get-Content "$dist/SOURCE.txt" -Raw
if ($source -notmatch "\(commit [0-9a-f]{40}\)") { throw "dist is not from a clean commit: $source" }

$version = [regex]::Match((Get-Content src/main.cpp -Raw), '#define RECORDER_VERSION "([0-9.]+)"').Groups[1].Value
if (-not $version) { throw "RECORDER_VERSION not found in src/main.cpp" }

$zip = "dist/forfeit-recorder-$version.zip"
Remove-Item $zip -ErrorAction SilentlyContinue
Compress-Archive -Path "$dist/*" -DestinationPath $zip
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()

Write-Host "zip:    $zip"
Write-Host "sha256: $hash"
Write-Host ""
Write-Host "Next: a GitHub release tagged v$version with this zip attached, then in Rewind's"
Write-Host "recorder.lock: line 1 $version, line 2 $hash"
