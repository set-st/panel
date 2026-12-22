#pragma once
// airmon data for the panel's weather, outages and info cards (the same
// pages the Prospector display has). Talks to airmon over the LAN:
//   GET {url}/api/v1/weather/coords/{lat}/{lon}   home hromada (or chosen point)
//   GET {url}/api/v1/regions/{region}/groups/{group}   outage schedule
//   GET {url}/api/v1/regions/{region}/groups/{group}/history?limit=5   changes for the detail overlay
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
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include <ArduinoJson.h>

#include "panel_lock.h"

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
constexpr int FORECAST_DAYS = 4;
constexpr int HOURLY_MAX = 12;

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

struct Hour {
  std::string time, icon;
  float temp = NAN;
  bool is_day = true;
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
  std::string point_name;
  std::string sunrise, sunset;  // today's HH:MM
  Day days[FORECAST_DAYS];
  int ndays = 0;
  Hour hours[HOURLY_MAX];
  int nhours = 0;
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
  time_t updated_epoch = 0;
  std::string attention;  // DTEK message for the region, if any
};

constexpr int HISTORY_MAX = 5;
struct HistoryItem {
  char summary[128];
  char day[12];
  char changed_at[28];
  char kind[16];
};
struct OutageHistory {
  bool valid = false;
  uint32_t fetched_ms = 0;
  int http = 0;
  int count = 0;
  char region_name[64];
  HistoryItem items[HISTORY_MAX];
};
inline OutageHistory g_history;

// Copy a UTF-8 string into a fixed buffer, never cutting a multi-byte glyph.
inline void copy_utf8(char *dst, size_t cap, const char *src) {
  if (dst == nullptr || cap == 0) return;
  if (src == nullptr) {
    dst[0] = 0;
    return;
  }
  size_t n = strlen(src);
  if (n >= cap) {
    n = cap - 1;
    while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src, n);
  dst[n] = 0;
}

