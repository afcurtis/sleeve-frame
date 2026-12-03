#pragma once
// Copy this file to secrets.h and fill it in. secrets.h is gitignored.

#define WIFI_SSID      "your-2.4GHz-network"
#define WIFI_PASSWORD  "your-wifi-password"

// From https://developer.spotify.com/dashboard -> your app -> Settings
// Redirect URI in the app must include exactly: http://127.0.0.1:8888/callback
#define SPOTIFY_CLIENT_ID      "paste-client-id"
#define SPOTIFY_CLIENT_SECRET  "paste-client-secret"

// Filled in automatically by: python tools/get_refresh_token.py
#define SPOTIFY_REFRESH_TOKEN  ""

// Your location, for sunset dimming (decimal degrees; west is negative). Optional: defaults to central London.
// #define LOCATION_LAT 51.5072
// #define LOCATION_LON -0.1276
