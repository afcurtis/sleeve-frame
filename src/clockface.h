// Amber VFD clock on black, rendered off-screen into a 480x480 RGB565 buffer:
// solid 7-segment digits with faint unlit segments, the date, and today's weather plus a six-day forecast.
#pragma once
#include <Arduino_GFX_Library.h>
#include <time.h>

namespace clockface {

static const int CW = 480, CH = 480;
static Arduino_Canvas *cv = nullptr;   // drawing surface
static uint16_t *src = nullptr;        // cv's framebuffer

static const char *DAYS[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
static const char *MONTHS[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};

// Set by the net task, picked up on the next repaint. ok = false hides the weather lines.
struct Weather {
  bool ok;
  int now, hi[6];           // degrees C: now, highs for the next six days
  char nowWord[4], dayWord[6][4];   // 3-letter conditions
};
Weather weather = {};

// ------------------------------------------------------------ palette
static inline uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); }
static const uint16_t LINE = rgb(255, 140, 24), GHOST = rgb(24, 8, 0);
static const uint16_t TEXT = rgb(150, 80, 16), DIM = rgb(110, 58, 12);

static bool begin(Arduino_G *output) {
  cv = new Arduino_Canvas(CW, CH, output);
  if (!cv->begin(GFX_SKIP_OUTPUT_BEGIN)) return false;
  src = cv->getFramebuffer();
  return src != nullptr;
}

static void centerText(const char *s, int cx, int y, uint8_t size, uint16_t col) {
  cv->setTextSize(size);
  cv->setTextColor(col);
  cv->setCursor(cx - (int)strlen(s) * 3 * size + size / 2, y);
  cv->print(s);
}

// ------------------------------------------------------------ 7-segment digits
static const uint8_t SEGMENTS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};  // bit0=a .. bit6=g

// Draws one filled 7-segment cell (segment mask m) in a w x h box, segment thickness t, gap g.
static void segCell(int x, int y, uint8_t m, int w, int h, int t, int g, uint16_t line) {
  const int hw = w - 2 * t - 2 * g, vh = h / 2 - t / 2 - g / 2 - 1, r = t / 2;
  const int S[7][4] = {
      {x + t + g, y, hw, t},                                 // a
      {x + w - t, y + t / 2, t, vh},                         // b
      {x + w - t, y + h / 2 + g / 2 + 1, t, vh},             // c
      {x + t + g, y + h - t, hw, t},                         // d
      {x, y + h / 2 + g / 2 + 1, t, vh},                     // e
      {x, y + t / 2, t, vh},                                 // f
      {x + t + g, y + h / 2 - t / 2, hw, t}};                // g
  for (int i = 0; i < 7; i++) {
    const int *s = S[i];
    cv->fillRoundRect(s[0], s[1], s[2], s[3], r, (m >> i & 1) ? line : GHOST);
  }
}

// ------------------------------------------------------------ big time
static const int DIG_W = 82, DIG_H = 160, SEG_T = 14, SEG_G = 3, DIG_Y = 90;
static const int DIG_X[4] = {40, 140, 258, 358};

static void drawTime(const struct tm &t) {
  int d[4] = {t.tm_hour / 10, t.tm_hour % 10, t.tm_min / 10, t.tm_min % 10};
  for (int i = 0; i < 4; i++) segCell(DIG_X[i], DIG_Y, SEGMENTS[d[i]], DIG_W, DIG_H, SEG_T, SEG_G, LINE);
  for (int cy : {DIG_Y + 46, DIG_Y + DIG_H - 60}) {
    cv->fillRoundRect(CW / 2 - 7, cy, 14, 14, 3, LINE);
  }
}

// ------------------------------------------------------------ weather
// Today centered under the date, then days +1..+3 bottom-left and +4..+6 bottom-right:
//                    9° CLD   (size 3)
//   MON 10° RAN                THU 12° SUN
//   TUE ...                    FRI ...
//   WED ...                    SAT ...
static void drawWeather(const struct tm &t) {
  if (!weather.ok) return;
  char line[20];
  const int y0 = DIG_Y + DIG_H + 104, dy = 28, margin = 20;   // tucked toward the corners
  snprintf(line, sizeof(line), "%d\xF8 %s", weather.now, weather.nowWord);
  centerText(line, CW / 2, y0 - 8, 3, DIM);   // a size up; nudged up to clear the columns
  cv->setTextSize(2);
  cv->setTextColor(DIM);
  for (int i = 0; i < 6; i++) {
    snprintf(line, sizeof(line), "%s %3d\xF8 %-3s", DAYS[(t.tm_wday + 1 + i) % 7], weather.hi[i], weather.dayWord[i]);
    int w = (int)strlen(line) * 12;
    cv->setCursor(i < 3 ? margin : CW - margin - w, y0 + 10 + dy * (i % 3 + 1));
    cv->print(line);
  }
}

// ------------------------------------------------------------ entry point
// Renders the face into `out` (480x480).
static void render(const struct tm &t, uint16_t *out) {
  cv->fillScreen(BLACK);
  drawTime(t);
  char date[24];
  snprintf(date, sizeof(date), "%s  %s %02d  %04d", DAYS[t.tm_wday], MONTHS[t.tm_mon], t.tm_mday, t.tm_year + 1900);
  centerText(date, CW / 2, DIG_Y + DIG_H + 34, 4, TEXT);
  drawWeather(t);
  memcpy(out, src, CW * CH * 2);
}

}  // namespace clockface
