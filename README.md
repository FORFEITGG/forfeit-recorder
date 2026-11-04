# forfeit-recorder

The recorder of the FORFEIT app for Windows: a small program that records League of Legends
with **libobs, the engine of [OBS Studio](https://obsproject.com)**, without OBS's interface.
The FORFEIT app starts it during a game and drives it over stdin/stdout ([PROTOCOL.md](PROTOCOL.md)).

It captures the game's window (Windows Graphics Capture) or the monitor the game is on
(Desktop Duplication or Windows Graphics Capture, optionally cropped to the game's window),
encodes on the GPU (NVIDIA NVENC, AMD AMF, Intel QSV; x264 when none works, falling through to
the next when one fails to start), and writes Hybrid MP4 files: short ones the app cuts clips
from, and optionally the whole game. It never connects to the internet.

## License

GPL-2.0-or-later, like libobs ([LICENSE](LICENSE)). Built on OBS Studio 33.0.1
([obs-studio](obs-studio), a submodule at that tag), changed only by the patches in
[patches](patches) (win-capture no longer downloads compatibility data from obsproject.com).
The FORFEIT app itself is a separate program that runs this one; it does not link to it.

`dist/forfeit-recorder` ships FFmpeg, built by obs-deps with `--enable-gpl --enable-version3`
(GPL-3.0-or-later), and x264 (GPL-2.0-or-later). `THIRD-PARTY.txt` there names their sources,
next to `COPYING` (GPLv2), `GPL-3.0.txt` and the other libraries' licences in `licenses`.

## Building

Needs Windows, Visual Studio 2026 (desktop C++, Windows 11 SDK 26100, ATL), CMake 4.2 or
newer and Git.

```powershell
git clone --recurse-submodules --shallow-submodules https://github.com/FORFEITGG/forfeit-recorder
cd forfeit-recorder
./build.ps1
```

`dist/forfeit-recorder` is the result: the helper in `bin/64bit` with FFmpeg from OBS's
prebuilt dependencies and the Visual C++ runtime (so a PC without the redistributable runs it),
OBS's modules in `core`, and the licences. `build.ps1` applies `patches/` to the submodule
first and writes the commit it was built from to `SOURCE.txt`.

## Game capture

Not built in. It needs a signed hook; when it is added, its kernel objects and its
ProgramData folder will carry this project's own names, so it never meets OBS Studio's.
