#pragma once
// Custom canvas UI for the wall panel (variant 6: no LVGL).
// Keeps the full runtime page/card functionality, Home Assistant integration,
// alert map, weather/outages details and the Prospector admin colour palette.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "esphome/components/api/api_server.h"
#include "esphome/components/touchscreen/touchscreen.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#ifdef USE_ESP32
#include "esp_heap_caps.h"
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "panel_lock.h"
#include "panel_icons.h"
#include "panel_map.h"
#include "panel_buzzer.h"
#include "panel_airmon.h"
#include "panel_weather_icon.h"
#include "panel_canvas.h"
#include "fonts_aa.h"

namespace panel_ui {

using namespace canvas;

constexpr int SLOTS = 24;
constexpr int MAX_PAGES = 8;
constexpr int GAP = 10;

struct Card {
  std::string type, entity, label, icon;
  int page = 0, size = 1, period = 24;
  bool valid() const { return !type.empty() && !entity.empty(); }
};
struct Page {
  std::string title, icon;
  bool nav = true;
  bool rotate = true;
  int seconds = 15;  // page display time in rotation mode
};
struct History {
  std::string entity;
  int period = 0;
  float *buckets = nullptr;
  int filled = 0, count = 0;
  float sum = 0, last = NAN;
  uint32_t bucket_start = 0;
  uint32_t bucket_ms() const { return static_cast<uint32_t>(period) * 3600000u / 120; }
  void reset(const std::string &e, int p) {
    entity = e;
    period = p;
    if (p > 0 && buckets == nullptr) {
#ifdef USE_ESP32
      buckets = static_cast<float *>(heap_caps_malloc(sizeof(float) * 120, MALLOC_CAP_SPIRAM));
#else
      buckets = static_cast<float *>(malloc(sizeof(float) * 120));
#endif
      if (buckets == nullptr) period = 0;
    }
    filled = 0; count = 0; sum = 0; last = NAN;
    bucket_start = esphome::millis();
  }
  void add(float v) { sum += v; count++; last = v; }
  bool advance(uint32_t now) {
    bool moved = false;
    while (period > 0 && now - bucket_start >= bucket_ms()) {
      float v = count > 0 ? sum / count : last;
      if (filled == 120) {
        std::move(buckets + 1, buckets + 120, buckets);
        filled--;
      }
      buckets[filled++] = v;
      sum = 0; count = 0;
      bucket_start += bucket_ms();
      moved = true;
    }
    return moved;
  }
  int points(float *out) const {
    int n = 0;
    int skip = filled == 120 ? 1 : 0;
    for (int i = skip; i < filled; i++) out[n++] = buckets[i];
    out[n++] = count > 0 ? sum / count : last;
    return n;
  }
};

inline Card g_cards[SLOTS];
inline History g_history[SLOTS];
inline std::vector<Page> g_pages = {{"Головна", "home", true, true, 15}};
inline std::map<std::string, std::string> g_states;
inline std::set<std::string> g_subscribed;
inline std::vector<int> g_nav_stack;
inline int g_page = 0;
inline bool g_page_rotation_enabled = false;
inline uint32_t g_page_shown_ms = 0;
inline std::string g_header_entity;
inline volatile uint32_t g_clicks_blocked_until = 0;
inline volatile bool g_dirty = true;
struct Dirty {
  bool full = false;     // whole frame (page switch, alarm background, boot)
  bool content = false;  // content area: page grid, title or overlay
  bool top = false;      // 50 px status bar
  bool nav = false;      // 50 px bottom menu
  bool marker = false;   // blinking home marker only
  uint32_t slots = 0;    // individual card slots (bit i = slot i)
};
inline Dirty g_dirty_flags;
inline int g_scroll = 0;
inline bool g_boot_done = false;
inline bool g_boot_frame_drawn = false;
inline bool g_antiburn = false;
inline uint32_t g_last_antiburn = 0;
// Display settings mirrored from the YAML number/switch entities and edited
// by the on-panel "settings" card. Pending values are applied by the main loop.
inline float g_scr_brightness_pct = 80.0f;
inline int g_scr_timeout_s = 60;
inline float g_scr_dim_pct = 3.0f;
inline bool g_scr_antiburn = false;
inline bool g_scr_page_rotation = false;
inline float g_pending_brightness_pct = NAN;
inline int g_pending_timeout_s = -1;
inline float g_pending_dim_pct = NAN;
inline int g_pending_antiburn = -1;
inline int g_pending_page_rotation = -1;

// Status-bar data, pushed from the YAML interval (system_canvas.yaml).
inline std::string g_time_str = "--:--";
inline std::string g_date_str = "";
inline bool g_ha_connected = false;
inline bool g_wifi_valid = false;
inline float g_wifi_rssi = 0;
inline bool g_bat_valid = false;
inline float g_bat_pct = NAN;

inline Canvas g_canvas;
inline uint16_t *g_map_buf = nullptr;
inline int g_map_cap = 0, g_map_w = 0, g_map_h = 0, g_map_cache_sel = -2;
inline uint32_t g_map_rev = 0;
inline bool g_map_blink = false, g_map_big = false;
inline uint16_t *g_scratch = nullptr;
inline int g_scratch_cap = 0;
inline uint16_t *g_bar_buf = nullptr;
inline int g_bar_cap = 0;

enum Overlay { OV_NONE, OV_MAP, OV_OUTAGES, OV_WEATHER };
inline Overlay g_overlay = OV_NONE;
inline int g_map_sel = -1;

// Canvas rendering and framebuffer flushing run in a dedicated task pinned to
// core 0; the ESPHome loop (core 1) stays free for touch, HA, web and HTTP.
inline TaskHandle_t g_ui_task = nullptr;
inline void ui_task_main(void *arg);
inline void wake_ui() {
  if (g_ui_task != nullptr) xTaskNotifyGive(g_ui_task);
}

// Mark helpers; callers must hold panel_sync::mutex().
inline void mark_full_locked() { g_dirty_flags.full = true; g_dirty = true; }
inline void mark_content_locked() { g_dirty_flags.content = true; g_dirty = true; }
inline void mark_top_locked() { g_dirty_flags.top = true; g_dirty = true; }
inline void mark_nav_locked() { g_dirty_flags.nav = true; g_dirty = true; }
inline void mark_slot_locked(int idx) {
  if (idx >= 0 && idx < SLOTS) {
    g_dirty_flags.slots |= (1u << idx);
    g_dirty = true;
  }
}
inline void mark_marker_locked() { g_dirty_flags.marker = true; g_dirty = true; }

inline void request_redraw() {
  panel_sync::Guard lock;
  mark_full_locked();
  wake_ui();
}
inline void suppress_clicks(uint32_t ms) { g_clicks_blocked_until = esphome::millis() + ms; }
inline bool clicks_blocked() { return static_cast<int32_t>(g_clicks_blocked_until - esphome::millis()) > 0; }
inline void set_antiburn(bool on) {
  panel_sync::Guard lock;
  g_antiburn = on;
  g_scr_antiburn = on;
  mark_full_locked();
  wake_ui();
}

inline void set_screen_settings(float brightness_pct, int timeout_s, float dim_pct, bool antiburn,
                                bool page_rotation) {
  panel_sync::Guard lock;
  bool changed = false;
  if (std::fabs(brightness_pct - g_scr_brightness_pct) >= 0.5f) {
    g_scr_brightness_pct = brightness_pct;
    changed = true;
  }
  if (timeout_s != g_scr_timeout_s) {
    g_scr_timeout_s = timeout_s;
    changed = true;
  }
  if (std::fabs(dim_pct - g_scr_dim_pct) >= 0.5f) {
    g_scr_dim_pct = dim_pct;
    changed = true;
  }
  if (antiburn != g_scr_antiburn) {
    g_scr_antiburn = antiburn;
    changed = true;
  }
  if (page_rotation != g_scr_page_rotation) {
    g_scr_page_rotation = page_rotation;
    changed = true;
  }
  if (changed) {
    for (int i = 0; i < SLOTS; i++)
      if (g_cards[i].type == "settings") mark_slot_locked(i);
    wake_ui();
  }
}

inline bool take_pending_brightness(float &v) {
  panel_sync::Guard lock;
  if (std::isnan(g_pending_brightness_pct)) return false;
  v = g_pending_brightness_pct;
  g_pending_brightness_pct = NAN;
  return true;
}
inline bool take_pending_timeout(int &v) {
  panel_sync::Guard lock;
  if (g_pending_timeout_s < 0) return false;
  v = g_pending_timeout_s;
  g_pending_timeout_s = -1;
  return true;
}
inline bool take_pending_dim(float &v) {
  panel_sync::Guard lock;
  if (std::isnan(g_pending_dim_pct)) return false;
  v = g_pending_dim_pct;
  g_pending_dim_pct = NAN;
  return true;
}
inline bool take_pending_antiburn(int &v) {
  panel_sync::Guard lock;
  if (g_pending_antiburn < 0) return false;
  v = g_pending_antiburn;
  g_pending_antiburn = -1;
  return true;
}
inline bool take_pending_page_rotation(int &v) {
  panel_sync::Guard lock;
  if (g_pending_page_rotation < 0) return false;
  v = g_pending_page_rotation;
  g_pending_page_rotation = -1;
  return true;
}

inline void set_time(const std::string &t, const std::string &d) {
  panel_sync::Guard lock;
  if (t != g_time_str || d != g_date_str) {
    g_time_str = t;
    g_date_str = d;
    mark_top_locked();
    for (int i = 0; i < SLOTS; i++) {
      const std::string &ty = g_cards[i].type;
      if (ty == "clock" || ty == "info" || ty == "outages" || ty == "weather") mark_slot_locked(i);
    }
    if (g_overlay != OV_NONE) mark_content_locked();
  }
}
inline void set_ha(bool ok) {
  panel_sync::Guard lock;
  if (ok != g_ha_connected) { g_ha_connected = ok; mark_top_locked(); wake_ui(); }
}
inline void set_wifi(float dbm, bool valid) {
  panel_sync::Guard lock;
  if (valid != g_wifi_valid || (valid && std::fabs(dbm - g_wifi_rssi) >= 0.5f)) {
    g_wifi_valid = valid; g_wifi_rssi = dbm; mark_top_locked(); wake_ui();
  }
}
inline void set_battery(float pct) {
  panel_sync::Guard lock;
  if (std::isnan(pct) != std::isnan(g_bat_pct) || (!std::isnan(pct) && std::fabs(pct - g_bat_pct) >= 0.4f)) {
    g_bat_pct = pct; g_bat_valid = !std::isnan(pct); mark_top_locked(); wake_ui();
  }
}

// -------------------------------------------------------------- helpers

inline std::vector<std::string> split(const std::string &s, char sep) {
  std::vector<std::string> out;
  size_t start = 0;
  while (true) {
    size_t pos = s.find(sep, start);
    out.push_back(s.substr(start, pos == std::string::npos ? std::string::npos : pos - start));
    if (pos == std::string::npos) break;
    start = pos + 1;
  }
  return out;
}

inline std::string cp_string(uint32_t cp) {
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
  return buf;
}

inline uint32_t first_cp(const char *s) {
  if (s == nullptr || *s == 0) return 0;
  const char *p = s;
  return utf8_next(p);
}

inline uint32_t find_icon_cp(const std::string &name) {
  if (name.empty()) return 0;
  const panel_cards::Icon *first = std::begin(panel_cards::kIcons);
  const panel_cards::Icon *last = std::end(panel_cards::kIcons);
  const panel_cards::Icon *it = std::lower_bound(first, last, name, [](const panel_cards::Icon &icon, const std::string &n) {
    return std::strcmp(icon.name, n.c_str()) < 0;
  });
  return it != last && name == it->name ? first_cp(it->glyph) : 0;
}

inline uint32_t card_icon_cp(const Card &c) {
  if (uint32_t cp = find_icon_cp(c.icon)) return cp;
  const char *def = "lightbulb";
  if (c.type == "sensor") def = "gauge";
  else if (c.type == "action") def = "gesture-tap-button";
  else if (c.type == "subpage") def = "folder-outline";
  else if (c.type == "alarm") def = "alarm-light";
  else if (c.type == "chart") def = "chart-line";
  else if (c.type == "weather") def = "weather-partly-cloudy";
  else if (c.type == "outages") def = "power-plug-off";
  else if (c.type == "info") def = "information-outline";
  else if (c.type == "settings") def = "cog";
  else if (c.type == "map") def = "map";
  return find_icon_cp(def);
}

inline std::string domain_of(const std::string &entity) {
  size_t dot = entity.find('.');
  return dot == std::string::npos ? std::string() : entity.substr(0, dot);
}
inline bool is_active_state(const std::string &s) {
  return s == "on" || s == "open" || s == "opening" || s == "playing" || s == "unlocked" || s == "home" ||
         s == "heat" || s == "cool" || s == "heat_cool" || s == "auto" || s == "dry" || s == "fan_only" ||
         s == "cleaning";
}
inline bool is_unavailable(const std::string &s) { return s.empty() || s == "unavailable" || s == "unknown"; }
inline std::string state_of(const std::string &key) {
  auto it = g_states.find(key);
  return it == g_states.end() ? std::string() : it->second;
}
inline std::string format_sensor(const std::string &entity) {
  std::string state = state_of(entity);
  if (is_unavailable(state)) return "--";
  std::string value = state;
  char *end = nullptr;
  float f = strtof(state.c_str(), &end);
  if (end != state.c_str() && *end == '\0' && state.find('.') != std::string::npos) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%.1f", f);
    value = buf;
  }
  std::string unit = state_of(entity + "|unit_of_measurement");
  if (!unit.empty()) value += " " + unit;
  return value;
}
inline bool parse_number(const std::string &s, float *out) {
  if (is_unavailable(s)) return false;
  char *end = nullptr;
  float f = strtof(s.c_str(), &end);
  if (end == s.c_str() || *end != '\0' || std::isnan(f)) return false;
  *out = f;
  return true;
}
inline std::string format_number(float v) {
  char buf[24];
  if (std::fabs(v) >= 1000) snprintf(buf, sizeof(buf), "%.0f", v);
  else snprintf(buf, sizeof(buf), "%.1f", v);
  return buf;
}
inline std::string deg_text(float v) {
  char b[16];
  snprintf(b, sizeof(b), "%.0f°", static_cast<double>(v));
  return b;
}
inline std::string age_text(bool valid, uint32_t fetched_ms) {
  if (!valid) return "немає даних";
  const uint32_t s = panel_airmon::age_s(fetched_ms);
  char b[32];
  if (s < 60) snprintf(b, sizeof(b), "%u с тому", static_cast<unsigned>(s));
  else if (s < 3600) snprintf(b, sizeof(b), "%u хв тому", static_cast<unsigned>(s / 60));
  else snprintf(b, sizeof(b), "%u год тому", static_cast<unsigned>(s / 3600));
  return b;
}
inline bool local_now(struct tm *out) {
  time_t t = ::time(nullptr);
  localtime_r(&t, out);
  return out->tm_year + 1900 >= 2024;
}

