// gfx.h - small retained-free graphics layer for Desk Pod.
//
// View is an Adafruit_GFX surface that renders into a horizontal strip of the 320x240 screen held in RAM.
// The UI draws the whole scene once per strip and pushes each changed strip to the TFT, which gives
// flicker-free animation, alpha blending and translation without needing a 150 KB frame buffer.
#pragma once
#include <Adafruit_GFX.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include <Fonts/FreeMono9pt7b.h>
#include <Fonts/FreeMonoBold9pt7b.h>
#include <Fonts/FreeMonoBold12pt7b.h>
#include <Fonts/FreeMonoBold24pt7b.h>

#define RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

// Blend: t = 0 -> a, t = 255 -> b.
static inline uint16_t mix565(uint16_t a, uint16_t b, uint8_t t) {
  if (t == 0) return a;
  if (t == 255) return b;
  // Classic fast RGB565 blend: spread the three channels apart inside a 32-bit word so one multiply blends all
  // of them (5-bit alpha precision, no divisions).
  uint32_t fg = b, bg = a;
  fg = (fg | (fg << 16)) & 0x07E0F81F;
  bg = (bg | (bg << 16)) & 0x07E0F81F;
  uint32_t t5 = (t + 4) >> 3;               // 0..32
  uint32_t r = (((fg - bg) * t5) >> 5) + bg;
  r &= 0x07E0F81F;
  return (uint16_t)((r >> 16) | r);
}

static inline float clamp01(float x) { return x < 0 ? 0 : (x > 1 ? 1 : x); }
static inline float easeOutCubic(float t) { t = 1 - clamp01(t); return 1 - t * t * t; }
static inline float easeOutBack(float t) {
  t = clamp01(t);
  const float c1 = 1.70158f, c3 = c1 + 1;
  float u = t - 1;
  return 1 + c3 * u * u * u + c1 * u * u;
}

// Exponential smoothing toward a target.
struct Smooth {
  float v = 0, t = 0;
  void snap(float x) { v = t = x; }
  void step(float k) { v += (t - v) * k; if (fabsf(t - v) < 0.002f) v = t; }
};

class View : public Adafruit_GFX {
 public:
  int16_t tx = 0, ty = 0;   // translation applied to everything drawn
  uint8_t alpha = 255;      // global opacity for everything drawn

  View(int16_t w, int16_t h, int16_t stripH) : Adafruit_GFX(w, h), sh_(stripH) {
    buf_ = (uint16_t*)malloc((size_t)w * stripH * 2);
  }
  bool ok() const { return buf_ != nullptr; }
  uint16_t* buf() { return buf_; }
  int stripH() const { return sh_; }
  int stripY() const { return y0_; }
  void setStrip(int y0) { y0_ = y0; }

