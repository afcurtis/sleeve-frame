// Sleeve Frame — full-screen now-playing album art (via the Spotify Web API) on the ESP32-4848S040 (480x480 ST7701S + GT911).
//
// Invisible controls:
//   tap top 20%           -> show song info (title, album, track n/N, progress)
//   tap left third below  -> previous track
//   tap middle third      -> play / pause
//   tap right third       -> next track
//   swipe up / down       -> brightness
//
// Clock: retro 7-segment clock + date when nothing has played for 2 minutes.
// Auto-brightness: at sunrise album art and clock both default to 75%, at sunset to 40%
// (LOCATION_LAT/LON). A manual swipe holds until the next sunrise/sunset or a reboot.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <time.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <JPEGDEC.h>
// stb_image is only used for CMYK JPEGs, which JPEGDEC can't decode. Keep its big buffers in PSRAM.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_MALLOC(sz) ps_malloc(sz)
#define STBI_REALLOC(p, sz) ps_realloc(p, sz)
#define STBI_FREE(p) free(p)
#include "stb_image.h"
#include <Arduino_GFX_Library.h>
#include <base64.h>
#include "secrets.h"
#include "clockface.h"
#include "eventlog.h"

// ---------------------------------------------------------------- settings
#define SHOW_FEEDBACK        1        // brief icon on tap + brightness bar while swiping (0 = fully invisible)
#define SCREEN_ROTATION      1        // 0 = native, 1 = 90° clockwise, 2 = 180°, 3 = 270°

static const uint32_t POLL_PLAYING_MS  = 3000;
static const uint32_t POLL_PAUSED_MS   = 5000;
static const uint32_t POLL_IDLE_MS     = 10000;
static const uint32_t CLOCK_AFTER_MS   = 1UL * 60UL * 1000UL;   // clock replaces art after 1 min of nothing playing
static const uint32_t INFO_NEW_TRACK_MS = 6000;                  // info strip on a new song
static const uint32_t INFO_TAP_MS       = 5000;                  // info strip after tapping the top
static const float    BRIGHT_DAY = 75, BRIGHT_NIGHT = 40, BRIGHT_MIN = 3, BRIGHT_MAX = 100;
static const int      SWIPE_FULL_RANGE_PX = 320;                 // swipe this far = 0..100%
// Location for sunset dimming. Set your own in secrets.h; defaults to central London.
#ifndef LOCATION_LAT
  #define LOCATION_LAT 51.5072
#endif
#ifndef LOCATION_LON
  #define LOCATION_LON -0.1276
#endif
static const char    *TIMEZONE = "GMT0BST,M3.5.0/1,M10.5.0";      // Europe/London

// Touch mapping follows the rotation (flip these by hand if taps land in the wrong zone)
#if SCREEN_ROTATION == 1
  #define TOUCH_SWAP_XY 1
  #define TOUCH_INVERT_X 0
  #define TOUCH_INVERT_Y 1
#elif SCREEN_ROTATION == 2
  #define TOUCH_SWAP_XY 0
  #define TOUCH_INVERT_X 1
  #define TOUCH_INVERT_Y 1
#elif SCREEN_ROTATION == 3
  #define TOUCH_SWAP_XY 1
  #define TOUCH_INVERT_X 1
  #define TOUCH_INVERT_Y 0
#else
  #define TOUCH_SWAP_XY 0
  #define TOUCH_INVERT_X 0
  #define TOUCH_INVERT_Y 0
#endif

// ---------------------------------------------------------------- hardware
static const int W = 480, H = 480;
static const int PIN_BL = 38, PIN_TOUCH_SDA = 19, PIN_TOUCH_SCL = 45;

Arduino_DataBus *bus = new Arduino_SWSPI(GFX_NOT_DEFINED /*DC*/, 39 /*CS*/, 48 /*SCK*/, 47 /*MOSI*/, GFX_NOT_DEFINED /*MISO*/);
Arduino_ESP32RGBPanel *rgbpanel = new Arduino_ESP32RGBPanel(
    18 /*DE*/, 17 /*VSYNC*/, 16 /*HSYNC*/, 21 /*PCLK*/,
    11, 12, 13, 14, 0,          // R0-R4
    8, 20, 3, 46, 9, 10,        // G0-G5
    4, 5, 6, 7, 15,             // B0-B4
    1, 10, 8, 50,               // hsync polarity, front porch, pulse width, back porch
    1, 10, 8, 20);              // vsync polarity, front porch, pulse width, back porch
Arduino_RGB_Display *gfx = new Arduino_RGB_Display(
    W, H, rgbpanel, SCREEN_ROTATION, true, bus, GFX_NOT_DEFINED,
    st7701_type9_init_operations, sizeof(st7701_type9_init_operations));  // type9 = GUITION 4848S040

// ---------------------------------------------------------------- shared state
enum Cmd : uint8_t { CMD_PREV, CMD_TOGGLE, CMD_NEXT };
enum Status : uint8_t { ST_BOOT, ST_WIFI, ST_AUTH_FAIL, ST_NOTHING, ST_PLAYING };

struct TrackInfo {
  char id[40];
  char title[100];
  char album[100];
  int trackNo, totalTracks;
  uint32_t durationMs, progressMs, progressAtMs;   // progress as of millis() == progressAtMs
};

static QueueHandle_t cmdQueue;
static SemaphoreHandle_t infoMutex;
static TrackInfo track = {};
static volatile Status status = ST_BOOT;
static volatile bool isPlaying = false;
static volatile bool artReady = false;          // net task -> UI: staging holds a new image
static volatile bool trackChanged = false;      // net task -> UI: show the info strip
static volatile uint32_t lastActiveMs = 0;      // last time something was playing
static volatile uint32_t lastPollMs = 0;        // net task -> heartbeat: when the last poll finished
static volatile int lastPollCode = 0;           // ... and its HTTP code

static uint16_t *art, *staging, *scratch;       // 480x480 RGB565 buffers in PSRAM
static uint16_t *clockBuf;                      // the rendered clock face
static bool hasArt = false;
static Preferences prefs;

// ---------------------------------------------------------------- helpers
static inline uint16_t blend565(uint8_t a /*0..32*/, uint16_t fg, uint16_t bg) {
  uint32_t f = (fg | (uint32_t)fg << 16) & 0x07E0F81F;
  uint32_t b = (bg | (uint32_t)bg << 16) & 0x07E0F81F;
  b += ((f - b) * a) >> 5;
  b &= 0x07E0F81F;
  return (uint16_t)(b | b >> 16);
}
static inline uint16_t dim565(uint16_t c) { return (c >> 2) & 0x39E7; }  // 25% brightness

static bool timeValid() { return time(nullptr) > 1700000000; }