// -------------------------------------------------------------- alarm

enum AlarmLevel { ALARM_UNKNOWN = -1, ALARM_CLEAR = 0, ALARM_YELLOW = 1, ALARM_RED = 2 };
struct AlarmKind {
  const char *suffix;
  const char *text;
  AlarmLevel level;
};
inline const AlarmKind kAlarmKinds[] = {
    {"_air_red", "БАЛІСТИКА", ALARM_RED},
    {"_air", "ПОВІТРЯНА ТРИВОГА", ALARM_RED},
    {"_artillery", "АРТОБСТРІЛ", ALARM_RED},
    {"_urban_fights", "ВУЛИЧНІ БОЇ", ALARM_RED},
    {"_chemical", "ХІМІЧНА ЗАГРОЗА", ALARM_RED},
    {"_nuclear", "ЯДЕРНА ЗАГРОЗА", ALARM_RED},
    {"_unknown", "ЗАГРОЗА", ALARM_RED},
    {"_air_yellow", "ДРОНИ", ALARM_YELLOW},
};
constexpr size_t kAlarmKindCount = sizeof(kAlarmKinds) / sizeof(kAlarmKinds[0]);
inline std::string g_alarm_entities[kAlarmKindCount];

inline uint16_t alarm_page_bg(AlarmLevel l) {
  return l == ALARM_RED ? rgb565(0x3A1714) : l == ALARM_YELLOW ? rgb565(0x322A16) : theme::BG;
}
inline uint16_t alarm_card_bg(AlarmLevel l) {
  return l == ALARM_RED ? rgb565(0x4A1D19) : l == ALARM_YELLOW ? rgb565(0x3F341B)
      : l == ALARM_CLEAR ? rgb565(0x1F2B1C) : theme::CARD;
}
inline uint16_t alarm_card_border(AlarmLevel l) {
  return l == ALARM_RED ? theme::ERR : l == ALARM_YELLOW ? theme::WARN : l == ALARM_CLEAR ? theme::OK : theme::BORDER;
}
inline bool is_alarm_entity(const std::string &entity) {
  if (entity.empty()) return false;
  for (const auto &e : g_alarm_entities)
    if (e == entity) return true;
  return false;
}
inline AlarmLevel alarm_status(std::string *text = nullptr) {
  if (g_alarm_entities[0].empty()) return ALARM_UNKNOWN;
  bool known = false;
  bool on[kAlarmKindCount] = {};
  for (size_t i = 0; i < kAlarmKindCount; i++) {
    std::string s = state_of(g_alarm_entities[i]);
    on[i] = s == "on";
    known = known || s == "on" || s == "off";
  }
  auto is_on = [&](const char *suffix) {
    for (size_t i = 0; i < kAlarmKindCount; i++)
      if (strcmp(kAlarmKinds[i].suffix, suffix) == 0) return on[i];
    return false;
  };
  const bool typed_air = is_on("_air_red") || is_on("_air_yellow");
  AlarmLevel level = known ? ALARM_CLEAR : ALARM_UNKNOWN;
  std::string names;
  for (size_t i = 0; i < kAlarmKindCount; i++) {
    if (!on[i]) continue;
    if (typed_air && strcmp(kAlarmKinds[i].suffix, "_air") == 0) continue;
    if (kAlarmKinds[i].level > level) level = kAlarmKinds[i].level;
    if (!names.empty()) names += " · ";
    names += kAlarmKinds[i].text;
  }
  if (text != nullptr) *text = level == ALARM_UNKNOWN ? "Немає даних" : level == ALARM_CLEAR ? "НЕБО ЧИСТЕ" : names;
  return level;
}
inline int alarm_level() { return alarm_status(); }

// -------------------------------------------------------------- HA / config

inline void subscribe_key(const std::string &entity, const std::string &attribute) {
  auto *api = esphome::api::global_api_server;
  if (api == nullptr) return;
  std::string key = attribute.empty() ? entity : entity + "|" + attribute;
  if (!g_subscribed.insert(key).second) return;
  std::function<void(esphome::StringRef)> cb = [key, entity, attribute](esphome::StringRef value) {
    panel_sync::Guard lock;
    g_states[key] = value.str();
    float v;
    if (attribute.empty() && parse_number(state_of(entity), &v))
      for (int i = 0; i < SLOTS; i++)
        if (g_cards[i].type == "chart" && g_cards[i].entity == entity) g_history[i].add(v);
    for (int i = 0; i < SLOTS; i++) {
      const Card &c = g_cards[i];
      if (c.valid() && c.entity == entity && c.type != "subpage" && c.type != "alarm") mark_slot_locked(i);
    }
    if (entity == g_header_entity) mark_top_locked();
    if (is_alarm_entity(entity)) mark_full_locked();
    wake_ui();
  };
  esphome::optional<std::string> attr;
  if (!attribute.empty()) attr = attribute;
  api->subscribe_home_assistant_state(entity, attr, std::move(cb));
  if (!api->is_connected()) return;
  esphome::api::SubscribeHomeAssistantStateResponse req;
  req.entity_id = esphome::StringRef(entity);
  req.attribute = esphome::StringRef(attribute);
  req.once = false;
  for (auto &client : api->active_clients()) {
    if (!client || client->is_marked_for_removal() || !client->is_authenticated()) continue;
    const char *name = client->get_name();
    if (name == nullptr || strstr(name, "Home Assistant") == nullptr) continue;
    (void) client->send_message(req);
  }
}
inline void subscribe_entity(const std::string &entity, bool with_unit) {
  if (entity.empty()) return;
  subscribe_key(entity, "");
  if (with_unit) subscribe_key(entity, "unit_of_measurement");
}
inline void call_action(const std::string &service, const std::string &entity) {
  auto *api = esphome::api::global_api_server;
  if (api == nullptr || !api->is_connected()) {
    ESP_LOGW("panel_ui", "Home Assistant not connected; dropping %s", service.c_str());
    return;
  }
  esphome::api::HomeassistantActionRequest req;
  req.service = esphome::StringRef(service);
  esphome::api::HomeassistantServiceMap kv;
  kv.key = esphome::StringRef("entity_id");
  kv.value = esphome::StringRef(entity);
  req.data.init(1);
  req.data.push_back(kv);
  api->send_homeassistant_action(req);
}

inline void set_page(int page, bool push = true) {
  panel_sync::Guard lock;
  if (page < 0 || page >= static_cast<int>(g_pages.size())) page = 0;
  if (push && page != g_page) g_nav_stack.push_back(g_page);
  g_page = page;
  g_page_shown_ms = esphome::millis();
  g_scroll = 0;
  mark_full_locked();
  wake_ui();
}
inline void open_root(int page) {
  g_nav_stack.clear();
  set_page(page, false);
}
inline void go_home() { open_root(0); }
inline void go_back() {
  if (clicks_blocked()) return;
  if (g_nav_stack.empty()) {
    go_home();
    return;
  }
  int prev = g_nav_stack.back();
  g_nav_stack.pop_back();
  set_page(prev, false);
}

inline void set_config(int slot, const std::string &raw) {
  panel_sync::Guard lock;
  if (slot < 1 || slot > SLOTS) return;
  Card c;
  auto parts = split(raw, ';');
  if (parts.size() >= 2) {
    c.type = parts[0];
    c.entity = parts[1];
    if (parts.size() > 2) c.label = parts[2];
    if (parts.size() > 3) c.icon = parts[3];
    if (parts.size() > 4) c.page = atoi(parts[4].c_str());
    if (parts.size() > 5) c.size = atoi(parts[5].c_str());
    if (parts.size() > 6) c.period = atoi(parts[6].c_str());
    if (c.period != 1 && c.period != 6 && c.period != 24) c.period = 24;
    if (c.page < 0 || c.page >= MAX_PAGES) c.page = 0;
    if (c.size < 1 || c.size > 5) c.size = 1;
    const bool known = c.type == "toggle" || c.type == "sensor" || c.type == "action" || c.type == "subpage" ||
                       c.type == "alarm" || c.type == "chart" || c.type == "clock" || c.type == "map" ||
                       c.type == "weather" || c.type == "outages" || c.type == "info" ||
                       c.type == "settings";
    if (!known) c = Card{};
  }
  g_cards[slot - 1] = c;
  History &h = g_history[slot - 1];
  if (c.type != "chart") {
    h.reset("", 0);
  } else if (h.entity != c.entity || h.period != c.period) {
    h.reset(c.entity, c.period);
    float v;
    if (parse_number(state_of(c.entity), &v)) h.add(v);
  }
  if (c.valid() && c.type != "subpage" && c.type != "alarm" && c.type != "clock" && c.type != "map" &&
      c.type != "weather" && c.type != "outages" && c.type != "info" && c.type != "settings")
    subscribe_entity(c.entity, c.type == "sensor" || c.type == "chart");
  g_scroll = 0;
  mark_full_locked();
  wake_ui();
}

inline void set_pages(const std::string &raw) {
  panel_sync::Guard lock;
  std::vector<Page> pages;
  for (const auto &entry : split(raw, ';')) {
    if (pages.size() >= static_cast<size_t>(MAX_PAGES)) break;
    auto f = split(entry, '|');
    Page p;
    p.title = f[0];
    if (p.title.empty()) continue;
    if (f.size() > 1) p.icon = f[1];
    p.nav = f.size() < 3 || f[2] != "0";
    p.rotate = f.size() < 4 || f[3] != "0";
    p.seconds = f.size() > 4 ? atoi(f[4].c_str()) : 15;
    if (p.seconds < 3 || p.seconds > 3600) p.seconds = 15;
    pages.push_back(p);
  }
  if (pages.empty()) pages.push_back({"Головна", "home", true, true, 15});
  g_pages = pages;
  g_nav_stack.clear();
  if (g_page >= static_cast<int>(g_pages.size())) g_page = 0;
  g_page_shown_ms = esphome::millis();
  g_scroll = 0;
  mark_full_locked();
  wake_ui();
}

inline void set_page_rotation(bool enabled) {
  panel_sync::Guard lock;
  if (enabled != g_page_rotation_enabled) {
    g_page_rotation_enabled = enabled;
    g_page_shown_ms = esphome::millis();
  }
}
inline void set_header_entity(const std::string &entity) {
  panel_sync::Guard lock;
  g_header_entity = entity;
  subscribe_entity(entity, true);
  mark_full_locked();
  wake_ui();
}
inline bool ends_with(const std::string &s, const char *suffix) {
  size_t n = strlen(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}
inline void set_alarm_entity(const std::string &raw) {
  panel_sync::Guard lock;
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= raw.size()) {
    size_t end = raw.find(';', start);
    if (end == std::string::npos) end = raw.size();
    std::string p = raw.substr(start, end - start);
    size_t a = p.find_first_not_of(' ');
    p.erase(0, a == std::string::npos ? p.size() : a);
    size_t b = p.find_last_not_of(' ');
    if (b != std::string::npos) p.erase(b + 1);
    if (!p.empty()) parts.push_back(p);
    start = end + 1;
  }
  for (auto &e : g_alarm_entities) e.clear();
  if (!parts.empty()) {
    std::string base = parts[0];
    if (ends_with(base, "_air")) base.resize(base.size() - 4);
    for (size_t i = 0; i < kAlarmKindCount; i++) g_alarm_entities[i] = base + kAlarmKinds[i].suffix;
    for (size_t j = 1; j < parts.size(); j++)
      for (size_t i = 0; i < kAlarmKindCount; i++)
        if (ends_with(parts[j], kAlarmKinds[i].suffix)) {
          g_alarm_entities[i] = parts[j];
          break;
        }
    for (const auto &e : g_alarm_entities) subscribe_entity(e, false);
  }
  mark_full_locked();
  wake_ui();
}

inline void on_card_click(int slot) {
  if (slot < 1 || slot > SLOTS || clicks_blocked()) return;
  const Card &c = g_cards[slot - 1];
  if (!c.valid()) return;
  if (c.type == "subpage") {
    set_page(atoi(c.entity.c_str()));
    return;
  }
  if (c.type == "map") { g_overlay = OV_MAP; g_map_sel = -1; mark_content_locked(); wake_ui(); return; }
  if (c.type == "outages") { g_overlay = OV_OUTAGES; mark_content_locked(); wake_ui(); return; }
  if (c.type == "weather") { g_overlay = OV_WEATHER; mark_content_locked(); wake_ui(); return; }
  if (c.type == "sensor" || c.type == "alarm" || c.type == "clock" || c.type == "info" ||
      c.type == "settings") return;
  std::string domain = domain_of(c.entity);
  std::string service;
  if (c.type == "toggle") {
    if (domain == "cover") service = "cover.toggle";
    else if (domain == "lock") service = is_active_state(state_of(c.entity)) ? "lock.lock" : "lock.unlock";
    else service = "homeassistant.toggle";
  } else {
    if (domain == "scene") service = "scene.turn_on";
    else if (domain == "script") service = "script.turn_on";
    else if (domain == "automation") service = "automation.trigger";
    else if (domain == "button") service = "button.press";
    else if (domain == "input_button") service = "input_button.press";
    else service = "homeassistant.turn_on";
  }
  call_action(service, c.entity);
}

// -------------------------------------------------------------- layout

