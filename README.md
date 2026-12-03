# Sleeve Frame (ESP32-4848S040)

Full-screen now-playing album art from Spotify on the 4" 480×480 Guition board, with a clock when nothing's playing.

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

Settings are at the top of `src/main.cpp`: timings, brightness levels, rotation, timezone, and `SHOW_FEEDBACK`.