// The built-in font is plain ASCII: fold accented Latin letters, drop what can't be shown.
static void toAscii(const char *in, char *out, size_t n) {
  static const char LATIN[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
  size_t o = 0;
  const uint8_t *p = (const uint8_t *)in;
  while (*p && o + 1 < n) {
    uint32_t cp; int len;
    if (*p < 0x80) { cp = *p; len = 1; }
    else if ((*p & 0xE0) == 0xC0) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
    else if ((*p & 0xF0) == 0xE0) { cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
    else { cp = 0; len = 4; }
    for (int i = 1; i < len; i++) if (!p[i]) { len = i; cp = 0; break; }
    p += len;
    char c = 0;
    if (cp >= 0x20 && cp < 0x7F) c = (char)cp;
    else if (cp >= 0xC0 && cp <= 0xFF) c = LATIN[cp - 0xC0];
    else if (cp == 0x2018 || cp == 0x2019) c = '\'';
    else if (cp == 0x201C || cp == 0x201D) c = '"';
    else if (cp == 0x2013 || cp == 0x2014) c = '-';
    if (c) out[o++] = c;
  }
  out[o] = 0;
}

// Cut a string to maxChars, ending in ".." if it was longer.
static String fit(const char *s, int maxChars) {
  String r(s);
  if ((int)r.length() > maxChars) r = r.substring(0, max(0, maxChars - 2)) + "..";
  return r;
}

// ================================================================ SUN
static void sunTimes(time_t now, time_t &rise, time_t &set) {
  double JD = now / 86400.0 + 2440587.5;
  double n = floor(JD - 2451545.0 + 0.5);
  double Js = n - LOCATION_LON / 360.0;
  double M = fmod(357.5291 + 0.98560028 * Js, 360.0), Mr = M * DEG_TO_RAD;
  double C = 1.9148 * sin(Mr) + 0.02 * sin(2 * Mr) + 0.0003 * sin(3 * Mr);
  double L = fmod(M + C + 180 + 102.9372, 360.0) * DEG_TO_RAD;
  double Jt = 2451545.0 + Js + 0.0053 * sin(Mr) - 0.0069 * sin(2 * L);
  double sd = sin(L) * sin(23.4397 * DEG_TO_RAD), cd = cos(asin(sd));
  double cw = (sin(-0.833 * DEG_TO_RAD) - sin(LOCATION_LAT * DEG_TO_RAD) * sd) / (cos(LOCATION_LAT * DEG_TO_RAD) * cd);
  double w = acos(constrain(cw, -1.0, 1.0)) * RAD_TO_DEG;
  rise = (time_t)((Jt - w / 360.0 - 2440587.5) * 86400.0);
  set  = (time_t)((Jt + w / 360.0 - 2440587.5) * 86400.0);
}

// ================================================================ BACKLIGHT
static float brightness = BRIGHT_DAY;
static int sunPeriod = -1;            // -1 unknown (no time yet), 0 day, 1 night

static float clockBrightness = BRIGHT_DAY;    // separate level while the clock is up
static float shownLevel = 0;                    // what the backlight is actually at (eases toward target)
static bool snapBacklight = false;              // jump straight to target (while swiping)
static bool clockShown = false;

static float targetLevel() { return clockShown ? clockBrightness : brightness; }

static float blMaxDuty = 1023;   // full scale of the PWM resolution set in setup()

static void writeBacklight(float level) {
  float p = constrain(level, 0.0f, 100.0f) / 100.0f;
  // The panel goes dark below ~16/1023 duty (old 15% setting), so the curve starts at a floor
  // just above that. The very bottom of the swipe (BRIGHT_MIN) is still fully off, on purpose.
  if (level <= BRIGHT_MIN) { ledcWrite(0, 0); return; }
  const float floorDuty = 18.0f * blMaxDuty / 1023.0f;
  int duty = (int)(floorDuty + powf(p, 2.2f) * (blMaxDuty - floorDuty) + 0.5f);  // perceptual curve
  ledcWrite(0, duty);
}
static void applyBacklight() { snapBacklight = true; }

// Called every loop: glide toward the target (about 1 s for a big change).
static void updateBacklight() {
  static uint32_t last = millis();
  uint32_t now = millis();
  float dt = (now - last) / 1000.0f; last = now;
  float target = targetLevel();
  if (snapBacklight) { shownLevel = target; snapBacklight = false; }
  else if (shownLevel != target) {
    float step = 70.0f * dt;
    shownLevel = fabsf(target - shownLevel) <= step ? target : shownLevel + (target > shownLevel ? step : -step);
  } else return;
  writeBacklight(shownLevel);
}

static void updateAutoDim() {
  static uint32_t last = 0;
  if (millis() - last < 1000) return;
  last = millis();
  if (!timeValid()) return;
  time_t now = time(nullptr), rise, set;
  sunTimes(now, rise, set);
  int period = (now >= set || now < rise) ? 1 : 0;
  if (period == sunPeriod) return;
  // Boot (first valid time) or a sunrise/sunset crossing: reset both levels to the period
  // default; the backlight glides there. Swipes after this hold until the next crossing.
  sunPeriod = period;
  brightness = clockBrightness = period ? BRIGHT_NIGHT : BRIGHT_DAY;
  Serial.printf("%s: art + clock -> %.0f%%\n", period ? "Night" : "Day", brightness);
}

static bool isNight() {
  if (!timeValid()) return false;
  time_t now = time(nullptr), rise, set;
  sunTimes(now, rise, set);
  return now >= set || now < rise;
}

// ================================================================ TOUCH (GT911)
static uint8_t gtAddr = 0;

static bool gtWrite(uint16_t reg, uint8_t val) {
  Wire.beginTransmission(gtAddr);
  Wire.write(reg >> 8); Wire.write(reg & 0xFF); Wire.write(val);
  return Wire.endTransmission() == 0;
}
static bool gtRead(uint16_t reg, uint8_t *buf, uint8_t len) {
  Wire.beginTransmission(gtAddr);
  Wire.write(reg >> 8); Wire.write(reg & 0xFF);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom(gtAddr, len) != len) return false;
  for (uint8_t i = 0; i < len; i++) buf[i] = Wire.read();
  return true;
}
static void touchBegin() {
  Wire.begin(PIN_TOUCH_SDA, PIN_TOUCH_SCL, 400000);
  for (uint8_t a : {0x5D, 0x14}) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { gtAddr = a; break; }
  }
  if (!gtAddr) { Serial.println("GT911 not found"); return; }
  uint8_t id[4] = {0};
  gtRead(0x8140, id, 4);
  Serial.printf("GT911 at 0x%02X, id %c%c%c%c\n", gtAddr, id[0], id[1], id[2], id[3]);
}
// Returns true while a finger is down. Keeps last state if the controller has no fresh data.
static bool touchRead(int16_t &x, int16_t &y) {
  static bool down = false;
  static int16_t lx = 0, ly = 0;
  if (!gtAddr) return false;
  uint8_t st;
  if (gtRead(0x814E, &st, 1) && (st & 0x80)) {
    uint8_t n = st & 0x0F;
    if (n > 0) {
      uint8_t p[4];
      if (gtRead(0x8150, p, 4)) {
        int16_t rx = p[0] | (p[1] << 8), ry = p[2] | (p[3] << 8);
#if TOUCH_SWAP_XY
        int16_t t = rx; rx = ry; ry = t;
#endif
#if TOUCH_INVERT_X
        rx = W - 1 - rx;
#endif
#if TOUCH_INVERT_Y
        ry = H - 1 - ry;
#endif
        lx = constrain(rx, 0, W - 1); ly = constrain(ry, 0, H - 1);
      }
    }
    down = n > 0;
    gtWrite(0x814E, 0);
  }
  x = lx; y = ly;
  return down;
}