struct CardRect {
  int slot = -1, x = 0, y = 0, w = 0, h = 0;
};

inline bool title_visible() {
  return g_page >= 0 && g_page < static_cast<int>(g_pages.size()) &&
         !(g_pages[g_page].nav && g_nav_stack.empty());
}
inline void grid_metrics(int &grid_y, int &grid_h) {
  grid_y = CONTENT_Y + 12;
  if (title_visible()) grid_y += 44 + 8;
  grid_h = (H - NAV_H - 12) - grid_y;
  if (grid_h < 60) grid_h = 60;
}
inline int card_span_x(int size, int cols) {
  switch (size) { case 2: return std::min(2, cols); case 3: return std::min(2, cols); case 4: return cols; case 5: return cols; default: return 1; }
}
inline int card_span_y(int size, int rows) {
  switch (size) { case 3: return std::min(2, rows); case 5: return rows; default: return 1; }
}

inline std::vector<CardRect> layout_cards(int &total_h, int &grid_y, int &grid_h) {
  grid_metrics(grid_y, grid_h);
  const int grid_w = W - 24;
  int cols = grid_w >= 900 ? 4 : (grid_w >= 600 ? 3 : 2);
  int rows = grid_h >= 380 ? 3 : 2;
  const int cw = (grid_w - (cols - 1) * GAP) / cols;
  const int rh = (grid_h - (rows - 1) * GAP) / rows;
  std::vector<CardRect> out;
  int x = 0, y = 0, line_h = 0;
  for (int i = 0; i < SLOTS; i++) {
    const Card &c = g_cards[i];
    if (!c.valid() || c.page != g_page) continue;
    int sx = card_span_x(c.size, cols), sy = card_span_y(c.size, rows);
    int w = cw * sx + GAP * (sx - 1);
    int h = rh * sy + GAP * (sy - 1);
    if (x > 0 && x + sx > cols) {
      y += line_h + GAP;
      x = 0;
      line_h = 0;
    }
    CardRect r;
    r.slot = i;
    r.x = 12 + x * (cw + GAP);
    r.y = grid_y + y;
    r.w = w;
    r.h = h;
    out.push_back(r);
    x += sx;
    if (h > line_h) line_h = h;
  }
  total_h = y + line_h;
  return out;
}
inline int max_scroll() {
  int total_h = 0, gy = 0, gh = 0;
  layout_cards(total_h, gy, gh);
  return std::max(0, total_h - gh);
}

// -------------------------------------------------------------- drawing helpers

inline void draw_cp(int x, int y_top, const AAFont &f, uint16_t color, uint32_t cp, int align = 0) {
  if (cp == 0) return;
  g_canvas.text_top(x, y_top, f, color, cp_string(cp), align);
}

inline void draw_close_button(int x, int y) {
  g_canvas.fill_round_rect(x, y, 46, 46, 23, theme::CARD2);
  g_canvas.fill_round_rect(x + 1, y + 1, 44, 44, 22, theme::CARD2);
  // border ring
  g_canvas.fill_round_rect(x, y, 46, 46, 23, theme::BORDER);
  g_canvas.fill_round_rect(x + 1, y + 1, 44, 44, 22, theme::CARD2);
  g_canvas.line(x + 15, y + 15, x + 30, y + 30, theme::FG, 2);
  g_canvas.line(x + 30, y + 15, x + 15, y + 30, theme::FG, 2);
}

inline bool draw_weather_icon(int x, int y, int size, const std::string &icon, bool is_day, uint16_t bg) {
  if (size <= 0) return false;
  const int need = size * size;
  if (g_scratch == nullptr || g_scratch_cap < need) {
    if (g_scratch != nullptr) heap_caps_free(g_scratch);
    g_scratch = static_cast<uint16_t *>(heap_caps_malloc(static_cast<size_t>(need) * 2, MALLOC_CAP_SPIRAM));
    g_scratch_cap = g_scratch != nullptr ? need : 0;
    if (g_scratch == nullptr) return false;
  }
  panel_wx::draw(g_scratch, size, size, icon, is_day, bg);
  g_canvas.blit(g_scratch, size, size, x, y);
  return true;
}

// Render the outage bar into the scratch buffer, remapped to the admin palette.
inline void draw_outage_bar(int x, int y, int w, int bar_h, int now_sec, bool has_tomorrow, uint16_t bg) {
  if (w <= 0 || bar_h <= 0) return;
  const int img_h = panel_airmon::bar_image_height(bar_h);
  const int need = w * img_h;
  if (g_bar_buf == nullptr || g_bar_cap < need) {
    if (g_bar_buf != nullptr) heap_caps_free(g_bar_buf);
    g_bar_buf = static_cast<uint16_t *>(heap_caps_malloc(static_cast<size_t>(need) * 2, MALLOC_CAP_SPIRAM));
    g_bar_cap = g_bar_buf != nullptr ? need : 0;
    if (g_bar_buf == nullptr) return;
  }
  panel_airmon::render_bar(g_bar_buf, w, bar_h, now_sec, has_tomorrow);
  for (int i = 0; i < need; i++) {
    const uint16_t v = g_bar_buf[i];
    if (v == panel_airmon::C_BAR_BG) g_bar_buf[i] = bg;
    else if (v == panel_airmon::C_OUT) g_bar_buf[i] = panel_airmon::C_OUT;
    else if (v == panel_airmon::C_PWR) g_bar_buf[i] = panel_airmon::C_PWR;
    else if (v == panel_airmon::C_UNK) g_bar_buf[i] = theme::TRK;
    else if (v == panel_airmon::C_BAR_MARK) g_bar_buf[i] = theme::ACC;
  }
  g_canvas.blit(g_bar_buf, w, img_h, x, y);
}

inline bool ensure_map_image(int w, int h, bool big, int sel) {
  if (w <= 0 || h <= 0) return false;
  const size_t need = static_cast<size_t>(w) * h;
  if (g_map_buf == nullptr || static_cast<size_t>(g_map_cap) < need) {
    if (g_map_buf != nullptr) heap_caps_free(g_map_buf);
    g_map_buf = static_cast<uint16_t *>(heap_caps_malloc(need * 2, MALLOC_CAP_SPIRAM));
    g_map_cap = g_map_buf != nullptr ? static_cast<int>(need) : 0;
    g_map_w = g_map_h = 0;
    if (g_map_buf == nullptr) return false;
  }
  if (g_map_w != w || g_map_h != h || g_map_rev != panel_map::g_revision ||
      g_map_cache_sel != sel || g_map_big != big) {
    // Cache the static map only; the blinking home marker is drawn on top of
    // the cached image each frame (no 1 MB PSRAM map re-render every second).
    panel_map::render(g_map_buf, w, h, big, sel, false);
    g_map_w = w;
    g_map_h = h;
    g_map_rev = panel_map::g_revision;
    g_map_cache_sel = sel;
    g_map_big = big;
  }
  return true;
}

inline void draw_home_marker(int map_x, int map_y, int w, int h, bool big) {
  int cx = -1, cy = -1, r_out = 0, r_in = 0;
  panel_map::marker_pos(w, h, big, cx, cy, r_out, r_in);
  if (cx < 0) return;
  uint16_t fill = panel_map::config().home_color;
  if (panel_map::g_blink && panel_map::g_home >= 0 &&
      panel_map::level_of(panel_map::g_home) != panel_map::LEVEL_NONE)
    fill = panel_map::level_color(panel_map::level_of(panel_map::g_home));
  g_canvas.circle(map_x + cx, map_y + cy, r_out, theme::BLACK);
  g_canvas.circle(map_x + cx, map_y + cy, r_in, fill);
}

inline std::string strip_oblast(std::string s) {
  static const char *const suffix = " обл.";
  size_t pos = s.find(suffix);
  if (pos != std::string::npos) s.erase(pos, strlen(suffix));
  return s;
}

inline std::string safe_history_summary(const char *src) {
  std::string out = src != nullptr ? src : "";
  static const std::string arrow = "→";
  size_t pos = 0;
  while ((pos = out.find(arrow, pos)) != std::string::npos) {
    out.replace(pos, arrow.size(), "->");
    pos += 2;
  }
  return out;
}

// -------------------------------------------------------------- top / bottom bars

inline void draw_top_bar() {
  g_canvas.reset_clip();
  g_canvas.rect(0, 0, W, TOP_H, theme::BG);
  g_canvas.rect(0, TOP_H - 1, W, 1, theme::BORDER);
  const int y_time = (TOP_H - font22b.lineHeight) / 2;
  const int tw = g_canvas.text_top(16, y_time, font22b, theme::ACC, g_time_str);
  if (!g_date_str.empty())
    g_canvas.text_top(tw + 12, (TOP_H - font14.lineHeight) / 2, font14, theme::DIM, g_date_str);

  int rx = W - 16;
  const std::string hdr = g_header_entity.empty() ? "" : format_sensor(g_header_entity);
  if (!hdr.empty()) {
    const std::string h = ellipsize(font14, hdr, 180);
    const int hw = text_width(font14, h);
    g_canvas.text_top(rx, (TOP_H - font14.lineHeight) / 2, font14, theme::DIM, h, 2);
    rx -= hw + 16;
  }
  // HA icon
  draw_cp(rx, (TOP_H - icons20.lineHeight) / 2, icons20, g_ha_connected ? theme::OK : theme::ERR, 0xE935, 2);
  rx -= 20 + 14;
  // WiFi icon
  if (g_wifi_valid) {
    int level = g_wifi_rssi >= -55.0f ? 4 : g_wifi_rssi >= -65.0f ? 3 : g_wifi_rssi >= -75.0f ? 2 : g_wifi_rssi >= -85.0f ? 1 : 0;
    static const uint32_t wifi_cp[] = {0xE931, 0xE931, 0xE932, 0xE933, 0xE934};
    draw_cp(rx, (TOP_H - icons20.lineHeight) / 2, icons20, level == 0 ? theme::ERR : theme::DIM, wifi_cp[level], 2);
  }
  rx -= 20 + 14;
  // Battery: fill + percent
  const int pct = g_bat_valid ? static_cast<int>(clamp(static_cast<int>(g_bat_pct + 0.5f), 0, 100)) : -1;
  if (pct >= 0) {
    char b[8];
    snprintf(b, sizeof(b), "%d%%", pct);
    const int bw = text_width(font14, b);
    g_canvas.text_top(rx, (TOP_H - font14.lineHeight) / 2, font14, theme::DIM, b, 2);
    rx -= bw + 6;
    const int bx = rx - 28, by = (TOP_H - 14) / 2;
    g_canvas.fill_round_rect(bx, by, 28, 14, 3, theme::DIM);
    g_canvas.fill_round_rect(bx + 2, by + 2, 24, 10, 1, theme::BG);
    const int fill_w = std::max(1, 22 * pct / 100);
    const uint16_t bc = pct >= 45 ? theme::OK : pct >= 20 ? theme::WARN : theme::ERR;
    g_canvas.fill_round_rect(bx + 3, by + 3, fill_w, 8, 1, bc);
    g_canvas.rect(bx + 28, by + 4, 2, 6, theme::DIM);
  }
}

inline void draw_bottom_nav() {
  g_canvas.reset_clip();
  const int y0 = H - NAV_H;
  g_canvas.rect(0, y0, W, NAV_H, theme::BG);
  g_canvas.rect(0, y0, W, 1, theme::BORDER);
  int nav_count = 0;
  for (const auto &p : g_pages)
    if (p.nav) nav_count++;
  const int nav_right = W - 80;
  if (nav_count > 0) {
    const int seg = nav_right / nav_count;
    int idx = 0;
    for (int pi = 0; pi < static_cast<int>(g_pages.size()); pi++) {
      const Page &p = g_pages[pi];
      if (!p.nav) continue;
      const int x0 = idx * seg, sw = (idx == nav_count - 1) ? (nav_right - x0) : seg;
      const bool active = pi == g_page;
      if (active) {
        g_canvas.rect(x0, y0 + 1, sw, NAV_H - 1, theme::CARD);
        g_canvas.rect(x0, y0 + 1, sw, 3, theme::ACC);
      }
      const uint32_t icp = find_icon_cp(p.icon);
      const int iw = icp ? 36 : 0;
      const int gap = icp && !p.title.empty() ? 8 : 0;
      const int tw = text_width(font22, p.title);
      const int total = iw + gap + tw;
      int x = x0 + (sw - total) / 2;
      if (icp) {
        draw_cp(x, y0 + (NAV_H - mdi36.lineHeight) / 2, mdi36, active ? theme::ACC : theme::DIM, icp);
        x += iw + gap;
      }
      g_canvas.text_top(x, y0 + (NAV_H - font22.lineHeight) / 2, font22, active ? theme::FG : theme::DIM, p.title);
      idx++;
    }
  }
  // sleep button
  g_canvas.rect(W - 80, y0 + 1, 1, NAV_H - 1, theme::BORDER);
  draw_cp(W - 40, y0 + (NAV_H - mdi36.lineHeight) / 2, mdi36, theme::DIM, 0x0F0425, 1);
}

// -------------------------------------------------------------- cards

