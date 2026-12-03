# forfeit-recorder

The recorder of the FORFEIT app for Windows: a small program that records League of Legends
with **libobs, the engine of [OBS Studio](https://obsproject.com)**, without OBS's interface.
The FORFEIT app starts it during a game and drives it over stdin/stdout ([PROTOCOL.md](PROTOCOL.md)).
It also builds on Linux ([below](#linux)).

It captures the game itself (game capture, falling back on its own when that can't hook), the
game's window (Windows Graphics Capture) or the monitor the game is on (Desktop Duplication or
Windows Graphics Capture, optionally cropped to the game's window), on the GPU the game draws on,
encodes on the GPU (NVIDIA NVENC, AMD AMF, Intel QSV; x264 when none works, falling through to
the next when one fails to start), and writes Hybrid MP4 files: short ones the app cuts clips
from, and optionally the whole game. It never connects to the internet.

## License

GPL-2.0-or-later, like libobs ([LICENSE](LICENSE)). Built on OBS Studio 33.0.1
([obs-studio](obs-studio), a submodule at that tag), changed only by the patches in
[patches](patches): win-capture no longer downloads compatibility data from obsproject.com,
desktop sound can leave one process out, the frame timer waits on a high-resolution timer
instead of spinning, and Windows Graphics Capture takes at most two frames per recorded frame.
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

## Linux

The same helper and protocol on Linux, against the system's libobs (31 or newer, with its
headers) instead of the submodule: Wayland (tested on KDE Plasma) or X11. It needs CMake, a C++20
compiler and the development files of libobs, PipeWire, libpulse, GIO, wayland-client, X11 with
XRandR, and SIMDe.

```sh
./build.sh
```

`dist/forfeit-recorder` then holds the helper, `LICENSE`, `PROTOCOL.md` and `SOURCE.txt`;
OBS's modules and FFmpeg come from the system. What differs from Windows:

- Picture: on Wayland the desktop portal's PipeWire capture (the player picks the screen or window
  once; the portal's restore token is kept in `~/.config/forfeit-recorder`), on X11 window
  capture (XComposite) or monitor capture (XSHM). There is no game capture: `"source": "game"`
  records its fallback.
- Encoders: NVENC, VA-API, then x264. `--adapter` takes a render node (`renderD128`), a PCI id or
  a PCI slot; there is no check of the GPU the game draws on.
- Sound: an app's sound and the desktop without one process tree through PipeWire, the mic and
  the whole desktop through PulseAudio (PipeWire's own server answers it).
- Keys: on X11 as on Windows; on Wayland through the desktop portal's global shortcuts, else
  KDE's KGlobalAccel. The window in front and the game's window come from a small KWin script on
  KDE Wayland, and from the window manager's own list on X11.

## Game capture

The hook that game capture loads into the game is OBS Project's own signed build, unchanged:
`build.ps1` takes `graphics-hook`, `inject-helper` and `get-graphics-offsets` (32 and 64 bit)
from OBS Studio 33.0.1's official Windows release (checked by SHA-256 and by their signature)
instead of the ones built here, because anti-cheat software lets only signed code into a game.
The Vulkan layer stays out, so win-capture never copies the hook to ProgramData or touches the
Vulkan registry: it loads from this folder, and OBS Studio's own files are left alone.

The hook's kernel objects carry OBS's names, so the helper uses game capture only while OBS
Studio (or Streamlabs) isn't running, and falls back to the capture the app gave it when the
game hasn't been hooked within 15 seconds of its window appearing.