// ================================================================ DRAWING
static void drawStatus(const char *line1, const char *line2 = nullptr) {
  if (hasArt || clockShown) return;   // never cover album art or the clock with status text
  gfx->fillScreen(BLACK);
  gfx->setTextColor(0x8410);
  gfx->setTextSize(3);
  int16_t bx, by; uint16_t bw, bh;
  gfx->getTextBounds(line1, 0, 0, &bx, &by, &bw, &bh);
  gfx->setCursor((W - bw) / 2, H / 2 - (line2 ? 24 : 12));
  gfx->print(line1);
  if (line2) {
    gfx->setTextSize(2);
    gfx->getTextBounds(line2, 0, 0, &bx, &by, &bw, &bh);
    gfx->setCursor((W - bw) / 2, H / 2 + 16);
    gfx->print(line2);
  }
}

// Copy a bitmap into the panel's framebuffer, rotated. Replaces gfx->draw16bitRGBBitmap, whose
// 90° path in this library version writes one pixel off and never refreshes the bottom line.
// Mapping matches Arduino_RGB_Display::writePixelPreclipped, so text and shapes still line up.
static void blit(int x, int y, const uint16_t *bmp, int w, int h) {
  uint16_t *fb = gfx->getFramebuffer();
  int rowLo, rowHi;                                   // physical rows touched, for the cache flush
  switch (SCREEN_ROTATION) {
    case 1:
      for (int i = 0; i < w; i++) {
        uint16_t *dst = fb + (x + i) * W + (W - 1 - y);
        const uint16_t *s = bmp + i;
        for (int j = 0; j < h; j++, s += w) *(dst - j) = *s;
      }
      rowLo = x; rowHi = x + w - 1;
      break;
    case 2:
      for (int j = 0; j < h; j++) {
        uint16_t *dst = fb + (H - 1 - y - j) * W + (W - 1 - x);
        const uint16_t *s = bmp + j * w;
        for (int i = 0; i < w; i++) *(dst - i) = s[i];
      }
      rowLo = H - y - h; rowHi = H - 1 - y;
      break;
    case 3:
      for (int i = 0; i < w; i++) {
        uint16_t *dst = fb + (H - 1 - x - i) * W + y;
        const uint16_t *s = bmp + i;
        for (int j = 0; j < h; j++, s += w) dst[j] = *s;
      }
      rowLo = H - x - w; rowHi = H - 1 - x;
      break;
    default:
      for (int j = 0; j < h; j++) memcpy(fb + (y + j) * W + x, bmp + j * w, w * 2);
      rowLo = y; rowHi = y + h - 1;
  }
  Cache_WriteBack_Addr((uint32_t)(fb + rowLo * W), (rowHi - rowLo + 1) * W * 2);
}

// Whatever full-screen image is up: album art or the clock face.
static uint16_t *screenImage() { return clockShown ? clockBuf : art; }

// Copy a rectangle of the current screen image back (erases overlays).
static void restoreRegion(int x, int y, int w, int h) {
  x = max(0, x); y = max(0, y); w = min(w, W - x); h = min(h, H - y);
  uint16_t *img = screenImage();
  for (int r = 0; r < h; r++) memcpy(scratch + r * w, img + (y + r) * W + x, w * 2);
  blit(x, y, scratch, w, h);
}

// ---------------------------------------------------------------- song info strip
static const int INFO_Y = 360, INFO_H = H - INFO_Y;
static const int BAR_PX = 24, BAR_PY = 458, BAR_PW = W - 48, BAR_PH = 4;
static uint32_t infoHideAt = 0;

static void drawProgress() {
  TrackInfo t;
  xSemaphoreTake(infoMutex, portMAX_DELAY); t = track; xSemaphoreGive(infoMutex);
  uint32_t pos = t.progressMs + (isPlaying ? millis() - t.progressAtMs : 0);
  if (t.durationMs == 0) return;
  int fill = (int)((uint64_t)min(pos, t.durationMs) * BAR_PW / t.durationMs);
  gfx->fillRect(BAR_PX + fill, BAR_PY, BAR_PW - fill, BAR_PH, 0x39E7);
  gfx->fillRect(BAR_PX, BAR_PY, fill, BAR_PH, 0xDEFB);
}

static void showInfo(uint32_t forMs) {
  if (!hasArt || clockShown) return;
  // Soft dark fade up from the bottom edge so text reads on any cover.
  for (int r = 0; r < INFO_H; r++) {
    uint8_t a = (uint8_t)(r * 26 / INFO_H);
    const uint16_t *src = art + (INFO_Y + r) * W;
    uint16_t *dst = scratch + r * W;
    for (int c = 0; c < W; c++) dst[c] = blend565(a, 0, src[c]);
  }
  blit(0, INFO_Y, scratch, W, INFO_H);

  TrackInfo t;
  xSemaphoreTake(infoMutex, portMAX_DELAY); t = track; xSemaphoreGive(infoMutex);
  const int maxChars = (W - 48) / 12;            // size-2 font = 12 px per character
  gfx->setTextSize(2);
  gfx->setTextColor(WHITE);
  gfx->setCursor(24, 404);
  gfx->print(fit(t.title, maxChars));

  char num[12] = "";
  if (t.trackNo > 0 && t.totalTracks > 0) snprintf(num, sizeof(num), "%d/%d", t.trackNo, t.totalTracks);
  int numChars = strlen(num);
  gfx->setTextColor(0xA514);
  gfx->setCursor(24, 428);
  gfx->print(fit(t.album, maxChars - (numChars ? numChars + 2 : 0)));
  if (numChars) {
    gfx->setCursor(W - 24 - numChars * 12, 428);
    gfx->print(num);
  }
  drawProgress();
  infoHideAt = millis() + forMs;
}

static void updateInfo() {
  static uint32_t lastBar = 0;
  if (!infoHideAt) return;
  if (millis() > infoHideAt) { restoreRegion(0, INFO_Y, W, INFO_H); infoHideAt = 0; return; }
  if (millis() - lastBar > 500) { lastBar = millis(); drawProgress(); }
}

