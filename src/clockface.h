// Clock faces on black, rendered off-screen into a 480x480 RGB565 buffer.
//   0  AMBER VFD      amber 7-segment, faint ghost segments
//   1  AMBER OUTLINE  hollow 7-segment outlines with a soft inner glow
//   2  DOT MATRIX     red round-LED grid with ghost dots
//   3  SPLIT FLAP     off-white numerals on charcoal flaps, flips on the minute
//   4  ANALOG         two amber hands and twelve ticks
//   5  FUTABA BLUE    teal VFD with 14-segment "starburst" date
#pragma once
#include <Arduino_GFX_Library.h>
#include <time.h>

namespace clockface {

static const int CW = 480, CH = 480;
static const int STYLE_COUNT = 6;
static Arduino_Canvas *cv = nullptr;   // drawing surface
static uint16_t *src = nullptr;        // cv's framebuffer
static uint16_t *prevFace = nullptr;   // last rendered face (split-flap animation)
static void (*blitFn)(int, int, const uint16_t *, int, int) = nullptr;  // straight to the panel

static const char *DAYS[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
static const char *MONTHS[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};

// ------------------------------------------------------------ pixel helpers
static inline uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); }
static inline uint16_t mix(uint8_t a /*0..32*/, uint16_t fg, uint16_t bg) {
  uint32_t f = (fg | (uint32_t)fg << 16) & 0x07E0F81F;
  uint32_t b = (bg | (uint32_t)bg << 16) & 0x07E0F81F;
  b += ((f - b) * a) >> 5;
  b &= 0x07E0F81F;
  return (uint16_t)(b | b >> 16);
}
static inline uint16_t shade(uint16_t c, uint8_t a) { return mix(a, c, 0); }

// Anti-aliased line with round caps (r = half thickness), blended into the canvas.
static void capsule(float x0, float y0, float x1, float y1, float r, uint16_t col) {
  int minx = max(0, (int)floorf(min(x0, x1) - r - 1)), maxx = min(CW - 1, (int)ceilf(max(x0, x1) + r + 1));
  int miny = max(0, (int)floorf(min(y0, y1) - r - 1)), maxy = min(CH - 1, (int)ceilf(max(y0, y1) + r + 1));
  float dx = x1 - x0, dy = y1 - y0, L2 = dx * dx + dy * dy;
  for (int y = miny; y <= maxy; y++) {
    uint16_t *row = src + y * CW;
    for (int x = minx; x <= maxx; x++) {
      float t = L2 > 0 ? ((x - x0) * dx + (y - y0) * dy) / L2 : 0;
      t = t < 0 ? 0 : t > 1 ? 1 : t;
      float ex = x0 + t * dx - x, ey = y0 + t * dy - y;
      float cov = r + 0.5f - sqrtf(ex * ex + ey * ey);
      if (cov <= 0) continue;
      row[x] = mix(cov >= 1 ? 32 : (uint8_t)(cov * 32), col, row[x]);
    }
  }
}
static inline void dot(float x, float y, float r, uint16_t col) { capsule(x, y, x, y, r, col); }

static bool begin(Arduino_G *output) {
  cv = new Arduino_Canvas(CW, CH, output);
  if (!cv->begin(GFX_SKIP_OUTPUT_BEGIN)) return false;
  src = cv->getFramebuffer();
  prevFace = (uint16_t *)ps_calloc(CW * CH, 2);
  return src != nullptr && prevFace != nullptr;
}

static void centerText(const char *s, int y, uint8_t size, uint16_t col) {
  cv->setTextSize(size);
  cv->setTextColor(col);
  cv->setCursor((CW - (int)strlen(s) * 6 * size) / 2 + size / 2, y);
  cv->print(s);
}

static void dateString(const struct tm &t, char *out, size_t n) {
  snprintf(out, n, "%s  %s %02d  %04d", DAYS[t.tm_wday], MONTHS[t.tm_mon], t.tm_mday, t.tm_year + 1900);
}

