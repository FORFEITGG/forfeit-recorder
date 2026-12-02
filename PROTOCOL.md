# Protocol (version 1)

The app starts `bin/64bit/forfeit-recorder.exe` with pipes on stdin, stdout and stderr.
Every line on stdin is one command; every line on stdout is one event. Both are JSON objects.
Events carry `"v": 1`. stderr is libobs's log, as plain text.

Closing stdin is the same as `quit`: the helper stops any recording, closes its files and exits.

## Commands

A command may carry a numeric `id`; the event that answers it carries the same `id`.

### `start`

```json
{
  "op": "start", "id": 1,
  "video": {
    "source": "window",
    "window": "League of Legends (TM) Client:RiotWindowClass:League of Legends.exe",
    "cursor": true,
    "width": 1920, "height": 1080, "outWidth": 1920, "outHeight": 1080, "fps": 60,
    "encoder": "auto", "codec": "h264", "kbps": 12000, "keyint": 2
  },
  "audio": [
    { "track": 2, "app": "League of Legends.exe" },
    { "track": 3, "app": "Discord.exe" },
    { "track": 4, "mic": "default", "mono": true, "db": 0 }
  ],
  "ring": { "dir": "D:/Videos/FORFEIT/.ring", "seconds": 10 },
  "game": "D:/Videos/FORFEIT/2026-11-01 EUW1_7000000000/game.mp4",
  "hotkeys": {
    "clip": { "key": "OBS_KEY_F9", "alt": true },
    "mark": { "key": "OBS_KEY_F10", "alt": true }
  }
}
```

- `video.source`: `game` (game capture: the frames from the game's own Present through OBS's
  signed hook), `window` (Windows Graphics Capture of one window, `title:class:exe`, matched by
  title, else by executable), `monitor` or `test` (a plain colour, for tests that must not
  capture anything).
- Game capture (`"source": "game"`) needs `video.window` and `video.fallback`: a `window` or
  `monitor` video object (its own `source`, `window`, `method`…). The fallback records instead
  while OBS Studio or Streamlabs runs (they share the hook), or once the game's window has been
  there 15 s without a hook; the switch keeps the same files going and sends `capture`.
- The helper records on the GPU it started on: the one named by `--adapter <LUID>` (16 hex
  digits, as `ready`'s `gpuLuid` and `error` `adapter`'s `luid` give it), else the GPU with the
  most video memory. When the game named in `video.window` draws on another GPU, `start` answers
  `error` with `code` `adapter` and that GPU's `luid`: start the helper again with it.
- Monitor capture (`"source": "monitor"`), all optional:
  - `video.monitor`: OBS's id of the monitor. Empty or missing: the monitor that holds the
    window named in `video.window` (exclusive fullscreen too), else the primary monitor.
  - `video.method`: `auto` (default, OBS's choice), `dxgi` (Desktop Duplication: no yellow
    border on Windows 10) or `wgc` (Windows Graphics Capture).
  - `video.cropToWindow`: `true` crops the picture to the client area of the `video.window`
    window (windowed League on Windows 10), measured again every second.
- `video.encoder`: `auto` (NVENC, then AMF, then QSV, then x264) or one of those names. With
  `auto`, an encoder that fails to start (an old driver, say) hands over to the next one.
  Constant bitrate, a keyframe every `keyint` seconds, no B-frames.
- `video.codec`: `h264` (the default), `hevc` or `av1`, tried on the encoders in the same
  order. When none of them can record it (AV1 on an older GPU, or x264, which is H.264 only),
  the recording is H.264 instead of failing; `started.codec` says which.
- `audio`: each source has its own track (2–6) and is also mixed into track 1. Opus audio.
  - `db`: optional, the source's volume in dB (0, the default, is as captured), applied to its
    own track and the mix alike.
  - `mic`: an id from `mics`, or `default` (Windows' default microphone). One that is gone
    (unplugged) records from the default microphone instead. When Windows' default is Stereo Mix
    (it records what the speakers play, so the game and apps would be in twice), `default`
    records the communications default or the device most like a microphone instead.
  - `desktop`: `true` records everything Windows' default speakers play (every app's sound, so
    an `app` entry beside it would be in the mix twice). For recordings of the desktop. Since
    0.1.5; older helpers answer `error`.
- `ring`: Hybrid MP4 files of `seconds` each (a multiple of `keyint`) in `dir`. The helper never
  deletes them: the app does.
- `game`: optional. The whole game as one Hybrid MP4 from the same encoders.
- `hotkeys`: optional, in OBS's hotkey format. They work while another window has focus and do
  not take the key from it.

Answer: `started` with `encoder` (the OBS encoder id), `codec` and `capture`, or `error`.

### `game_front`

`{"op": "game_front", "front": false}` while another window is in front of the game: with
monitor capture the picture goes black and the audio keeps going, so it never records what the
player switched to. `"front": true` brings the picture back. Other captures record only the game
and ignore it. Each recording starts in front. No answer.

### `mark`

`{"op": "mark", "name": "Triple kill"}` adds a chapter to the whole-game file. Answer: `marked`.

### `mics`

`{"op": "mics", "id": 1}` lists the microphones. Answer: `mics` with `mics`
(`[{id, name}]`), `default` first.

### `stop`, `quit`

`stop` ends the recording and closes the files (answer: `stopped`). `quit` also exits.

## Events

| Event | Fields |
|---|---|
| `ready` | `version`, `obs`, `protocol`, `encoders` (`[{name, codecs}]`, `codecs` such as `["h264", "hevc"]`: the codecs that encoder is registered for), `modules` (all loaded), `gpu` and `gpuLuid` (the GPU it records on) |
| `started` | `encoder`, `codec` (`h264`, `hevc` or `av1`: what really records), `capture`: `game` (game capture, waiting for its hook until `capture` says otherwise), `wgc` (window capture, or monitor capture with `wgc`), `dxgi`, `monitor` (monitor capture, method `auto`) or `test`; `gpu`; `gameGpu` (`name`, `exe`, `weaker`: a GPU with far more video memory sits idle) when the game's GPU is known; `screenGpu` when the game's screen is plugged into another GPU than it draws on (desktops only) |
| `capture` | `method`: `game` once the hook is in, or the fallback's capture with `reason` |
| `segment` | `file`, `start`: a new ring file began; `start` is the wall-clock time (ms since 1970) of its first frame |
| `game` | `start`: the wall-clock time of the whole-game file's first frame |
| `hotkey` | `name` (`clip` or `mark`), `at` (wall-clock ms); the helper also plays a short tick |
| `stats` | every 5 s while recording: `fps`, `frames`, `lagged`, `skipped`, `dropped`, `cpu` (% of the whole CPU), `memMB`, `source` (the window is being captured) |
| `mics` | `mics`: `[{id, name}]`, `default` first |
| `marked`, `stopped` | |
| `error` | `code`, `message` (`output_stopped` also has `output` and `status`) |

`video.method`, `video.cropToWindow`, `game_front`, `capture`, `mics`, game capture, `--adapter`,
the GPU fields, `video.codec`, `ready.encoders[].codecs` and `started.codec` were added within
version 1:
all optional, so an app that never sends or reads them keeps working.

Times in a file map to the wall clock as `start + t`: the file's timeline begins at its first
frame.