inline void draw_generic_card(const Card &c, const CardRect &r) {
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  const std::string state = state_of(c.entity);
  const bool unavailable = is_unavailable(state) && c.type != "action";
  const bool on = c.type == "toggle" && is_active_state(state);
  uint16_t bg = theme::CARD, border = theme::BORDER, icon_col = theme::ACC;
  if (c.type == "toggle" && on) { bg = theme::CARD2; border = theme::ACC; icon_col = theme::ACC; }
  if (unavailable) { icon_col = theme::TRK; border = theme::BRD2; }
  g_canvas.card(x, y, w, h, 12, bg, border, 1);
  const uint32_t cp = card_icon_cp(c);
  draw_cp(x + 14, y + 12, mdi36, icon_col, cp);

  std::string value;
  if (c.type == "sensor" || c.type == "chart") value = format_sensor(c.entity);
  else if (c.type == "toggle") value = unavailable ? "н/д" : (on ? "Увімк" : "Вимк");
  else if (c.type == "subpage") {
    value.clear();
  }
  if (!value.empty()) {
    const std::string v = ellipsize(font22, value, std::max(20, w - 80));
    g_canvas.text_top(x + w - 14, y + 12, font22, (c.type == "toggle" && on) ? theme::ACC : theme::DIM, v, 2);
  }

  std::string label = c.label;
  if (c.type == "subpage" && label.empty()) {
    int target = atoi(c.entity.c_str());
    if (target >= 0 && target < static_cast<int>(g_pages.size())) label = g_pages[target].title;
  }
  const std::string lab = ellipsize(font22, label, std::max(20, w - 28));
  const int label_y = y + h - 14 - font22.lineHeight;
  // Charts draw the label themselves after measuring the stats text, so the
  // two cannot overlap on narrow cards.
  if (c.type != "chart")
    g_canvas.text_top(x + 14, label_y, font22, unavailable ? theme::DIM : theme::FG, lab);

  if (c.type == "chart") {
    float pts[120];
    int n = g_history[r.slot].points(pts);
    float lo = INFINITY, hi = -INFINITY;
    int known = 0;
    for (int k = 0; k < n; k++)
      if (!std::isnan(pts[k])) { lo = std::min(lo, pts[k]); hi = std::max(hi, pts[k]); known++; }
    const int cx0 = x + 14, cx1 = x + w - 14;
    // Leave room below the graph for the label + stats rows; ending at h-38
    // put the baseline at h-34, which crossed through the title text on 1-row
    // chart cards (home page). h-58 keeps the baseline above the label.
    const int cy0 = y + 56, cy1 = y + h - 58;
    if (known < 2) {
      g_canvas.text_top((cx0 + cx1) / 2, (cy0 + cy1) / 2 - font14.lineHeight / 2, font14, theme::DIM, "збираю дані…", 1);
    } else if (cx1 > cx0 && cy1 > cy0) {
      const float mid = (lo + hi) / 2;
      const float span = std::max(hi - lo, std::max(std::fabs(mid) * 0.02f, 0.1f));
      const float mn = mid - span * 0.6f, mx = mid + span * 0.6f;
      int px = 0, py = 0;
      bool have = false;
      for (int k = 0; k < n; k++) {
        if (std::isnan(pts[k])) continue;
        const int qx = cx0 + (cx1 - cx0) * k / std::max(1, n - 1);
        const int qy = cy1 - static_cast<int>((pts[k] - mn) / (mx - mn) * (cy1 - cy0));
        g_canvas.pixel(qx, qy, theme::ACC);
        if (g_canvas.buf) {
          for (int oy = -1; oy <= 1; oy++)
            for (int ox = -1; ox <= 1; ox++)
              if (std::abs(ox) + std::abs(oy) <= 1) g_canvas.pixel(qx + ox, qy + oy, theme::ACC);
        }
        if (have) g_canvas.line(px, py, qx, qy, theme::ACC, 2);
        px = qx; py = qy; have = true;
      }
      g_canvas.rect(cx0, cy1 + 4, cx1 - cx0, 1, theme::BRD2);
    }
    std::string stats;
    if (known < 2) stats = "збираю дані…";
    else stats = "мін " + format_number(lo) + "  макс " + format_number(hi);
    const int stats_w = text_width(font14, stats);
    const bool show_stats = (w - 28 - stats_w - 12) >= 120;
    if (show_stats)
      g_canvas.text_top(x + w - 14, label_y + (font22.lineHeight - font14.lineHeight) / 2, font14,
                        theme::DIM, stats, 2);
    const int label_max_w = std::max(20, (w - 28) - (show_stats ? stats_w + 12 : 0));
    g_canvas.text_top(x + 14, label_y, font22, unavailable ? theme::DIM : theme::FG,
                      ellipsize(font22, lab, label_max_w));
  }
}

inline void draw_alarm_card(const Card &c, const CardRect &r) {
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  std::string text;
  AlarmLevel level = alarm_status(&text);
  g_canvas.card(x, y, w, h, 12, alarm_card_bg(level), alarm_card_border(level), 1);
  const uint32_t cp = card_icon_cp(c);
  const uint16_t ic = level == ALARM_RED ? theme::ERR : level == ALARM_YELLOW ? theme::WARN
                    : level == ALARM_CLEAR ? theme::OK : theme::DIM;
  draw_cp(x + 14, y + 12, mdi36, ic, cp);
  const std::string corner = c.label.empty() ? "Тривога" : c.label;
  g_canvas.text_top(x + w - 14, y + 12, font22, theme::DIM, ellipsize(font22, corner, w - 80), 2);
  const std::string lab = ellipsize(font22b, g_alarm_entities[0].empty() ? "Не налаштовано" : text, w - 28);
  g_canvas.text_top(x + 14, y + h - 14 - font22b.lineHeight, font22b, theme::FG, lab);
}

inline void draw_clock_card(const Card &c, const CardRect &r) {
  (void)c;
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  struct tm now;
  const bool synced = local_now(&now);
  char tb[8];
  if (synced) snprintf(tb, sizeof(tb), "%02d:%02d", now.tm_hour, now.tm_min);
  else snprintf(tb, sizeof(tb), "--:--");
  static const char *const kWeekdays[] = {"неділя", "понеділок", "вівторок", "середа", "четвер", "п'ятниця", "субота"};
  static const char *const kMonths[] = {"січня", "лютого", "березня", "квітня", "травня", "червня",
                                        "липня", "серпня", "вересня", "жовтня", "листопада", "грудня"};
  std::string date;
  if (synced) date = std::string(kWeekdays[now.tm_wday]) + ", " + std::to_string(now.tm_mday) + " " + kMonths[now.tm_mon];
  const AAFont *tf = &clock56;
  const AAFont *df = h >= 200 ? &font36b : &font22;
  const AAFont *candidates[] = {&clock56, &clock110, &clock200};
  for (const AAFont *f : candidates) {
    const AAFont *cand_date = (f == &clock200) ? &font36b : (f == &clock110) ? &font14 : (h >= 200 ? &font36b : &font22);
    const int dh = date.empty() ? 0 : cand_date->lineHeight;
    if (text_width(*f, "00:00") <= w - 16 && f->lineHeight + dh <= h - 4) {
      tf = f;
      df = cand_date;
    }
  }
  const int dh = date.empty() ? 0 : df->lineHeight;
  const int total = tf->lineHeight + dh;
  const int y0 = y + (h - total) / 2;
  g_canvas.text_top(x + w / 2, y0, *tf, theme::FG, tb, 1);
  if (!date.empty()) g_canvas.text_top(x + w / 2, y0 + tf->lineHeight, *df, theme::DIM, date, 1);
}

inline void draw_map_card(const Card &c, const CardRect &r) {
  (void)c;
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  g_canvas.card(x, y, w, h, 12, theme::BLACK, theme::BORDER, 1);
  const int inset = 4;
  const int legend_h = (w >= 180 && h >= 120) ? 26 : 0;
  const int map_x = x + inset, map_y = y + inset;
  const int map_w = w - 2 * inset, map_h = h - 2 * inset - legend_h;
  if (map_w > 0 && map_h > 0 && ensure_map_image(map_w, map_h, map_w >= 380, -1)) {
    g_canvas.blit(g_map_buf, map_w, map_h, map_x, map_y);
    draw_home_marker(map_x, map_y, map_w, map_h, map_w >= 380);
  }
  if (legend_h > 0) {
    const uint16_t cols[3] = {panel_map::C_CLEAR, panel_map::C_YELLOW, panel_map::C_RED};
    const char *names[3] = {"Спокій", "Загроза", "Тривога"};
    int total = 0;
    for (int i = 0; i < 3; i++) total += 10 + 6 + text_width(font14, names[i]) + (i < 2 ? 14 : 0);
    int lx = x + (w - total) / 2;
    const int ly = y + h - legend_h - 2;
    for (int i = 0; i < 3; i++) {
      g_canvas.fill_round_rect(lx, ly + (font14.lineHeight - 10) / 2, 10, 10, 2, cols[i]);
      lx += 16;
      g_canvas.text_top(lx, ly, font14, theme::DIM, names[i]);
      lx += text_width(font14, names[i]) + 14;
    }
    if (w >= 300) {
      const std::string name = strip_oblast(panel_map::home_oblast_name());
      const uint8_t lv = panel_map::home_oblast_level();
      const uint16_t dotc = panel_map::level_color(lv);
      const std::string lvl = panel_map::level_text(lv);
      const int bx = x + 10, bw = std::min(w - 20, 180), bh = 58;
      const int by = y + h - legend_h - 8 - bh;
      g_canvas.card(bx, by, bw, bh, 8, theme::CARD2, theme::BORDER, 1);
      g_canvas.text_top(bx + 10, by + 6, font14, theme::DIM, "Домашній");
      g_canvas.text_top(bx + 10, by + 19, font22, theme::FG, ellipsize(font22, name, bw - 20));
      g_canvas.fill_round_rect(bx + 10, by + 45, 8, 8, 4, dotc);
      g_canvas.text_top(bx + 23, by + 40, font14, theme::DIM, lvl);
    }
  }
}

inline void draw_outages_card(const Card &c, const CardRect &r) {
  (void)c;
  using namespace panel_airmon;
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  g_canvas.card(x, y, w, h, 12, theme::CARD, theme::BORDER, 1);
  const int pad = 14;
  const int cw = w - 2 * pad, ch = h - 2 * pad;
  const bool large = cw >= 300 && ch >= 170;
  const AAFont &fb = large ? font22 : font14;
  const AAFont &fs = font14;
  const Outages &o = g_outages;
  if (!o.valid) {
    const char *msg = panel_airmon::configured() ? "Завантаження..." : "Не налаштовано";
    g_canvas.text_top(x + pad, y + pad, font22, theme::DIM, msg);
    return;
  }
  struct tm t;
  const bool have_time = local_now(&t);
  const int now_sec = have_time ? t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec : -1;
  const int lh = fb.lineHeight;
  const int slh = fs.lineHeight;
  bool show_title = ch >= 115 && cw >= 180;
  bool show_next = ch >= 100;
  bool show_labels = ch >= 190;
  bool show_upd = ch >= 205;
  const bool show_time = cw >= 280;
  int yrel = 0;
  const int y_title = yrel;
  if (show_title) yrel += lh + 2;
  const int y_hours = yrel;
  yrel += lh + 6;
  const int bar_y = yrel;
  auto total_extra = [&]() {
    int used = BAR_MARKER_H + BAR_TOMORROW_GAP + BAR_TOMORROW_H + 4;
    if (show_labels) used += slh + 4;
    if (show_next) used += lh + 4;
    if (show_upd) used += slh;
    return used;
  };
  while (bar_y + 16 + total_extra() > ch && show_upd) show_upd = false;
  while (bar_y + 16 + total_extra() > ch && show_labels) show_labels = false;
  while (bar_y + 16 + total_extra() > ch && show_next) show_next = false;
  const int max_bar = large ? std::min(110, std::max(24, ch * 70 / 240)) : 70;
  const int bar_h = std::max(16, std::min(max_bar, ch - bar_y - total_extra()));
  const int total_used = bar_y + bar_h + total_extra();
  const int shift = total_used < ch ? (ch - total_used) / 2 : 0;
  if (show_title) {
    std::string title = o.group;
    if (!o.region.empty()) title += " · " + o.region;
    g_canvas.text_top(x + pad, y + pad + y_title + shift, fb, theme::DIM, ellipsize(fb, title, cw));
  }
  g_canvas.text_top(x + pad, y + pad + y_hours + shift, fb, theme::FG,
                    ellipsize(fb, "Без світла: " + format_number(o.outage_hours) + " год", show_time ? cw - 64 : cw));
  if (show_time && have_time) {
    char tb[8];
    snprintf(tb, sizeof(tb), "%02d:%02d", t.tm_hour, t.tm_min);
    g_canvas.text_top(x + w - pad, y + pad + y_hours + shift, fb, theme::ACC, tb, 2);
  }
  draw_outage_bar(x + pad, y + pad + bar_y + shift, cw, bar_h, now_sec, o.tomorrow_n > 0, theme::CARD);
  int y_after = y + pad + bar_y + shift + bar_image_height(bar_h) + 4;
  if (show_labels) {
    const int n = o.today_n > 0 ? o.today_n : 24;
    const int step = n >= 48 ? 12 : 6;
    for (int k = 0; k < 5; k++) {
      std::string label = k == 4 ? std::string("24:00") : slot_label(std::min(k * step, n - 1), o.slot_minutes);
      const int px = x + pad + cw * k / 4;
      g_canvas.text_top(px, y_after, fb, theme::DIM, label, k == 0 ? 0 : (k == 4 ? 2 : 1));
    }
    y_after += slh + 4;
  }
  if (show_next) {
    std::string next = "Світло є";
    if (!o.next_start.empty()) {
      next = (o.next_active ? "Зараз " : "Наступне ") + o.next_start;
      if (!o.next_end.empty()) next += "–" + o.next_end;
    }
    g_canvas.text_top(x + pad, y_after, fb, o.next_active ? theme::ERR : theme::FG, ellipsize(fb, next, cw));
    y_after += lh + 4;
  }
  if (show_upd) {
    const long age_min = static_cast<long>(age_s(o.fetched_ms) / 60);
    const long stale = std::max(3L, static_cast<long>(panel_airmon::config().outages_ms / 60000UL * 2UL));
    std::string upd;
    bool stale_now = false;
    if (o.updated_epoch > 0) {
      struct tm ut;
      localtime_r(&o.updated_epoch, &ut);
      char hhmm[8];
      snprintf(hhmm, sizeof(hhmm), "%02d:%02d", ut.tm_hour, ut.tm_min);
      upd = std::string("Оновлено ") + hhmm;
      stale_now = age_min > stale;
      if (stale_now) upd += " · застаріло";
    } else {
      upd = age_min <= 0 ? "Оновлено щойно" : "Оновлено " + std::to_string(age_min) + " хв тому";
      stale_now = age_min > stale;
    }
    g_canvas.text_top(x + pad, y_after, fs, stale_now ? theme::WARN : theme::DIM, ellipsize(fs, upd, cw));
  }
}

