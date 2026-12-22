#pragma once
// GET /screenshot.bmp — full-resolution 16-bit BMP read directly from the RGB
// panel framebuffer (active screen + LVGL top layer are already composed in it).
// GET /api/screen — half-resolution RLE RGB565 frames for the live preview in
// the web editor: (uint16 count, uint16 RGB565) pairs, little endian.
//
// Reading the panel framebuffer directly (instead of lv_snapshot_take) avoids
// allocating/rendering/copying a full 1.2 MB PSRAM frame and competing with the
// RGB LCD scanout, which used to make the screen shake while a screenshot was
// taken. The live preview samples every second pixel/row (512x300) and yields
// between row groups, keeping PSRAM bandwidth low; the RLE output buffer (1 KB)
// lives in PSRAM and is streamed to the client.

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esphome/components/rpi_dpi_rgb/rpi_dpi_rgb.h"
#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <esp_heap_caps.h>

namespace screenshot {

static const char *const TAG = "screenshot";

constexpr size_t RLE_OUT_PAIRS = 256;
constexpr uint32_t RLE_STEP = 2;
constexpr uint32_t BMP_CHUNK_ROWS = 2;  // 4 KB at 1024 px: small PSRAM bursts keep RGB scanout happy
inline uint16_t *g_rle_buf = nullptr;
inline uint8_t *g_bmp_buf = nullptr;
inline bool g_installed = false;

inline uint16_t swap16(uint16_t v) { return static_cast<uint16_t>((v >> 8) | (v << 8)); }

inline const uint8_t *framebuffer(uint16_t &width, uint16_t &height) {
  auto *disp = esphome::rpi_dpi_rgb::global_rpi_dpi_rgb;
  if (disp == nullptr) return nullptr;
  return disp->get_framebuffer(width, height);
}

inline void put_le(uint8_t *p, uint32_t v, int n) {
  for (int i = 0; i < n; i++) p[i] = (v >> (8 * i)) & 0xFF;
}

inline esp_err_t send_screen_rle(httpd_req_t *req, const uint8_t *pixels, uint32_t fw, uint32_t fh) {
  if (g_rle_buf == nullptr) return ESP_ERR_NO_MEM;
  const uint32_t ow = fw / RLE_STEP, oh = fh / RLE_STEP;
  char owbuf[16], ohbuf[16], fwbuf[16], fhbuf[16];
  snprintf(owbuf, sizeof(owbuf), "%u", static_cast<unsigned>(ow));
  snprintf(ohbuf, sizeof(ohbuf), "%u", static_cast<unsigned>(oh));
  snprintf(fwbuf, sizeof(fwbuf), "%u", static_cast<unsigned>(fw));
  snprintf(fhbuf, sizeof(fhbuf), "%u", static_cast<unsigned>(fh));
  httpd_resp_set_type(req, "application/octet-stream");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "X-Width", owbuf);
  httpd_resp_set_hdr(req, "X-Height", ohbuf);
  httpd_resp_set_hdr(req, "X-Screen-Width", fwbuf);
  httpd_resp_set_hdr(req, "X-Screen-Height", fhbuf);

  uint16_t *out = g_rle_buf;
  size_t out_pairs = 0;
  auto flush = [&]() -> esp_err_t {
    if (out_pairs == 0) return ESP_OK;
    esp_err_t err = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(out),
                                          out_pairs * 2 * sizeof(uint16_t));
    out_pairs = 0;
    return err;
  };

  uint32_t run = 0;
  uint16_t color = 0;
  bool have = false;
  esp_err_t err = ESP_OK;
  for (uint32_t y = 0; y < oh && err == ESP_OK; y++) {
    const auto *row = reinterpret_cast<const uint16_t *>(pixels + static_cast<size_t>(y * RLE_STEP) * fw * 2);
    for (uint32_t x = 0; x < ow && err == ESP_OK; x++) {
      const uint16_t v = swap16(row[x * RLE_STEP]);  // panel framebuffer stores RGB565 big-endian
      if (!have) {
        have = true;
        color = v;
        run = 1;
      } else if (v == color && run < 65535) {
        run++;
      } else {
        out[out_pairs * 2] = static_cast<uint16_t>(run);
        out[out_pairs * 2 + 1] = color;
        out_pairs++;
        if (out_pairs >= RLE_OUT_PAIRS) err = flush();
        color = v;
        run = 1;
      }
    }
    vTaskDelay(1);  // one sampled row per tick: ~2 KB PSRAM read, well under the RGB FIFO budget
  }
  if (err == ESP_OK && have) {
    out[out_pairs * 2] = static_cast<uint16_t>(run);
    out[out_pairs * 2 + 1] = color;
    out_pairs++;
    err = flush();
  }
  if (err == ESP_OK) err = httpd_resp_send_chunk(req, nullptr, 0);
  return err;
}

