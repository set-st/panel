#pragma once
// Small RGB565 vector weather icons for the panel's weather card and detail
// page, styled after the Prospector display (sun/moon/cloud/rain/snow/storm).
// Buffers are small PSRAM images; no LVGL canvas or extra font sizes needed.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace panel_wx {

inline void put(uint16_t *b, int w, int h, int x, int y, uint16_t c) {
  if (b != nullptr && x >= 0 && x < w && y >= 0 && y < h) b[y * w + x] = c;
}

inline void fill(uint16_t *b, int w, int h, uint16_t c) {
  if (b == nullptr) return;
  for (int i = 0; i < w * h; i++) b[i] = c;
}

inline void circle(uint16_t *b, int w, int h, int cx, int cy, int r, uint16_t c) {
  if (r <= 0) return;
  for (int y = -r; y <= r; y++) {
    const int dx = static_cast<int>(sqrtf(static_cast<float>(r * r - y * y)));
    for (int x = -dx; x <= dx; x++) put(b, w, h, cx + x, cy + y, c);
  }
}

inline void rect(uint16_t *b, int w, int h, int x, int y, int rw, int rh, uint16_t c) {
  for (int yy = y; yy < y + rh; yy++)
    for (int xx = x; xx < x + rw; xx++) put(b, w, h, xx, yy, c);
}

// Rounded horizontal bar (capsule) for cloud bottoms and fog lines.
inline void capsule(uint16_t *b, int w, int h, int x, int y, int rw, int rh, uint16_t c) {
  if (rh <= 0 || rw <= 0) return;
  const int r = rh / 2;
  rect(b, w, h, x + r, y, rw - 2 * r, rh, c);
  circle(b, w, h, x + r, y + r, r, c);
  circle(b, w, h, x + rw - r - 1, y + r, r, c);
}