// ---------------------------------------------------------------- tap feedback
#if SHOW_FEEDBACK
static const int ICON_R = 56;
static uint32_t iconHideAt = 0, barHideAt = 0;
static int iconCx = 0;
static const int BAR_X = 418, BAR_Y = 10, BAR_W = 52, BAR_H = 28;   // small % readout, top right

static void drawIcon(Cmd c, bool playingAfter) {
  int cx = (c == CMD_PREV) ? 80 : (c == CMD_NEXT) ? 400 : 240, cy = 240;
  int x0 = cx - ICON_R, y0 = cy - ICON_R, s = ICON_R * 2;
  for (int r = 0; r < s; r++)
    for (int col = 0; col < s; col++) {
      int dx = col - ICON_R, dy = r - ICON_R;
      uint16_t px = art[(y0 + r) * W + x0 + col];
      scratch[r * s + col] = (dx * dx + dy * dy <= ICON_R * ICON_R) ? dim565(px) : px;
    }
  blit(x0, y0, scratch, s, s);
  const uint16_t C = WHITE;
  switch (c) {
    case CMD_TOGGLE:
      if (playingAfter) gfx->fillTriangle(cx - 14, cy - 24, cx - 14, cy + 24, cx + 26, cy, C);
      else { gfx->fillRect(cx - 20, cy - 24, 13, 48, C); gfx->fillRect(cx + 7, cy - 24, 13, 48, C); }
      break;
    case CMD_NEXT:
      gfx->fillTriangle(cx - 26, cy - 20, cx - 26, cy + 20, cx, cy, C);
      gfx->fillTriangle(cx - 2, cy - 20, cx - 2, cy + 20, cx + 24, cy, C);
      gfx->fillRect(cx + 24, cy - 20, 6, 40, C);
      break;
    case CMD_PREV:
      gfx->fillTriangle(cx + 26, cy - 20, cx + 26, cy + 20, cx, cy, C);
      gfx->fillTriangle(cx + 2, cy - 20, cx + 2, cy + 20, cx - 24, cy, C);
      gfx->fillRect(cx - 30, cy - 20, 6, 40, C);
      break;
  }
  iconCx = cx;
  iconHideAt = millis() + 600;
}

static void drawBrightnessBar(float level, uint32_t forMs = 900) {
  uint16_t *img = screenImage();
  for (int r = 0; r < BAR_H; r++)
    for (int c = 0; c < BAR_W; c++) scratch[r * BAR_W + c] = dim565(img[(BAR_Y + r) * W + BAR_X + c]);
  blit(BAR_X, BAR_Y, scratch, BAR_W, BAR_H);
  char buf[5]; snprintf(buf, sizeof buf, "%d", (int)(level + 0.5f));
  int len = strlen(buf);
  gfx->setTextSize(2);
  gfx->setTextColor(clockShown ? 0x8410 : WHITE);
  gfx->setCursor(BAR_X + BAR_W - 6 - len * 12, BAR_Y + 7);
  gfx->print(buf);
  barHideAt = millis() + forMs;
}

static void hideOverlays(bool force = false) {
  uint32_t now = millis();
  if (iconHideAt && (force || now > iconHideAt)) {
    restoreRegion(iconCx - ICON_R, 240 - ICON_R, ICON_R * 2, ICON_R * 2);
    iconHideAt = 0;
  }
  if (barHideAt && (force || now > barHideAt)) {
    restoreRegion(BAR_X, BAR_Y, BAR_W, BAR_H);
    barHideAt = 0;
  }
}
#endif

static void cancelOverlays() {
  infoHideAt = 0;
#if SHOW_FEEDBACK
  iconHideAt = barHideAt = 0;
#endif
}

// Short message band (e.g. a failed Spotify command), over the art or the clock.
static const char *volatile toastMsg = nullptr;   // set by the network task, shown by the UI
static uint32_t toastHideAt = 0;
static const int TOAST_Y = 330, TOAST_H = 44;

static void drawToast(const char *msg) {
  if (!hasArt && !clockShown) return;
  uint16_t *img = screenImage();
  for (int r = 0; r < TOAST_H; r++)
    for (int c = 0; c < W; c++) scratch[r * W + c] = dim565(img[(TOAST_Y + r) * W + c]);
  blit(0, TOAST_Y, scratch, W, TOAST_H);
  gfx->setTextSize(2);
  gfx->setTextColor(WHITE);
  gfx->setCursor((W - (int)strlen(msg) * 12) / 2, TOAST_Y + 15);
  gfx->print(msg);
  toastHideAt = millis() + 2500;
}

static void hideToast() {
  if (!toastHideAt || (int32_t)(millis() - toastHideAt) < 0) return;
  restoreRegion(0, TOAST_Y, W, TOAST_H);
  toastHideAt = 0;
}

static void hideInfo() {
  if (!infoHideAt) return;
  restoreRegion(0, INFO_Y, W, INFO_H);
  infoHideAt = 0;
}

// Swap in the freshly decoded image, with a short crossfade if art is on screen.
static void showNewArt() {
  bool fade = hasArt && !clockShown;
  if (fade) {
    for (int a = 4; a < 32; a += 4) {
      for (int i = 0; i < W * H; i++) scratch[i] = blend565(a, staging[i], art[i]);
      blit(0, 0, scratch, W, H);
    }
  }
  uint16_t *t = art; art = staging; staging = t;
  hasArt = true;
  if (!clockShown) {
    blit(0, 0, art, W, H);
    cancelOverlays();
  }
}

// ---------------------------------------------------------------- vintage clock
// Renders the face off-screen and blits it. Repaints on the minute (CRT: every second for the cursor).
static void drawClock(bool force) {
  static int lastMin = -1;
  time_t now = time(nullptr);
  struct tm t; localtime_r(&now, &t);
  if (!force && t.tm_min == lastMin) return;
  lastMin = t.tm_min;
  clockface::render(t, clockBuf);
  blit(0, 0, clockBuf, W, H);
#if SHOW_FEEDBACK
  if (barHideAt) drawBrightnessBar(clockBrightness, max<int32_t>(1, (int32_t)(barHideAt - millis())));
#endif
}

// ================================================================ SPOTIFY
static String accessToken;
static uint32_t tokenExpiresAt = 0;
static String refreshToken;
static String currentArtUrl;
static uint32_t backoffUntil = 0;

static WiFiClientSecure apiTls;
static HTTPClient api;

static void loadRefreshToken() {
  prefs.begin("spotify", false);
  // If the token in secrets.h changed (re-ran the login script), it wins over the stored one.
  if (!prefs.isKey("seed") || prefs.getString("seed", "") != SPOTIFY_REFRESH_TOKEN) {
    prefs.putString("seed", SPOTIFY_REFRESH_TOKEN);
    prefs.putString("rt", SPOTIFY_REFRESH_TOKEN);
  }
  refreshToken = prefs.getString("rt", SPOTIFY_REFRESH_TOKEN);
}