  void drawPixel(int16_t x, int16_t y, uint16_t c) override {
    x += tx; y += ty - y0_;
    if ((uint16_t)x >= (uint16_t)_width || (uint16_t)y >= (uint16_t)sh_) return;
    uint16_t* p = &buf_[y * _width + x];
    *p = (alpha == 255) ? c : mix565(*p, c, alpha);
  }
  void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) override {
    if (w <= 0 || h <= 0) return;
    x += tx; y += ty - y0_;
    int x0 = max(0, (int)x), x1 = min((int)_width, (int)x + w);
    int r0 = max(0, (int)y), r1 = min((int)sh_, (int)y + h);
    if (x0 >= x1 || r0 >= r1) return;
    for (int r = r0; r < r1; r++) {
      uint16_t* row = &buf_[r * _width];
      if (alpha == 255) { for (int i = x0; i < x1; i++) row[i] = c; }
      else { for (int i = x0; i < x1; i++) row[i] = mix565(row[i], c, alpha); }
    }
  }
  void writeFillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) override { fillRect(x, y, w, h, c); }
  void drawFastHLine(int16_t x, int16_t y, int16_t w, uint16_t c) override { fillRect(x, y, w, 1, c); }
  void drawFastVLine(int16_t x, int16_t y, int16_t h, uint16_t c) override { fillRect(x, y, 1, h, c); }
  void writeFastHLine(int16_t x, int16_t y, int16_t w, uint16_t c) override { fillRect(x, y, w, 1, c); }
  void writeFastVLine(int16_t x, int16_t y, int16_t h, uint16_t c) override { fillRect(x, y, 1, h, c); }
  void fillScreen(uint16_t c) override { rawRow(0, sh_, c); }

  // Opaque fill of whole strip rows (strip-local row numbers), ignoring translation and alpha. Two pixels per store.
  void rawRow(int r0, int r1, uint16_t c) {
    const uint32_t c2 = ((uint32_t)c << 16) | c;
    const int words = _width / 2;
    for (int r = max(0, r0); r < min(r1, (int)sh_); r++) {
      uint32_t* row = (uint32_t*)&buf_[r * _width];
      for (int i = 0; i < words; i++) row[i] = c2;
    }
  }

  // Could anything drawn between screen rows ya..yb (before translation) land in the current strip?
  // Used to skip whole objects in the strip passes they cannot touch.
  bool visible(int ya, int yb) const { return yb + ty >= y0_ && ya + ty < y0_ + sh_; }

  // Draw a w x h RGB565 bitmap with an 8-bit alpha plane, scaled (nearest neighbour) into a size x size box
  // centred on (cx, cy). Honours translation and the global alpha, and only touches rows inside this strip.
  void blit(const uint16_t* px, const uint8_t* al, int w, int h, int cx, int cy, int size) {
    int x0 = cx - size / 2 + tx, y0 = cy - size / 2 + ty - y0_;
    for (int dy = 0; dy < size; dy++) {
      int yy = y0 + dy;
      if (yy < 0 || yy >= sh_) continue;
      int sy = dy * h / size;
      const uint16_t* prow = px + sy * w;
      const uint8_t* arow = al + sy * w;
      uint16_t* drow = &buf_[yy * _width];
      for (int dx = 0; dx < size; dx++) {
        int xx = x0 + dx;
        if (xx < 0 || xx >= _width) continue;
        int sx = dx * w / size;
        uint32_t a = arow[sx];
        if (a < 6) continue;
        a = a * alpha / 255;
        drow[xx] = a >= 250 ? prow[sx] : mix565(drow[xx], prow[sx], (uint8_t)a);
      }
    }
  }

  // ---- text helpers (y is the baseline; align 0 = left, 1 = centre, 2 = right)
  int tw(const GFXfont* f, const char* s, int scale = 1) {
    int16_t x1, y1; uint16_t w, h;
    setFont(f); setTextSize(scale);
    getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
    return w;
  }
  void text(const GFXfont* f, const String& s, int x, int y, uint16_t col, int align = 0, int scale = 1) {
    if (!s.length()) return;
    int top = y - f->yAdvance * scale + ty, bot = y + f->yAdvance * scale / 3 + ty;
    if (bot < y0_ || top >= y0_ + sh_) return;
    setFont(f); setTextSize(scale); setTextColor(col);
    setTextWrap(false);   // never push a glyph that touches the right edge onto a new line
    if (align) { int w = tw(f, s.c_str(), scale); x -= (align == 1) ? w / 2 : w; }
    setFont(f); setTextSize(scale);
    setCursor(x, y);
    print(s);
  }

 private:
  uint16_t* buf_ = nullptr;
  int sh_;
  int y0_ = 0;
};