inline void draw_weather_card(const Card &c, const CardRect &r) {
  (void)c;
  using namespace panel_airmon;
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  g_canvas.card(x, y, w, h, 12, theme::CARD, theme::BORDER, 1);
  const int pad = 14;
  const int cw = w - 2 * pad, ch = h - 2 * pad;
  const Weather &wx = g_weather;
  if (!wx.valid) {
    g_canvas.text_top(x + pad, y + pad, font22, theme::DIM, configured() ? "Завантаження..." : "Не налаштовано");
    return;
  }
  const bool large = cw >= 300 && ch >= 230;
  if (!large) {
    const int isz = std::max(28, std::min(44, ch / 2));
    draw_weather_icon(x + pad, y + pad, isz, wx.icon, wx.is_day, theme::CARD);
    g_canvas.text_top(x + w - pad, y + pad - 4, font36, theme::FG, deg_text(wx.temp), 2);
    g_canvas.text_top(x + pad, y + pad + isz + 2, font22, theme::FG, ellipsize(font22, wx.text, cw));
    std::string det = "Відчувається " + deg_text(wx.feels) + " · " +
                      (wx.humidity >= 0 ? std::to_string(wx.humidity) + "%" : std::string("—")) + " · " +
                      (std::isnan(wx.wind) ? std::string("—") : format_number(wx.wind)) + " м/с";
    if (ch >= isz + 44)
      g_canvas.text_top(x + pad, y + pad + isz + 26, font14, theme::DIM, ellipsize(font14, det, cw));
    return;
  }
  const int icon_sz = ch >= 360 ? 88 : 64;
  draw_weather_icon(x + pad, y + pad, icon_sz, wx.icon, wx.is_day, theme::CARD);
  g_canvas.text_top(x + w - pad, y + pad - 10, font60, theme::FG, deg_text(wx.temp), 2);
  int yy = y + pad + icon_sz + 4;
  g_canvas.text_top(x + pad, yy, font22, theme::FG, ellipsize(font22, wx.text, cw));
  yy += font22.lineHeight + 2;
  std::string det = "Відчувається " + deg_text(wx.feels) + " · " +
                    (wx.humidity >= 0 ? std::to_string(wx.humidity) + "%" : std::string("—")) + " · " +
                    (std::isnan(wx.wind) ? std::string("—") : format_number(wx.wind)) + " м/с";
  g_canvas.text_top(x + pad, yy, font14, theme::DIM, ellipsize(font14, det, cw));
  yy += font14.lineHeight + 8;
  g_canvas.rect(x + pad, yy, cw, 1, theme::BRD2);
  yy += 10;
  const int dsz = ch >= 360 ? 40 : 32;
  for (int k = 0; k < 3; k++) {
    const int d = k + 1;
    if (d >= wx.ndays) break;
    const Day &day = wx.days[d];
    const int cx = x + pad + cw * (k * 2 + 1) / 6;
    draw_weather_icon(cx - dsz / 2, yy, dsz, day.icon, true, theme::CARD);
    g_canvas.text_top(cx, yy + dsz + 2, font22, theme::FG, day.label, 1);
    const std::string temps = deg_text(day.tmax) + " " + deg_text(day.tmin);
    g_canvas.text_top(cx, yy + dsz + 4 + font22.lineHeight, font14, theme::DIM, temps, 1);
  }
  std::string upd = "Погода · оновлено " + age_text(true, wx.fetched_ms) + " · Open-Meteo";
  g_canvas.text_top(x + pad, y + h - pad - font14.lineHeight, font14, theme::DIM, ellipsize(font14, upd, cw));
}

inline void draw_info_card(const Card &c, const CardRect &r) {
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  g_canvas.card(x, y, w, h, 12, theme::CARD, theme::BORDER, 1);
  const bool large = (w - 28) >= 300 && (h - 28) >= 170;
  const AAFont &f = large ? font22 : font14;
  int yy = y + 14;
  std::string wifi = g_wifi_valid ? "Wi-Fi: " + std::to_string(static_cast<int>(std::lround(g_wifi_rssi))) + " dBm" : "Wi-Fi: н/д";
  std::string lines[4] = {wifi, "Тривоги: " + age_text(panel_map::g_valid, panel_map::g_updated),
                          "Погода: " + age_text(panel_airmon::g_weather.valid, panel_airmon::g_weather.fetched_ms),
                          "Відключення: " + age_text(panel_airmon::g_outages.valid, panel_airmon::g_outages.fetched_ms)};
  const uint16_t cols[4] = {theme::FG, theme::DIM, theme::DIM, theme::DIM};
  for (int k = 0; k < 4; k++) {
    g_canvas.text_top(x + 14, yy, f, cols[k], ellipsize(f, lines[k], w - 28));
    yy += f.lineHeight + 4;
  }
  const std::string title = c.label.empty() ? "Інфо" : c.label;
  g_canvas.text_top(x + 14, y + h - 14 - font22.lineHeight, font22, theme::DIM, ellipsize(font22, title, w - 28));
}

// Shared geometry for the on-panel display settings card (drawing + hit test).
struct SettingsLayout {
  int pad = 10;
  int title_h = 0;
  int row_y0 = 0;
  int row_h = 24;
  int btn = 24;
  int btn_gap = 6;
  int value_w = 54;
};

inline SettingsLayout settings_layout(int w, int h) {
  SettingsLayout L;
  const bool compact = (h < 260 || w < 360);
  L.pad = compact ? 10 : 14;
  L.title_h = (h >= 190 && w >= 240) ? (compact ? 24 : 32) : 0;
  const int avail = h - 2 * L.pad - L.title_h;
  L.row_h = std::max(20, avail / 4);
  L.row_y0 = L.pad + L.title_h;
  L.btn = std::min(L.row_h - 6, compact ? 28 : 38);
  if (L.btn < 18) L.btn = std::max(16, L.row_h - 4);
  L.btn_gap = compact ? 5 : 8;
  L.value_w = compact ? 50 : 74;
  return L;
}

inline std::string format_timeout_value(int s) {
  char buf[24];
  if (s < 60) snprintf(buf, sizeof(buf), "%d с", s);
  else if (s % 60 == 0) snprintf(buf, sizeof(buf), "%d хв", s / 60);
  else snprintf(buf, sizeof(buf), "%d с", s);
  return buf;
}

inline void draw_settings_card(const Card &c, const CardRect &r) {
  const int x = r.x, y = r.y, w = r.w, h = r.h;
  g_canvas.card(x, y, w, h, 12, theme::CARD, theme::BORDER, 1);
  const SettingsLayout L = settings_layout(w, h);
  const bool compact = (h < 260 || w < 360);
  const AAFont &f = compact ? font14 : font22;
  if (L.title_h > 0) {
    const AAFont &ft = L.title_h >= 30 ? font22b : font14;
    const std::string title = c.label.empty() ? "Налаштування" : c.label;
    g_canvas.text_top(x + L.pad, y + L.pad + (L.title_h - ft.lineHeight) / 2, ft, theme::ACC,
                      ellipsize(ft, title, w - 2 * L.pad));
  }
  const int right = x + w - L.pad;
  const int plus_x = right - L.btn;
  const int value_x = plus_x - L.btn_gap - L.value_w;
  const int minus_x = value_x - L.btn_gap - L.btn;
  const int row3_gap = L.btn_gap;
  const int row3_half = (w - 2 * L.pad - row3_gap) / 2;
  const int row3_left_x = x + L.pad;
  const int row3_right_x = x + L.pad + row3_half + row3_gap;

  for (int row = 0; row < 4; row++) {
    const int ry = y + L.row_y0 + row * L.row_h;
    if (row > 0) g_canvas.rect(x + L.pad, ry, w - 2 * L.pad, 1, theme::BRD2);
    const int cy = ry + (L.row_h - f.lineHeight) / 2;
    if (row == 3) {
      // Last row: two side-by-side toggles — antiburn on the left, auto page
      // rotation on the right.
      const int by = ry + (L.row_h - L.btn) / 2;
      auto toggle = [&](int bx, int bw, bool on, const char *full, const char *short_label) {
        const uint16_t bg = on ? theme::CARD2 : theme::CARD;
        const uint16_t border = on ? theme::ACC : theme::BORDER;
        g_canvas.card(bx, by, bw, L.btn, 8, bg, border, 1);
        std::string txt = std::string(full) + (on ? ": Увімк" : ": Вимк");
        std::string short_txt = std::string(short_label) + (on ? ": Увімк" : ": Вимк");
        if (text_width(f, txt) > bw - 12) txt = short_txt;
        if (text_width(f, txt) > bw - 8) txt = ellipsize(f, txt, bw - 8);
        g_canvas.text_top(bx + (bw - text_width(f, txt)) / 2, by + (L.btn - f.lineHeight) / 2, f,
                          on ? theme::ACC : theme::DIM, txt);
      };
      toggle(row3_left_x, row3_half, g_scr_antiburn,
             compact ? "Антивигорання" : "Захист від вигорання", "Антивигор.");
      toggle(row3_right_x, row3_half, g_scr_page_rotation, "Автоперемикання", "Ротація");
      continue;
    }
    const int label_right = minus_x - 6;
    const int label_w = label_right - (x + L.pad);
    const char *label;
    if (row == 0) label = "Яскравість";
    else if (row == 1) label = "Таймер сну";
    else label = "Межа затемн.";
    if (!compact) {
      if (row == 1) label = "Таймер затемнення";
      else if (row == 2) label = "Межа затемнення";
    }
    if (label_w > 0) g_canvas.text_top(x + L.pad, cy, f, theme::DIM, ellipsize(f, label, label_w));

    const int by = ry + (L.row_h - L.btn) / 2;
    auto button = [&](int bx) {
      g_canvas.card(bx, by, L.btn, L.btn, 8, theme::CARD2, theme::BORDER, 1);
    };
    button(minus_x);
    button(plus_x);
    const int mcx = minus_x + L.btn / 2, mcy = by + L.btn / 2;
    g_canvas.rect(mcx - 6, mcy - 1, 12, 2, theme::FG);
    const int pcx = plus_x + L.btn / 2;
    g_canvas.rect(pcx - 6, mcy - 1, 12, 2, theme::FG);
    g_canvas.rect(pcx - 1, mcy - 6, 2, 12, theme::FG);
    std::string value;
    if (row == 0) value = std::to_string(static_cast<int>(std::lround(g_scr_brightness_pct))) + "%";
    else if (row == 1) value = format_timeout_value(g_scr_timeout_s);
    else value = std::to_string(static_cast<int>(std::lround(g_scr_dim_pct))) + "%";
    g_canvas.text_top(value_x + L.value_w, cy, f, theme::FG, value, 2);
  }
}

inline void draw_card(const Card &c, const CardRect &r) {
  if (c.type == "clock") draw_clock_card(c, r);
  else if (c.type == "alarm") draw_alarm_card(c, r);
  else if (c.type == "map") draw_map_card(c, r);
  else if (c.type == "outages") draw_outages_card(c, r);
  else if (c.type == "weather") draw_weather_card(c, r);
  else if (c.type == "info") draw_info_card(c, r);
  else if (c.type == "settings") draw_settings_card(c, r);
  else draw_generic_card(c, r);
}

// -------------------------------------------------------------- overlays

inline void draw_outage_period_column(int x, int y, int w, const char *title, const uint8_t *slots, int n,
                                      int slot_minutes, uint8_t kind, uint16_t color, int max_bottom) {
  std::string out = std::string(title) + "\n";
  panel_airmon::Period ps[panel_airmon::MAX_SLOTS];
  const int count = panel_airmon::compute_periods(slots, n, ps, panel_airmon::MAX_SLOTS);
  bool any = false;
  for (int k = 0; k < count; k++) {
    if (ps[k].kind != kind) continue;
    out += panel_airmon::slot_boundary_label(ps[k].start, slot_minutes) + "–" +
           panel_airmon::slot_boundary_label(ps[k].end, slot_minutes) + " · " +
           panel_airmon::period_hours_text(ps[k].start, ps[k].end, slot_minutes) + " год\n";
    any = true;
  }
  if (!any) out += "—\n";
  while (!out.empty() && out.back() == '\n') out.pop_back();
  g_canvas.set_clip(x, y, w, std::max(0, max_bottom - y));
  g_canvas.text_wrapped(x, y, w, font14.lineHeight, font14, color, out);
  g_canvas.reset_clip();
}

inline int outage_day_lines(const uint8_t *slots, int n, int slot_minutes) {
  using namespace panel_airmon;
  (void) slot_minutes;
  Period ps[MAX_SLOTS];
  const int count = compute_periods(slots, n, ps, MAX_SLOTS);
  int outages = 0, power = 0;
  for (int k = 0; k < count; k++) {
    if (ps[k].kind == ST_OUTAGE) outages++;
    else if (ps[k].kind == ST_POWER) power++;
  }
  // Header + at least one line ("—") + the larger of the two columns.
  return 1 + std::max(1, std::max(outages, power));
}