static bool refreshAccessToken() {
  WiFiClientSecure tls;
  tls.setInsecure();
  HTTPClient http;
  http.begin(tls, "https://accounts.spotify.com/api/token");
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  http.addHeader("Authorization", "Basic " + base64::encode(String(SPOTIFY_CLIENT_ID) + ":" + SPOTIFY_CLIENT_SECRET));
  int code = http.POST("grant_type=refresh_token&refresh_token=" + refreshToken);
  String body = http.getString();
  http.end();
  if (code != 200) {
    elogP("Token refresh failed: %d %.120s", code, body.c_str());
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, body)) return false;
  accessToken = doc["access_token"].as<String>();
  tokenExpiresAt = millis() + (doc["expires_in"] | 3600) * 1000UL - 60000UL;
  if (doc["refresh_token"].is<const char *>()) {          // Spotify occasionally rotates it
    refreshToken = doc["refresh_token"].as<String>();
    prefs.putString("rt", refreshToken);
  }
  elog("Access token refreshed");
  return true;
}

static bool ensureToken() {
  if (accessToken.length() && (int32_t)(tokenExpiresAt - millis()) > 0) return true;
  return refreshAccessToken();
}

// Calls the Web API. Retries once after a 401. Returns HTTP status (negative = transport error).
static int apiCall(const char *method, const String &path, String *out = nullptr, const char *body = nullptr) {
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!ensureToken()) return -100;
    api.begin(apiTls, "https://api.spotify.com" + path);
    api.addHeader("Authorization", "Bearer " + accessToken);
    const char *keys[] = {"Retry-After"};
    api.collectHeaders(keys, 1);
    int code;
    if (strcmp(method, "GET") == 0) code = api.GET();
    else if (body) {
      api.addHeader("Content-Type", "application/json");
      code = api.sendRequest(method, (uint8_t *)body, strlen(body));
    } else { api.addHeader("Content-Length", "0"); code = api.sendRequest(method, (uint8_t *)nullptr, 0); }
    if (code == 429) {
      int wait = api.header("Retry-After").toInt();
      backoffUntil = millis() + max(wait, 5) * 1000UL;
      elogP("Rate limited, waiting %ds", max(wait, 5));
    }
    if (out && code == 200) *out = api.getString();
    // Drain so the connection can be reused, but only if a body can follow: a 204 has none, and
    // reading one on a kept-alive connection blocks forever ("Connecting..." when nothing plays).
    else if (code > 0 && code != 204 && code != 304) api.getString();
    api.end();
    if (code == 401 && attempt == 0) { accessToken = ""; continue; }
    if (code < 0) { apiTls.stop(); }    // drop a broken keep-alive connection
    return code;
  }
  return 401;
}

