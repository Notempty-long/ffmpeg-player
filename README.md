# FFmpeg Player

Minimal Windows video player built directly on the FFmpeg libraries
(Win32 window + GDI for video, `waveOut` for audio).

## What it does

- Prints media info: container, duration, bitrate, codecs, resolution, fps,
  audio sample rate/channels.
- `/night` (`--night`) mode: plays the video at 1.35× speed with raised
  pitch, applied live to the decoded streams — no temp file, no re-encode:

  ```
  video: setpts=PTS/1.35
  audio: asetrate=<sr>*1.35,aresample=<sr>
  ```

  `<sr>` is the audio track's sample rate. Files without audio still get
  the sped-up video. (This replaces the old ffmpeg.exe transcode pass, so
  output quality is now the source quality.)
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
  - the runtime DLLs in `ffmpeg\bin`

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

- `--night`, `/night` — play at 1.35× speed with pitch shift (applied live).
- `--auto-close N` — close after N seconds (useful for smoke tests).
- `--help`

## Notes

- `/night` writes nothing to disk; playback works directly off the input file.
- `ffmpeg/` is git-ignored; download it separately as described above.
- This links against the **GPL** FFmpeg build; mind the license if you
  distribute binaries.