// ------------------------------------------------------------ 7-segment geometry (VFD, outline, Futaba)
static const uint8_t SEGMENTS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};  // bit0=a .. bit6=g
static const int DIG_W = 82, DIG_H = 160, SEG_T = 14, SEG_G = 3, DIG_Y = 120;
static const int DIG_X[4] = {40, 140, 258, 358};

// Calls fn(lit, x, y, w, h) for each of the 7 segments of digit d.
template <typename F>
static void segShapes(int x, int y, int d, F fn) {
  uint8_t m = SEGMENTS[d];
  const int t = SEG_T, g = SEG_G, hw = DIG_W - 2 * t - 2 * g, vh = DIG_H / 2 - t / 2 - g / 2 - 1;
  fn(m & 0x01, x + t + g, y, hw, t);
  fn(m & 0x02, x + DIG_W - t, y + t / 2, t, vh);
  fn(m & 0x04, x + DIG_W - t, y + DIG_H / 2 + g / 2 + 1, t, vh);
  fn(m & 0x08, x + t + g, y + DIG_H - t, hw, t);
  fn(m & 0x10, x, y + DIG_H / 2 + g / 2 + 1, t, vh);
  fn(m & 0x20, x, y + t / 2, t, vh);
  fn(m & 0x40, x + t + g, y + DIG_H / 2 - t / 2, hw, t);
}

static void solidSegTime(const struct tm &t, uint16_t on, uint16_t off) {
  int d[4] = {t.tm_hour / 10, t.tm_hour % 10, t.tm_min / 10, t.tm_min % 10};
  for (int i = 0; i < 4; i++)
    segShapes(DIG_X[i], DIG_Y, d[i], [&](bool lit, int x, int y, int w, int h) {
      cv->fillRoundRect(x, y, w, h, SEG_T / 2, lit ? on : off);
    });
  cv->fillRoundRect(CW / 2 - 7, DIG_Y + 46, 14, 14, 3, on);
  cv->fillRoundRect(CW / 2 - 7, DIG_Y + DIG_H - 60, 14, 14, 3, on);
}

// ------------------------------------------------------------ 0: AMBER VFD
static void renderVFD(const struct tm &t) {
  cv->fillScreen(BLACK);
  solidSegTime(t, rgb(255, 140, 24), rgb(24, 8, 0));
  char date[24]; dateString(t, date, sizeof(date));
  centerText(date, DIG_Y + DIG_H + 56, 3, rgb(150, 80, 16));
}

// ------------------------------------------------------------ 1: AMBER OUTLINE
static void renderOutline(const struct tm &t) {
  const uint16_t LINE = rgb(255, 150, 40), FILL = rgb(46, 20, 0), GHOST = rgb(34, 14, 0);
  cv->fillScreen(BLACK);
  int d[4] = {t.tm_hour / 10, t.tm_hour % 10, t.tm_min / 10, t.tm_min % 10};
  for (int i = 0; i < 4; i++)
    segShapes(DIG_X[i], DIG_Y, d[i], [&](bool lit, int x, int y, int w, int h) {
      const int r = SEG_T / 2;
      if (lit) {
        cv->fillRoundRect(x, y, w, h, r, FILL);
        cv->drawRoundRect(x, y, w, h, r, LINE);
        cv->drawRoundRect(x + 1, y + 1, w - 2, h - 2, r - 1, LINE);
      } else {
        cv->drawRoundRect(x, y, w, h, r, GHOST);
      }
    });
  for (int cy : {DIG_Y + 46, DIG_Y + DIG_H - 60}) {
    cv->fillRoundRect(CW / 2 - 7, cy, 14, 14, 3, FILL);
    cv->drawRoundRect(CW / 2 - 7, cy, 14, 14, 3, LINE);
    cv->drawRoundRect(CW / 2 - 6, cy + 1, 12, 12, 2, LINE);
  }
  char date[24]; dateString(t, date, sizeof(date));
  centerText(date, DIG_Y + DIG_H + 56, 3, rgb(150, 84, 20));
}