inline esp_err_t send_screen_bmp(httpd_req_t *req, const uint8_t *pixels, uint32_t w, uint32_t h) {
  if (g_bmp_buf == nullptr) return ESP_ERR_NO_MEM;
  const uint32_t row = w * 2;
  const uint32_t pad = (4 - row % 4) % 4, offset = 14 + 40 + 12;
  const uint32_t size = offset + (row + pad) * h;
  uint8_t hdr[offset] = {'B', 'M'};
  put_le(hdr + 2, size, 4);
  put_le(hdr + 10, offset, 4);
  put_le(hdr + 14, 40, 4);                  // BITMAPINFOHEADER
  put_le(hdr + 18, w, 4);
  put_le(hdr + 22, static_cast<uint32_t>(-static_cast<int32_t>(h)), 4);  // top-down
  put_le(hdr + 26, 1, 2);                   // planes
  put_le(hdr + 28, 16, 2);                  // bpp
  put_le(hdr + 30, 3, 4);                   // BI_BITFIELDS
  put_le(hdr + 34, (row + pad) * h, 4);
  put_le(hdr + 54, 0xF800, 4);              // R mask
  put_le(hdr + 58, 0x07E0, 4);              // G mask
  put_le(hdr + 62, 0x001F, 4);              // B mask

  httpd_resp_set_type(req, "image/bmp");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t err = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(hdr), offset);
  const uint32_t max_chunk_bytes = BMP_CHUNK_ROWS * row + pad * BMP_CHUNK_ROWS;
  (void) max_chunk_bytes;
  static const char zeros[4] = {};
  for (uint32_t y = 0; y < h && err == ESP_OK; y += BMP_CHUNK_ROWS) {
    const uint32_t n = std::min(BMP_CHUNK_ROWS, h - y);
    uint8_t *dst = g_bmp_buf;
    for (uint32_t i = 0; i < n; i++) {
      const auto *src = reinterpret_cast<const uint16_t *>(pixels + static_cast<size_t>(y + i) * row);
      auto *out = reinterpret_cast<uint16_t *>(dst + i * (row + pad));
      for (uint32_t x = 0; x < w; x++) out[x] = swap16(src[x]);  // BMP wants little-endian RGB565
      if (pad) memset(dst + i * (row + pad) + row, 0, pad);
    }
    err = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(dst), n * (row + pad));
    if (err == ESP_OK) vTaskDelay(1);  // 1-2 rows per tick: no PSRAM flood during RGB scanout
  }
  if (err == ESP_OK) httpd_resp_send_chunk(req, nullptr, 0);
  return err;
}

class Handler : public AsyncWebHandler {
 public:
  explicit Handler(bool rle) : rle_(rle) {}

  bool canHandle(AsyncWebServerRequest *request) const override {
    if (request->method() != HTTP_GET) return false;
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    return request->url_to(buf) == (rle_ ? "/api/screen" : "/screenshot.bmp");
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    httpd_req_t *req = *request;
    uint16_t w = 0, h = 0;
    const uint8_t *pixels = framebuffer(w, h);
    if (pixels == nullptr || w == 0 || h == 0) {
      request->send(503, "text/plain", "Framebuffer unavailable");
      return;
    }
    if (rle_) {
      const esp_err_t err = send_screen_rle(req, pixels, w, h);
      ESP_LOGD(TAG, "Sent %ux%u live screen RLE (%s)", (unsigned) (w / RLE_STEP), (unsigned) (h / RLE_STEP),
               err == ESP_OK ? "ok" : esp_err_to_name(err));
    } else {
      const esp_err_t err = send_screen_bmp(req, pixels, w, h);
      ESP_LOGD(TAG, "Sent %ux%u screenshot BMP (%s)", (unsigned) w, (unsigned) h,
               err == ESP_OK ? "ok" : esp_err_to_name(err));
    }
  }

 private:
  bool rle_;
};

inline void install() {
  if (g_installed) return;
  if (esphome::web_server_base::global_web_server_base == nullptr) return;
  g_rle_buf = static_cast<uint16_t *>(
      heap_caps_malloc(RLE_OUT_PAIRS * 2 * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
  if (g_rle_buf == nullptr) {
    g_rle_buf = static_cast<uint16_t *>(
        heap_caps_malloc(RLE_OUT_PAIRS * 2 * sizeof(uint16_t), MALLOC_CAP_8BIT));
  }
  g_bmp_buf = static_cast<uint8_t *>(
      heap_caps_malloc(BMP_CHUNK_ROWS * (1024 * 2 + 4), MALLOC_CAP_SPIRAM));
  if (g_bmp_buf == nullptr) {
    g_bmp_buf = static_cast<uint8_t *>(
        heap_caps_malloc(BMP_CHUNK_ROWS * (1024 * 2 + 4), MALLOC_CAP_8BIT));
  }
  if (g_rle_buf == nullptr || g_bmp_buf == nullptr) ESP_LOGW(TAG, "No memory for screenshot buffers");
  esphome::web_server_base::global_web_server_base->add_handler(new Handler(false));  // NOLINT
  esphome::web_server_base::global_web_server_base->add_handler(new Handler(true));   // NOLINT
  g_installed = true;
  ESP_LOGI(TAG, "Screenshot available at /screenshot.bmp, live RLE at /api/screen (direct RGB framebuffer)");
}

inline void poll() {
  install();
}

}  // namespace screenshot
