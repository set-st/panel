#pragma once
// Web endpoints for the panel editor (config/panel/configurator.js):
//
//   GET /api/map.bin  the big raster and the hromada table, so the editor can
//                     draw the same map and turn a click into a hromada name.
//   GET /api/alerts   current levels + feed status as JSON.
//
// The map is ~230 KB, so it streams straight out of flash through a small
// buffer instead of being built in RAM. The handler is registered from the main
// loop (the web server exists by then), like the screenshot handler.
//
// The simulator has no web server: USE_WEBSERVER is absent there and web_poll()
// becomes a no-op.

#include <algorithm>
#include <cstring>
#include <string>

#include "panel_map.h"

#ifdef USE_WEBSERVER

#include "favicon_data.h"
#include "esphome/components/web_server_base/web_server_base.h"

namespace panel_map {
namespace web {

// Layout (little-endian):
//   char magic[4] "PMAP", uint16 version, uint16 w, uint16 h, uint32 rle_len,
//   uint16 oblasts, uint16 raions, uint16 hromadas
//   uint32 rows[h]
//   oblast codes ("UA-05") each followed by "\0"
//   hromadas: uint8 oblast, uint8 raion, name "\0"
//   uint8 rle[rle_len]
constexpr uint16_t kVersion = 1;

inline void put_u16(uint8_t *p, uint16_t v) {
  p[0] = v & 0xFF;
  p[1] = v >> 8;
}

inline void put_u32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = (v >> (8 * i)) & 0xFF;
}

class Handler : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest *request) const override {
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    if (request->method() == HTTP_GET)
      return request->url_to(buf) == "/api/map.bin" || request->url_to(buf) == "/api/alerts" ||
             request->url_to(buf) == "/favicon.ico" || request->url_to(buf) == "/favicon.png";
    if (request->method() == HTTP_POST) return request->url_to(buf) == "/api/map/refresh";
    return false;
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    if (request->method() == HTTP_POST) {
      // the editor asks for an immediate fetch after the source was changed
      request_refresh();
      request->send(200, "application/json", "{\"ok\":true}");
      return;
    }
    if (request->url_to(buf) == "/api/alerts") {
      send_alerts(request);
    } else if (request->url_to(buf) == "/favicon.ico" || request->url_to(buf) == "/favicon.png") {
      send_favicon(request);
    } else {
      send_map(request);
    }
  }

 protected:
  static void send_favicon(AsyncWebServerRequest *request) {
    httpd_req_t *req = *request;
    httpd_resp_set_type(req, "image/x-icon");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    httpd_resp_send(req, reinterpret_cast<const char *>(kPanelFaviconIco),
                    static_cast<ssize_t>(kPanelFaviconIcoLen));
  }

  static void send_alerts(AsyncWebServerRequest *request) {
    httpd_req_t *req = *request;
    std::string body = summary_json();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, body.c_str(), body.size());
  }

  static void send_map(AsyncWebServerRequest *request) {
    httpd_req_t *req = *request;
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");

    // ~3600 hromada names would mean one TCP chunk each: buffer 512 bytes.
    char chunk[512];
    size_t used = 0;
    auto flush = [&]() -> esp_err_t {
      if (used == 0) return ESP_OK;
      esp_err_t err = httpd_resp_send_chunk(req, chunk, used);
      used = 0;
      return err;
    };
    auto push = [&](const void *data, size_t len) -> esp_err_t {
      const char *p = static_cast<const char *>(data);
      while (len > 0) {
        size_t take = std::min(len, sizeof(chunk) - used);
        memcpy(chunk + used, p, take);
        used += take;
        p += take;
        len -= take;
        if (used == sizeof(chunk)) {
          esp_err_t err = flush();
          if (err != ESP_OK) return err;
        }
      }
      return ESP_OK;
    };

    uint8_t header[20];
    memcpy(header, "PMAP", 4);
    put_u16(header + 4, kVersion);
    put_u16(header + 6, MAP_B_W);
    put_u16(header + 8, MAP_B_H);
    put_u32(header + 10, MAP_B_RLE_LEN);
    put_u16(header + 14, MAP_OBLASTS);
    put_u16(header + 16, MAP_RAION_ROWS);
    put_u16(header + 18, MAP_HROMADAS);
    esp_err_t err = push(header, sizeof(header));
    if (err == ESP_OK) err = push(MAP_B_ROW, sizeof(MAP_B_ROW));
    for (int i = 0; i < MAP_OBLASTS && err == ESP_OK; i++) {
      err = push(MAP_OBLAST_CODES[i], strlen(MAP_OBLAST_CODES[i]));
      if (err == ESP_OK) err = push("\0", 1);
    }
    for (int i = 0; i < MAP_HROMADAS && err == ESP_OK; i++) {
      uint8_t row[2] = {MAP_HROMADA[i].oblast, MAP_HROMADA[i].raion};
      err = push(row, sizeof(row));
      if (err == ESP_OK) err = push(MAP_HROMADA[i].name, strlen(MAP_HROMADA[i].name));
      if (err == ESP_OK) err = push("\0", 1);
    }
    if (err == ESP_OK) err = push(MAP_B_RLE, MAP_B_RLE_LEN);
    if (err == ESP_OK) err = flush();
    if (err == ESP_OK) httpd_resp_send_chunk(req, nullptr, 0);
    ESP_LOGD(TAG, "Sent map.bin (%s)", err == ESP_OK ? "ok" : esp_err_to_name(err));
  }
};

inline bool g_installed = false;

// Called from the main loop: the web server is ready after setup().
inline void poll() {
  if (g_installed) return;
  if (esphome::web_server_base::global_web_server_base == nullptr) return;
  esphome::web_server_base::global_web_server_base->add_handler(new Handler());  // NOLINT
  g_installed = true;
  ESP_LOGI(TAG, "Map endpoints: /api/map.bin, /api/alerts, /favicon.ico");
}

}  // namespace web

inline void web_poll() { web::poll(); }

}  // namespace panel_map

#else  // no web server (simulator)

namespace panel_map {
inline void web_poll() {}
}  // namespace panel_map

#endif  // USE_WEBSERVER