// ------------------------------------------------------------ 2: DOT MATRIX
// Rasterise text with the built-in 5x7 font, then redraw each pixel as an LED.
static int sampleText(const char *s, bool grid[][8], int maxCols) {
  int cols = min((int)strlen(s) * 6, maxCols);
  cv->fillRect(0, 0, cols + 6, 8, BLACK);
  cv->setTextSize(1); cv->setTextColor(WHITE);
  cv->setCursor(0, 0); cv->print(s);
  for (int c = 0; c < cols; c++)
    for (int r = 0; r < 8; r++) grid[c][r] = src[r * CW + c] != 0;
  cv->fillRect(0, 0, cols + 6, 8, BLACK);
  return cols - 1;                                  // drop the trailing spacing column
}

static void renderDotMatrix(const struct tm &t) {
  static bool g[100][8];
  const uint16_t ON = rgb(255, 46, 24), HALO = rgb(70, 8, 4), GHOST = rgb(30, 6, 4);
  cv->fillScreen(BLACK);

  char hhmm[8]; snprintf(hhmm, sizeof(hhmm), "%02d:%02d", t.tm_hour, t.tm_min);
  int cols = sampleText(hhmm, g, 100);
  const float P = 15.5f;                            // dot pitch
  float x0 = (CW - (cols - 1) * P) / 2, y0 = 150;
  for (int c = 0; c < cols; c++)
    for (int r = 0; r < 7; r++) {
      float x = x0 + c * P, y = y0 + r * P;
      if (g[c][r]) { dot(x, y, 8.5f, HALO); dot(x, y, 6.0f, ON); dot(x - 1.5f, y - 1.5f, 1.6f, rgb(255, 150, 120)); }
      else dot(x, y, 5.0f, GHOST);
    }

  char date[24];
  snprintf(date, sizeof(date), "%s %s %02d %04d", DAYS[t.tm_wday], MONTHS[t.tm_mon], t.tm_mday, t.tm_year + 1900);
  cols = sampleText(date, g, 100);
  const float p = 5.0f;
  x0 = (CW - (cols - 1) * p) / 2; y0 = 330;
  for (int c = 0; c < cols; c++)
    for (int r = 0; r < 7; r++)
      if (g[c][r]) dot(x0 + c * p, y0 + r * p, 1.9f, rgb(190, 34, 18));
}

// ------------------------------------------------------------ 3: SPLIT FLAP
// Rounded sans numerals as wire strokes in a 100x160 box: L=line, A=arc (deg, CCW, 0=right), B=quadratic bezier.
struct Stroke { char k; int16_t a, b, c, d, e, f; };
static const Stroke N0[] = {{'A', 50, 80, 40, 70, 0, 360}};
static const Stroke N1[] = {{'L', 54, 10, 54, 150}, {'L', 28, 36, 54, 10}};
static const Stroke N2[] = {{'A', 50, 48, 36, 36, 160, -40}, {'L', 78, 71, 14, 150}, {'L', 14, 150, 88, 150}};
static const Stroke N3[] = {{'A', 50, 44, 32, 32, 150, -90}, {'A', 50, 114, 36, 36, 90, -150}};
static const Stroke N4[] = {{'L', 68, 150, 68, 10}, {'L', 68, 10, 10, 108}, {'L', 10, 108, 90, 108}};
static const Stroke N5[] = {{'L', 84, 10, 24, 10}, {'L', 24, 10, 22, 78}, {'A', 50, 108, 38, 40, 135, -150}};
static const Stroke N6[] = {{'B', 78, 12, 14, 32, 14, 108}, {'A', 52, 110, 38, 40, 0, 360}};
static const Stroke N7[] = {{'L', 12, 10, 88, 10}, {'L', 88, 10, 40, 150}};
static const Stroke N8[] = {{'A', 50, 42, 30, 32, 0, 360}, {'A', 50, 112, 38, 38, 0, 360}};
static const Stroke N9[] = {{'A', 48, 50, 38, 40, 0, 360}, {'B', 86, 52, 86, 130, 22, 148}};
static const Stroke *NUM[10] = {N0, N1, N2, N3, N4, N5, N6, N7, N8, N9};
static const uint8_t NUM_LEN[10] = {1, 2, 3, 2, 3, 3, 2, 2, 2, 2};