// ---------------------------------------------------------------- shapes
static void thickLine(View& g, int x0, int y0, int x1, int y1, int th, uint16_t c) {
  bool flat = abs(x1 - x0) >= abs(y1 - y0);
  for (int o = 0; o < th; o++) {
    int k = o - th / 2;
    if (flat) g.drawLine(x0, y0 + k, x1, y1 + k, c); else g.drawLine(x0 + k, y0, x1 + k, y1, c);
  }
}
static void rrect(View& g, int x, int y, int w, int h, int r, int th, uint16_t c) {
  for (int i = 0; i < th; i++) g.drawRoundRect(x + i, y + i, w - 2 * i, h - 2 * i, max(0, r - i), c);
}
static void circ(View& g, int cx, int cy, int r, int th, uint16_t c) {
  for (int i = 0; i < th; i++) g.drawCircle(cx, cy, r - i, c);
}
static void ell(View& g, int cx, int cy, int rx, int ry, uint16_t c) {
  int px = cx + rx, py = cy;
  for (int k = 1; k <= 28; k++) {
    float a = k * 6.2832f / 28;
    int x = cx + (int)(rx * cosf(a)), y = cy + (int)(ry * sinf(a));
    g.drawLine(px, py, x, y, c);
    px = x; py = y;
  }
}
// Arc ring between radii (r - th) and r. Angles in degrees, clockwise from 12 o'clock.
static void ringArc(View& g, int cx, int cy, int r, int th, float a0, float a1, uint16_t col) {
  if (a1 <= a0) return;
  int top = cy - r + g.ty, bot = cy + r + g.ty;
  if (bot < g.stripY() || top >= g.stripY() + g.stripH()) return;
  float step = 50.0f / r;
  for (float a = a0; a <= a1; a += step) {
    float rad = (a - 90.0f) * 0.0174533f;
    float c = cosf(rad), s = sinf(rad);
    g.drawLine(cx + (int)((r - th) * c), cy + (int)((r - th) * s), cx + (int)(r * c), cy + (int)(r * s), col);
  }
}
static void heart(View& g, int cx, int cy, int s, uint16_t c) {
  g.fillCircle(cx - s / 2, cy - s / 3, s / 2 + 1, c);
  g.fillCircle(cx + s / 2, cy - s / 3, s / 2 + 1, c);
  g.fillTriangle(cx - s - 1, cy - s / 5, cx + s + 1, cy - s / 5, cx, cy + s, c);
}

// ---------------------------------------------------------------- icons
enum IconId { IC_WEB, IC_APP, IC_KEY, IC_YT, IC_AI, IC_CALC, IC_NOTE, IC_TASK, IC_LOCK, IC_SHOT, IC_DESK,
              IC_VOL, IC_CLOCK, IC_TIMER, IC_SAY, IC_GEAR, IC_SEARCH, IC_MUSIC, IC_FOLDER, IC_TERM, IC_CAST };