static bool downloadAndDecode(const String &url) {
  WiFiClientSecure tls;
  tls.setInsecure();
  HTTPClient http;
  http.begin(tls, url);
  int code = http.GET();
  if (code != 200) { Serial.printf("Image GET %d\n", code); http.end(); return false; }

  const size_t MAX_JPG = 600 * 1024;
  int len = http.getSize();
  size_t cap = (len > 0 && (size_t)len <= MAX_JPG) ? len : MAX_JPG;
  uint8_t *jpg = (uint8_t *)ps_malloc(cap);
  if (!jpg) { http.end(); return false; }
  WiFiClient *s = http.getStreamPtr();
  size_t got = 0;
  uint32_t deadline = millis() + 10000;
  while ((len < 0 || got < (size_t)len) && got < cap && millis() < deadline) {
    size_t avail = s->available();
    if (avail) got += s->readBytes(jpg + got, min(avail, cap - got));
    else if (!http.connected()) break;
    else delay(2);
  }
  http.end();
  if (len > 0 && got != (size_t)len) { free(jpg); Serial.println("Image download incomplete"); return false; }

  // Progressive JPEGs: JPEGDEC decodes only the first (DC) scan, always at 1/8 size. If that scan
  // carries luma only (common with optimized encoders), chroma reads as zero and RGB output turns
  // solid green, so decode those as grayscale instead.
  // Also find the frame's component count: 4 means Adobe CMYK/YCCK, which JPEGDEC can't decode
  // (it reads only the first channel, giving solid green), so those go through stb_image instead.
  bool lumaOnly = false;
  int components = 3;
  for (size_t i = 0; i + 9 < got; i++) {
    if (jpg[i] != 0xFF) continue;
    uint8_t m = jpg[i + 1];
    if (m == 0xC0 || m == 0xC1 || m == 0xC2) components = jpg[i + 9];
    if (m == 0xDA) { lumaOnly = jpg[i + 4] == 1; break; }
  }

  static JPEGDEC jpeg;
  static uint16_t *dec = nullptr;
  static int decW, decH;
  static bool gray;
  bool ok = false;
  if (components == 4) {
    int w, h, n;
    uint8_t *rgb = stbi_load_from_memory(jpg, got, &w, &h, &n, 3);
    if (rgb) {
      elogP("CMYK cover art: %dx%d via stb_image", w, h);
      decW = w; decH = h;
      dec = (uint16_t *)ps_malloc(w * h * 2);
      if (dec) {
        for (int i = 0; i < w * h; i++) {
          const uint8_t *p = rgb + i * 3;
          dec[i] = ((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3);
        }
        ok = true;
      }
      stbi_image_free(rgb);
    } else Serial.printf("stb_image failed: %s\n", stbi_failure_reason());
  } else if (jpeg.openRAM(jpg, got, [](JPEGDRAW *d) -> int {
        for (int r = 0; r < d->iHeight; r++) {
          int y = d->y + r;
          if (y >= decH) break;
          int w = min(d->iWidth, decW - d->x);
          if (w <= 0) continue;
          uint16_t *dst = dec + y * decW + d->x;
          if (gray) {
            const uint8_t *src = (const uint8_t *)d->pPixels + r * d->iWidth;
            for (int i = 0; i < w; i++) { uint8_t v = src[i]; dst[i] = ((v >> 3) << 11) | ((v >> 2) << 5) | (v >> 3); }
          } else memcpy(dst, d->pPixels + r * d->iWidth, w * 2);
        }
        return 1;
      })) {
    bool progressive = jpeg.getJPEGType() == JPEG_MODE_PROGRESSIVE;
    gray = progressive && lumaOnly;
    int scale = 0, opt = 0;
    if (progressive) scale = 3;
    else while ((jpeg.getWidth() >> scale) > 800 && scale < 3) scale++;
    if (scale == 1) opt = JPEG_SCALE_HALF; else if (scale == 2) opt = JPEG_SCALE_QUARTER; else if (scale == 3) opt = JPEG_SCALE_EIGHTH;
    decW = (jpeg.getWidth() + (1 << scale) - 1) >> scale; decH = (jpeg.getHeight() + (1 << scale) - 1) >> scale;
    if (progressive) elogP("Progressive cover art: %dx%d preview%s", decW, decH, gray ? " (grayscale)" : "");
    dec = (uint16_t *)ps_malloc(decW * decH * 2);
    if (dec) {
      memset(dec, 0, decW * decH * 2);
      jpeg.setPixelType(gray ? EIGHT_BIT_GRAYSCALE : RGB565_LITTLE_ENDIAN);
      ok = jpeg.decode(0, 0, opt);
    }
    jpeg.close();
  }
  free(jpg);
  if (!ok) { Serial.println("JPEG decode failed"); free(dec); dec = nullptr; return false; }

  // Wait until the UI has taken the previous image, then scale (center crop, bilinear) into staging.
  while (artReady) delay(10);
  int side = min(decW, decH), ox = (decW - side) / 2, oy = (decH - side) / 2;
  for (int y = 0; y < H; y++) {
    int32_t sy = (int32_t)(((2 * y + 1) * (int64_t)side << 16) / (2 * H)) - 32768;
    sy = constrain(sy, 0, (side - 1) << 16);
    int y0 = sy >> 16, y1 = min(y0 + 1, side - 1), fy = (sy >> 11) & 31;
    const uint16_t *r0 = dec + (oy + y0) * decW + ox, *r1 = dec + (oy + y1) * decW + ox;
    uint16_t *dst = staging + y * W;
    for (int x = 0; x < W; x++) {
      int32_t sx = (int32_t)(((2 * x + 1) * (int64_t)side << 16) / (2 * W)) - 32768;
      sx = constrain(sx, 0, (side - 1) << 16);
      int x0 = sx >> 16, x1 = min(x0 + 1, side - 1), fx = (sx >> 11) & 31;
      uint16_t top = blend565(fx, r0[x1], r0[x0]);
      uint16_t bot = blend565(fx, r1[x1], r1[x0]);
      dst[x] = blend565(fy, bot, top);
    }
  }
  free(dec); dec = nullptr;
  artReady = true;
  return true;
}

static void pollNowPlaying() {
  String body;
  static int lastCode = 0; static bool lastPlaying = false;
  int code = apiCall("GET", "/v1/me/player/currently-playing?additional_types=episode&market=from_token", &body);
  lastPollMs = millis(); lastPollCode = code;
  if (code != lastCode && code != 200) elogP("Spotify poll -> %d%s", code, code == 204 || code == 202 ? " (nothing playing per Spotify)" : "");
  if (code != 200) lastCode = code;
  if (code == 204 || code == 202) { isPlaying = false; status = ST_NOTHING; return; }
  if (code == -100) { status = ST_AUTH_FAIL; return; }
  if (code != 200) return;

  JsonDocument filter;
  filter["is_playing"] = true;
  filter["progress_ms"] = true;
  JsonObject fi = filter["item"].to<JsonObject>();
  fi["id"] = true;
  fi["name"] = true;
  fi["duration_ms"] = true;
  fi["track_number"] = true;
  fi["album"]["name"] = true;
  fi["album"]["total_tracks"] = true;
  fi["album"]["images"][0]["url"] = true;
  fi["album"]["images"][0]["width"] = true;
  fi["show"]["name"] = true;                     // podcasts
  fi["images"][0]["url"] = true;
  fi["images"][0]["width"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return;

  isPlaying = doc["is_playing"] | false;
  status = ST_PLAYING;
  if (lastCode != 200 || isPlaying != lastPlaying) elog("Spotify poll -> 200, %s", isPlaying ? "playing" : "paused");
  lastCode = 200; lastPlaying = isPlaying;
  if (isPlaying) lastActiveMs = millis();

  JsonObject item = doc["item"];
  const char *id = item["id"] | "";
  bool newTrack;
  xSemaphoreTake(infoMutex, portMAX_DELAY);
  newTrack = strcmp(track.id, id) != 0;
  strlcpy(track.id, id, sizeof(track.id));
  toAscii(item["name"] | "", track.title, sizeof(track.title));
  const char *albumName = item["album"]["name"].is<const char *>() ? item["album"]["name"] : (item["show"]["name"] | "");
  toAscii(albumName, track.album, sizeof(track.album));
  track.trackNo = item["track_number"] | 0;
  track.totalTracks = item["album"]["total_tracks"] | 0;
  track.durationMs = item["duration_ms"] | 0;
  track.progressMs = doc["progress_ms"] | 0;
  track.progressAtMs = millis();
  xSemaphoreGive(infoMutex);

  JsonArray imgs = item["album"]["images"];
  if (imgs.isNull() || imgs.size() == 0) imgs = item["images"];
  String best; int bestW = 0;
  for (JsonObject im : imgs) {
    int w = im["width"] | 0;
    if (w > bestW || best.isEmpty()) { bestW = w; best = im["url"].as<String>(); }
  }
  if (best.length() && best != currentArtUrl) {
    Serial.printf("Art URL %s (w %d)\n", best.c_str(), bestW);
    if (downloadAndDecode(best)) currentArtUrl = best;
  }
  if (newTrack && id[0]) {
    elog("Now playing: %s", track.title);
    trackChanged = true;                         // set after the art so the strip lands on the new cover
  }
}

// After a long pause Spotify drops the playback session and player commands return 404
// (no active device). Pick a device it still lists (last active first) and transfer playback
// to it, which also resumes. Fails if no Spotify client is running (e.g. the phone app was killed).
static int resumeOnAvailableDevice() {
  String body;
  int code = apiCall("GET", "/v1/me/player/devices", &body);
  if (code != 200) return code;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return -1;
  String id;
  for (JsonObject d : doc["devices"].as<JsonArray>()) {
    if (d["is_restricted"] | false) continue;
    if (d["is_active"] | false) { id = d["id"].as<String>(); break; }
    if (id.isEmpty()) id = d["id"].as<String>();
  }
  if (id.isEmpty()) { elog("No Spotify devices available"); return 404; }
  elog("Transferring playback to %s", id.c_str());
  String req = "{\"device_ids\":[\"" + id + "\"],\"play\":true}";
  return apiCall("PUT", "/v1/me/player", nullptr, req.c_str());
}

static void runCommand(Cmd c) {
  int code;
  bool wantPlay = isPlaying;                   // CMD_TOGGLE: already flipped optimistically by the UI
  switch (c) {
    case CMD_NEXT: code = apiCall("POST", "/v1/me/player/next"); break;
    case CMD_PREV: code = apiCall("POST", "/v1/me/player/previous"); break;
    default: code = apiCall("PUT", wantPlay ? "/v1/me/player/play" : "/v1/me/player/pause"); break;
  }
  elog("Command %d -> %d", c, code);
  if (code == 404 && (c != CMD_TOGGLE || wantPlay)) {
    code = resumeOnAvailableDevice();
    elog("Resume on device -> %d", code);
    if (code >= 200 && code < 300 && c != CMD_TOGGLE)       // now active; redo the skip
      code = apiCall("POST", c == CMD_NEXT ? "/v1/me/player/next" : "/v1/me/player/previous");
  }
  if (code >= 200 && code < 300) return;
  if (c == CMD_TOGGLE) isPlaying = !wantPlay;  // undo the optimistic flip
  toastMsg = code == 404 ? "No active Spotify device" : code == 403 ? "Needs Spotify Premium" : "Spotify command failed";
}

static void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  status = ST_WIFI;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  uint32_t start = millis();
  int attempt = 0;
  elogP("WiFi connecting to %s", WIFI_SSID);
  while (WiFi.status() != WL_CONNECTED) {
    attempt++;
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) delay(500);  // retry every 10 s
    if (WiFi.status() != WL_CONNECTED) elogP("WiFi attempt %d failed: %s", attempt, wlStatusStr(WiFi.status()));
  }
  elogP("WiFi connected in %.1fs (attempt %d), IP %s, RSSI %d", (millis() - start) / 1000.0f, attempt,
        WiFi.localIP().toString().c_str(), WiFi.RSSI());
}