static void strokeNumeral(int d, float ox, float oy, float s, float r, uint16_t col) {
  for (int i = 0; i < NUM_LEN[d]; i++) {
    const Stroke &k = NUM[d][i];
    int n; float px = 0, py = 0;
    if (k.k == 'L') n = 1;
    else if (k.k == 'A') n = max(12, (int)(fabsf((k.f - k.e) * DEG_TO_RAD) * max(k.c, k.d) * s / 4));
    else n = max(10, (int)((hypotf(k.c - k.a, k.d - k.b) + hypotf(k.e - k.c, k.f - k.d)) * s / 4));
    for (int j = 0; j <= n; j++) {
      float u = j / (float)n, x, y;
      if (k.k == 'L') { x = k.a + (k.c - k.a) * u; y = k.b + (k.d - k.b) * u; }
      else if (k.k == 'A') {
        float a = (k.e + (k.f - k.e) * u) * DEG_TO_RAD;
        x = k.a + k.c * cosf(a); y = k.b - k.d * sinf(a);
      } else {
        float v = 1 - u;
        x = v * v * k.a + 2 * v * u * k.c + u * u * k.e;
        y = v * v * k.b + 2 * v * u * k.d + u * u * k.f;
      }
      x = ox + x * s; y = oy + y * s;
      if (j > 0) capsule(px, py, x, y, r, col);
      px = x; py = y;
    }
  }
}

static const int FW = 98, FH = 172, FY = 112;
static const int FX[4] = {22, 126, 256, 360};

static void renderSplitFlap(const struct tm &t) {
  const uint16_t TOP = rgb(38, 38, 40), BOT = rgb(30, 30, 32), INK = rgb(232, 228, 216);
  cv->fillScreen(BLACK);
  int d[4] = {t.tm_hour / 10, t.tm_hour % 10, t.tm_min / 10, t.tm_min % 10};
  const float S = 0.74f;
  for (int i = 0; i < 4; i++) {
    int x = FX[i];
    cv->fillRoundRect(x, FY, FW, FH, 10, BOT);
    cv->fillRoundRect(x, FY, FW, FH / 2 + 6, 10, TOP);
    cv->fillRect(x, FY + FH / 2, FW, 6, BOT);
    strokeNumeral(d[i], x + (FW - 100 * S) / 2, FY + (FH - 160 * S) / 2, S, 7.5f, INK);
    cv->fillRect(x, FY + FH / 2 - 1, FW, 3, BLACK);                 // hinge gap
    cv->fillRect(x - 3, FY + FH / 2 - 5, 5, 10, rgb(60, 60, 62));    // hinge pins
    cv->fillRect(x + FW - 2, FY + FH / 2 - 5, 5, 10, rgb(60, 60, 62));
  }
  for (int cy : {FY + 56, FY + FH - 56}) dot(CW / 2, cy, 6, rgb(150, 148, 140));
  char date[24]; dateString(t, date, sizeof(date));
  centerText(date, FY + FH + 52, 3, rgb(140, 138, 130));
}

