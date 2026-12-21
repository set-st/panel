#pragma once
// airmon data for the panel's weather, outages and info cards (the same
// pages the Prospector display has). Talks to airmon over the LAN:
//   GET {url}/api/v1/weather/coords/{lat}/{lon}   home hromada (or chosen point)
//   GET {url}/api/v1/regions/{region}/groups/{group}   outage schedule
//
// Settings come from the "Panel Airmon" text entity (JSON):
//   {"url":"http://<airmon>:8099","key":"","region":"kyiv-region",
//    "group":"GPV1.1","weather":900,"outages":300,"wlat":50.45,"wlon":30.52}
// weather and outages are intervals in seconds. "key" is sent as X-Api-Key.
// wlat/wlon (optional) select a weather point from airmon's cached points;
// when absent the home hromada coordinates from the map are used.
// Empty url = no fetching; the cards then say that nothing is configured.
//
// Bodies are read into PSRAM (internal RAM is tight, see CLAUDE.md) and only
// the fields the cards show are kept.

#include <cmath>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include <ArduinoJson.h>

#include "esphome/components/http_request/http_request.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include "panel_map.h"

namespace panel_airmon {

static const char *const TAG = "panel_airmon";

// Outage slot states, as drawn on the bar.
constexpr uint8_t ST_UNKNOWN = 0;
constexpr uint8_t ST_POWER = 1;   // "yes": the power is on
constexpr uint8_t ST_OUTAGE = 2;  // "no", "first", "second", "maybe": outage
constexpr int MAX_SLOTS = 48;     // 30-minute slots in a day
constexpr int FORECAST_DAYS = 3;

struct Config {
  std::string url;  // airmon base address, empty = off
  std::string key;
  std::string region = "kyiv-region";
  std::string group = "GPV1.1";
  uint32_t weather_ms = 900000;
  uint32_t outages_ms = 300000;
  float weather_lat = NAN;
  float weather_lon = NAN;
};

struct Day {
  std::string label, icon, text;
  float tmax = NAN, tmin = NAN;
  int pop = -1;
};

struct Weather {
  bool valid = false;
  uint32_t fetched_ms = 0;
  int http = 0;
  float temp = NAN, feels = NAN, wind = NAN;
  int humidity = -1;
  std::string text, icon;
  bool is_day = true;
  Day days[FORECAST_DAYS];
  int ndays = 0;
};

struct Outages {
  bool valid = false;
  uint32_t fetched_ms = 0;
  int http = 0;
  int slot_minutes = 30;
  std::string date, region, group;
  uint8_t today[MAX_SLOTS] = {};
  int today_n = 0;
  uint8_t tomorrow[MAX_SLOTS] = {};
  int tomorrow_n = 0;  // 0 = tomorrow not published yet
  float outage_hours = 0;
  std::string next_start, next_end;  // "HH:MM"
  bool next_active = false;
};

inline Config &config() {
  static Config cfg;
  return cfg;
}
inline Weather g_weather;
inline Outages g_outages;
inline int g_rssi = 0;
inline bool g_has_rssi = false;
inline uint32_t g_revision = 0;  // bumped on every successful fetch of either kind
inline uint32_t g_last_fetch = 0;  // millis of the last request of either kind
inline uint32_t g_next_weather = 0, g_next_outages = 0;  // millis when the next request is due
constexpr uint32_t RETRY_MS = 60000;  // after a failure

inline bool configured() { return !config().url.empty(); }

inline uint32_t age_s(uint32_t fetched_ms) {
  return fetched_ms == 0 ? 0 : (esphome::millis() - fetched_ms) / 1000;
}

inline uint8_t status_code(const char *text) {
  if (!strcmp(text, "no") || !strcmp(text, "first") || !strcmp(text, "second") || !strcmp(text, "maybe"))
    return ST_OUTAGE;
  if (!strcmp(text, "yes")) return ST_POWER;
  return ST_UNKNOWN;
}

// HH:MM out of "2026-12-21T10:00:00+02:00".
inline std::string hhmm(const char *iso) {
  return strlen(iso) >= 16 ? std::string(iso + 11, 5) : std::string();
}

// Reads the whole body into a PSRAM buffer. The caller frees it with
// panel_map::pfree. Returns nullptr on any failure; g_http is kept for the UI.
inline char *download(const std::string &url, size_t *out_len, int *http_code) {
  *out_len = 0;
  *http_code = 0;
  if (panel_map::g_http_req == nullptr) return nullptr;
  std::vector<esphome::http_request::Header> headers;
  if (!config().key.empty()) headers.push_back({"X-Api-Key", config().key});
  std::shared_ptr<esphome::http_request::HttpContainer> c = panel_map::g_http_req->get(url, headers);
  if (c == nullptr) {
    *http_code = -1;
    return nullptr;
  }
  *http_code = c->status_code;
  if (c->status_code != esphome::http_request::HTTP_STATUS_OK || c->content_length == 0) {
    c->end();
    return nullptr;
  }
  const size_t len = c->content_length;
  auto *buf = static_cast<char *>(panel_map::pmalloc(len + 1));
  if (buf == nullptr) {
    c->end();
    ESP_LOGE(TAG, "no memory for %u bytes", (unsigned) len);
    return nullptr;
  }
  auto res = esphome::http_request::http_read_fully(c.get(), reinterpret_cast<uint8_t *>(buf), len, 4096, 20000);
  c->end();
  if (res.status != esphome::http_request::HttpReadStatus::OK) {
    panel_map::pfree(buf);
    return nullptr;
  }
  buf[len] = 0;
  *out_len = len;
  return buf;
}

inline bool fetch_weather() {
  const float lat = !std::isnan(config().weather_lat) ? config().weather_lat : panel_map::g_home_lat;
  const float lon = !std::isnan(config().weather_lon) ? config().weather_lon : panel_map::g_home_lon;
  if (std::isnan(lat) || std::isnan(lon)) {
    ESP_LOGW(TAG, "weather: no home coordinates yet");
    return false;
  }
  char url[160];
  snprintf(url, sizeof(url), "%s/api/v1/weather/coords/%.4f/%.4f", config().url.c_str(), lat, lon);
  size_t len = 0;
  int code = 0;
  char *buf = download(url, &len, &code);
  g_weather.http = code;
  if (buf == nullptr) {
    ESP_LOGW(TAG, "weather failed, HTTP %d", code);
    return false;
  }
  JsonDocument filter;
  filter["current"]["temp"] = true;
  filter["current"]["feels"] = true;
  filter["current"]["humidity"] = true;
  filter["current"]["wind"] = true;
  filter["current"]["text"] = true;
  filter["current"]["icon"] = true;
  filter["current"]["is_day"] = true;
  filter["daily"][0]["label"] = true;
  filter["daily"][0]["text"] = true;
  filter["daily"][0]["icon"] = true;
  filter["daily"][0]["tmax"] = true;
  filter["daily"][0]["tmin"] = true;
  filter["daily"][0]["pop"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, buf, len, DeserializationOption::Filter(filter));
  panel_map::pfree(buf);
  if (err) {
    ESP_LOGW(TAG, "weather JSON: %s", err.c_str());
    return false;
  }
  JsonObject cur = doc["current"];
  if (cur.isNull()) return false;
  Weather &w = g_weather;
  w.temp = cur["temp"] | NAN;
  w.feels = cur["feels"] | NAN;
  w.humidity = cur["humidity"] | -1;
  w.wind = cur["wind"] | NAN;
  w.text = cur["text"] | "";
  w.icon = cur["icon"] | "";
  w.is_day = cur["is_day"] | true;
  w.ndays = 0;
  JsonArray arr_d = doc["daily"];
  for (JsonObject d : arr_d) {
    if (w.ndays >= FORECAST_DAYS) break;
    Day &day = w.days[w.ndays++];
    day.label = d["label"] | "";
    day.text = d["text"] | "";
    day.icon = d["icon"] | "";
    day.tmax = d["tmax"] | NAN;
    day.tmin = d["tmin"] | NAN;
    day.pop = d["pop"] | -1;
  }
  w.valid = true;
  w.fetched_ms = esphome::millis();
  g_revision++;
  ESP_LOGI(TAG, "weather ok: %.1f C, %s", w.temp, w.text.c_str());
  return true;
}

inline bool fetch_outages() {
  char url[200];
  snprintf(url, sizeof(url), "%s/api/v1/regions/%s/groups/%s", config().url.c_str(), config().region.c_str(),
           config().group.c_str());
  size_t len = 0;
  int code = 0;
  char *buf = download(url, &len, &code);
  g_outages.http = code;
  if (buf == nullptr) {
    ESP_LOGW(TAG, "outages failed, HTTP %d", code);
    return false;
  }
  JsonDocument filter;
  filter["region"] = true;
  filter["group"] = true;
  filter["date"] = true;
  filter["slot_minutes"] = true;
  filter["outage_hours"] = true;
  filter["slots"][0]["status"] = true;
  filter["next"]["start"] = true;
  filter["next"]["end"] = true;
  filter["next"]["active"] = true;
  filter["tomorrow"]["slots"][0]["status"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, buf, len, DeserializationOption::Filter(filter));
  panel_map::pfree(buf);
  if (err) {
    ESP_LOGW(TAG, "outages JSON: %s", err.c_str());
    return false;
  }
  Outages &o = g_outages;
  o.slot_minutes = doc["slot_minutes"] | 30;
  if (o.slot_minutes <= 0) o.slot_minutes = 30;
  o.outage_hours = doc["outage_hours"] | 0.0f;
  o.date = doc["date"] | "";
  o.region = doc["region"] | "";
  o.group = doc["group"] | "";
  o.today_n = 0;
  JsonArray arr_today = doc["slots"];
  for (JsonObject s : arr_today) {
    if (o.today_n >= MAX_SLOTS) break;
    const char *st = s["status"] | "";
    o.today[o.today_n++] = status_code(st);
  }
  o.tomorrow_n = 0;
  JsonArray arr_tomorrow = doc["tomorrow"]["slots"];
  for (JsonObject s : arr_tomorrow) {
    if (o.tomorrow_n >= MAX_SLOTS) break;
    const char *st = s["status"] | "";
    o.tomorrow[o.tomorrow_n++] = status_code(st);
  }
  o.next_start = hhmm(doc["next"]["start"] | "");
  o.next_end = hhmm(doc["next"]["end"] | "");
  o.next_active = doc["next"]["active"] | false;
  if (o.today_n == 0) {
    ESP_LOGW(TAG, "outages: no slots");
    return false;
  }
  o.valid = true;
  o.fetched_ms = esphome::millis();
  g_revision++;
  ESP_LOGI(TAG, "outages ok: %d slots, %.1f h", o.today_n, o.outage_hours);
  return true;
}

// Ask the next tick to refresh both cards right away (airmon webhook).
inline void request_refresh() {
  g_next_weather = 0;
  g_next_outages = 0;
}

// One request per call at most, and never in the same second as the alert
// map (they share the HTTP component). A failure retries after RETRY_MS.
inline void tick() {
  if (config().url.empty() || panel_map::g_http_req == nullptr) return;
  const uint32_t now = esphome::millis();
  if (now - panel_map::g_last_try < 3000) return;  // the map just fetched
  if (now - g_last_fetch < 2000) return;           // something else just fetched
  if ((int32_t) (now - g_next_weather) >= 0) {
    g_last_fetch = now;
    g_next_weather = now + (fetch_weather() ? config().weather_ms : RETRY_MS);
    return;
  }
  if ((int32_t) (now - g_next_outages) >= 0) {
    g_last_fetch = now;
    g_next_outages = now + (fetch_outages() ? config().outages_ms : RETRY_MS);
  }
}

// "Panel Airmon" text entity.
inline bool apply_config(const std::string &json) {
  if (json.empty()) return false;
  JsonDocument doc;
  if (deserializeJson(doc, json)) {
    ESP_LOGW(TAG, "bad airmon settings JSON");
    return false;
  }
  Config &cfg = config();
  if (doc["url"].is<const char *>()) {
    cfg.url = doc["url"].as<const char *>();
    while (!cfg.url.empty() && cfg.url.back() == '/') cfg.url.pop_back();
  }
  if (doc["key"].is<const char *>()) cfg.key = doc["key"].as<const char *>();
  if (doc["region"].is<const char *>()) cfg.region = doc["region"].as<const char *>();
  if (doc["group"].is<const char *>()) cfg.group = doc["group"].as<const char *>();
  uint32_t w = doc["weather"] | 0, o = doc["outages"] | 0;
  if (w >= 60) cfg.weather_ms = w * 1000UL;
  if (o >= 60) cfg.outages_ms = o * 1000UL;
  if (doc["wlat"].is<float>() && doc["wlon"].is<float>()) {
    const float lat = doc["wlat"].as<float>(), lon = doc["wlon"].as<float>();
    if (lat >= -90.f && lat <= 90.f && lon >= -180.f && lon <= 180.f) {
      cfg.weather_lat = lat;
      cfg.weather_lon = lon;
    }
  } else {
    cfg.weather_lat = NAN;
    cfg.weather_lon = NAN;
  }
  // fetch again soon with the new address
  g_next_weather = 0;
  g_next_outages = 0;
  ESP_LOGI(TAG, "settings: %s %s/%s", cfg.url.c_str(), cfg.region.c_str(), cfg.group.c_str());
  return true;
}

// Called from the 1 s interval with the Wi-Fi signal (dBm), so the info card
// works without a direct dependency on the Wi-Fi component.
inline void set_rssi(float dbm, bool valid) {
  g_has_rssi = valid && !std::isnan(dbm);
  if (g_has_rssi) g_rssi = (int) dbm;
}

// Outage bar: today's slots on the top row, tomorrow's (if published) below,
// a white tick at the current slot. Colours: red outage, green power, grey no data.
constexpr uint16_t C_OUT = 0xE000;
constexpr uint16_t C_PWR = 0x04A0;
constexpr uint16_t C_UNK = 0x3186;
constexpr uint16_t C_BAR_BG = 0x0882;

inline uint16_t status_color(uint8_t s) {
  return s == ST_OUTAGE ? C_OUT : s == ST_POWER ? C_PWR : C_UNK;
}

// Renders into an RGB565 buffer of w x h pixels. now_slot < 0 hides the tick.
inline void render_bar(uint16_t *buf, int w, int h, int now_slot) {
  for (int i = 0; i < w * h; i++) buf[i] = C_BAR_BG;
  const int gap = 2;
  const int rows = g_outages.tomorrow_n > 0 ? 2 : 1;
  const int row_h = (h - (rows - 1) * gap) / rows;
  const int slots = g_outages.today_n;
  for (int r = 0; r < rows; r++) {
    const uint8_t *src = r == 0 ? g_outages.today : g_outages.tomorrow;
    const int n = r == 0 ? g_outages.today_n : g_outages.tomorrow_n;
    const int y0 = r * (row_h + gap);
    for (int x = 0; x < w; x++) {
      const int idx = (int) ((int64_t) x * MAX_SLOTS / w);
      if (idx >= n || (r == 0 && idx >= slots)) continue;
      const uint16_t c = status_color(src[idx]);
      for (int y = y0; y < y0 + row_h && y < h; y++) buf[y * w + x] = c;
    }
  }
  if (now_slot >= 0 && now_slot < MAX_SLOTS) {
    const int x = (int) ((int64_t) now_slot * w / MAX_SLOTS);
    for (int y = 0; y < h; y++)
      if (x < w) buf[y * w + x] = 0xFFFF;
  }
}

}  // namespace panel_airmon