inline void draw_outages_overlay() {
  using namespace panel_airmon;
  const int oy = CONTENT_Y;
  g_canvas.reset_clip();
  g_canvas.rect(0, oy, W, CONTENT_H, theme::BG);
  g_canvas.set_clip(0, oy, W, CONTENT_H);
  const int left_w = 600, right_x = 644, right_w = 360;
  const Outages &o = g_outages;
  g_canvas.text_top(20, oy + 10, font22b, theme::ACC, "Відключення");
  std::string sub = o.group;
  const char *reg = panel_airmon::g_history.region_name[0] ? panel_airmon::g_history.region_name : o.region.c_str();
  if (reg && *reg) sub += std::string(" · ") + reg;
  if (!o.date.empty()) sub += " · " + o.date;
  g_canvas.text_top(20, oy + 38, font14, theme::DIM, ellipsize(font14, sub, left_w));
  draw_close_button(W - 14 - 46, oy + 14);

  const bool has_att = o.valid && !o.attention.empty();
  int y = oy + 60;
  if (has_att) {
    g_canvas.set_clip(20, y, left_w, 38);
    g_canvas.text_wrapped(20, y, left_w, font14.lineHeight, font14, theme::WARN,
                          "Повідомлення ДТЕК: " + o.attention, 0, 2);
    g_canvas.reset_clip();
    y += 42;
  }
  if (!o.valid) {
    g_canvas.text_top(20, y, font22, theme::DIM, configured() ? "Завантаження..." : "Не налаштовано");
    g_canvas.text_top(20, y + 30, font22, theme::DIM, "Графік відключень ще не завантажено");
  } else {
    struct tm t;
    const bool have_time = local_now(&t);
    const int now_sec = have_time ? t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec : -1;
    g_canvas.text_top(20, y, font22, theme::FG, "Без світла: " + format_number(o.outage_hours) + " год");
    if (have_time) {
      char tb[8];
      snprintf(tb, sizeof(tb), "%02d:%02d", t.tm_hour, t.tm_min);
      g_canvas.text_top(20 + left_w, y, font22, theme::ACC, tb, 2);
    }
    std::string next = "Світло є";
    if (!o.next_start.empty()) {
      next = (o.next_active ? "Зараз " : "Наступне ") + o.next_start;
      if (!o.next_end.empty()) next += "–" + o.next_end;
    }
    g_canvas.text_top(20, y + 30, font22, o.next_active ? theme::ERR : theme::FG, next);
    const int bar_y = y + 62;
    const int bar_h = 64;
    const int img_h = bar_image_height(bar_h);
    draw_outage_bar(20, bar_y, left_w, bar_h, now_sec, o.tomorrow_n > 0, theme::BG);
    const int labels_y = bar_y + img_h + 4;
    const int n = o.today_n > 0 ? o.today_n : 24;
    const int step = n >= 48 ? 12 : 6;
    for (int k = 0; k < 5; k++) {
      std::string label = k == 4 ? std::string("24:00") : slot_label(std::min(k * step, n - 1), o.slot_minutes);
      const int px = 20 + left_w * k / 4;
      g_canvas.text_top(px, labels_y, font22, theme::DIM, label, k == 0 ? 0 : (k == 4 ? 2 : 1));
    }
    const int per_y = labels_y + 26 + 10;
    const int period_bottom = oy + CONTENT_H - 16;
    const int line_h = font14.lineHeight;
    const int gap_h = 4;
    const bool has_tomorrow = o.tomorrow_n > 0;
    const int today_lines = outage_day_lines(o.today, o.today_n, o.slot_minutes);
    const int tomorrow_lines = has_tomorrow ? outage_day_lines(o.tomorrow, o.tomorrow_n, o.slot_minutes) : 0;
    const int avail_h = period_bottom - per_y;
    int total_lines = (avail_h - (has_tomorrow ? gap_h : 0)) / line_h;
    if (total_lines >= 2) {
      // Split the remaining height between today and tomorrow, favouring the
      // day with more periods when both do not fit at full length. This keeps
      // tomorrow's schedule visible even if today has many rows.
      int alloc_today = today_lines;
      int alloc_tomorrow = tomorrow_lines;
      if (has_tomorrow && today_lines + tomorrow_lines > total_lines) {
        const int base_today = std::min(today_lines, 2);
        const int base_tomorrow = std::min(tomorrow_lines, 2);
        if (base_today + base_tomorrow >= total_lines) {
          alloc_today = std::max(1, total_lines / 2);
          alloc_tomorrow = std::max(1, total_lines - alloc_today);
        } else {
          const int rem = total_lines - base_today - base_tomorrow;
          const int need_today = today_lines - base_today;
          const int need_tomorrow = tomorrow_lines - base_tomorrow;
          const int total_need = need_today + need_tomorrow;
          int extra_today = total_need > 0 ? (rem * need_today + total_need / 2) / total_need : 0;
          extra_today = std::min(extra_today, need_today);
          int extra_tomorrow = std::min(need_tomorrow, rem - extra_today);
          extra_today = std::min(need_today, extra_today + (rem - extra_today - extra_tomorrow));
          alloc_today = base_today + extra_today;
          alloc_tomorrow = base_tomorrow + extra_tomorrow;
        }
      } else if (today_lines > total_lines) {
        alloc_today = total_lines;
      }
      const int today_bottom = per_y + alloc_today * line_h;
      const int col_w = (left_w - 16) / 2;
      draw_outage_period_column(20, per_y, col_w, "Сьогодні · відключення", o.today, o.today_n,
                                o.slot_minutes, ST_OUTAGE, theme::ERR, today_bottom);
      draw_outage_period_column(20 + col_w + 16, per_y, col_w, "Сьогодні · світло", o.today, o.today_n,
                                o.slot_minutes, ST_POWER, theme::OK, today_bottom);
      if (has_tomorrow) {
        const int ty = today_bottom + gap_h;
        const int tomorrow_bottom = std::min(period_bottom, ty + alloc_tomorrow * line_h);
        if (ty + line_h <= period_bottom) {
          draw_outage_period_column(20, ty, col_w, "Завтра · відключення", o.tomorrow, o.tomorrow_n,
                                    o.slot_minutes, ST_OUTAGE, theme::ERR, tomorrow_bottom);
          draw_outage_period_column(20 + col_w + 16, ty, col_w, "Завтра · світло", o.tomorrow, o.tomorrow_n,
                                    o.slot_minutes, ST_POWER, theme::OK, tomorrow_bottom);
        }
      } else {
        const int ty = today_bottom + gap_h;
        if (ty + line_h <= period_bottom)
          g_canvas.text_top(20 + col_w + 16, ty, font14, theme::OK, "Завтра · графік не опубліковано");
      }
    }
  }
  // History column
  g_canvas.text_top(right_x, oy + 10, font22b, theme::FG, "Історія змін");
  const auto &hist = panel_airmon::g_history;
  int hy = oy + 10 + font22b.lineHeight + 10;
  const int bottom = oy + CONTENT_H - 16;
  if (!hist.valid) {
    g_canvas.text_top(right_x, hy, font14, theme::DIM,
                      hist.http != 0 ? "Історія змін недоступна" : "Історія змін завантажується...");
  } else if (hist.count == 0) {
    g_canvas.text_top(right_x, hy, font14, theme::DIM, "Історія змін порожня");
  } else {
    for (int k = 0; k < hist.count && hy < bottom; k++) {
      const HistoryItem &it = hist.items[k];
      uint16_t color = theme::WARN;
      const char *kind = "змінено";
      if (!strcmp(it.kind, "appeared")) { color = theme::OK; kind = "з'явився"; }
      else if (!strcmp(it.kind, "removed")) { color = theme::ERR; kind = "зник"; }
      char meta[80];
      time_t ts = panel_airmon::parse_iso_epoch(it.changed_at);
      if (ts > 0) {
        struct tm lt;
        localtime_r(&ts, &lt);
        snprintf(meta, sizeof(meta), "%02d.%02d %02d:%02d · %s", lt.tm_mday, lt.tm_mon + 1, lt.tm_hour, lt.tm_min, kind);
      } else {
        snprintf(meta, sizeof(meta), "%s · %s", it.day[0] ? it.day : "—", kind);
      }
      std::string summary = safe_history_summary(it.summary);
      if (summary.empty()) summary = "—";
      const std::string body = summary + "\n" + meta;
      g_canvas.set_clip(right_x, hy, right_w, std::max(0, bottom - hy));
      const int used = g_canvas.text_wrapped(right_x + 12, hy, right_w - 14, font14.lineHeight, font14, theme::FG, body);
      g_canvas.reset_clip();
      g_canvas.rect(right_x, hy, 3, std::min(used, bottom - hy), color);
      hy += used + 8;
    }
  }
  g_canvas.reset_clip();
}

inline void draw_weather_overlay() {
  using namespace panel_airmon;
  const int oy = CONTENT_Y;
  g_canvas.reset_clip();
  g_canvas.rect(0, oy, W, CONTENT_H, theme::BG);
  g_canvas.set_clip(0, oy, W, CONTENT_H);
  const Weather &wx = g_weather;
  g_canvas.text_top(20, oy + 10, font22b, theme::ACC, "Погода");
  draw_close_button(W - 14 - 46, oy + 14);
  const int span = W - 40;
  if (!wx.valid) {
    g_canvas.text_top(20, oy + 38, font14, theme::DIM, configured() ? "Завантаження..." : "Не налаштовано");
    g_canvas.text_top(20, oy + 70, font22, theme::DIM, "Немає даних погоди");
    g_canvas.reset_clip();
    return;
  }
  g_canvas.text_top(20, oy + 38, font14, theme::DIM, ellipsize(font14, wx.point_name.empty() ? "Погода" : wx.point_name, W - 100));
  draw_weather_icon(20, oy + 58, 72, wx.icon, wx.is_day, theme::BG);
  g_canvas.text_top(104, oy + 52, font60, theme::FG, deg_text(wx.temp));
  g_canvas.text_top(222, oy + 62, font22b, theme::FG, wx.text);
  std::string stats = "Відчувається " + deg_text(wx.feels) + "   Вологість " +
                      (wx.humidity >= 0 ? std::to_string(wx.humidity) + "%" : std::string("—")) + "   Вітер " +
                      (std::isnan(wx.wind) ? std::string("—") : format_number(wx.wind)) + " м/с\nСхід " +
                      (wx.sunrise.empty() ? std::string("—") : wx.sunrise) + "   Захід " +
                      (wx.sunset.empty() ? std::string("—") : wx.sunset);
  g_canvas.text_wrapped(222, oy + 92, W - 250, font14.lineHeight, font14, theme::DIM, stats);
  g_canvas.text_top(20, oy + 146, font14, theme::DIM, "Найближчі 12 годин");
  const int col_w = span / HOURLY_MAX;
  for (int k = 0; k < HOURLY_MAX; k++) {
    if (k >= wx.nhours) break;
    const Hour &h = wx.hours[k];
    const int cx = 20 + k * col_w + col_w / 2;
    draw_weather_icon(cx - 13, oy + 163, 26, h.icon, h.is_day, theme::BG);
    const std::string lbl = h.time + "\n" + deg_text(h.temp) + "\n" + (h.pop >= 0 ? std::to_string(h.pop) + "%" : "—");
    int ly = oy + 192;
    const char *p = lbl.c_str();
    while (*p) {
      const char *e = strchr(p, '\n');
      std::string line = e ? std::string(p, e - p) : std::string(p);
      g_canvas.text_top(cx, ly, font14, theme::FG, line, 1);
      ly += font14.lineHeight;
      p = e ? e + 1 : p + strlen(p);
    }
  }
  g_canvas.text_top(20, oy + 256, font14, theme::DIM, "Прогноз на 4 дні");
  const int day_w = span / FORECAST_DAYS;
  for (int k = 0; k < FORECAST_DAYS; k++) {
    if (k >= wx.ndays) break;
    const Day &d = wx.days[k];
    const int cx = 20 + k * day_w + day_w / 2;
    draw_weather_icon(cx - 17, oy + 280, 34, d.icon, true, theme::BG);
    std::string lbl = d.label + "\n" + deg_text(d.tmax) + " / " + deg_text(d.tmin) + "\n" + d.text;
    if (d.pop >= 0) lbl += "\nопади " + std::to_string(d.pop) + "%";
    int ly = oy + 318;
    const char *p = lbl.c_str();
    while (*p) {
      const char *e = strchr(p, '\n');
      std::string line = e ? std::string(p, e - p) : std::string(p);
      g_canvas.text_top(cx, ly, font14, theme::FG, line, 1);
      ly += font14.lineHeight;
      p = e ? e + 1 : p + strlen(p);
    }
  }
  g_canvas.text_top(20, oy + CONTENT_H - 12 - font14.lineHeight, font14, theme::DIM,
                    "Оновлено " + age_text(true, wx.fetched_ms) + " · Open-Meteo (CC BY 4.0)");
  g_canvas.reset_clip();
}

inline void map_duration(int hromada, char *buf, size_t size) {
  buf[0] = 0;
  if (hromada < 0 || hromada >= MAP_HROMADAS || panel_map::g_since == nullptr || panel_map::g_since[hromada] == 0)
    return;
  const time_t now = ::time(nullptr);
  if (now <= 1700000000) return;
  const long minutes = static_cast<long>(now - static_cast<time_t>(panel_map::g_since[hromada])) / 60;
  if (minutes < 0) return;
  if (minutes >= 1440) snprintf(buf, size, "%ld д %ld год", minutes / 1440, minutes % 1440 / 60);
  else if (minutes >= 60) snprintf(buf, size, "%ld год %ld хв", minutes / 60, minutes % 60);
  else snprintf(buf, size, "%ld хв", minutes);
}