// ================================================================ WEATHER (Open-Meteo, no key)
static const uint32_t WEATHER_EVERY_MS = 15UL * 60UL * 1000UL, WEATHER_RETRY_MS = 60UL * 1000UL;
static const uint32_t WEATHER_STALE_MS = 2UL * 60UL * 60UL * 1000UL;   // hide if no update for 2 h

static const char *weatherWord(int code) {   // WMO weather code -> 3 letters
  if (code < 0) return "";
  if (code <= 1) return "CLR";
  if (code == 2) return "PTC";
  if (code == 3) return "CLD";
  if (code == 45 || code == 48) return "FOG";
  if (code >= 51 && code <= 57) return "DRZ";
  if (code >= 61 && code <= 67) return "RAN";
  if (code >= 71 && code <= 77) return "SNO";
  if (code >= 80 && code <= 82) return "SHR";
  if (code >= 85 && code <= 86) return "SNO";
  if (code >= 95) return "STM";
  return "";
}

static bool fetchWeather() {
  char url[260];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code"
           "&daily=temperature_2m_max,weather_code&forecast_days=3&timezone=auto",
           (double)LOCATION_LAT, (double)LOCATION_LON);
  WiFiClientSecure tls;
  tls.setInsecure();
  tls.setHandshakeTimeout(8);                      // seconds; never let weather block Spotify
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.begin(tls, url);
  int code = http.GET();
  String body = code == 200 ? http.getString() : String();
  http.end();
  if (code != 200) { elog("Weather fetch failed: %d", code); return false; }
  JsonDocument doc;
  if (deserializeJson(doc, body)) return false;
  JsonVariant cur = doc["current"], day = doc["daily"];
  if (cur["temperature_2m"].isNull() || day["temperature_2m_max"][2].isNull()) return false;
  clockface::Weather w = {};
  w.now = (int)lroundf(cur["temperature_2m"].as<float>());
  for (int i = 0; i < 2; i++) {
    w.hi[i] = (int)lroundf(day["temperature_2m_max"][i + 1].as<float>());
    strlcpy(w.dayWord[i], weatherWord(day["weather_code"][i + 1] | -1), sizeof(w.dayWord[i]));
  }
  strlcpy(w.nowWord, weatherWord(cur["weather_code"] | -1), sizeof(w.nowWord));
  w.ok = true;
  clockface::weather = w;                          // picked up on the clock's next repaint
  return true;
}

static void netTask(void *) {
  apiTls.setInsecure();
  apiTls.setHandshakeTimeout(8);   // seconds; the default (120 s) let a stalled handshake freeze polling
  api.setReuse(true);
  api.setConnectTimeout(8000);
  api.setTimeout(8000);
  connectWiFi();
  configTzTime(TIMEZONE, "pool.ntp.org", "time.google.com");
  loadRefreshToken();
  if (strlen(SPOTIFY_REFRESH_TOKEN) == 0) { status = ST_AUTH_FAIL; Serial.println("No refresh token in secrets.h"); }

  uint32_t nextPoll = 0, nextWeather = millis() + 20000, weatherOkAt = 0;   // first weather after Spotify is up
  int quickPolls = 0;
  for (;;) {
    if ((int32_t)(millis() - nextWeather) >= 0 && WiFi.status() == WL_CONNECTED) {
      if (fetchWeather()) { weatherOkAt = millis(); nextWeather = millis() + WEATHER_EVERY_MS; }
      else {
        nextWeather = millis() + WEATHER_RETRY_MS;
        if (weatherOkAt && millis() - weatherOkAt > WEATHER_STALE_MS) clockface::weather.ok = false;
      }
    }
    int32_t wait = (int32_t)(nextPoll - millis());
    Cmd c;
    if (xQueueReceive(cmdQueue, &c, pdMS_TO_TICKS(max(wait, (int32_t)0)))) {
      connectWiFi();
      runCommand(c);
      quickPolls = 3;                       // catch the track change quickly
      nextPoll = millis() + 400;
      continue;
    }
    connectWiFi();
    if ((int32_t)(backoffUntil - millis()) > 0) { nextPoll = backoffUntil; continue; }
    pollNowPlaying();
    uint32_t interval = quickPolls > 0 ? 700 : isPlaying ? POLL_PLAYING_MS : status == ST_PLAYING ? POLL_PAUSED_MS : POLL_IDLE_MS;
    if (quickPolls > 0) quickPolls--;
    if (status == ST_AUTH_FAIL) interval = 30000;
    nextPoll = millis() + interval;
  }
}

// ================================================================ UI (core 1)
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\nSleeve Frame");
  elogBegin();
  elogP("Boot (reset: %s)", resetReasonStr());

  if (!psramFound()) Serial.println("WARNING: no PSRAM");
  art = (uint16_t *)ps_calloc(W * H, 2);
  staging = (uint16_t *)ps_calloc(W * H, 2);
  scratch = (uint16_t *)ps_calloc(W * H, 2);

  // 25 kHz keeps the backlight from whining (5 kHz was audible). The LEDC clock here is 40 MHz,
  // so freq x 2^bits must stay under that: 25 kHz allows 10-bit.
  if (!ledcSetup(0, 25000, 10)) { ledcSetup(0, 5000, 12); blMaxDuty = 4095; }
  ledcAttachPin(PIN_BL, 0);
  ledcWrite(0, 0);

  gfx->begin();
  gfx->fillScreen(BLACK);
  applyBacklight();                         // boots at BRIGHT_DAY
  updateBacklight();

  clockBuf = (uint16_t *)ps_calloc(W * H, 2);
  if (!clockface::begin(gfx)) Serial.println("WARNING: clock canvas allocation failed");

  touchBegin();
  drawStatus("Connecting...", WIFI_SSID);

  lastActiveMs = millis();
  infoMutex = xSemaphoreCreateMutex();
  cmdQueue = xQueueCreate(4, sizeof(Cmd));
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
}

static bool debugClock = false;   // serial 'c': force the clock on (for screenshots)