// s = half size in pixels (designed on a 28 px half-size grid). c1 main colour, c2 detail colour, bg for cut-outs.
static void drawIcon(View& g, int id, int cx, int cy, int s, uint16_t c1, uint16_t c2, uint16_t bg) {
#define U(v) ((v) * s / 28)
  switch (id) {
    case IC_WEB:
      circ(g, cx, cy, U(23), 3, c1);
      ell(g, cx, cy, U(10), U(23), c1);
      ell(g, cx, cy, U(17), U(23), c2);
      thickLine(g, cx - U(23), cy, cx + U(23), cy, 2, c1);
      g.drawFastHLine(cx - U(19), cy - U(12), U(38), c2);
      g.drawFastHLine(cx - U(19), cy + U(12), U(38), c2);
      break;
    case IC_APP:
      rrect(g, cx - U(24), cy - U(19), U(48), U(38), U(6), 3, c1);
      thickLine(g, cx - U(24), cy - U(8), cx + U(24), cy - U(8), 2, c1);
      for (int i = 0; i < 3; i++) g.fillCircle(cx - U(17) + i * U(6), cy - U(13), max(1, U(2)), c2);
      g.fillRoundRect(cx - U(16), cy - U(1), U(32), U(8), U(3), c2);
      g.fillRoundRect(cx - U(16), cy + U(11), U(20), U(4), U(2), c1);
      break;
    case IC_KEY:
      rrect(g, cx - U(24), cy - U(24), U(48), U(48), U(10), 3, c1);
      g.fillTriangle(cx + U(6), cy - U(17), cx - U(8), cy + U(2), cx + U(1), cy + U(2), c2);
      g.fillTriangle(cx - U(6), cy + U(17), cx + U(8), cy - U(2), cx - U(1), cy - U(2), c2);
      break;
    case IC_YT:
      g.fillRoundRect(cx - U(26), cy - U(18), U(52), U(36), U(10), RGB(255, 32, 32));
      g.fillTriangle(cx - U(6), cy - U(10), cx - U(6), cy + U(10), cx + U(12), cy, RGB(255, 255, 255));
      break;
    case IC_AI:
      g.fillTriangle(cx, cy - U(24), cx + U(5), cy - U(5), cx - U(5), cy - U(5), c1);
      g.fillTriangle(cx + U(24), cy, cx + U(5), cy + U(5), cx + U(5), cy - U(5), c1);
      g.fillTriangle(cx, cy + U(24), cx - U(5), cy + U(5), cx + U(5), cy + U(5), c1);
      g.fillTriangle(cx - U(24), cy, cx - U(5), cy - U(5), cx - U(5), cy + U(5), c1);
      g.fillRect(cx - U(5), cy - U(5), U(10) + 1, U(10) + 1, c1);
      g.fillTriangle(cx + U(17), cy - U(24), cx + U(19), cy - U(17), cx + U(15), cy - U(17), c2);
      g.fillTriangle(cx + U(17), cy - U(10), cx + U(19), cy - U(17), cx + U(15), cy - U(17), c2);
      g.fillCircle(cx - U(18), cy + U(16), max(1, U(2)), c2);
      break;
    case IC_CALC:
      rrect(g, cx - U(19), cy - U(25), U(38), U(50), U(5), 3, c1);
      g.fillRect(cx - U(13), cy - U(19), U(26), U(10), c2);
      for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++)
        g.fillRect(cx - U(13) + c * U(10), cy - U(4) + r * U(10), U(6), U(6), c1);
      break;
    case IC_NOTE:
      rrect(g, cx - U(19), cy - U(24), U(38), U(48), U(4), 3, c1);
      for (int i = 0; i < 3; i++) thickLine(g, cx - U(10) + i * U(10), cy - U(28), cx - U(10) + i * U(10), cy - U(20), 3, c2);
      for (int i = 0; i < 4; i++) g.fillRect(cx - U(12), cy - U(8) + i * U(8), i == 3 ? U(14) : U(24), 2, c2);
      break;
    case IC_TASK:
      for (int i = 0; i < 4; i++) {
        int h = U(12) + i * U(9);
        g.fillRoundRect(cx - U(22) + i * U(12), cy + U(22) - h, U(8), h, 2, i == 3 ? c2 : c1);
      }
      thickLine(g, cx - U(26), cy + U(24), cx + U(26), cy + U(24), 2, c1);
      break;
    case IC_LOCK:
      circ(g, cx, cy - U(6), U(11), 4, c1);
      g.fillRoundRect(cx - U(17), cy - U(2), U(34), U(26), U(5), c1);
      g.fillCircle(cx, cy + U(8), max(2, U(4)), bg);
      g.fillRect(cx - max(1, U(2)), cy + U(8), max(2, U(4)), U(8), bg);
      break;
    case IC_SHOT: {
      int hx = U(22), hy = U(17), L = U(10);
      for (int sx = -1; sx <= 1; sx += 2) for (int sy = -1; sy <= 1; sy += 2) {
        thickLine(g, cx + sx * hx, cy + sy * hy, cx + sx * (hx - L), cy + sy * hy, 3, c1);
        thickLine(g, cx + sx * hx, cy + sy * hy, cx + sx * hx, cy + sy * (hy - L + U(3)), 3, c1);
      }
      g.fillCircle(cx, cy, max(2, U(5)), c2);
      break;
    }
    case IC_DESK:
      rrect(g, cx - U(24), cy - U(20), U(48), U(32), U(4), 3, c1);
      g.fillRect(cx - U(4), cy + U(12), U(8), U(6), c1);
      g.fillRoundRect(cx - U(14), cy + U(18), U(28), U(4), 2, c1);
      g.fillRect(cx - U(18), cy - U(14), U(14), 3, c2);
      break;
    case IC_VOL:
      g.fillRect(cx - U(24), cy - U(8), U(10), U(16), c1);
      g.fillTriangle(cx - U(14), cy - U(8), cx + U(2), cy - U(22), cx + U(2), cy + U(22), c1);
      g.fillTriangle(cx - U(14), cy - U(8), cx - U(14), cy + U(8), cx + U(2), cy + U(22), c1);
      for (int k = 0; k < 2; k++) for (int d = 0; d < 2; d++) {
        float r = U(12) + k * U(9) + d;
        for (float a = -40; a <= 40; a += 6) {
          float rad = a * 0.0174533f;
          g.drawPixel(cx + U(6) + (int)(r * cosf(rad)), cy + (int)(r * sinf(rad)), c2);
        }
      }
      break;
    case IC_CLOCK:
      circ(g, cx, cy, U(23), 3, c1);
      for (int k = 0; k < 4; k++) {
        float a = k * 1.5708f;
        g.fillCircle(cx + (int)(U(18) * cosf(a)), cy + (int)(U(18) * sinf(a)), max(1, U(2)), c2);
      }
      thickLine(g, cx, cy, cx, cy - U(14), 3, c2);
      thickLine(g, cx, cy, cx + U(10), cy + U(5), 3, c1);
      g.fillCircle(cx, cy, max(2, U(3)), c1);
      break;
    case IC_TIMER:
      circ(g, cx, cy + U(4), U(20), 3, c1);
      g.fillRoundRect(cx - U(5), cy - U(25), U(10), U(5), 2, c1);
      thickLine(g, cx + U(14), cy - U(12), cx + U(19), cy - U(17), 3, c1);
      thickLine(g, cx, cy + U(4), cx, cy - U(10), 3, c2);
      thickLine(g, cx, cy + U(4), cx + U(8), cy + U(8), 2, c2);
      g.fillCircle(cx, cy + U(4), max(2, U(3)), c1);
      break;
    case IC_SAY:
      g.fillRoundRect(cx - U(24), cy - U(20), U(48), U(32), U(8), c1);
      g.fillTriangle(cx - U(12), cy + U(10), cx - U(18), cy + U(24), cx + U(2), cy + U(10), c1);
      for (int i = 0; i < 5; i++) {
        static const int hh[5] = {6, 12, 18, 12, 6};
        int h = U(hh[i]);
        g.fillRoundRect(cx - U(14) + i * U(7), cy - U(4) - h / 2, max(2, U(3)), h, 1, bg);
      }
      break;
    case IC_GEAR:
      for (int k = 0; k < 8; k++) {
        float a = k * 0.7854f;
        thickLine(g, cx + (int)(U(15) * cosf(a)), cy + (int)(U(15) * sinf(a)),
                  cx + (int)(U(24) * cosf(a)), cy + (int)(U(24) * sinf(a)), max(3, U(6)), c1);
      }
      circ(g, cx, cy, U(17), max(3, U(6)), c1);
      g.fillCircle(cx, cy, max(2, U(6)), c2);
      break;
    case IC_SEARCH:
      circ(g, cx - U(5), cy - U(5), U(15), 4, c1);
      thickLine(g, cx + U(6), cy + U(6), cx + U(22), cy + U(22), 5, c1);
      g.fillCircle(cx - U(8), cy - U(9), max(1, U(3)), c2);
      break;
    case IC_MUSIC:
      g.fillCircle(cx - U(10), cy + U(14), U(7), c1);
      g.fillCircle(cx + U(12), cy + U(10), U(7), c1);
      thickLine(g, cx - U(4), cy + U(14), cx - U(4), cy - U(14), 3, c1);
      thickLine(g, cx + U(18), cy + U(10), cx + U(18), cy - U(18), 3, c1);
      thickLine(g, cx - U(4), cy - U(14), cx + U(18), cy - U(18), 4, c2);
      break;
    case IC_FOLDER:
      g.fillRoundRect(cx - U(24), cy - U(20), U(20), U(12), 3, c1);
      g.fillRoundRect(cx - U(24), cy - U(14), U(48), U(34), U(5), c1);
      thickLine(g, cx - U(24), cy - U(6), cx + U(24), cy - U(6), 2, bg);
      g.fillRect(cx - U(14), cy + U(6), U(28), 3, c2);
      break;
    case IC_CAST:   // second screen: a monitor showing a play button
      rrect(g, cx - U(24), cy - U(20), U(48), U(32), U(4), 3, c1);
      g.fillRect(cx - U(4), cy + U(12), U(8), U(6), c1);
      g.fillRoundRect(cx - U(14), cy + U(18), U(28), U(4), 2, c1);
      g.fillTriangle(cx - U(6), cy - U(12), cx - U(6), cy + U(4), cx + U(9), cy - U(4), c2);
      break;
    case IC_TERM:
      rrect(g, cx - U(24), cy - U(18), U(48), U(36), U(5), 3, c1);
      thickLine(g, cx - U(14), cy - U(8), cx - U(5), cy, 3, c2);
      thickLine(g, cx - U(5), cy, cx - U(14), cy + U(8), 3, c2);
      thickLine(g, cx + U(1), cy + U(8), cx + U(14), cy + U(8), 3, c2);
      break;
  }
#undef U
}