inline void draw_map_overlay() {
  const int oy = CONTENT_Y;
  const int legend_h = 26;
  const int map_h = CONTENT_H - legend_h;
  g_canvas.reset_clip();
  g_canvas.rect(0, oy, W, CONTENT_H, theme::BG);
  g_canvas.set_clip(0, oy, W, CONTENT_H);
  if (ensure_map_image(W, map_h, true, g_map_sel)) {
    g_canvas.blit(g_map_buf, W, map_h, 0, oy);
    draw_home_marker(0, oy, W, map_h, true);
  }
  if (g_map_sel < 0) {
    const uint16_t cols[3] = {panel_map::C_CLEAR, panel_map::C_YELLOW, panel_map::C_RED};
    const char *names[3] = {"Спокій", "Загроза", "Тривога"};
    int total = 0;
    for (int i = 0; i < 3; i++) total += 10 + 6 + text_width(font22, names[i]) + (i < 2 ? 18 : 0);
    int lx = (W - total) / 2;
    const int ly = oy + map_h + (legend_h - font22.lineHeight) / 2;
    for (int i = 0; i < 3; i++) {
      g_canvas.fill_round_rect(lx, ly + (font22.lineHeight - 10) / 2, 10, 10, 2, cols[i]);
      lx += 16;
      g_canvas.text_top(lx, ly, font22, theme::FG, names[i]);
      lx += text_width(font22, names[i]) + 18;
    }
    // home status box bottom-left above legend
    const int bx = 16, by = oy + map_h - 16 - 70, bw = 220, bh = 70;
    g_canvas.card(bx, by, bw, bh, 10, theme::CARD2, theme::BORDER, 1);
    g_canvas.text_top(bx + 12, by + 6, font14, theme::DIM, "Домашній");
    const std::string name = strip_oblast(panel_map::home_oblast_name());
    g_canvas.text_top(bx + 12, by + 20, font22b, theme::FG, ellipsize(font22b, name, bw - 24));
    const uint8_t lv = panel_map::home_oblast_level();
    g_canvas.fill_round_rect(bx + 12, by + 48, 10, 10, 5, panel_map::level_color(lv));
    g_canvas.text_top(bx + 28, by + 44, font14, theme::DIM, panel_map::level_text(lv));
  } else {
    const int hi = g_map_sel;
    char dur[40];
    map_duration(hi, dur, sizeof(dur));
    const std::string oblast = panel_map::oblast_name(MAP_HROMADA[hi].oblast);
    const std::string ob_short = strip_oblast(oblast);
    const std::string lvl = panel_map::level_text(panel_map::level_of(hi));
    std::string opts[4];
    opts[0] = oblast + " · " + lvl + (dur[0] ? " " + std::string(dur) : "");
    opts[1] = ob_short + " · " + lvl + (dur[0] ? " " + std::string(dur) : "");
    opts[2] = ob_short + (dur[0] ? " · " + std::string(dur) : " · " + lvl);
    opts[3] = dur[0] ? std::string(dur) : ob_short;
    const int info_w = 420, info_h = 78;
    const int ix = (W - info_w) / 2, iy = oy + CONTENT_H - info_h - 12;
    g_canvas.card(ix, iy, info_w, info_h, 12, theme::CARD2, theme::BORDER, 1);
    const uint16_t dotc = panel_map::level_color(panel_map::level_of(hi));
    g_canvas.fill_round_rect(ix + 16, iy + 16, 10, 10, 5, dotc);
    const std::string nm = ellipsize(font22b, MAP_HROMADA[hi].name, info_w - 48);
    g_canvas.text_top(ix + 32, iy + 10, font22b, theme::FG, nm);
    std::string sub = opts[3];
    for (const auto &candidate : opts) {
      if (text_width(font14, candidate) <= info_w - 28) {
        sub = candidate;
        break;
      }
    }
    g_canvas.text_top(ix + 14, iy + 40, font14, theme::DIM, ellipsize(font14, sub, info_w - 28));
  }
  draw_close_button(W - 14 - 46, oy + 14);
  g_canvas.reset_clip();
}


inline void draw_boot_screen() {
  g_canvas.reset_clip();
  g_canvas.clear(theme::BG);
  const int cx = W / 2, cy = 240;
  // logo mark: rounded frame + signal bars (like the Prospector admin logo)
  g_canvas.fill_round_rect(cx - 58, cy - 58, 116, 116, 28, theme::ACC);
  g_canvas.fill_round_rect(cx - 55, cy - 55, 110, 110, 26, theme::BG);
  g_canvas.fill_round_rect(cx - 24, cy - 12, 48, 24, 10, theme::ACC);
  g_canvas.circle(cx + 8, cy, 6, theme::ERR);
  g_canvas.text_top(cx, cy + 92, font36b, theme::FG, "Controll Panel", 1);
  const uint32_t now = esphome::millis();
  const float phase = static_cast<float>(now % 1000) * 0.006283f;
  for (int i = 0; i < 8; i++) {
    const float a = phase + i * 0.785398f;
    const int dx = static_cast<int>(cosf(a) * 22.0f);
    const int dy = static_cast<int>(sinf(a) * 22.0f);
    const uint8_t alpha = static_cast<uint8_t>(3 + (i * 12) / 8);
    g_canvas.circle(cx + dx, cy + 168 + dy, 4, blend565(theme::ACC, theme::BG, alpha));
  }
  g_canvas.text_top(cx, cy + 220, font14, theme::DIM, "Завантаження...", 1);
}

inline void draw_snow() {
  // Anti-burn-in static-like snow (animated when frame() keeps requesting redraw).
  uint32_t seed = esphome::millis() / 5 + 0x1234567u;
  for (int i = 0; i < 2600; i++) {
    seed = seed * 1664525u + 1013904223u;
    const int x = static_cast<int>((seed >> 8) % W);
    seed = seed * 1664525u + 1013904223u;
    const int y = static_cast<int>((seed >> 8) % H);
    seed = seed * 1664525u + 1013904223u;
    const uint8_t a = static_cast<uint8_t>(4 + ((seed >> 8) % 12));
    g_canvas.pixel(x, y, blend565(theme::WHITE, theme::BG, a));
    g_canvas.pixel((x + 1) % W, y, blend565(theme::WHITE, theme::BG, a));
  }
}

inline void draw_main_content() {
  g_canvas.reset_clip();
  g_canvas.rect(0, CONTENT_Y, W, CONTENT_H, alarm_page_bg(alarm_status()));
  const bool show_title = title_visible();
  const int title_y = CONTENT_Y + 12;
  if (show_title) {
    if (!g_nav_stack.empty()) {
      g_canvas.card(12, title_y, 80, 44, 10, theme::CARD2, theme::BORDER, 1);
      draw_cp(12 + 26, title_y + (44 - mdi36.lineHeight) / 2, mdi36, theme::FG, find_icon_cp("chevron-left"));
    }
    const int tx = g_nav_stack.empty() ? 24 : 104;
    g_canvas.text_top(tx, title_y + (44 - font22b.lineHeight) / 2, font22b, theme::FG,
                      ellipsize(font22b, g_pages[g_page].title, W - tx - 24));
  }
  int total_h = 0, gy = 0, gh = 0;
  auto rects = layout_cards(total_h, gy, gh);
  if (rects.empty()) {
    g_canvas.text_wrapped(24, gy + 8, W - 48, font22.lineHeight, font22, theme::DIM,
                          "На цій сторінці ще немає карток. Щоб додати картки, відкрийте IP-адресу панелі в браузері.");
    return;
  }
  const int ms = std::max(0, total_h - gh);
  g_scroll = clamp(g_scroll, 0, ms);
  g_canvas.set_clip(12, gy, W - 24, gh);
  for (const auto &r : rects) {
    CardRect rr = r;
    rr.y = r.y - g_scroll;
    if (rr.y + rr.h < gy || rr.y >= gy + gh) continue;
    draw_card(g_cards[rr.slot], rr);
  }
  g_canvas.reset_clip();
  if (ms > 0) {
    const int track_x = W - 8;
    const int bh = std::max(30, gh * gh / total_h);
    const int by = gy + (gh - bh) * g_scroll / ms;
    g_canvas.fill_round_rect(track_x, gy, 4, gh, 2, theme::BRD2);
    g_canvas.fill_round_rect(track_x, by, 4, bh, 2, theme::TRK);
  }
}

// Caller must hold panel_sync::mutex() (state is read while main loop / web
// task may update it). Flushing happens after releasing the lock.
inline void add_dirty_rect(std::vector<DrawRect> &rects, int x, int y, int w, int h) {
  const int x0 = std::max(0, x), y0 = std::max(0, y);
  const int x1 = std::min(W, x + w), y1 = std::min(H, y + h);
  if (x1 <= x0 || y1 <= y0) return;
  DrawRect r;
  r.x = x0; r.y = y0; r.w = x1 - x0; r.h = y1 - y0;
  rects.push_back(r);
}

inline void redraw_slot_locked(int slot, std::vector<DrawRect> &rects) {
  if (g_overlay != OV_NONE) return;  // overlays own the whole content area
  const Card &c = g_cards[slot];
  if (!c.valid() || c.page != g_page) return;
  int total_h = 0, gy = 0, gh = 0;
  auto all = layout_cards(total_h, gy, gh);
  CardRect r;
  bool found = false;
  for (const auto &it : all) {
    if (it.slot == slot) { r = it; found = true; break; }
  }
  if (!found) return;
  r.y -= g_scroll;
  const int x0 = std::max(r.x, 12), y0 = std::max(r.y, gy);
  const int x1 = std::min(r.x + r.w, W - 12), y1 = std::min(r.y + r.h, gy + gh);
  if (x0 >= x1 || y0 >= y1) return;
  const uint16_t bg = alarm_page_bg(alarm_status());
  g_canvas.set_clip(12, gy, W - 24, gh);
  // Clear the card rectangle (including transparent clock background); the
  // card renderer draws its own rounded body/border on top.
  g_canvas.rect(r.x, r.y, r.w, r.h, bg);
  draw_card(c, r);
  g_canvas.reset_clip();
  add_dirty_rect(rects, x0, y0, x1 - x0, y1 - y0);
}

inline void redraw_marker_locked(std::vector<DrawRect> &rects) {
  if (g_boot_done && g_overlay == OV_MAP) {
    const int map_h = CONTENT_H - 26;
    int cx = -1, cy = -1, ro = 0, ri = 0;
    panel_map::marker_pos(W, map_h, true, cx, cy, ro, ri);
    if (cx >= 0) {
      draw_home_marker(0, CONTENT_Y, W, map_h, true);
      add_dirty_rect(rects, cx - ro, CONTENT_Y + cy - ro, 2 * ro + 1, 2 * ro + 1);
    }
    return;
  }
  if (g_boot_done && g_overlay == OV_NONE) {
    int total_h = 0, gy = 0, gh = 0;
    auto all = layout_cards(total_h, gy, gh);
    for (const auto &r : all) {
      if (g_cards[r.slot].type != "map") continue;
      const int inset = 4;
      const int legend_h = (r.w >= 180 && r.h >= 120) ? 26 : 0;
      const int map_x = r.x + inset, map_y = r.y - g_scroll + inset;
      const int map_w = r.w - 2 * inset, map_h = r.h - 2 * inset - legend_h;
      if (map_w <= 0 || map_h <= 0) continue;
      const bool big = map_w >= 380;
      int cx = -1, cy = -1, ro = 0, ri = 0;
      panel_map::marker_pos(map_w, map_h, big, cx, cy, ro, ri);
      if (cx < 0) continue;
      const int x0 = std::max(map_x + cx - ro, 12), y0 = std::max(map_y + cy - ro, gy);
      const int x1 = std::min(map_x + cx + ro + 1, W - 12), y1 = std::min(map_y + cy + ro + 1, gy + gh);
      if (x0 >= x1 || y0 >= y1) continue;
      g_canvas.set_clip(12, gy, W - 24, gh);
      draw_home_marker(map_x, map_y, map_w, map_h, big);
      g_canvas.reset_clip();
      add_dirty_rect(rects, x0, y0, x1 - x0, y1 - y0);
    }
  }
}

inline bool render_frame_locked(const Dirty &d, std::vector<DrawRect> &rects, bool &full_update) {
  rects.clear();
  full_update = false;
  if (!g_canvas.ensure()) return false;
  g_canvas.reset_pace();
  if (!g_boot_done) {
    if (!g_boot_frame_drawn) {
      draw_boot_screen();
      g_boot_frame_drawn = true;
      add_dirty_rect(rects, 0, 0, W, H);
      full_update = true;
    }
    // Ignore background dirty events (airmon fetch, minute tick, etc.) while
    // the boot screen is shown: re-rendering/flipping the boot frame during
    // boot was causing PSRAM bursts and visible glitches on the boot screen.
    return true;
  }
  if (d.full) {
    g_canvas.reset_clip();
    // Top bar + nav + content/overlay each fill their own rectangles, so no
    // full-screen clear is needed here (saves a 1.2 MB PSRAM write burst).
    if (g_overlay == OV_MAP) draw_map_overlay();
    else if (g_overlay == OV_OUTAGES) draw_outages_overlay();
    else if (g_overlay == OV_WEATHER) draw_weather_overlay();
    else draw_main_content();
    draw_top_bar();
    draw_bottom_nav();
    if (g_antiburn) draw_snow();
    add_dirty_rect(rects, 0, 0, W, H);
    full_update = true;
    return true;
  }
  if (d.content) {
    if (g_overlay == OV_MAP) draw_map_overlay();
    else if (g_overlay == OV_OUTAGES) draw_outages_overlay();
    else if (g_overlay == OV_WEATHER) draw_weather_overlay();
    else draw_main_content();
    if (g_antiburn) draw_snow();
    add_dirty_rect(rects, 0, CONTENT_Y, W, CONTENT_H);
  } else if (d.slots != 0) {
    if (g_overlay != OV_NONE) {
      // Stale slot-dirty flags must not paint cards over a detail overlay.
      if (g_overlay == OV_MAP) draw_map_overlay();
      else if (g_overlay == OV_OUTAGES) draw_outages_overlay();
      else if (g_overlay == OV_WEATHER) draw_weather_overlay();
      if (g_antiburn) draw_snow();
      add_dirty_rect(rects, 0, CONTENT_Y, W, CONTENT_H);
    } else {
      for (int i = 0; i < SLOTS; i++) {
        if (d.slots & (1u << i)) redraw_slot_locked(i, rects);
      }
      if (d.marker) redraw_marker_locked(rects);
    }
  } else if (d.marker) {
    redraw_marker_locked(rects);
  }
  if (d.top) {
    draw_top_bar();
    add_dirty_rect(rects, 0, 0, W, TOP_H);
  }
  if (d.nav) {
    draw_bottom_nav();
    add_dirty_rect(rects, 0, H - NAV_H, W, NAV_H);
  }
  return true;
}

// -------------------------------------------------------------- touch

inline bool g_sleep_request = false;
inline bool g_touch_down = false;
inline bool g_touch_dragging = false;
inline int g_touch_start_x = 0, g_touch_start_y = 0;
inline int g_touch_last_y = 0;
inline uint32_t g_touch_start_ms = 0;
inline int g_touch_scroll_start = 0;

inline void close_overlay() {
  panel_sync::Guard lock;
  g_overlay = OV_NONE;
  g_map_sel = -1;
  mark_content_locked();
  wake_ui();
}