static void updateClockMode() {
  bool want = timeValid() && !isPlaying && (status == ST_NOTHING || status == ST_PLAYING) &&
              ((status == ST_NOTHING && !hasArt) || millis() - lastActiveMs > CLOCK_AFTER_MS);
  if (debugClock && timeValid()) want = true;
  if (want && !clockShown) {
    clockShown = true;
    cancelOverlays();
    drawClock(true);
    elogP("Clock on (status %d, playing %d, idle %lus)", status, isPlaying, (unsigned long)((millis() - lastActiveMs) / 1000));
  } else if (!want && clockShown) {
    clockShown = false;
    cancelOverlays();
    if (hasArt) blit(0, 0, art, W, H);
    elogP("Clock off (status %d, playing %d)", status, isPlaying);
  } else if (clockShown) {
    drawClock(false);
  }
}

// Serial debug commands (for screenshots; harmless otherwise):
//   s      dump the screen as raw RGB565, in on-screen orientation ("DUMP w h\n" + bytes + "\nEND\n")
//   l      dump the event log (flash + RAM)
//   i      show the info strip for 60 s
//   c      toggle forcing the clock on
//   0-5    switch clock style
static void serialCommands() {
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == 's') {
      uint16_t *fb = gfx->getFramebuffer();
      uint16_t *snap = (uint16_t *)ps_malloc(W * H * 2);
      if (!snap) { Serial.println("ERR no memory"); continue; }
      for (int y = 0; y < H; y++)                       // undo the panel rotation (matches blit())
        for (int x = 0; x < W; x++) {
          int idx;
          switch (SCREEN_ROTATION) {
            case 1: idx = x * W + (W - 1 - y); break;
            case 2: idx = (H - 1 - y) * W + (W - 1 - x); break;
            case 3: idx = (H - 1 - x) * W + y; break;
            default: idx = y * W + x;
          }
          snap[y * W + x] = fb[idx];
        }
      Serial.printf("DUMP %d %d\n", W, H);
      Serial.write((uint8_t *)snap, W * H * 2);
      Serial.print("\nEND\n");
      free(snap);
    } else if (ch == 'l') {
      elogDump();
    } else if (ch == 'i') {
      showInfo(60000);
    } else if (ch == 'c') {
      debugClock = !debugClock;
      Serial.printf("Debug clock %s\n", debugClock ? "on" : "off");
    }
  }
}

// Heartbeat to the flash log, run from the UI loop so it still fires if the network task hangs:
// every 10 min the last poll's age, code and play state, plus an immediate line when polls stall.
static void heartbeat() {
  static uint32_t lastBeat = 0; static bool stalled = false;
  uint32_t now = millis();
  uint32_t age = lastPollMs ? (now - lastPollMs) / 1000 : 0;
  bool isStalled = lastPollMs && age > 60;
  if (isStalled && !stalled) elogP("Polls stalled: last poll %lus ago -> %d", (unsigned long)age, lastPollCode);
  if (!isStalled && stalled) elogP("Polls resumed");
  stalled = isStalled;
  if (now - lastBeat >= 10 * 60 * 1000UL) {
    lastBeat = now;
    if (lastPollMs) elogP("Heartbeat: last poll %lus ago -> %d, status %d, playing %d, RSSI %d",
                          (unsigned long)age, lastPollCode, status, isPlaying, WiFi.RSSI());
  }
}

void loop() {
  static Status shownStatus = ST_BOOT;
  serialCommands();
  heartbeat();
  static bool down = false, swiping = false;
  static int16_t x0, y0;
  static uint32_t t0;
  static float startBright;

  // New album art from the network task
  if (artReady) { showNewArt(); artReady = false; }
  if (trackChanged) { trackChanged = false; showInfo(INFO_NEW_TRACK_MS); }

  updateClockMode();

  // Status screen (only until the first artwork arrives, and never over the clock)
  if (status != shownStatus && !clockShown) {
    shownStatus = status;
    if (status == ST_AUTH_FAIL) drawStatus("Spotify login failed", "run tools/get_refresh_token.py");
    else if (status == ST_NOTHING) drawStatus("Nothing playing");
    else if (status == ST_WIFI) drawStatus("Connecting...", WIFI_SSID);
  }

  updateAutoDim();

  // Touch
  int16_t x, y;
  bool now = touchRead(x, y);
  if (now && !down) {                       // finger down
    down = true; swiping = false;
    x0 = x; y0 = y; t0 = millis(); startBright = targetLevel();
  } else if (now && down) {                 // dragging
    int dx = x - x0, dy = y - y0;
    if (!swiping && abs(dy) > 25 && abs(dy) > abs(dx)) swiping = true;
    if (swiping) {
      float b = constrain(startBright - dy * 100.0f / SWIPE_FULL_RANGE_PX, BRIGHT_MIN, BRIGHT_MAX);
      // Always land exactly on the ends (BRIGHT_MIN = off), even if the last step is under 1%.
      bool atEnd = (b == BRIGHT_MIN || b == BRIGHT_MAX) && b != targetLevel();
      if (atEnd || fabsf(b - targetLevel()) >= 1.0f) {
        if (clockShown) clockBrightness = b;
        else {
          brightness = b;
        }
        applyBacklight();
#if SHOW_FEEDBACK
        if (hasArt || clockShown) drawBrightnessBar(b);
#endif
      }
    }
  } else if (!now && down) {                // finger up
    down = false;
    int dx = x - x0, dy = y - y0;
    if (!swiping && abs(dx) < 40 && abs(dy) < 40 && millis() - t0 < 800) {
      if (y < H / 5 && clockShown) {
        // top of the clock: nothing to toggle
      } else if (y < H / 5 && hasArt) {
        Serial.printf("Tap (%d,%d) -> info %s\n", x, y, infoHideAt ? "off" : "on");
        if (infoHideAt) hideInfo(); else showInfo(INFO_TAP_MS);
      } else {
        Cmd c = x < W / 3 ? CMD_PREV : x < 2 * W / 3 ? CMD_TOGGLE : CMD_NEXT;
        if (c == CMD_TOGGLE) isPlaying = !isPlaying;
        if (isPlaying) lastActiveMs = millis();
        Serial.printf("Tap (%d,%d) -> %s\n", x, y, c == CMD_PREV ? "prev" : c == CMD_NEXT ? "next" : "play/pause");
        xQueueSend(cmdQueue, &c, 0);
#if SHOW_FEEDBACK
        if (hasArt && !clockShown) { hideOverlays(true); drawIcon(c, isPlaying); }
#endif
      }
    }
  }

  if (const char *m = toastMsg) {
    toastMsg = nullptr;
#if SHOW_FEEDBACK
    hideOverlays(true);
#endif
    drawToast(m);
  }
  hideToast();
  if (hasArt && !clockShown) updateInfo();
#if SHOW_FEEDBACK
  if (hasArt || clockShown) hideOverlays();
#endif
  updateBacklight();
  delay(10);
}