inline void line(uint16_t *b, int w, int h, int x0, int y0, int x1, int y1, uint16_t c, int thick = 1) {
  int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  while (true) {
    if (thick <= 1) {
      put(b, w, h, x0, y0, c);
    } else {
      const int t = thick / 2;
      for (int oy = -t; oy <= t; oy++)
        for (int ox = -t; ox <= t; ox++) put(b, w, h, x0 + ox, y0 + oy, c);
    }
    if (x0 == x1 && y0 == y1) break;
    const int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

inline void sun(uint16_t *b, int w, int h, int cx, int cy, int r) {
  const uint16_t c = 0xFE40;
  const int thick = r > 16 ? 2 : 1;
  for (int i = 0; i < 8; i++) {
    const float a = i * 3.14159265f / 4.0f;
    const int x0 = cx + static_cast<int>(cosf(a) * r * 0.66f);
    const int y0 = cy + static_cast<int>(sinf(a) * r * 0.66f);
    const int x1 = cx + static_cast<int>(cosf(a) * r * 0.95f);
    const int y1 = cy + static_cast<int>(sinf(a) * r * 0.95f);
    line(b, w, h, x0, y0, x1, y1, c, thick);
  }
  circle(b, w, h, cx, cy, static_cast<int>(r * 0.48f), c);
}

inline void moon(uint16_t *b, int w, int h, int cx, int cy, int r, uint16_t bg) {
  circle(b, w, h, cx, cy, static_cast<int>(r * 0.55f), 0xE71C);
  circle(b, w, h, cx + static_cast<int>(r * 0.30f), cy - static_cast<int>(r * 0.20f),
         static_cast<int>(r * 0.45f), bg);
}

inline void cloud(uint16_t *b, int w, int h, int cx, int cy, int r, uint16_t c) {
  circle(b, w, h, cx - static_cast<int>(r * 0.38f), cy + static_cast<int>(r * 0.08f),
         static_cast<int>(r * 0.34f), c);
  circle(b, w, h, cx + static_cast<int>(r * 0.02f), cy - static_cast<int>(r * 0.16f),
         static_cast<int>(r * 0.46f), c);
  circle(b, w, h, cx + static_cast<int>(r * 0.46f), cy + static_cast<int>(r * 0.10f),
         static_cast<int>(r * 0.32f), c);
  capsule(b, w, h, cx - static_cast<int>(r * 0.72f), cy + static_cast<int>(r * 0.02f),
          static_cast<int>(r * 1.5f), static_cast<int>(r * 0.40f), c);
}

// icon names match the Airmon weather API: clear, partly, cloud, fog, rain,
// snow, storm (unknown falls back to cloud).
inline void draw(uint16_t *b, int w, int h, const std::string &icon, bool is_day, uint16_t bg = 0x0000) {
  if (b == nullptr || w <= 0 || h <= 0) return;
  fill(b, w, h, bg);
  const int cx = w / 2, cy = h / 2;
  const int r = std::min(w, h) / 2 - 1;
  if (icon == "clear") {
    if (is_day) sun(b, w, h, cx, cy, r);
    else moon(b, w, h, cx, cy, r, bg);
    return;
  }
  if (icon == "partly") {
    const int sx = cx - static_cast<int>(r * 0.30f), sy = cy - static_cast<int>(r * 0.30f);
    if (is_day) sun(b, w, h, sx, sy, static_cast<int>(r * 0.70f));
    else moon(b, w, h, sx, sy, static_cast<int>(r * 0.75f), bg);
    cloud(b, w, h, cx + static_cast<int>(r * 0.15f), cy + static_cast<int>(r * 0.20f),
          static_cast<int>(r * 0.80f), 0xD69A);
    return;
  }
  if (icon == "fog") {
    cloud(b, w, h, cx, cy - static_cast<int>(r * 0.22f), r, 0xCE59);
    const int top = cy - static_cast<int>(r * 0.22f) + static_cast<int>(r * 0.5f);
    for (int i = 0; i < 2; i++)
      capsule(b, w, h, cx - static_cast<int>(r * 0.65f), top + static_cast<int>(i * r * 0.24f),
              static_cast<int>(r * 1.3f), std::max(2, static_cast<int>(r * 0.12f)), 0xCE59);
    return;
  }
  const bool dark = (icon == "rain" || icon == "storm");
  const int ccy = (icon == "cloud") ? cy : cy - static_cast<int>(r * 0.22f);
  cloud(b, w, h, cx, ccy, r, dark ? 0x9CF3 : 0xCE59);
  const int top = ccy + static_cast<int>(r * 0.50f);
  if (icon == "rain") {
    for (int i = -1; i <= 1; i++) {
      const int x = cx + static_cast<int>(i * r * 0.40f);
      line(b, w, h, x, top, x - static_cast<int>(r * 0.15f), top + static_cast<int>(r * 0.36f),
           0x3D7F, r > 16 ? 2 : 1);
    }
  } else if (icon == "snow") {
    for (int i = -1; i <= 1; i++) {
      const int x = cx + static_cast<int>(i * r * 0.40f);
      const int y = top + static_cast<int>(r * 0.20f) + (i & 1 ? static_cast<int>(r * 0.12f) : 0);
      circle(b, w, h, x, y, std::max(1, static_cast<int>(r * 0.09f)), 0xFFFF);
    }
  } else if (icon == "storm") {
    const int bx = cx, by = top;
    line(b, w, h, bx, by, bx - static_cast<int>(r * 0.16f), by + static_cast<int>(r * 0.28f),
         0xFE40, r > 16 ? 2 : 1);
    line(b, w, h, bx - static_cast<int>(r * 0.16f), by + static_cast<int>(r * 0.28f),
         bx + static_cast<int>(r * 0.12f), by + static_cast<int>(r * 0.28f), 0xFE40, r > 16 ? 2 : 1);
    line(b, w, h, bx + static_cast<int>(r * 0.12f), by + static_cast<int>(r * 0.28f),
         bx - static_cast<int>(r * 0.06f), by + static_cast<int>(r * 0.58f), 0xFE40, r > 16 ? 2 : 1);
  }
}

}  // namespace panel_wx
