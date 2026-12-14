# FFmpeg Player

Minimal Windows video player built directly on the FFmpeg libraries
(Win32 window + GDI for video, `waveOut` for audio).

## What it does

- Prints media info: container, duration, bitrate, codecs, resolution, fps,
  audio sample rate/channels.
- `/night` (`--night`) mode: re-encodes through `ffmpeg.exe` with the
  "night" effect (1.35× speed-up with pitch shift) and plays the result:

  ```
  -filter_complex "[0:v]setpts=PTS/1.35[v];[0:a]asetrate=<sr>*1.35,aresample=<sr>[a]"
  -map "[v]" -map "[a]"
  -c:v libx264 -crf 18 -preset fast
  -c:a aac -b:a 192k
  ```

  `<sr>` is the audio track's sample rate. Files without audio skip the
  audio filter/map.
- Decodes video frames and presents them in a resizable Win32 window
  (aspect-fit, `Esc` closes).
- Decodes audio, resamples to 16-bit stereo PCM, and plays it via `waveOut`.
  Playback timing is driven by the audio clock.

## Requirements

- Windows, MSVC (VS 2019+; tested with VS 2019 Build Tools)
- FFmpeg 9.x shared build with headers and import libs at `..\ffmpeg`
  (e.g. `ffmpeg-n9.1-*-win64-gpl-shared-*.zip` from
  <https://github.com/BtbN/FFmpeg-Builds/releases>), providing:
  - `ffmpeg\include\...`
  - `ffmpeg\lib\*.lib`
  - `ffmpeg\bin\ffmpeg.exe` and the runtime DLLs

## Build

```
player\build.bat
```

Outputs `player\build\player.exe` and copies the FFmpeg DLLs next to it.

## Run

```
player\build\player.exe path\to\video.mp4
player\build\player.exe --night path\to\video.mp4
```

Options:

- `--night`, `/night` — apply the 1.35× effect before playback
  (requires `ffmpeg.exe` in `PATH`, `FFMPEG_EXE`, or `..\ffmpeg\bin`).
- `--auto-close N` — close after N seconds (useful for smoke tests).
- `--help`

## Notes

- The `/night` pass writes a temp file to `%TEMP%` and deletes it on exit.
- `ffmpeg/` is git-ignored; download it separately as described above.
- This links against the **GPL** FFmpeg build; mind the license if you
  distribute binaries.
