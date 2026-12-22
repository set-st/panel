#pragma once
// Custom RGB565 canvas for the wall panel (replaces LVGL on the device).
// Everything is drawn into a PSRAM frame and flushed to the RGB panel's
// big-endian framebuffer; the web editor screenshots keep working unchanged.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esphome/components/rpi_dpi_rgb/rpi_dpi_rgb.h"
#include "fonts_aa.h"

namespace canvas {

constexpr int W = 1024;
constexpr int H = 600;
constexpr int TOP_H = 50;
constexpr int NAV_H = 50;
constexpr int CONTENT_Y = TOP_H;
constexpr int CONTENT_H = H - TOP_H - NAV_H;

constexpr uint16_t rgb565(uint32_t c) {
  return static_cast<uint16_t>((((c >> 19) & 0x1F) << 11) | (((c >> 10) & 0x3F) << 5) | ((c >> 3) & 0x1F));
}

// Palette from the Prospector admin (dark warm theme) + semantic alert colours.
namespace theme {
constexpr uint32_t BG_HEX = 0x171717;
constexpr uint32_t CARD_HEX = 0x222221;
constexpr uint32_t CARD2_HEX = 0x292927;
constexpr uint32_t BORDER_HEX = 0x373632;
constexpr uint32_t BRD2_HEX = 0x302F2B;
constexpr uint32_t FG_HEX = 0xF3F1EC;
constexpr uint32_t DIM_HEX = 0xA6A198;
constexpr uint32_t ACC_HEX = 0xF5A568;
constexpr uint32_t ONACC_HEX = 0x23170E;
constexpr uint32_t OK_HEX = 0x8FBF72;
constexpr uint32_t ERR_HEX = 0xFF9D90;
constexpr uint32_t WARN_HEX = 0xFFB65C;
constexpr uint32_t TRK_HEX = 0x514E47;
constexpr uint16_t BG = rgb565(BG_HEX);
constexpr uint16_t CARD = rgb565(CARD_HEX);
constexpr uint16_t CARD2 = rgb565(CARD2_HEX);
constexpr uint16_t BORDER = rgb565(BORDER_HEX);
constexpr uint16_t BRD2 = rgb565(BRD2_HEX);
constexpr uint16_t FG = rgb565(FG_HEX);
constexpr uint16_t DIM = rgb565(DIM_HEX);
constexpr uint16_t ACC = rgb565(ACC_HEX);
constexpr uint16_t ONACC = rgb565(ONACC_HEX);
constexpr uint16_t OK = rgb565(OK_HEX);
constexpr uint16_t ERR = rgb565(ERR_HEX);
constexpr uint16_t WARN = rgb565(WARN_HEX);
constexpr uint16_t TRK = rgb565(TRK_HEX);
constexpr uint16_t BLACK = rgb565(0x000000);
constexpr uint16_t WHITE = rgb565(0xFFFFFF);
constexpr uint16_t RED = rgb565(0xFF5A4F);
constexpr uint16_t GREEN = rgb565(0x7FD36B);
constexpr uint16_t YELLOW = rgb565(0xFFC24D);
constexpr int RADIUS = 12;
}  // namespace theme

inline uint16_t swap16(uint16_t v) { return static_cast<uint16_t>((v >> 8) | (v << 8)); }

inline uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a) {
  if (a >= 15) return fg;
  if (a == 0) return bg;
  const uint16_t ia = 15 - a;
  const uint16_t r = (((fg >> 11) & 0x1F) * a + ((bg >> 11) & 0x1F) * ia) / 15;
  const uint16_t g = (((fg >> 5) & 0x3F) * a + ((bg >> 5) & 0x3F) * ia) / 15;
  const uint16_t b = ((fg & 0x1F) * a + (bg & 0x1F) * ia) / 15;
  return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

inline int clamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

inline uint32_t utf8_next(const char *&p) {
  uint8_t c = static_cast<uint8_t>(*p);
  if (!c) return 0;
  p++;
  if (c < 0x80) return c;
  int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : 1;
  uint32_t cp = c & (0x3F >> extra);
  while (extra-- && (*p & 0xC0) == 0x80) cp = (cp << 6) | (*p++ & 0x3F);
  return cp;
}

inline const AAGlyph *glyph(const AAFont &f, uint32_t cp) {
  int lo = 0, hi = f.count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    const uint32_t c = f.glyphs[mid].cp;
    if (c == cp) return &f.glyphs[mid];
    if (c < cp) lo = mid + 1;
    else hi = mid - 1;
  }
  return nullptr;
}