// Top flap falls over the hinge, then its back (the new bottom half) lands. Draws straight to the panel.
static void flipAnimate(const uint16_t *oldF, const uint16_t *newF, uint8_t mask) {
  static uint16_t *buf = nullptr;
  if (!buf) buf = (uint16_t *)ps_malloc(FW * FH * 2);
  if (!buf || !blitFn) return;
  const int half = FH / 2, STEPS = 6;
  for (int phase = 0; phase < 2; phase++)
    for (int k = 1; k <= STEPS; k++) {
      float s = phase == 0 ? 1 - k / (float)STEPS : k / (float)STEPS;   // visible height of the moving flap
      uint8_t light = (uint8_t)(12 + 20 * s);
      for (int i = 0; i < 4; i++) {
        if (!(mask & (1 << i))) continue;
        for (int r = 0; r < FH; r++) {
          const uint16_t *base = (r < half ? newF : oldF) + (FY + r) * CW + FX[i];
          memcpy(buf + r * FW, base, FW * 2);
          int sr = -1; const uint16_t *from = nullptr;
          if (phase == 0 && r < half && r >= half - half * s && s > 0) { sr = half - (int)((half - r) / s); from = oldF; }
          if (phase == 1 && r >= half && r < half + half * s) { sr = half + (int)((r - half) / s); from = newF; }
          if (from && sr >= 0 && sr < FH) {
            const uint16_t *p = from + (FY + sr) * CW + FX[i];
            for (int c = 0; c < FW; c++) buf[r * FW + c] = shade(p[c], light);
          }
        }
        blitFn(FX[i], FY, buf, FW, FH);
      }
      delay(16);
    }
}

// ------------------------------------------------------------ 4: ANALOG
static void renderAnalog(const struct tm &t) {
  const float cx = CW / 2, cy = CH / 2;
  cv->fillScreen(BLACK);
  for (int i = 0; i < 12; i++) {
    float a = i * 30 * DEG_TO_RAD;
    bool major = i % 3 == 0;
    float r0 = major ? 168 : 178, r1 = 194;
    capsule(cx + r0 * sinf(a), cy - r0 * cosf(a), cx + r1 * sinf(a), cy - r1 * cosf(a), major ? 2.6f : 1.6f,
            major ? rgb(190, 104, 20) : rgb(110, 60, 12));
  }
  char date[16]; snprintf(date, sizeof(date), "%s %02d", MONTHS[t.tm_mon], t.tm_mday);
  centerText(date, (int)cy + 96, 2, rgb(130, 72, 14));
  float hm = (t.tm_hour % 12 + t.tm_min / 60.0f) * 30 * DEG_TO_RAD, mm = t.tm_min * 6 * DEG_TO_RAD;
  capsule(cx - 18 * sinf(hm), cy + 18 * cosf(hm), cx + 104 * sinf(hm), cy - 104 * cosf(hm), 6.0f, rgb(255, 150, 36));
  capsule(cx - 24 * sinf(mm), cy + 24 * cosf(mm), cx + 164 * sinf(mm), cy - 164 * cosf(mm), 3.6f, rgb(255, 170, 60));
  dot(cx, cy, 9, rgb(255, 150, 36));
  dot(cx, cy, 3, BLACK);
}

// ------------------------------------------------------------ 5: FUTABA BLUE (14-segment date)
// Bits: 0 A top, 1 B up-right, 2 C low-right, 3 D bottom, 4 E low-left, 5 F up-left, 6 G1 mid-left, 7 G2 mid-right,
//       8 H diag up-left, 9 I up-centre, 10 J diag up-right, 11 K diag low-left, 12 L low-centre, 13 M diag low-right
static uint16_t seg14(char c) {
  switch (c) {
    case '0': return 0x003F | 0x0400 | 0x0800;
    case '1': return 0x0006 | 0x0400;
    case '2': return 0x00DB;
    case '3': return 0x008F;
    case '4': return 0x00E6;
    case '5': return 0x00ED;
    case '6': return 0x00FD;
    case '7': return 0x0007;
    case '8': return 0x00FF;
    case '9': return 0x00EF;
    case 'A': return 0x00F7;
    case 'B': return 0x008F | 0x0200 | 0x1000;
    case 'C': return 0x0039;
    case 'D': return 0x000F | 0x0200 | 0x1000;
    case 'E': return 0x0079;
    case 'F': return 0x0071;
    case 'G': return 0x00BD;
    case 'H': return 0x00F6;
    case 'I': return 0x0009 | 0x0200 | 0x1000;
    case 'J': return 0x001E;
    case 'L': return 0x0038;
    case 'M': return 0x0036 | 0x0100 | 0x0400;
    case 'N': return 0x0036 | 0x0100 | 0x2000;
    case 'O': return 0x003F;
    case 'P': return 0x00F3;
    case 'R': return 0x00F3 | 0x2000;
    case 'S': return 0x00ED;
    case 'T': return 0x0001 | 0x0200 | 0x1000;
    case 'U': return 0x003E;
    case 'V': return 0x0030 | 0x0800 | 0x0400;
    case 'W': return 0x0036 | 0x0800 | 0x2000;
    case 'Y': return 0x0100 | 0x0400 | 0x1000;
    default:  return 0;
  }
}