inline void handle_settings_tap(int slot, int lx, int ly, int w, int h) {
  if (clicks_blocked()) return;
  const SettingsLayout L = settings_layout(w, h);
  const int rel = ly - L.row_y0;
  if (rel < 0) return;
  const int row = rel / L.row_h;
  if (row < 0 || row > 3) return;
  const int right = w - L.pad;
  const int plus_x = right - L.btn;
  const int value_x = plus_x - L.btn_gap - L.value_w;
  const int minus_x = value_x - L.btn_gap - L.btn;
  bool plus = false;
  if (row == 3) {
    const int gap = L.btn_gap;
    const int half = (w - 2 * L.pad - gap) / 2;
    const int left_x = L.pad;
    const int right_x = L.pad + half + gap;
    if (lx >= left_x - 4 && lx <= left_x + half + 4) {
      g_scr_antiburn = !g_scr_antiburn;
      g_pending_antiburn = g_scr_antiburn ? 1 : 0;
    } else if (lx >= right_x - 4 && lx <= right_x + half + 4) {
      g_scr_page_rotation = !g_scr_page_rotation;
      g_pending_page_rotation = g_scr_page_rotation ? 1 : 0;
    } else {
      return;
    }
  } else {
    if (lx >= minus_x - 2 && lx <= minus_x + L.btn + 2) plus = false;
    else if (lx >= plus_x - 2 && lx <= plus_x + L.btn + 2) plus = true;
    else return;
    if (row == 0) {
      float v = g_scr_brightness_pct + (plus ? 5.0f : -5.0f);
      v = std::max(5.0f, std::min(100.0f, v));
      if (std::fabs(v - g_scr_brightness_pct) >= 0.5f) {
        g_scr_brightness_pct = v;
        g_pending_brightness_pct = v;
      }
    } else if (row == 1) {
      int step = g_scr_timeout_s <= 60 ? 10 : (g_scr_timeout_s <= 300 ? 60 : 300);
      int v = plus ? std::min(3600, g_scr_timeout_s + step) : std::max(10, g_scr_timeout_s - step);
      if (v != g_scr_timeout_s) {
        g_scr_timeout_s = v;
        g_pending_timeout_s = v;
      }
    } else {
      int v = static_cast<int>(std::lround(g_scr_dim_pct)) + (plus ? 1 : -1);
      v = std::max(1, std::min(50, v));
      if (v != static_cast<int>(std::lround(g_scr_dim_pct))) {
        g_scr_dim_pct = static_cast<float>(v);
        g_pending_dim_pct = static_cast<float>(v);
      }
    }
  }
  mark_slot_locked(slot - 1);
  wake_ui();
}

inline void handle_tap(int x, int y) {
  if (!g_boot_done) {
    g_boot_done = true;
    mark_full_locked();
    return;
  }
  if (g_overlay != OV_NONE) {
    if (x >= W - 14 - 46 && x < W - 14 && y >= CONTENT_Y + 14 && y < CONTENT_Y + 14 + 46) {
      close_overlay();
      return;
    }
    if (g_overlay == OV_MAP) {
      const int map_h = CONTENT_H - 26;
      if (y >= CONTENT_Y && y < CONTENT_Y + map_h) {
        const int hit = panel_map::hromada_at(x, y - CONTENT_Y, W, map_h, true);
        if (hit >= 0) {
          g_map_sel = hit;
          mark_content_locked();
        } else if (g_map_sel >= 0) {
          g_map_sel = -1;
          mark_content_locked();
        } else {
          close_overlay();
        }
      } else if (g_map_sel >= 0) {
        g_map_sel = -1;
        mark_content_locked();
      }
    }
    return;
  }
  if (y >= H - NAV_H) {
    if (x >= W - 80) {
      g_sleep_request = true;
      return;
    }
    int nav_count = 0;
    for (const auto &p : g_pages)
      if (p.nav) nav_count++;
    if (nav_count > 0) {
      const int nav_right = W - 80;
      const int seg = nav_right / nav_count;
      int idx = 0;
      for (int pi = 0; pi < static_cast<int>(g_pages.size()); pi++) {
        const Page &p = g_pages[pi];
        if (!p.nav) continue;
        const int x0 = idx * seg;
        const int x1 = (idx == nav_count - 1) ? nav_right : x0 + seg;
        if (x >= x0 && x < x1) {
          open_root(pi);
          return;
        }
        idx++;
      }
    }
    return;
  }
  if (y < TOP_H) return;
  if (title_visible() && !g_nav_stack.empty() && x >= 12 && x < 92 && y >= CONTENT_Y + 12 && y < CONTENT_Y + 56) {
    go_back();
    return;
  }
  int total_h = 0, gy = 0, gh = 0;
  auto rects = layout_cards(total_h, gy, gh);
  if (x < 12 || x >= W - 12 || y < gy || y >= gy + gh) return;
  for (const auto &r : rects) {
    const int ry = r.y - g_scroll;
    if (x >= r.x && x < r.x + r.w && y >= ry && y < ry + r.h) {
      if (g_cards[r.slot].type == "settings") {
        handle_settings_tap(r.slot + 1, x - r.x, y - ry, r.w, r.h);
      } else {
        on_card_click(r.slot + 1);
      }
      return;
    }
  }
}

inline void touch_down(int x, int y) {
  panel_sync::Guard lock;
  g_touch_down = true;
  g_touch_dragging = false;
  g_touch_start_x = x;
  g_touch_start_y = y;
  g_touch_last_y = y;
  g_touch_start_ms = esphome::millis();
  g_touch_scroll_start = g_scroll;
}

inline void touch_move(int x, int y) {
  (void)x;
  panel_sync::Guard lock;
  if (!g_touch_down) return;
  g_touch_last_y = y;
  if (g_overlay == OV_NONE && std::abs(y - g_touch_start_y) > 10) g_touch_dragging = true;
  if (g_touch_dragging && g_overlay == OV_NONE) {
    int total_h = 0, gy = 0, gh = 0;
    layout_cards(total_h, gy, gh);
    const int ms = std::max(0, total_h - gh);
    const int ns = clamp(g_touch_scroll_start + (g_touch_start_y - y), 0, ms);
    if (ns != g_scroll) {
      g_scroll = ns;
      mark_content_locked();
      wake_ui();
    }
  }
}

inline void touch_up() {
  panel_sync::Guard lock;
  if (!g_touch_down) return;
  g_touch_down = false;
  if (!g_touch_dragging && esphome::millis() - g_touch_start_ms < 900 && !clicks_blocked())
    handle_tap(g_touch_start_x, g_touch_last_y);
  g_touch_dragging = false;
  wake_ui();
}

class TouchHandler : public esphome::touchscreen::TouchListener {
 public:
  void touch(esphome::touchscreen::TouchPoint tp) override { touch_down(tp.x, tp.y); }
  void update(const esphome::touchscreen::TouchPoints_t &points) override {
    if (!points.empty()) touch_move(points.front().x, points.front().y);
  }
  void release() override { touch_up(); }
};
inline TouchHandler g_touch_handler;
inline bool g_touch_bound = false;

inline void bind_touchscreen(esphome::touchscreen::Touchscreen *ts) {
  if (g_touch_bound || ts == nullptr) return;
  ts->register_listener(&g_touch_handler);
  g_touch_bound = true;
  ESP_LOGI("panel_ui", "custom canvas UI attached to touchscreen");
}

inline bool g_started = false;
inline void begin(esphome::touchscreen::Touchscreen *ts) {
  if (g_started) return;
  g_started = true;
  bind_touchscreen(ts);
  {
    panel_sync::Guard lock;
    g_canvas.ensure();
    g_boot_done = false;
    g_boot_frame_drawn = false;
    mark_full_locked();
  }
  if (g_ui_task == nullptr) {
    const BaseType_t ok =
        xTaskCreatePinnedToCore(ui_task_main, "panel_ui", 12288, nullptr, 2, &g_ui_task, 0);
    if (ok != pdPASS) {
      ESP_LOGE("panel_ui", "failed to create canvas UI task");
      g_ui_task = nullptr;
    } else {
      ESP_LOGI("panel_ui", "canvas UI task started on core 0 (loop task stays on core 1)");
    }
  }
  wake_ui();
}

// -------------------------------------------------------------- tick

inline bool take_sleep_request() {
  const bool v = g_sleep_request;
  g_sleep_request = false;
  return v;
}

inline void tick() {
  // Network fetches stay on the main loop outside the UI lock; their commit
  // blocks take the lock themselves (see panel_map.h / panel_airmon.h).
  panel_map::tick();
  panel_airmon::tick();
  {
    panel_sync::Guard lock;
    const uint32_t now = esphome::millis();
    struct tm t;
    const int minute = local_now(&t) ? t.tm_hour * 60 + t.tm_min : -1;
    static uint32_t seen_map = 0xFFFFFFFFu, seen_airmon = 0xFFFFFFFFu;
    static bool seen_blink = false;
    static int last_minute = -2, last_alarm = -99;
    bool map_visible = g_overlay == OV_MAP;
    if (!map_visible && g_overlay == OV_NONE) {
      for (int i = 0; i < SLOTS; i++)
        if (g_cards[i].type == "map" && g_cards[i].page == g_page) { map_visible = true; break; }
    }
    const bool blink_matters =
        panel_map::g_home >= 0 && panel_map::level_of(panel_map::g_home) != panel_map::LEVEL_NONE;
    if (panel_map::g_revision != seen_map) {
      if (g_overlay == OV_MAP) {
        mark_content_locked();
      } else if (g_overlay == OV_NONE) {
        for (int i = 0; i < SLOTS; i++)
          if (g_cards[i].type == "map") mark_slot_locked(i);
      }
      // While an outage/weather detail overlay is open, a changed map feed
      // must not paint the map card over it.
    } else if (map_visible && blink_matters && panel_map::g_blink != seen_blink) {
      if (g_overlay == OV_MAP) {
        mark_marker_locked();
      } else {
        for (int i = 0; i < SLOTS; i++)
          if (g_cards[i].type == "map" && g_cards[i].page == g_page) mark_marker_locked();
      }
    }
    seen_map = panel_map::g_revision;
    seen_blink = panel_map::g_blink;
    if (panel_airmon::g_revision != seen_airmon) {
      if (g_overlay == OV_WEATHER || g_overlay == OV_OUTAGES) {
        mark_content_locked();
      } else if (g_overlay == OV_NONE) {
        for (int i = 0; i < SLOTS; i++) {
          const std::string &ty = g_cards[i].type;
          if (ty == "weather" || ty == "outages" || ty == "info") mark_slot_locked(i);
        }
      }
      // While the map detail overlay is open, airmon card updates must not
      // paint the weather/outages/info cards over it.
    }
    seen_airmon = panel_airmon::g_revision;
    if (minute != last_minute) {
      mark_top_locked();
      for (int i = 0; i < SLOTS; i++) {
        const std::string &ty = g_cards[i].type;
        if (ty == "clock" || ty == "info" || ty == "outages" || ty == "weather") mark_slot_locked(i);
      }
      if (g_overlay != OV_NONE) mark_content_locked();
    }
    last_minute = minute;
    const int al = alarm_status();
    if (al != last_alarm) {
      if (last_alarm >= 0 && al >= 0) panel_buzzer::on_alarm_change(last_alarm, al);
      last_alarm = al;
      mark_full_locked();
    }
    for (int i = 0; i < SLOTS; i++) {
      if (g_cards[i].type != "chart") continue;
      if (g_history[i].advance(now)) mark_slot_locked(i);
    }
    if (!g_boot_done && now >= 5000) {
      g_boot_done = true;
      mark_full_locked();
    }
    // Auto page rotation: only between pages that are included in rotation;
    // pauses over overlays, on excluded pages, while the screen sleeps and
    // until the boot screen is replaced by the first page.
    const int page_count = static_cast<int>(g_pages.size());
    const bool rotatable = g_page >= 0 && g_page < page_count && g_pages[g_page].rotate;
    if (g_page_rotation_enabled && g_boot_done && g_overlay == OV_NONE && rotatable) {
      const uint32_t interval_ms = static_cast<uint32_t>(g_pages[g_page].seconds) * 1000u;
      if (now - g_page_shown_ms >= interval_ms) {
        int next = -1;
        for (int step = 1; step < page_count; step++) {
          const int cand = (g_page + step) % page_count;
          if (g_pages[cand].rotate) { next = cand; break; }
        }
        if (next >= 0 && next != g_page) open_root(next);
        else g_page_shown_ms = now;
      }
    } else {
      g_page_shown_ms = now;
    }
    if (g_dirty) wake_ui();
  }
}

// -------------------------------------------------------------- UI task

inline void ui_task_main(void *arg) {
  (void) arg;
  bool logged_heap = false;
  std::vector<DrawRect> rects;
  rects.reserve(12);
  for (;;) {
    bool rendered = false;
    bool full_update = false;
    bool boot_frame = false;
    rects.clear();
    {
      panel_sync::Guard lock;
      const uint32_t now = esphome::millis();
      if (!g_boot_done && now >= 5000) {
        g_boot_done = true;
        mark_full_locked();
      }
      if (g_antiburn && now - g_last_antiburn > 150) {
        g_last_antiburn = now;
        mark_full_locked();
      }
      if (g_dirty) {
        Dirty d = g_dirty_flags;
        g_dirty_flags = Dirty{};
        g_dirty = false;
        boot_frame = !g_boot_done;
        if (render_frame_locked(d, rects, full_update)) {
          rendered = true;
        } else {
          g_dirty_flags = d;
          g_dirty = true;
        }
      }
    }
    if (rendered) {
      if (!rects.empty()) {
        // Flush outside the lock: main loop can process touches/HA/web while
        // the hidden back buffer is filled and flipped. New input cancels a
        // transfer and the task renders the latest state once.
        const bool ok = g_canvas.flush(rects.data(), static_cast<int>(rects.size()), full_update, &g_dirty, boot_frame);
        if (!ok) {
          panel_sync::Guard lock;
          if (!g_dirty) mark_full_locked();
        }
      }
      if (!logged_heap && g_boot_done && esphome::millis() >= 12000) {
        logged_heap = true;
        ESP_LOGI("panel_ui", "canvas ready: PSRAM free %u B, internal free %u B (largest %u B)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
      }
    } else {
      const uint32_t wait = g_antiburn ? pdMS_TO_TICKS(30) : pdMS_TO_TICKS(50);
      ulTaskNotifyTake(pdTRUE, wait);
    }
  }
}

}  // namespace panel_ui