inline int text_width(const AAFont &f, const char *s) {
  int w = 0;
  while (uint32_t cp = utf8_next(s)) {
    const AAGlyph *g = glyph(f, cp);
    w += g ? g->adv : std::max(1, f.lineHeight / 3);
  }
  return w;
}
inline int text_width(const AAFont &f, const std::string &s) { return text_width(f, s.c_str()); }

// Last UTF-8 boundary at or before n bytes.
inline size_t utf8_floor(const std::string &s, size_t n) {
  if (n >= s.size()) return s.size();
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
  return n;
}

inline std::string ellipsize(const AAFont &f, const std::string &s, int max_w) {
  if (max_w <= 0) return "";
  if (text_width(f, s) <= max_w) return s;
  static const char *dots = "…";
  const int dw = text_width(f, dots);
  if (dw >= max_w) return s.substr(0, utf8_floor(s, 1));
  std::string out;
  const char *p = s.c_str();
  while (uint32_t cp = utf8_next(p)) {
    const AAGlyph *g = glyph(f, cp);
    const int adv = g ? g->adv : std::max(1, f.lineHeight / 3);
    if (text_width(f, out) + adv + dw > max_w) break;
    const char *q = p;
    // p already advanced; recover the bytes for this codepoint via temp encode
    (void)q;
    // encode cp back to UTF-8
    char buf[5] = {};
    if (cp < 0x80) {
      buf[0] = static_cast<char>(cp);
    } else if (cp < 0x800) {
      buf[0] = static_cast<char>(0xC0 | (cp >> 6));
      buf[1] = static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      buf[0] = static_cast<char>(0xE0 | (cp >> 12));
      buf[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      buf[2] = static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      buf[0] = static_cast<char>(0xF0 | (cp >> 18));
      buf[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      buf[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      buf[3] = static_cast<char>(0x80 | (cp & 0x3F));
    }
    out += buf;
  }
  return out + dots;
}

struct DrawRect {
  int x = 0, y = 0, w = 0, h = 0;
};

struct Canvas {
  uint16_t *buf = nullptr;
  int w = W, h = H;
  int clip_x0 = 0, clip_y0 = 0, clip_x1 = W, clip_y1 = H;

  void set_clip(int x, int y, int rw, int rh) {
    clip_x0 = clamp(x, 0, w);
    clip_y0 = clamp(y, 0, h);
    clip_x1 = clamp(x + rw, 0, w);
    clip_y1 = clamp(y + rh, 0, h);
  }
  void reset_clip() { clip_x0 = 0; clip_y0 = 0; clip_x1 = w; clip_y1 = h; }

  // Pace PSRAM writes: at most 4096 pixels (8 KB) per 1 ms, otherwise the
  // RGB LCD FIFO can underrun and the panel loses sync. apply to all bulk
  // drawing operations (clear/rect/blit/text); tiny primitives are negligible.
  bool back_synced_ = false;
  static constexpr int PACE_PIXELS = 4096;
  int pace_left_ = PACE_PIXELS;
  void reset_pace() { pace_left_ = PACE_PIXELS; }
  inline void pace(int pixels) {
    pace_left_ -= pixels;
    if (pace_left_ <= 0) {
      esphome::App.feed_wdt();
      vTaskDelay(1);
      pace_left_ = PACE_PIXELS;
    }
  }

  bool ensure() {
    if (buf != nullptr) return true;
    buf = static_cast<uint16_t *>(heap_caps_malloc(static_cast<size_t>(W) * H * 2, MALLOC_CAP_SPIRAM));
    if (buf == nullptr) {
      ESP_LOGE("panel_canvas", "no PSRAM for the canvas");
      return false;
    }
    return true;
  }

  inline void pixel(int x, int y, uint16_t c) {
    if (buf != nullptr && x >= clip_x0 && x < clip_x1 && y >= clip_y0 && y < clip_y1) buf[y * w + x] = c;
  }

  void clear(uint16_t c) {
    if (buf == nullptr) return;
    for (int y = 0; y < h; y++) {
      uint16_t *row = buf + y * w;
      for (int x = 0; x < w; x++) row[x] = c;
      pace(w);
    }
  }

  void rect(int x, int y, int rw, int rh, uint16_t c) {
    if (buf == nullptr || rw <= 0 || rh <= 0) return;
    int x0 = clamp(x, clip_x0, clip_x1), y0 = clamp(y, clip_y0, clip_y1);
    int x1 = clamp(x + rw, clip_x0, clip_x1), y1 = clamp(y + rh, clip_y0, clip_y1);
    for (int yy = y0; yy < y1; yy++) {
      uint16_t *p = buf + yy * w + x0;
      for (int xx = x0; xx < x1; xx++) *p++ = c;
      pace(x1 - x0);
    }
  }

  void fill_round_rect(int x, int y, int rw, int rh, int r, uint16_t c) {
    if (buf == nullptr || rw <= 0 || rh <= 0) return;
    if (r <= 0) {
      rect(x, y, rw, rh, c);
      return;
    }
    r = std::min(r, std::min(rw, rh) / 2);
    for (int yy = 0; yy < rh; yy++) {
      int py = y + yy;
      if (py < clip_y0 || py >= clip_y1) continue;
      int inset = 0;
      if (yy < r) {
        const int dy = r - yy;
        inset = r - static_cast<int>(sqrtf(static_cast<float>(r * r - dy * dy)));
      } else if (yy >= rh - r) {
        const int dy = yy - (rh - r - 1);
        inset = r - static_cast<int>(sqrtf(static_cast<float>(r * r - dy * dy)));
      }
      int x0 = clamp(x + inset, clip_x0, clip_x1), x1 = clamp(x + rw - inset, clip_x0, clip_x1);
      uint16_t *p = buf + py * w + x0;
      for (int xx = x0; xx < x1; xx++) *p++ = c;
      pace(x1 - x0);
    }
  }

  // Rounded rectangle with a border (drawn inside the outer bounds).
  void card(int x, int y, int rw, int rh, int r, uint16_t bg, uint16_t border, int bw = 1) {
    if (bw > 0 && border != 0) {
      fill_round_rect(x, y, rw, rh, r, border);
      fill_round_rect(x + bw, y + bw, rw - 2 * bw, rh - 2 * bw, std::max(0, r - bw), bg);
    } else {
      fill_round_rect(x, y, rw, rh, r, bg);
    }
  }

  void line(int x0, int y0, int x1, int y1, uint16_t c, int thick = 1) {
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    const int t = std::max(0, thick / 2);
    while (true) {
      for (int oy = -t; oy <= t; oy++)
        for (int ox = -t; ox <= t; ox++) pixel(x0 + ox, y0 + oy, c);
      if (x0 == x1 && y0 == y1) break;
      const int e2 = 2 * err;
      if (e2 >= dy) { err += dy; x0 += sx; }
      if (e2 <= dx) { err += dx; y0 += sy; }
    }
  }

  void circle(int cx, int cy, int r, uint16_t c) {
    for (int y = -r; y <= r; y++) {
      const int dx = static_cast<int>(sqrtf(static_cast<float>(r * r - y * y)));
      for (int x = -dx; x <= dx; x++) pixel(cx + x, cy + y, c);
      pace(2 * dx + 1);
    }
  }

  void blit(const uint16_t *src, int sw, int sh, int dx, int dy) {
    if (buf == nullptr || src == nullptr) return;
    for (int y = 0; y < sh; y++) {
      const int py = dy + y;
      if (py < clip_y0 || py >= clip_y1) continue;
      int x0 = std::max(0, -dx), x1 = std::min(sw, w - dx);
      const int cx0 = std::max(x0, clip_x0 - dx), cx1 = std::min(x1, clip_x1 - dx);
      if (cx0 >= cx1) continue;
      memcpy(buf + py * w + dx + cx0, src + y * sw + cx0, static_cast<size_t>(cx1 - cx0) * 2);
      pace(cx1 - cx0);
    }
  }

  // Draw text with its baseline at y. align: 0 left, 1 center, 2 right.
  int text(int x, int y, const AAFont &f, uint16_t color, const char *s, int align = 0) {
    if (buf == nullptr || s == nullptr) return x;
    if (align != 0) {
      const int tw = text_width(f, s);
      x -= (align == 1) ? tw / 2 : tw;
    }
    const int start = x;
    while (uint32_t cp = utf8_next(s)) {
      const AAGlyph *g = glyph(f, cp);
      if (g == nullptr) {
        x += std::max(1, f.lineHeight / 3);
        continue;
      }
      const uint8_t *bits = f.bits + g->off;
      for (int j = 0; j < g->h; j++) {
        const int py = y + g->yo + j;
        if (py < clip_y0 || py >= clip_y1) continue;
        for (int i = 0; i < g->w; i++) {
          const int px = x + g->xo + i;
          if (px < clip_x0 || px >= clip_x1) continue;
          const int idx = j * g->w + i;
          const uint8_t a = (idx & 1) ? (bits[idx >> 1] & 0x0F) : (bits[idx >> 1] >> 4);
          if (a) buf[py * w + px] = blend565(color, buf[py * w + px], a);
        }
      }
      x += g->adv;
      pace(std::max(1, (g->w * g->h) / 4));
    }
    return x;
  }
  int text(int x, int y, const AAFont &f, uint16_t color, const std::string &s, int align = 0) {
    return text(x, y, f, color, s.c_str(), align);
  }

  // Draw text with the top of its line box at y_top. align as above.
  int text_top(int x, int y_top, const AAFont &f, uint16_t color, const char *s, int align = 0) {
    return text(x, y_top + f.ascent, f, color, s, align);
  }
  int text_top(int x, int y_top, const AAFont &f, uint16_t color, const std::string &s, int align = 0) {
    return text_top(x, y_top, f, color, s.c_str(), align);
  }

  // Wraps text at spaces/newlines/width and draws it. Returns the height used.
  int text_wrapped(int x, int y, int max_w, int line_h, const AAFont &f, uint16_t color, const std::string &text,
                   int align = 0, int max_lines = 0) {
    if (buf == nullptr || text.empty()) return 0;
    int lines = 0;
    int y0 = y;
    const char *p = text.c_str();
    while (*p && (max_lines <= 0 || lines < max_lines)) {
      // one explicit line
      const char *eol = strchr(p, '\n');
      std::string line = eol ? std::string(p, eol - p) : std::string(p);
      p = eol ? eol + 1 : p + strlen(p);
      if (line.empty()) {
        y += line_h;
        lines++;
        continue;
      }
      // wrap by words
      size_t start = 0;
      while (start < line.size() && (max_lines <= 0 || lines < max_lines)) {
        size_t end = line.size();
        if (text_width(f, line.substr(start)) > max_w) {
          // find the farthest split <= max_w (prefer space)
          size_t fit = utf8_floor(line, start + 1);
          size_t last_space = std::string::npos;
          const char *q = line.c_str() + start;
          size_t pos = start;
          while (pos < line.size()) {
            const char *q0 = line.c_str() + pos;
            const char *q1 = q0;
            uint32_t cp = utf8_next(q1);
            if (!cp) break;
            pos = static_cast<size_t>(q1 - line.c_str());
            if (text_width(f, line.substr(start, pos - start)) > max_w) break;
            fit = pos;
            if (cp == ' ') last_space = pos;
          }
          if (fit <= start) fit = utf8_floor(line, start + 1);
          end = fit;
          if (last_space != std::string::npos && last_space > start && last_space <= fit) end = last_space;
          (void)q;
        }
        std::string part = line.substr(start, end - start);
        while (!part.empty() && part.back() == ' ') part.pop_back();
        this->text(x, y + f.ascent, f, color, part, align);
        y += line_h;
        lines++;
        start = end;
        while (start < line.size() && line[start] == ' ') start++;
      }
    }
    return y - y0;
  }

  // Copy dirty rectangles (or the whole frame) into the hidden back buffer,
  // flip atomically at VSync, then mirror the same rectangles into the now
  // hidden old front buffer so both hardware framebuffers stay identical.
  // Returns false if the update was not displayed (cancelled/failed); in that
  // case the caller renders again. `full_update` forces a full sync.
  bool flush(const DrawRect *rects, int n, bool full_update, const volatile bool *cancel = nullptr, bool skip_mirror = false) {
    if (buf == nullptr) return false;
    auto *disp = esphome::rpi_dpi_rgb::global_rpi_dpi_rgb;
    if (disp == nullptr) return false;
    uint16_t fw = 0, fh = 0;
    const int front_idx = disp->active_fb_index();
    uint8_t *front8 = disp->get_framebuffer_slot(front_idx, fw, fh);
    uint8_t *back8 = disp->get_framebuffer_slot(1 - front_idx, fw, fh);
    if (front8 == nullptr || back8 == nullptr) return false;
    const int cw = std::min(w, static_cast<int>(fw)), ch = std::min(h, static_cast<int>(fh));
    const bool sync_full = full_update || !back_synced_;
    constexpr int COPY_PIXELS = 4096;  // 8 KB per 1 ms

    auto copy_rect = [&](uint16_t *dst_fb, int rx, int ry, int rw, int rh, int &budget, bool &aborted) {
      const int x0 = std::max(0, rx), y0 = std::max(0, ry);
      const int x1 = std::min(cw, rx + rw), y1 = std::min(ch, ry + rh);
      for (int y = y0; y < y1 && !aborted; y++) {
        const uint16_t *src = buf + y * w;
        uint16_t *dst = dst_fb + y * fw;
        int x = x0;
        while (x < x1) {
          const int cnt = std::min(x1 - x, budget);
          for (int i = 0; i < cnt; i++) dst[x + i] = swap16(src[x + i]);
          x += cnt;
          budget -= cnt;
          if (budget <= 0) {
            esphome::App.feed_wdt();
            vTaskDelay(1);
            budget = COPY_PIXELS;
            if (cancel != nullptr && *cancel) {
              aborted = true;
              break;
            }
          }
        }
      }
    };
    auto copy_all = [&](uint16_t *dst_fb, int &budget, bool &aborted) {
      if (sync_full) {
        copy_rect(dst_fb, 0, 0, cw, ch, budget, aborted);
      } else {
        for (int i = 0; i < n && !aborted; i++)
          copy_rect(dst_fb, rects[i].x, rects[i].y, rects[i].w, rects[i].h, budget, aborted);
      }
    };

    bool aborted = false;
    int budget = COPY_PIXELS;
    copy_all(reinterpret_cast<uint16_t *>(back8), budget, aborted);
    if (aborted || (cancel != nullptr && *cancel)) {
      back_synced_ = false;
      return false;
    }
    if (!disp->flip_to(1 - front_idx)) {
      back_synced_ = false;
      return false;
    }
    if (skip_mirror) {
      // Boot screen is static until the first page renders; avoid a hidden
      // full-frame PSRAM write after the flip. The first page update does a
      // full sync anyway.
      back_synced_ = false;
      return true;
    }
    // The old front buffer can still be scanned by DMA until the frame
    // boundary after flip_to(). Never write into it before the driver
    // signals on_frame_buf_complete (old front reusable), otherwise the frame
    // being scanned gets partial new pixels (visible tear/glitch during
    // redraw). If the signal times out, leave back_synced_=false and let the
    // next update do a full resync instead of corrupting a live buffer.
    if (!disp->wait_frame_complete(200)) {
      back_synced_ = false;
      return true;
    }
    if (cancel != nullptr && *cancel) {
      back_synced_ = false;
      return true;
    }
    // Screen now shows the new frame and the old front is idle; mirror the
    // same rectangles there so the next update can flip into it again.
    aborted = false;
    budget = COPY_PIXELS;
    copy_all(reinterpret_cast<uint16_t *>(front8), budget, aborted);
    back_synced_ = !aborted;
    return true;
  }
};

}  // namespace canvas
