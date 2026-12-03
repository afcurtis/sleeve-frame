# Sleeve Frame (ESP32-4848S040)

Full-screen now-playing album art from Spotify on the 4" 480×480 Guition board, with a clock when nothing's playing.

<p align="center">
  <img src="docs/photo-now-playing.jpg" width="380" alt="The frame on a desk showing the AC/DC Power Up album cover">
  &nbsp;
  <img src="docs/photo-clock.jpg" width="380" alt="The frame showing the amber 7-segment clock at 21:52">
</p>

## Screens

<p align="center">
  <img src="docs/screen-now-playing.png" width="380" alt="Now playing: album art with the song info strip and progress bar">
  &nbsp;
  <img src="docs/screen-clock-amber.png" width="380" alt="Amber VFD clock face with ghost segments and date">
</p>

Left: the info strip shows for a few seconds on each new song, or when you tap the top of the screen. Right: the Amber VFD clock, one of six faces. These are pixel-exact captures taken with `tools/screenshot.py`.

## Touch (no buttons on screen)

| Where | Album art | Clock |
|---|---|---|
| Tap top 20% | Song info strip on/off | Next clock style |
| Tap left third | Previous track | Previous track |
| Tap middle third | Play / pause | Play / pause |
| Tap right third | Next track | Next track |
| Swipe up / down | Brightness | Clock brightness |

## Behaviour
- **New song:** the info strip (title, album, track n/N, progress) shows for about 6 s.
- **Clock:** takes over 1 min after playback stops and dims to 25%. Music brings the art back at its own brightness.
- **Clock styles:** Amber VFD, Amber Outline, Dot-Matrix, Split-Flap, Analog, Futaba Blue. The choice is remembered.
- **Auto-dim:** boots at 90%. From local sunset (set `LOCATION_LAT`/`LOCATION_LON` in `secrets.h`) it fades to 30% over 2 h. A swipe after dark wins until sunrise.
- **Power:** safe to cut at any time.

## Setup
1. Spotify dashboard → your app → Settings: add Redirect URI `http://127.0.0.1:8888/callback` and tick **Web API**.
2. Copy `include/secrets.example.h` to `include/secrets.h`, then fill in the WiFi details (2.4 GHz) and the Client ID/Secret.
3. Run `python tools/get_refresh_token.py` and log in. It writes the refresh token into `secrets.h`.
4. Flash with `python -m platformio run -t upload` (board on COM3).
5. View logs with `python -m platformio device monitor`.
6. Optional: take a screenshot over USB with `python tools/screenshot.py shot.png`. Add `--send i` for the info strip, or `--send c0` to force the clock (style 0–5).

Settings are at the top of `src/main.cpp`: timings, brightness levels, rotation, timezone, and `SHOW_FEEDBACK`.