static void char14(float x, float y, char c, float s, uint16_t on, uint16_t off) {
  static const int8_t P[14][4] = {
      {3, 0, 17, 0}, {20, 3, 20, 14}, {20, 18, 20, 29}, {3, 32, 17, 32}, {0, 18, 0, 29}, {0, 3, 0, 14},
      {3, 16, 8, 16}, {12, 16, 17, 16}, {4, 4, 8, 12}, {10, 3, 10, 13}, {16, 4, 12, 12},
      {8, 20, 4, 28}, {10, 19, 10, 29}, {12, 20, 16, 28}};
  uint16_t m = seg14(c);
  for (int pass = 0; pass < 2; pass++)
    for (int i = 0; i < 14; i++) {
      bool lit = (m >> i) & 1;
      if (lit != (pass == 1)) continue;             // ghosts first, lit on top
      capsule(x + P[i][0] * s, y + P[i][1] * s, x + P[i][2] * s, y + P[i][3] * s, 1.5f * s, lit ? on : off);
    }
}

static void renderFutaba(const struct tm &t) {
  cv->fillScreen(BLACK);
  solidSegTime(t, rgb(70, 236, 210), rgb(0, 26, 24));
  char date[24];
  snprintf(date, sizeof(date), "%s %s %02d %04d", DAYS[t.tm_wday], MONTHS[t.tm_mon], t.tm_mday, t.tm_year + 1900);
  const float s = 1.1f, pitch = 28;
  int n = strlen(date);
  float x0 = (CW - (n * pitch - (pitch - 20 * s))) / 2;
  for (int i = 0; i < n; i++)
    if (date[i] != ' ') char14(x0 + i * pitch, DIG_Y + DIG_H + 50, date[i], s, rgb(50, 190, 170), rgb(0, 24, 22));
}

// ------------------------------------------------------------ entry point
// Renders the chosen style into `out` (480x480). Split-flap animates changed digits unless `force`.
static bool render(int style, const struct tm &t, bool force, uint16_t *out) {
  static int lastStyle = -1, lastDigits[4] = {-1, -1, -1, -1};
  int d[4] = {t.tm_hour / 10, t.tm_hour % 10, t.tm_min / 10, t.tm_min % 10};
  switch (style) {
    case 1: renderOutline(t); break;
    case 2: renderDotMatrix(t); break;
    case 3: renderSplitFlap(t); break;
    case 4: renderAnalog(t); break;
    case 5: renderFutaba(t); break;
    default: renderVFD(t); break;
  }
  memcpy(out, src, CW * CH * 2);
  if (style == 3 && !force && lastStyle == 3) {
    uint8_t mask = 0;
    for (int i = 0; i < 4; i++) if (d[i] != lastDigits[i]) mask |= 1 << i;
    if (mask) flipAnimate(prevFace, out, mask);
  }
  memcpy(prevFace, out, CW * CH * 2);
  memcpy(lastDigits, d, sizeof(d));
  lastStyle = style;
  return false;
}

}  // namespace clockface