// "2026-12-22T03:48:52+00:00" / "...Z" -> unix epoch (UTC).
inline time_t parse_iso_epoch(const char *iso) {
  int Y = 0, M = 0, D = 0, h = 0, mi = 0, s = 0;
  if (iso == nullptr || sscanf(iso, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &mi, &s) != 6) return 0;
  int offset = 0;
  const char *z = iso + 19;
  if (*z == '+' || *z == '-') {
    int oh = 0, om = 0;
    if (sscanf(z + 1, "%d:%d", &oh, &om) == 2) offset = oh * 3600 + om * 60;
    if (*z == '-') offset = -offset;
  }
  const int y = Y - (M <= 2 ? 1 : 0);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153u * static_cast<unsigned>(M + (M > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(D - 1);
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  const long days = static_cast<long>(era) * 146097L + static_cast<long>(doe) - 719468L;
  return static_cast<time_t>(days) * 86400 + h * 3600 + mi * 60 + s - offset;
}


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

inline bool fetch_history(int limit = HISTORY_MAX) {
  if (config().url.empty()) return false;
  char url[240];
  snprintf(url, sizeof(url), "%s/api/v1/regions/%s/groups/%s/history?limit=%d", config().url.c_str(),
           config().region.c_str(), config().group.c_str(), limit);
  size_t len = 0;
  int code = 0;
  char *buf = download(url, &len, &code);
  {
    panel_sync::Guard guard;
    g_history.http = code;
    if (buf == nullptr) {
      g_history.valid = false;
      g_history.count = 0;
    }
  }
  if (buf == nullptr) {
    ESP_LOGW(TAG, "history failed, HTTP %d", code);
    return false;
  }
  JsonDocument filter;
  filter["name"] = true;
  filter["items"][0]["summary"] = true;
  filter["items"][0]["day"] = true;
  filter["items"][0]["changed_at"] = true;
  filter["items"][0]["kind"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, buf, len, DeserializationOption::Filter(filter));
  panel_map::pfree(buf);
  if (err) {
    ESP_LOGW(TAG, "history JSON: %s", err.c_str());
    panel_sync::Guard guard;
    g_history.valid = false;
    g_history.count = 0;
    return false;
  }
  {
    panel_sync::Guard guard;
    g_history.count = 0;
    copy_utf8(g_history.region_name, sizeof(g_history.region_name), doc["name"] | "");
    for (JsonObject it : doc["items"].as<JsonArray>()) {
      if (g_history.count >= HISTORY_MAX) break;
      HistoryItem &item = g_history.items[g_history.count++];
      copy_utf8(item.summary, sizeof(item.summary), it["summary"] | "");
      copy_utf8(item.day, sizeof(item.day), it["day"] | "");
      copy_utf8(item.changed_at, sizeof(item.changed_at), it["changed_at"] | "");
      copy_utf8(item.kind, sizeof(item.kind), it["kind"] | "");
    }
    g_history.valid = true;
    g_history.fetched_ms = esphome::millis();
  }
  return true;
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
  filter["daily"][0]["sunrise"] = true;
  filter["daily"][0]["sunset"] = true;
  filter["point"]["name"] = true;
  filter["hourly"][0]["time"] = true;
  filter["hourly"][0]["temp"] = true;
  filter["hourly"][0]["icon"] = true;
  filter["hourly"][0]["is_day"] = true;
  filter["hourly"][0]["pop"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, buf, len, DeserializationOption::Filter(filter));
  panel_map::pfree(buf);
  if (err) {
    ESP_LOGW(TAG, "weather JSON: %s", err.c_str());
    return false;
  }
  JsonObject cur = doc["current"];
  if (cur.isNull()) return false;
  panel_sync::Guard guard_weather;
  Weather &w = g_weather;
  w.temp = cur["temp"] | NAN;
  w.feels = cur["feels"] | NAN;
  w.humidity = cur["humidity"] | -1;
  w.wind = cur["wind"] | NAN;
  w.text = cur["text"] | "";
  w.icon = cur["icon"] | "";
  w.is_day = cur["is_day"] | true;
  w.point_name = doc["point"]["name"] | "";
  w.sunrise.clear();
  w.sunset.clear();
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
    if (w.ndays == 1) {
      w.sunrise = hhmm(d["sunrise"] | "");
      w.sunset = hhmm(d["sunset"] | "");
    }
  }
  w.nhours = 0;
  JsonArray arr_h = doc["hourly"];
  for (JsonObject h : arr_h) {
    if (w.nhours >= HOURLY_MAX) break;
    Hour &hh = w.hours[w.nhours++];
    hh.time = hhmm(h["time"] | "");
    hh.temp = h["temp"] | NAN;
    hh.icon = h["icon"] | "";
    hh.is_day = h["is_day"] | true;
    hh.pop = h["pop"] | -1;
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
  filter["attention"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, buf, len, DeserializationOption::Filter(filter));
  panel_map::pfree(buf);
  if (err) {
    ESP_LOGW(TAG, "outages JSON: %s", err.c_str());
    return false;
  }
  panel_sync::Guard guard_outages;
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
  o.attention = doc["attention"] | "";
  if (o.today_n == 0) {
    ESP_LOGW(TAG, "outages: no slots");
    return false;
  }
  o.valid = true;
  o.fetched_ms = esphome::millis();
  time_t now = ::time(nullptr);
  o.updated_epoch = now > 1700000000 ? now : 0;
  g_revision++;
  ESP_LOGI(TAG, "outages ok: %d slots, %.1f h", o.today_n, o.outage_hours);
  return true;
}

// Ask the next tick to refresh both cards right away (airmon webhook).
inline void request_refresh() {
  // Alert webhooks can arrive several times a minute during a mass alert;
  // weather and outage schedules change slowly, so force at most once a minute.
  const uint32_t now = esphome::millis();
  if (!g_weather.valid || now - g_weather.fetched_ms >= 60000) g_next_weather = 0;
  if (!g_outages.valid || now - g_outages.fetched_ms >= 60000) g_next_outages = 0;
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
    const bool ok = fetch_outages();
    g_next_outages = now + (ok ? config().outages_ms : RETRY_MS);
    // History is small and changes together with the schedule, so fetch it in
    // the normal poll loop instead of blocking the UI when the card is tapped.
    if (ok) fetch_history(HISTORY_MAX);
    g_last_fetch = esphome::millis();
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
  panel_sync::Guard guard_cfg;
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
  panel_sync::Guard guard;
  g_has_rssi = valid && !std::isnan(dbm);
  if (g_has_rssi) g_rssi = (int) dbm;
}

// Outage bar: a thick today bar with 1 px gaps, a thin tomorrow strip
// underneath, and a yellow triangle above the bar at the current time.
// Brighter red/green than the old Prospector palette so the bars read clearly
// on the dark panel: bright red #FF4D4D (0xFA69), bright green #4CE66B
// (0x4F2D), grey no data (0x3186), black background, yellow marker (0xFE40).
// The image always reserves space for the marker/tomorrow strip so text below
// does not jump.
constexpr uint16_t C_OUT = 0xFA69;
constexpr uint16_t C_PWR = 0x4F2D;
constexpr uint16_t C_UNK = 0x3186;
constexpr uint16_t C_BAR_BG = 0x0000;
constexpr uint16_t C_BAR_MARK = 0xFE40;
constexpr int BAR_MARKER_H = 12;
constexpr int BAR_TOMORROW_GAP = 4;
constexpr int BAR_TOMORROW_H = 4;

inline int bar_image_height(int bar_h) {
  return BAR_MARKER_H + bar_h + BAR_TOMORROW_GAP + BAR_TOMORROW_H;
}

inline uint16_t status_color(uint8_t s) {
  return s == ST_OUTAGE ? C_OUT : s == ST_POWER ? C_PWR : C_UNK;
}

// "00:00", "06:00", ... for the slot index, computed from slot_minutes when
// the API labels are not kept in RAM.
inline std::string slot_label(int index, int slot_minutes) {
  const int step = slot_minutes > 0 ? slot_minutes : 30;
  const int minutes = std::max(0, index) * step;
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", (minutes / 60) % 24, minutes % 60);
  return buf;
}

// Slot boundary label; an index at/past the end of the day is "24:00".
inline std::string slot_boundary_label(int index, int slot_minutes) {
  const int step = slot_minutes > 0 ? slot_minutes : 30;
  const int minutes = std::max(0, index) * step;
  if (minutes >= 1440) return "24:00";
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", minutes / 60, minutes % 60);
  return buf;
}

struct Period {
  uint8_t kind;  // ST_POWER or ST_OUTAGE
  int start;     // first slot index
  int end;       // exclusive slot index
};

// Contiguous power/outage periods of a day, like day_periods() in Airmon admin.
inline int compute_periods(const uint8_t *slots, int n, Period *out, int max) {
  int count = 0;
  int i = 0;
  while (i < n) {
    const uint8_t st = slots[i];
    if (st != ST_POWER && st != ST_OUTAGE) {
      i++;
      continue;
    }
    int j = i + 1;
    while (j < n && slots[j] == st) j++;
    if (count < max) out[count++] = {st, i, j};
    i = j;
  }
  return count;
}

inline std::string period_hours_text(int start, int end, int slot_minutes) {
  const int step = slot_minutes > 0 ? slot_minutes : 30;
  char buf[16];
  snprintf(buf, sizeof(buf), "%g", (end - start) * step / 60.0);
  return buf;
}

// Renders into an RGB565 buffer of w x bar_image_height(bar_h) pixels.
// now_sec is seconds since local midnight; < 0 hides the triangle.
inline void render_bar(uint16_t *buf, int w, int bar_h, int now_sec, bool has_tomorrow) {
  if (w <= 0 || bar_h <= 0) return;
  const int img_h = bar_image_height(bar_h);
#ifdef USE_ESP32
  int pace_left = 4096;
  auto pace = [&](int pixels) {
    pace_left -= pixels;
    if (pace_left <= 0) {
      esphome::App.feed_wdt();
      vTaskDelay(1);
      pace_left = 4096;
    }
  };
#else
  auto pace = [](int) {};
#endif
  for (int yy = 0; yy < img_h; yy++) {
    for (int xx = 0; xx < w; xx++) buf[yy * w + xx] = C_BAR_BG;
    pace(w);
  }
  auto fill = [&](int x, int y, int fw, int fh, uint16_t color) {
    if (y < 0) { fh += y; y = 0; }
    if (y + fh > img_h) fh = img_h - y;
    if (x < 0) { fw += x; x = 0; }
    if (x + fw > w) fw = w - x;
    for (int yy = 0; yy < fh; yy++) {
      for (int xx = 0; xx < fw; xx++) buf[(y + yy) * w + x + xx] = color;
      pace(fw);
    }
  };
  // Slightly rounded slot bars (like .oslots i { border-radius: 2px } in the
  // Prospector admin): radius 2 for the tall today bar, 1 for the thin
  // tomorrow strip, leaving the background pixels in the corners.
  auto fill_rounded = [&](int x, int y, int fw, int fh, int radius, uint16_t color) {
    if (y < 0) { fh += y; y = 0; }
    if (y + fh > img_h) fh = img_h - y;
    if (x < 0) { fw += x; x = 0; }
    if (x + fw > w) fw = w - x;
    if (fw <= 0 || fh <= 0) return;
    radius = std::min(radius, std::min((fw - 1) / 2, (fh - 1) / 2));
    for (int yy = 0; yy < fh; yy++) {
      int inset = 0;
      if (radius >= 2) {
        const int edge = std::min(yy, fh - 1 - yy);
        if (edge < radius) {
          const int dy = radius - 1 - edge;
          inset = radius - static_cast<int>(std::floor(std::sqrt(static_cast<double>(radius * radius - dy * dy))));
        }
      } else if (radius == 1 && (yy == 0 || yy == fh - 1)) {
        inset = 1;
      }
      const int x0 = x + inset, x1 = x + fw - inset;
      if (x1 <= x0) continue;
      uint16_t *row = buf + (y + yy) * w + x0;
      for (int xx = x0; xx < x1; xx++) *row++ = color;
      pace(x1 - x0);
    }
  };
  const int top = BAR_MARKER_H;
  const int n = g_outages.today_n > 0 ? g_outages.today_n : 24;
  const float bw = (float) w / n;
  for (int i = 0; i < n; i++) {
    const uint8_t st = i < g_outages.today_n ? g_outages.today[i] : ST_UNKNOWN;
    const int x = (int) (i * bw);
    const int x2 = (int) ((i + 1) * bw) - 1;
    fill_rounded(x, top, std::max(1, x2 - x), bar_h, 2, status_color(st));
  }
  if (has_tomorrow && g_outages.tomorrow_n > 0) {
    const int m = g_outages.tomorrow_n;
    const float tw = (float) w / m;
    const int sy = top + bar_h + BAR_TOMORROW_GAP;
    for (int i = 0; i < m; i++) {
      const int x = (int) (i * tw);
      const int x2 = (int) ((i + 1) * tw) - 1;
      fill_rounded(x, sy, std::max(1, x2 - x), BAR_TOMORROW_H, 2, status_color(g_outages.tomorrow[i]));
    }
  }
  if (now_sec >= 0) {
    int mx = (int) ((int64_t) now_sec * w / 86400);
    mx = std::max(5, std::min(w - 5, mx));
    // triangle (mx-5, top-10) - (mx+5, top-10) - (mx, top-3)
    for (int yy = 0; yy < 8; yy++) {
      const int half = 5 - (5 * yy) / 7;
      const int y = top - 10 + yy;
      fill(mx - half, y, half * 2 + 1, 1, C_BAR_MARK);
    }
  }
}

}  // namespace panel_airmon
