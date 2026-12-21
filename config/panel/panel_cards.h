#pragma once
// Runtime-configured pages and cards, modelled on jtenniswood/espcontrol:
//  * the whole UI (pages, bottom menu, cards) lives in text entities on the
//    device and is edited from the device's web page (configurator.js);
//  * the firmware subscribes to Home Assistant entity states itself through the
//    native API and fires Home Assistant actions directly — no extra Home
//    Assistant integration is needed.
//
// "Panel Pages" text entity: pages separated by ';', each "title|icon|nav"
//   (nav = 1 shows the page in the bottom menu). Page 0 is the start page.
// "Panel Card N" text entity: "type;entity;label;icon;page;size;period"
//     type   - toggle | sensor | action | subpage | alarm | chart | clock
//     entity - HA entity_id (for subpage: target page index; for alarm: "alarm",
//              the source is the "Panel Alarm Sensor" setting)
//     label  - caption shown on the card
//     icon   - MDI icon name from kIcons in panel_icons.h, generated from
//              icons.txt (empty = default for the type)
//     page   - page index the card lives on
//     size   - 1 = 1x1, 2 = 2x1, 3 = 2x2, 4 = full row, 5 = whole page
//     clock  - entity "clock"; time and date on a transparent card (no icon
//              or label); the digits use the largest font that fits
//     period - chart only: hours shown, 1 | 6 | 24 (history is kept in RAM
//              from the moment the card exists; it is lost on reboot)
// "Panel Header Sensor" text entity: entity_id shown in the status bar.
// "Panel Alarm Sensor" text entity: the Ukraine Alarm "Air" binary sensor of
//   the region (binary_sensor.<region>_air). Its siblings (_air_red,
//   _air_yellow, _artillery, ...) are derived from it; siblings whose
//   entity_id differs (e.g. HA prefixed an area) follow after ";" and are
//   matched by suffix: "binary_sensor.x_air;binary_sensor.area_x_air_yellow". While an alarm is active
//   the page background turns red (yellow for drones only) and alarm cards
//   show which threats are active.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "esphome/components/api/api_server.h"
#ifdef USE_ESP32
#include "esp_heap_caps.h"
#endif
#include "panel_icons.h"
#include "panel_map.h"
#include "panel_airmon.h"

namespace panel_cards {

constexpr int SLOTS = 24;
constexpr int MAX_PAGES = 8;
constexpr int GAP = 10;

struct Card {
  std::string type;
  std::string entity;
  std::string label;
  std::string icon;
  int page = 0;
  int size = 1;
  int period = 24;  // chart: hours
  bool valid() const { return !type.empty() && !entity.empty(); }
};

struct Page {
  std::string title;
  std::string icon;
  bool nav = true;
};

struct Widgets {
  lv_obj_t *card = nullptr;
  lv_obj_t *icon = nullptr;
  lv_obj_t *label = nullptr;
  lv_obj_t *value = nullptr;
  lv_obj_t *chart = nullptr;  // created on demand for chart cards
  lv_obj_t *stats = nullptr;
  lv_chart_series_t *series = nullptr;
  lv_obj_t *clock_time = nullptr;  // created on demand for clock cards
  lv_obj_t *clock_date = nullptr;
  // map card: an LVGL image over a PSRAM RGB565 buffer
  lv_obj_t *map_img = nullptr;
  lv_image_dsc_t *map_dsc = nullptr;
  uint16_t *map_buf = nullptr;
  int map_alloc_w = 0, map_alloc_h = 0;  // size the buffer was allocated for
  int map_w = 0, map_h = 0;
  uint32_t map_rev = 0;
  bool map_blink = false;
  // airmon cards (weather, outages, info): text lines under the title, and
  // the outage bar as an image over a PSRAM RGB565 buffer
  lv_obj_t *box = nullptr;
  std::vector<lv_obj_t *> lines;
  lv_obj_t *bar_img = nullptr;
  lv_image_dsc_t *bar_dsc = nullptr;
  uint16_t *bar_buf = nullptr;
  int bar_alloc_w = 0, bar_alloc_h = 0;
};

// Chart history: CHART_POINTS buckets over the period, each the average of the
// samples received in it (or the last known value if the sensor was quiet).
constexpr int CHART_POINTS = 120;

// Buckets live in PSRAM and only for chart cards: internal RAM is scarce and
// Wi-Fi needs it to send anything larger than a small packet.
struct History {
  std::string entity;
  int period = 0;
  float *buckets = nullptr;
  int filled = 0;           // completed buckets, newest at the end
  float sum = 0;
  int count = 0;
  float last = NAN;
  uint32_t bucket_start = 0;
  uint32_t bucket_ms() const { return (uint32_t) period * 3600000u / CHART_POINTS; }
  void reset(const std::string &e, int p) {
    entity = e;
    period = p;
    if (p > 0 && buckets == nullptr) {
#ifdef USE_ESP32
      buckets = static_cast<float *>(heap_caps_malloc(sizeof(float) * CHART_POINTS, MALLOC_CAP_SPIRAM));
#else
      buckets = static_cast<float *>(malloc(sizeof(float) * CHART_POINTS));
#endif
      if (buckets == nullptr) period = 0;  // no memory: the chart stays empty
    }
    filled = 0;
    sum = 0;
    count = 0;
    last = NAN;
    bucket_start = esphome::millis();
  }
  void add(float v) {
    sum += v;
    count++;
    last = v;
  }
  // Closes finished buckets; returns true if the series moved.
  bool advance(uint32_t now) {
    bool moved = false;
    while (period > 0 && now - bucket_start >= bucket_ms()) {
      float v = count > 0 ? sum / count : last;
      if (filled == CHART_POINTS) {
        std::move(buckets + 1, buckets + CHART_POINTS, buckets);
        filled--;
      }
      buckets[filled++] = v;
      sum = 0;
      count = 0;
      bucket_start += bucket_ms();
      moved = true;
    }
    return moved;
  }
  // Completed buckets plus the current partial one.
  int points(float *out) const {
    int n = 0;
    int skip = filled == CHART_POINTS ? 1 : 0;
    for (int i = skip; i < filled; i++) out[n++] = buckets[i];
    out[n++] = count > 0 ? sum / count : last;
    return n;
  }
};

inline Card g_cards[SLOTS];
inline Widgets g_widgets[SLOTS];
inline History g_history[SLOTS];
inline const lv_font_t *g_small_font = nullptr;
// Clock fonts, smallest first: digits only for the time, text for the date.
inline std::vector<const lv_font_t *> g_clock_fonts;
inline const lv_font_t *g_clock_date_small = nullptr;
inline const lv_font_t *g_clock_date_large = nullptr;
inline std::vector<Page> g_pages = {{"Головна", "home", true}};
inline std::map<std::string, std::string> g_states;  // key: entity or entity|attribute
inline std::set<std::string> g_subscribed;
inline std::vector<int> g_nav_stack;  // previously visited pages, for "back"
inline int g_page = 0;
inline std::string g_header_entity;
inline uint32_t g_clicks_blocked_until = 0;

inline lv_obj_t *g_title = nullptr;
inline lv_obj_t *g_back = nullptr;
inline lv_obj_t *g_empty_hint = nullptr;
inline lv_obj_t *g_grid = nullptr;
inline lv_obj_t *g_nav = nullptr;
inline lv_obj_t *g_header_label = nullptr;
inline const lv_font_t *g_icon_font = nullptr;
inline const lv_font_t *g_text_font = nullptr;
inline lv_obj_t *g_page_bg = nullptr;  // page background recoloured during an alarm
inline std::vector<lv_obj_t *> g_nav_buttons;  // index = page, nullptr if not in menu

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

inline std::string domain_of(const std::string &entity) {
  size_t dot = entity.find('.');
  return dot == std::string::npos ? std::string() : entity.substr(0, dot);
}

inline const char *find_icon(const std::string &name) {
  if (name.empty()) return nullptr;
  const Icon *first = std::begin(kIcons), *last = std::end(kIcons);
  const Icon *it = std::lower_bound(first, last, name, [](const Icon &icon, const std::string &n) {
    return std::strcmp(icon.name, n.c_str()) < 0;
  });
  return it != last && name == it->name ? it->glyph : nullptr;
}

inline const char *icon_glyph(const Card &c) {
  if (const char *g = find_icon(c.icon)) return g;
  // Defaults are forced into the font by REQUIRED in tools/gen_icons.py.
  if (c.type == "sensor") return find_icon("gauge");
  if (c.type == "action") return find_icon("gesture-tap-button");
  if (c.type == "subpage") return find_icon("folder-outline");
  if (c.type == "alarm") return find_icon("alarm-light");
  if (c.type == "chart") return find_icon("chart-line");
  if (c.type == "map") return find_icon("map-marker-radius");
  if (c.type == "weather") return find_icon("weather-partly-cloudy");
  if (c.type == "outages") return find_icon("power-plug-off");
  if (c.type == "info") return find_icon("information-outline");
  return find_icon("lightbulb");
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

// "21.456" -> "21.5", plus unit if HA reports one.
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

inline void set_hidden(lv_obj_t *obj, bool hidden) {
  if (obj == nullptr) return;
  if (hidden) {
    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
  }
}

inline void set_state(lv_obj_t *obj, lv_state_t state, bool on) {
  if (on) {
    lv_obj_add_state(obj, state);
  } else {
    lv_obj_clear_state(obj, state);
  }
}

// ----------------------------------------------------------------- alarm

// Ukraine Alarm integration sensors, by suffix of the region's entity ids.
// Air (red) is ballistic missiles, Air (yellow) is drones.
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
inline std::string g_alarm_entities[kAlarmKindCount];  // entity_id per kind; empty = not configured

constexpr uint32_t kPageBg = 0x0B1114;
inline uint32_t alarm_page_bg(AlarmLevel l) { return l == ALARM_RED ? 0x60120E : l == ALARM_YELLOW ? 0x4A3A00 : kPageBg; }
inline uint32_t alarm_card_bg(AlarmLevel l) {
  return l == ALARM_RED ? 0x60120E : l == ALARM_YELLOW ? 0x6B5300 : l == ALARM_CLEAR ? 0x17320E : 0x212121;
}
inline uint32_t alarm_card_border(AlarmLevel l) {
  return l == ALARM_RED ? 0xE53935 : l == ALARM_YELLOW ? 0xFDD835 : l == ALARM_CLEAR ? 0x2E7D32 : 0x444444;
}

inline bool is_alarm_entity(const std::string &entity) {
  if (entity.empty()) return false;
  for (const auto &e : g_alarm_entities)
    if (e == entity) return true;
  return false;
}

// Highest active level and the names of active threats (" · " separated).
// Ukraine Alarm turns the general "Air" sensor on together with Air (red) or
// Air (yellow); then the colour comes from the specific one: drones only is
// yellow even though "Air" is on. "Air" alone (no type given) is red.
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
  bool typed_air = is_on("_air_red") || is_on("_air_yellow");

  AlarmLevel level = known ? ALARM_CLEAR : ALARM_UNKNOWN;
  std::string names;
  for (size_t i = 0; i < kAlarmKindCount; i++) {
    if (!on[i]) continue;
    // The general "Air" is only a name/level of its own when no type is given.
    if (typed_air && strcmp(kAlarmKinds[i].suffix, "_air") == 0) continue;
    if (kAlarmKinds[i].level > level) level = kAlarmKinds[i].level;
    if (!names.empty()) names += " · ";
    names += kAlarmKinds[i].text;
  }
  if (text != nullptr) *text = level == ALARM_UNKNOWN ? "Немає даних" : level == ALARM_CLEAR ? "НЕБО ЧИСТЕ" : names;
  return level;
}

// For YAML: wake the screen when this rises.
inline int alarm_level() { return alarm_status(); }

// ---------------------------------------------------------------- layout

// Grid adapts to the available area: 4 columns on wide screens, fewer on
// narrow ones; three rows of cards fit without scrolling.
inline void apply_size(int i) {
  if (g_grid == nullptr || g_widgets[i].card == nullptr) return;
  lv_coord_t w = lv_obj_get_content_width(g_grid);
  lv_coord_t h = lv_obj_get_content_height(g_grid);
  if (w <= 0 || h <= 0) return;
  int cols = w >= 900 ? 4 : (w >= 600 ? 3 : 2);
  int rows = h >= 380 ? 3 : 2;
  lv_coord_t cw = (w - (cols - 1) * GAP) / cols;
  lv_coord_t rh = (h - (rows - 1) * GAP) / rows;
  int span_x = 1, span_y = 1;
  switch (g_cards[i].size) {
    case 2: span_x = 2; break;
    case 3: span_x = 2; span_y = 2; break;
    case 4: span_x = cols; break;
    case 5: span_x = cols; span_y = rows; break;
    default: break;
  }
  if (span_x > cols) span_x = cols;
  lv_coord_t card_h = rh * span_y + GAP * (span_y - 1);
  lv_obj_set_size(g_widgets[i].card, cw * span_x + GAP * (span_x - 1), card_h);
  if (lv_obj_t *chart = g_widgets[i].chart) {
    // Background of the card: full width (inside the border), lower part.
    lv_obj_t *card = g_widgets[i].card;
    lv_coord_t pad = lv_obj_get_style_pad_bottom(card, LV_PART_MAIN);
    lv_coord_t bw = lv_obj_get_style_border_width(card, LV_PART_MAIN);
    lv_coord_t card_w = cw * span_x + GAP * (span_x - 1);
    lv_obj_set_size(chart, card_w - 2 * bw, (card_h - 2 * bw) * 2 / 3);
    lv_obj_align(chart, LV_ALIGN_BOTTOM_MID, 0, pad - bw);
  }
}

// ---------------------------------------------------------------- charts

// Returns true when the chart widgets were just created.
inline bool ensure_chart(int i) {
  Widgets &w = g_widgets[i];
  if (w.chart != nullptr) return false;
  w.chart = lv_chart_create(w.card);
  lv_obj_remove_flag(w.chart, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(w.chart, LV_OBJ_FLAG_EVENT_BUBBLE);
  lv_obj_move_to_index(w.chart, 0);  // behind the icon and the labels
  lv_obj_set_style_bg_opa(w.chart, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(w.chart, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_hor(w.chart, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_ver(w.chart, 8, LV_PART_MAIN);
  lv_obj_set_style_radius(w.chart, 0, LV_PART_MAIN);
  lv_obj_set_style_line_width(w.chart, 3, LV_PART_ITEMS);
  lv_obj_set_style_line_opa(w.chart, LV_OPA_50, LV_PART_ITEMS);
  lv_obj_set_style_width(w.chart, 0, LV_PART_INDICATOR);
  lv_obj_set_style_height(w.chart, 0, LV_PART_INDICATOR);
  lv_chart_set_type(w.chart, LV_CHART_TYPE_LINE);
  lv_chart_set_div_line_count(w.chart, 0, 0);
  lv_chart_set_point_count(w.chart, CHART_POINTS);
  w.series = lv_chart_add_series(w.chart, lv_color_hex(0x64D2FF), LV_CHART_AXIS_PRIMARY_Y);

  w.stats = lv_label_create(w.card);
  if (g_small_font != nullptr) lv_obj_set_style_text_font(w.stats, g_small_font, 0);
  lv_obj_set_style_text_color(w.stats, lv_color_hex(0x8899A0), 0);
  lv_obj_align(w.stats, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  return true;
}

inline void hide_chart(int i) {
  set_hidden(g_widgets[i].chart, true);
  set_hidden(g_widgets[i].stats, true);
}

inline void render_chart(int i) {
  Widgets &w = g_widgets[i];
  const History &h = g_history[i];
  if (ensure_chart(i)) apply_size(i);
  set_hidden(w.chart, false);
  set_hidden(w.stats, false);

  static float pts[CHART_POINTS];
  int n = h.points(pts);
  float lo = INFINITY, hi = -INFINITY;
  int known = 0;
  for (int k = 0; k < n; k++)
    if (!std::isnan(pts[k])) {
      lo = std::min(lo, pts[k]);
      hi = std::max(hi, pts[k]);
      known++;
    }

  static int32_t vals[CHART_POINTS];
  // Right-aligned: the newest point is at the right edge.
  for (int k = 0; k < CHART_POINTS; k++) vals[k] = LV_CHART_POINT_NONE;
  if (known > 0) {
    // Don't blow sensor noise up to the full height: the visible range is at
    // least 2% of the value (6 V around 285 V, 0.4 degrees around 21).
    float mid = (lo + hi) / 2;
    float span = std::max(hi - lo, std::max(std::fabs(mid) * 0.02f, 0.1f));
    float min = mid - span * 0.6f, max = mid + span * 0.6f;
    for (int k = 0; k < n; k++)
      if (!std::isnan(pts[k])) vals[CHART_POINTS - n + k] = (int32_t) std::lround((pts[k] - min) / (max - min) * 1000);
  }
  lv_chart_set_axis_range(w.chart, LV_CHART_AXIS_PRIMARY_Y, 0, 1000);
  lv_chart_set_series_values(w.chart, w.series, vals, CHART_POINTS);

  if (known < 2)
    lv_label_set_text(w.stats, "збираю дані…");
  else
    lv_label_set_text(w.stats, ("мін " + format_number(lo) + "  макс " + format_number(hi)).c_str());
}

// ----------------------------------------------------------------- clock

inline const char *const kWeekdays[] = {"неділя", "понеділок", "вівторок", "середа", "четвер", "п'ятниця", "субота"};
inline const char *const kMonths[] = {"січня",  "лютого",  "березня",  "квітня",  "травня",    "червня",
                                      "липня", "серпня", "вересня", "жовтня", "листопада", "грудня"};

// Local time from SNTP (the time component sets TZ); false until synced.
inline bool local_now(struct tm *out) {
  time_t t = ::time(nullptr);
  localtime_r(&t, out);
  return out->tm_year + 1900 >= 2024;
}

inline void ensure_clock(int i) {
  Widgets &w = g_widgets[i];
  if (w.clock_time != nullptr) return;
  w.clock_time = lv_label_create(w.card);
  w.clock_date = lv_label_create(w.card);
  lv_obj_set_style_text_color(w.clock_time, lv_color_hex(0xFFFFFF), 0);
  lv_obj_set_style_text_color(w.clock_date, lv_color_hex(0xAAAAAA), 0);
}

inline void hide_clock(int i) {
  set_hidden(g_widgets[i].clock_time, true);
  set_hidden(g_widgets[i].clock_date, true);
}

// Transparent, borderless and not pressable while the slot shows a clock.
inline void set_card_transparent(lv_obj_t *card, bool on) {
  const lv_style_selector_t sel = LV_PART_MAIN | LV_STATE_DEFAULT;
  if (on) {
    lv_obj_set_style_bg_opa(card, LV_OPA_TRANSP, sel);
    lv_obj_set_style_border_opa(card, LV_OPA_TRANSP, sel);
    lv_obj_set_style_shadow_opa(card, LV_OPA_TRANSP, sel);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
  } else {
    lv_obj_remove_local_style_prop(card, LV_STYLE_BG_OPA, sel);
    lv_obj_remove_local_style_prop(card, LV_STYLE_BORDER_OPA, sel);
    lv_obj_remove_local_style_prop(card, LV_STYLE_SHADOW_OPA, sel);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
  }
}

inline void render_clock(int i) {
  Widgets &w = g_widgets[i];
  ensure_clock(i);
  set_hidden(w.clock_time, false);
  set_hidden(w.clock_date, false);
  lv_label_set_text(w.icon, "");
  lv_label_set_text(w.label, "");
  lv_label_set_text(w.value, "");

  struct tm now;
  bool synced = local_now(&now);
  char time_buf[8];
  if (synced) snprintf(time_buf, sizeof(time_buf), "%02d:%02d", now.tm_hour, now.tm_min);
  else snprintf(time_buf, sizeof(time_buf), "--:--");
  std::string date = synced ? std::string(kWeekdays[now.tm_wday]) + ", " + std::to_string(now.tm_mday) + " " +
                                  kMonths[now.tm_mon]
                            : std::string("");

  lv_obj_update_layout(w.card);
  lv_coord_t cw = lv_obj_get_content_width(w.card), ch = lv_obj_get_content_height(w.card);
  // Large date font on big cards (whole page, 2x2).
  const lv_font_t *date_font = ch >= 200 && g_clock_date_large != nullptr ? g_clock_date_large : g_clock_date_small;
  if (date_font != nullptr) lv_obj_set_style_text_font(w.clock_date, date_font, 0);
  lv_coord_t date_h = date.empty() || date_font == nullptr ? 0 : lv_font_get_line_height(date_font);
  // Largest time font that fits next to the date ("00:00" is as wide as any time).
  const lv_font_t *time_font = g_clock_fonts.empty() ? nullptr : g_clock_fonts.front();
  for (const lv_font_t *f : g_clock_fonts) {
    lv_point_t size;
    lv_text_get_size(&size, "00:00", f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (size.x <= cw && size.y + date_h <= ch) time_font = f;
  }
  if (time_font != nullptr) lv_obj_set_style_text_font(w.clock_time, time_font, 0);
  lv_label_set_text(w.clock_time, time_buf);
  lv_label_set_text(w.clock_date, date.c_str());
  lv_obj_align(w.clock_time, LV_ALIGN_CENTER, 0, -date_h / 2);
  lv_obj_align_to(w.clock_date, w.clock_time, LV_ALIGN_OUT_BOTTOM_MID, 0, 0);
}


// -------------------------------------------------------------------- map

// The "map" card shows the country map from panel_map.h; a tap opens a
// full-page overlay with the same map, a legend and the tapped hromada's card.
struct MapOverlay {
  lv_obj_t *root = nullptr;
  lv_obj_t *img = nullptr;
  lv_obj_t *legend = nullptr;
  lv_obj_t *info = nullptr;
  lv_obj_t *name = nullptr;
  lv_obj_t *sub = nullptr;
  lv_image_dsc_t dsc;
  uint16_t *buf = nullptr;
  int alloc_w = 0, alloc_h = 0;
  int w = 0, h = 0;
  int sel = -1;
};
inline MapOverlay g_map;

// Renders the raster into the PSRAM buffer and points the image at it.
inline void map_render_into(lv_obj_t *img, lv_image_dsc_t &dsc, uint16_t *&buf, int &alloc_w, int &alloc_h, int w,
                            int h, bool big, int sel) {
  const size_t bytes = (size_t) w * h * 2;
  // the card is resized after the grid is laid out, so the surface may grow
  if (buf == nullptr || alloc_w != w || alloc_h != h) {
    if (buf != nullptr) panel_map::pfree(buf);
    buf = static_cast<uint16_t *>(panel_map::pmalloc(bytes));
    alloc_w = w;
    alloc_h = h;
    if (buf == nullptr) {
      ESP_LOGE("panel_cards", "no PSRAM for a %dx%d map", w, h);
      return;
    }
  }
  panel_map::render(buf, w, h, big, sel);
  memset(&dsc, 0, sizeof(dsc));
  dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  dsc.header.w = w;
  dsc.header.h = h;
  dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  dsc.header.stride = w * 2;
  dsc.data = reinterpret_cast<const uint8_t *>(buf);
  dsc.data_size = bytes;
  lv_image_set_src(img, &dsc);
}

// The big raster carries hromada borders; the small one is for the tile.
inline bool map_wants_big(int width) { return width >= 380; }

// our palette is RGB565, LVGL wants RGB888
inline lv_color_t map_color(uint16_t c) {
  const uint32_t r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
  return lv_color_hex((r * 255 / 31) << 16 | (g * 255 / 63) << 8 | (b * 255 / 31));
}

inline void map_overlay_refresh();

inline void map_overlay_click(lv_event_t *e) {
  lv_indev_t *indev = lv_indev_active();
  if (indev == nullptr || g_map.root == nullptr) return;
  lv_point_t point;
  lv_indev_get_point(indev, &point);
  lv_area_t area;
  lv_obj_get_coords(g_map.root, &area);
  const int hit = panel_map::hromada_at(point.x - area.x1, point.y - area.y1, g_map.w, g_map.h, true);
  if (hit < 0) {
    // a tap outside Ukraine closes the hromada card first, then the map
    if (g_map.sel >= 0) {
      g_map.sel = -1;
      map_overlay_refresh();
      return;
    }
    lv_obj_add_flag(g_map.root, LV_OBJ_FLAG_HIDDEN);
    g_map.sel = -1;
    return;
  }
  g_map.sel = hit;
  map_overlay_refresh();
}

inline void map_overlay_close_click(lv_event_t *e) {
  if (g_map.root == nullptr) return;
  lv_obj_add_flag(g_map.root, LV_OBJ_FLAG_HIDDEN);
  g_map.sel = -1;
}

inline void map_duration(int hromada, char *buf, size_t size) {
  buf[0] = 0;
  if (hromada < 0 || panel_map::g_since == nullptr || panel_map::g_since[hromada] == 0) return;
  const time_t now = ::time(nullptr);
  if (now <= 1700000000) return;
  long minutes = (long) (now - (time_t) panel_map::g_since[hromada]) / 60;
  if (minutes < 0) return;
  if (minutes >= 1440) snprintf(buf, size, "%ld д %ld год", minutes / 1440, minutes % 1440 / 60);
  else if (minutes >= 60) snprintf(buf, size, "%ld год %ld хв", minutes / 60, minutes % 60);
  else snprintf(buf, size, "%ld хв", minutes);
}

inline void map_overlay_refresh() {
  if (g_map.root == nullptr || g_map.img == nullptr) return;
  map_render_into(g_map.img, g_map.dsc, g_map.buf, g_map.alloc_w, g_map.alloc_h, g_map.w, g_map.h, true, g_map.sel);
  if (g_map.info == nullptr) return;
  if (g_map.sel < 0) {
    lv_obj_add_flag(g_map.info, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  const int hi = g_map.sel;
  char dur[40];
  map_duration(hi, dur, sizeof(dur));
  lv_label_set_text(g_map.name, MAP_HROMADA[hi].name);
  std::string sub = panel_map::oblast_name(MAP_HROMADA[hi].oblast);
  sub += " · ";
  sub += panel_map::level_text(panel_map::level_of(hi));
  if (dur[0]) {
    sub += " · ";
    sub += dur;
  }
  lv_label_set_text(g_map.sub, sub.c_str());
  lv_obj_clear_flag(g_map.info, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(g_map.info);
}

inline void map_overlay_build() {
  if (g_map.root != nullptr) return;
  lv_obj_t *layer = lv_layer_top();
  const int screen_w = lv_obj_get_width(lv_screen_active());
  const int screen_h = lv_obj_get_height(lv_screen_active());
  lv_obj_t *root = lv_obj_create(layer);
  lv_obj_remove_style_all(root);
  // explicit pixels: a percentage size is only resolved on the next layout,
  // and the map needs its real size right now
  lv_obj_set_size(root, screen_w, screen_h - 100);
  lv_obj_set_pos(root, 0, 50);
  lv_obj_set_style_bg_color(root, lv_color_hex(0x05080A), 0);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(root, 0, 0);
  lv_obj_set_style_pad_all(root, 0, 0);
  lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(root, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(root, map_overlay_click, LV_EVENT_CLICKED, nullptr);
  g_map.root = root;
  g_map.w = screen_w;
  g_map.h = screen_h - 100;

  g_map.img = lv_image_create(root);
  lv_obj_center(g_map.img);
  lv_obj_remove_flag(g_map.img, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_size(g_map.img, g_map.w, g_map.h);

  // legend: a row of "box + label" pairs along the bottom of the map
  lv_obj_t *legend = lv_obj_create(root);
  lv_obj_remove_style_all(legend);
  lv_obj_set_size(legend, LV_SIZE_CONTENT, 26);
  lv_obj_align(legend, LV_ALIGN_BOTTOM_MID, 0, -8);
  lv_obj_set_style_bg_color(legend, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(legend, LV_OPA_50, 0);
  lv_obj_set_style_radius(legend, 6, 0);
  lv_obj_set_style_pad_hor(legend, 12, 0);
  lv_obj_set_style_pad_ver(legend, 3, 0);
  lv_obj_set_layout(legend, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(legend, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(legend, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(legend, 16, 0);
  const uint16_t colors[] = {panel_map::C_CLEAR, panel_map::C_YELLOW, panel_map::C_RED};
  const char *titles[] = {"Спокій", "Загроза", "Тривога"};
  for (int i = 0; i < 3; i++) {
    lv_obj_t *box = lv_obj_create(legend);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 14, 14);
    lv_obj_set_style_bg_color(box, map_color(colors[i]), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 3, 0);
    lv_obj_t *label = lv_label_create(legend);
    lv_label_set_text(label, titles[i]);
    if (g_small_font != nullptr) lv_obj_set_style_text_font(label, g_small_font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xDDDDDD), 0);
  }
  g_map.legend = legend;

  // tapped hromada: name, oblast, level and how long it has been active
  lv_obj_t *info = lv_obj_create(root);
  lv_obj_remove_style_all(info);
  lv_obj_set_size(info, 420, 78);
  lv_obj_align(info, LV_ALIGN_TOP_LEFT, 16, 16);
  lv_obj_set_style_bg_color(info, lv_color_hex(0x101820), 0);
  lv_obj_set_style_bg_opa(info, LV_OPA_90, 0);
  lv_obj_set_style_radius(info, 10, 0);
  lv_obj_set_style_border_width(info, 2, 0);
  lv_obj_set_style_border_color(info, lv_color_hex(0x2A3B47), 0);
  lv_obj_set_style_pad_all(info, 12, 0);
  lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE);
  g_map.name = lv_label_create(info);
  if (g_text_font != nullptr) lv_obj_set_style_text_font(g_map.name, g_text_font, 0);
  lv_obj_set_style_text_color(g_map.name, lv_color_hex(0xFFFFFF), 0);
  lv_obj_align(g_map.name, LV_ALIGN_TOP_LEFT, 0, 0);
  g_map.sub = lv_label_create(info);
  if (g_small_font != nullptr) lv_obj_set_style_text_font(g_map.sub, g_small_font, 0);
  lv_obj_set_style_text_color(g_map.sub, lv_color_hex(0xAAAAAA), 0);
  lv_obj_align(g_map.sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);
  g_map.info = info;
  lv_obj_add_flag(info, LV_OBJ_FLAG_HIDDEN);

  // a close button in the top-right corner of the overlay
  lv_obj_t *close = lv_button_create(root);
  lv_obj_remove_style_all(close);
  lv_obj_set_size(close, 46, 46);
  lv_obj_align(close, LV_ALIGN_TOP_RIGHT, -16, 16);
  lv_obj_set_style_bg_color(close, lv_color_hex(0x101820), 0);
  lv_obj_set_style_bg_opa(close, LV_OPA_90, 0);
  lv_obj_set_style_radius(close, 23, 0);
  lv_obj_add_event_cb(close, map_overlay_close_click, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *x = lv_label_create(close);
  lv_label_set_text(x, "\U000F0156");
  if (g_icon_font != nullptr) lv_obj_set_style_text_font(x, g_icon_font, 0);
  lv_obj_set_style_text_color(x, lv_color_hex(0xFFFFFF), 0);
  lv_obj_center(x);

  lv_obj_add_flag(g_map.root, LV_OBJ_FLAG_HIDDEN);
}

inline void map_overlay_open() {
  map_overlay_build();
  g_map.sel = -1;
  map_overlay_refresh();
  lv_obj_clear_flag(g_map.root, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(g_map.root);
  // ignore the rest of the tap that opened the overlay
  g_clicks_blocked_until = esphome::millis() + 250;
}

// ------------------------------------------- weather, outages, info (airmon)

// The Prospector's pages as cards. Data comes from panel_airmon.h; the cards
// show what the Prospector shows: current weather and 3 days, the outage bar of
// the day (and tomorrow when published), the device and data-age status.
inline bool is_airmon_type(const std::string &t) { return t == "weather" || t == "outages" || t == "info"; }

inline std::string airmon_title(const Card &c) {
  if (!c.label.empty()) return c.label;
  return c.type == "weather" ? "Погода" : c.type == "outages" ? "Відключення" : "Інфо";
}

inline const char *weather_glyph(const std::string &icon, bool is_day) {
  if (icon == "clear") return find_icon(is_day ? "weather-sunny" : "weather-night");
  if (icon == "partly") return find_icon("weather-partly-cloudy");
  if (icon == "cloud") return find_icon("weather-cloudy");
  if (icon == "fog") return find_icon("weather-fog");
  if (icon == "rain") return find_icon("weather-rainy");
  if (icon == "snow") return find_icon("weather-snowy");
  if (icon == "storm") return find_icon("weather-lightning");
  return find_icon("weather-cloudy");
}

inline std::string deg_text(float v) {
  char b[16];
  snprintf(b, sizeof(b), "%.0f°", (double) v);
  return b;
}

// "щойно", "5 хв тому", "2 год тому"; "немає даних" before the first update.
inline std::string age_text(bool valid, uint32_t fetched_ms) {
  if (!valid) return "немає даних";
  const uint32_t s = panel_airmon::age_s(fetched_ms);
  char b[32];
  if (s < 60) snprintf(b, sizeof(b), "%u с тому", (unsigned) s);
  else if (s < 3600) snprintf(b, sizeof(b), "%u хв тому", (unsigned) (s / 60));
  else snprintf(b, sizeof(b), "%u год тому", (unsigned) (s / 3600));
  return b;
}

struct LineSpec {
  const lv_font_t *font;
  std::string text;
  uint32_t color;
};

// Text lines in a column under `anchor` (the card title or the outage bar).
inline void render_lines(int i, const std::vector<LineSpec> &lines, lv_obj_t *anchor) {
  Widgets &w = g_widgets[i];
  if (w.box == nullptr) {
    w.box = lv_obj_create(w.card);
    lv_obj_remove_style_all(w.box);
    lv_obj_set_width(w.box, lv_pct(100));
    lv_obj_set_height(w.box, LV_SIZE_CONTENT);
    lv_obj_set_layout(w.box, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(w.box, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(w.box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(w.box, LV_OBJ_FLAG_SCROLLABLE);
  }
  set_hidden(w.box, false);
  // content sits at the top of the card (the title stays at the bottom, as on
  // the other cards); under the outage bar when there is one
  if (anchor == nullptr) lv_obj_align(w.box, LV_ALIGN_TOP_LEFT, 0, 0);
  else lv_obj_align_to(w.box, anchor, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 6);
  while (w.lines.size() < lines.size()) {
    lv_obj_t *l = lv_label_create(w.box);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(l, lv_pct(100));
    w.lines.push_back(l);
  }
  for (size_t k = 0; k < w.lines.size(); k++) {
    lv_obj_t *l = w.lines[k];
    if (k >= lines.size()) {
      set_hidden(l, true);
      continue;
    }
    set_hidden(l, false);
    if (lines[k].font != nullptr) lv_obj_set_style_text_font(l, lines[k].font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(lines[k].color), 0);
    lv_label_set_text(l, lines[k].text.c_str());
  }
}

// Outage bar of the card's content width x h; a tick at the current slot.
inline void render_bar_image(int i, int bw, int bh, int now_slot) {
  Widgets &w = g_widgets[i];
  if (w.bar_img == nullptr) {
    w.bar_img = lv_image_create(w.card);
    lv_obj_remove_flag(w.bar_img, LV_OBJ_FLAG_CLICKABLE);
    w.bar_dsc = new lv_image_dsc_t();
  }
  const size_t bytes = (size_t) bw * bh * 2;
  if (w.bar_buf == nullptr || w.bar_alloc_w != bw || w.bar_alloc_h != bh) {
    if (w.bar_buf != nullptr) panel_map::pfree(w.bar_buf);
    w.bar_buf = static_cast<uint16_t *>(panel_map::pmalloc(bytes));
    w.bar_alloc_w = bw;
    w.bar_alloc_h = bh;
    if (w.bar_buf == nullptr) {
      ESP_LOGE("panel_cards", "no PSRAM for the outage bar");
      set_hidden(w.bar_img, true);
      return;
    }
  }
  panel_airmon::render_bar(w.bar_buf, bw, bh, now_slot);
  memset(w.bar_dsc, 0, sizeof(lv_image_dsc_t));
  w.bar_dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
  w.bar_dsc->header.w = bw;
  w.bar_dsc->header.h = bh;
  w.bar_dsc->header.cf = LV_COLOR_FORMAT_RGB565;
  w.bar_dsc->header.stride = bw * 2;
  w.bar_dsc->data = reinterpret_cast<const uint8_t *>(w.bar_buf);
  w.bar_dsc->data_size = bytes;
  lv_image_set_src(w.bar_img, w.bar_dsc);
  lv_obj_set_size(w.bar_img, bw, bh);
  lv_obj_align(w.bar_img, LV_ALIGN_TOP_LEFT, 0, 0);
  set_hidden(w.bar_img, false);
}

inline void render_airmon(int i) {
  using namespace panel_airmon;
  Widgets &w = g_widgets[i];
  const Card &c = g_cards[i];
  lv_label_set_text(w.label, airmon_title(c).c_str());
  lv_label_set_text(w.value, "");
  lv_label_set_text(w.icon, "");
  set_hidden(w.bar_img, true);
  set_hidden(w.box, true);
  set_state(w.card, LV_STATE_CHECKED, false);
  set_state(w.card, LV_STATE_DISABLED, false);
  const uint32_t white = 0xFFFFFF, gray = 0xAAAAAA;
  const lv_font_t *small = g_small_font != nullptr ? g_small_font : g_text_font;

  if (!configured()) {
    render_lines(i, {{g_text_font, "Не налаштовано", gray}}, nullptr);
    return;
  }

  if (c.type == "weather") {
    if (!g_weather.valid) {
      render_lines(i, {{small, "Немає даних", gray}}, nullptr);
      return;
    }
    const Weather &wx = g_weather;
    const lv_font_t *big = g_clock_date_large != nullptr ? g_clock_date_large : g_text_font;
    if (const char *glyph = weather_glyph(wx.icon, wx.is_day)) lv_label_set_text(w.icon, glyph);
    std::vector<LineSpec> lines = {
        {big, deg_text(wx.temp), white},
        {small, wx.text + " · відчувається " + deg_text(wx.feels), gray},
        {small, "Вологість " + std::to_string(wx.humidity) + "% · вітер " + format_number(wx.wind) + " м/с", gray},
    };
    if (c.size >= 3) {
      for (int d = 0; d < wx.ndays; d++) {
        const Day &day = wx.days[d];
        std::string text = day.label + "  " + deg_text(day.tmin) + " / " + deg_text(day.tmax);
        if (day.pop >= 0) text += "  " + std::to_string(day.pop) + "%";
        lines.push_back({small, text, white});
      }
    }
    render_lines(i, lines, nullptr);
    return;
  }

  if (c.type == "outages") {
    if (!g_outages.valid) {
      render_lines(i, {{small, "Немає даних", gray}}, nullptr);
      return;
    }
    const Outages &o = g_outages;
    lv_obj_update_layout(w.card);
    const int cw = lv_obj_get_content_width(w.card), ch = lv_obj_get_content_height(w.card);
    int now_slot = -1;
    struct tm t;
    if (local_now(&t)) now_slot = (t.tm_hour * 60 + t.tm_min) / o.slot_minutes;
    if (cw > 0) {
      int bh = std::max(14, std::min(60, ch / 3));
      render_bar_image(i, cw, bh, now_slot);
    }
    // what is happening now
    std::string now_text = "Зараз: невідомо";
    uint32_t now_color = gray;
    if (now_slot >= 0 && now_slot < o.today_n) {
      const uint8_t st = o.today[now_slot];
      if (st == ST_OUTAGE) {
        now_text = "Зараз світла немає";
        now_color = 0xFF6B6B;
      } else if (st == ST_POWER) {
        now_text = "Зараз світло є";
        now_color = 0x7CFC7C;
      }
    }
    std::string next_text;
    if (o.next_active) next_text = "Відключення до " + o.next_end;
    else if (!o.next_start.empty()) next_text = "Наступне: " + o.next_start + "–" + o.next_end;
    else next_text = "Найближчим часом не заплановано";
    std::vector<LineSpec> lines = {
        {g_text_font, now_text, now_color},
        {small, next_text, gray},
        {small, "Сьогодні без світла " + format_number(o.outage_hours) + " год", gray},
    };
    if (o.tomorrow_n > 0) lines.push_back({small, "Завтра: графік опубліковано", gray});
    render_lines(i, lines, cw > 0 ? w.bar_img : nullptr);
    return;
  }

  // info: the device and how old the data is
  std::string wifi = g_has_rssi ? "Wi-Fi: " + std::to_string(g_rssi) + " dBm" : std::string("Wi-Fi: н/д");
  std::vector<LineSpec> lines = {
      {small, wifi, white},
      {small, "Тривоги: " + age_text(panel_map::g_valid, panel_map::g_updated), gray},
      {small, "Погода: " + age_text(g_weather.valid, g_weather.fetched_ms), gray},
      {small, "Відключення: " + age_text(g_outages.valid, g_outages.fetched_ms), gray},
  };
  render_lines(i, lines, nullptr);
}

// ---------------------------------------------------------------- rendering

inline void render_slot(int i) {
  Widgets &w = g_widgets[i];
  if (w.card == nullptr) return;
  const Card &c = g_cards[i];
  if (!c.valid() || c.page != g_page) {
    set_hidden(w.card, true);
    return;
  }
  set_hidden(w.card, false);
  apply_size(i);
  // the map wants the whole card; every other type keeps the card padding
  lv_obj_set_style_pad_all(w.card, c.type == "map" ? 0 : 14, 0);
  set_hidden(w.map_img, true);
  set_hidden(w.box, true);
  set_hidden(w.bar_img, true);
  lv_label_set_text(w.icon, icon_glyph(c));
  lv_label_set_text(w.label, c.label.empty() ? c.entity.c_str() : c.label.c_str());

  if (c.type != "chart") hide_chart(i);
  set_card_transparent(w.card, c.type == "clock");
  if (c.type == "map") {
    lv_label_set_text(w.icon, "");
    lv_label_set_text(w.value, "");
    lv_label_set_text(w.label, "");
    if (w.map_img == nullptr) {
      w.map_img = lv_image_create(w.card);
      lv_obj_remove_flag(w.map_img, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_center(w.map_img);
      w.map_dsc = new lv_image_dsc_t();
    }
    // a flex child's new size is only real after a layout pass
    lv_obj_update_layout(w.card);
    const int cw = lv_obj_get_width(w.card), ch = lv_obj_get_height(w.card);
    if (cw > 0 && ch > 0) {
      const bool big = map_wants_big(cw);
      if (w.map_w != cw || w.map_h != ch || w.map_rev != panel_map::g_revision || w.map_blink != panel_map::g_blink) {
        map_render_into(w.map_img, *w.map_dsc, w.map_buf, w.map_alloc_w, w.map_alloc_h, cw, ch, big, -1);
        lv_obj_set_size(w.map_img, cw, ch);
        w.map_w = cw;
        w.map_h = ch;
        w.map_rev = panel_map::g_revision;
        w.map_blink = panel_map::g_blink;
      }
      set_hidden(w.map_img, false);
    }
    set_state(w.card, LV_STATE_CHECKED, false);
    set_state(w.card, LV_STATE_DISABLED, false);
    return;
  }
  if (c.type == "clock") {
    set_state(w.card, LV_STATE_CHECKED, false);
    set_state(w.card, LV_STATE_DISABLED, false);
    render_clock(i);
    return;
  }
  hide_clock(i);
  if (is_airmon_type(c.type)) {
    render_airmon(i);
    return;
  }

  if (c.type == "alarm") {
    // Big status text at the bottom, card title in the corner.
    std::string text;
    AlarmLevel level = alarm_status(&text);
    lv_obj_set_style_bg_color(w.card, lv_color_hex(alarm_card_bg(level)), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(w.card, lv_color_hex(alarm_card_border(level)), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_label_set_text(w.label, g_alarm_entities[0].empty() ? "Не налаштовано" : text.c_str());
    lv_label_set_text(w.value, c.label.empty() ? "Тривога" : c.label.c_str());
    set_state(w.card, LV_STATE_CHECKED, false);
    set_state(w.card, LV_STATE_DISABLED, false);
    return;
  }
  if (c.type != "chart") lv_obj_set_width(w.label, lv_pct(100));
  lv_obj_remove_local_style_prop(w.card, LV_STYLE_BG_COLOR, LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_remove_local_style_prop(w.card, LV_STYLE_BORDER_COLOR, LV_PART_MAIN | LV_STATE_DEFAULT);

  if (c.type == "subpage") {
    int target = atoi(c.entity.c_str());
    if (c.label.empty() && target >= 0 && target < (int) g_pages.size())
      lv_label_set_text(w.label, g_pages[target].title.c_str());
    lv_label_set_text(w.value, "");
    set_state(w.card, LV_STATE_CHECKED, false);
    set_state(w.card, LV_STATE_DISABLED, false);
    return;
  }

  std::string state = state_of(c.entity);
  bool unavailable = is_unavailable(state) && c.type != "action";
  set_state(w.card, LV_STATE_DISABLED, unavailable);

  std::string value;
  bool on = false;
  if (c.type == "chart") {
    value = format_sensor(c.entity);
    render_chart(i);
    lv_obj_set_width(w.label, lv_pct(55));
  } else if (c.type == "sensor") {
    value = format_sensor(c.entity);
  } else if (c.type == "toggle") {
    on = is_active_state(state);
    value = unavailable ? "н/д" : (on ? "Увімк" : "Вимк");
  }
  set_state(w.card, LV_STATE_CHECKED, on);
  lv_label_set_text(w.value, value.c_str());
}

inline void render_nav() {
  for (int i = 0; i < (int) g_nav_buttons.size(); i++)
    if (g_nav_buttons[i] != nullptr) set_state(g_nav_buttons[i], LV_STATE_CHECKED, i == g_page);
}

inline void render_page() {
  if (g_page >= (int) g_pages.size()) g_page = 0;
  if (g_title != nullptr) {
    lv_label_set_text(g_title, g_pages[g_page].title.c_str());
    // The bottom menu already names the page: the title row (with the back
    // button) is only shown for pages outside the menu or after a jump.
    set_hidden(lv_obj_get_parent(g_title), g_pages[g_page].nav && g_nav_stack.empty());
  }
  set_hidden(g_back, g_nav_stack.empty());
  bool any = false;
  for (int i = 0; i < SLOTS; i++) any = any || (g_cards[i].valid() && g_cards[i].page == g_page);
  set_hidden(g_empty_hint, any);
  if (g_grid != nullptr) {
    set_hidden(g_grid, !any);
    lv_obj_update_layout(g_grid);
    lv_obj_scroll_to_y(g_grid, 0, LV_ANIM_OFF);
  }
  for (int i = 0; i < SLOTS; i++) render_slot(i);
  render_nav();
}

inline void render_header() {
  if (g_header_label == nullptr) return;
  lv_label_set_text(g_header_label, g_header_entity.empty() ? "" : format_sensor(g_header_entity).c_str());
}

inline void render_alarm() {
  if (g_page_bg != nullptr)
    lv_obj_set_style_bg_color(g_page_bg, lv_color_hex(alarm_page_bg(alarm_status())), LV_PART_MAIN);
  for (int i = 0; i < SLOTS; i++)
    if (g_cards[i].type == "alarm") render_slot(i);
}

inline void render_entity(const std::string &entity) {
  float v;
  if (parse_number(state_of(entity), &v))
    for (int i = 0; i < SLOTS; i++)
      if (g_cards[i].type == "chart" && g_cards[i].entity == entity) g_history[i].add(v);
  for (int i = 0; i < SLOTS; i++)
    if (g_cards[i].entity == entity && g_cards[i].type != "subpage" && g_cards[i].type != "alarm") render_slot(i);
  if (entity == g_header_entity) render_header();
  if (is_alarm_entity(entity)) {
    std::string text;
    int level = alarm_status(&text);
    ESP_LOGI("panel_cards", "Alarm sensor %s = %s -> level %d (%s)", entity.c_str(), state_of(entity).c_str(), level,
             text.c_str());
    render_alarm();
  }
}

// ------------------------------------------------------- Home Assistant API

inline void subscribe_key(const std::string &entity, const std::string &attribute) {
  auto *api = esphome::api::global_api_server;
  if (api == nullptr) return;
  std::string key = attribute.empty() ? entity : entity + "|" + attribute;
  if (!g_subscribed.insert(key).second) return;

  std::function<void(esphome::StringRef)> cb = [key, entity](esphome::StringRef value) {
    g_states[key] = value.str();
    render_entity(entity);
  };
  esphome::optional<std::string> attr;
  if (!attribute.empty()) attr = attribute;
  api->subscribe_home_assistant_state(entity, attr, std::move(cb));

  // Subscriptions are only replayed to Home Assistant when it (re)connects.
  // If it is already connected, announce the new subscription right away so a
  // card added from the web page goes live without a reboot.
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
    ESP_LOGW("panel_cards", "Home Assistant not connected; dropping %s", service.c_str());
    return;
  }
  esphome::api::HomeassistantActionRequest req;
  req.service = esphome::StringRef(service);
  esphome::api::HomeassistantServiceMap kv;
  kv.key = esphome::StringRef("entity_id");
  kv.value = esphome::StringRef(entity);
  req.data.init(1);
  req.data.push_back(kv);
  ESP_LOGI("panel_cards", "Calling %s on %s", service.c_str(), entity.c_str());
  api->send_homeassistant_action(req);
}

// ------------------------------------------------------------- navigation

// Ignore taps for a short while (used when a touch wakes the dimmed screen).
inline void suppress_clicks(uint32_t ms) { g_clicks_blocked_until = esphome::millis() + ms; }
inline bool clicks_blocked() { return (int32_t) (g_clicks_blocked_until - esphome::millis()) > 0; }

inline void set_page(int page, bool push = true) {
  if (page < 0 || page >= (int) g_pages.size()) page = 0;
  if (push && page != g_page) g_nav_stack.push_back(g_page);
  g_page = page;
  render_page();
}

// Bottom-menu navigation starts a fresh history.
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

inline void nav_event_cb(lv_event_t *e) {
  if (clicks_blocked()) return;
  open_root((int) (intptr_t) lv_event_get_user_data(e));
}

inline void rebuild_nav() {
  if (g_nav == nullptr) return;
  lv_obj_clean(g_nav);
  g_nav_buttons.assign(g_pages.size(), nullptr);
  for (int i = 0; i < (int) g_pages.size(); i++) {
    const Page &p = g_pages[i];
    if (!p.nav) continue;
    lv_obj_t *btn = lv_btn_create(g_nav);
    lv_obj_remove_style_all(btn);
    lv_obj_set_height(btn, lv_pct(100));
    lv_obj_set_flex_grow(btn, 1);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn, 8, 0);
    lv_obj_set_style_text_color(btn, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x103E5C), LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_set_style_border_side(btn, LV_BORDER_SIDE_TOP, LV_STATE_CHECKED);
    lv_obj_set_style_border_width(btn, 2, LV_STATE_CHECKED);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x00FF00), LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1A4A6A), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, nav_event_cb, LV_EVENT_CLICKED, (void *) (intptr_t) i);

    if (const char *glyph = find_icon(p.icon)) {
      lv_obj_t *icon = lv_label_create(btn);
      if (g_icon_font != nullptr) lv_obj_set_style_text_font(icon, g_icon_font, 0);
      lv_label_set_text(icon, glyph);
    }
    lv_obj_t *label = lv_label_create(btn);
    if (g_text_font != nullptr) lv_obj_set_style_text_font(label, g_text_font, 0);
    lv_label_set_text(label, p.title.c_str());
    g_nav_buttons[i] = btn;
  }
  render_nav();
}

// --------------------------------------------------------- config setters

inline void set_config(int slot, const std::string &raw) {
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
    if (c.type != "toggle" && c.type != "sensor" && c.type != "action" && c.type != "subpage" && c.type != "alarm" &&
        c.type != "chart" && c.type != "clock" && c.type != "map" && !is_airmon_type(c.type))
      c = Card{};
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
  if (c.valid() && c.type != "subpage" && c.type != "alarm" && c.type != "clock" && !is_airmon_type(c.type))
    subscribe_entity(c.entity, c.type == "sensor" || c.type == "chart");
  render_page();
}

inline void set_pages(const std::string &raw) {
  std::vector<Page> pages;
  for (const auto &entry : split(raw, ';')) {
    if (pages.size() >= (size_t) MAX_PAGES) break;
    auto f = split(entry, '|');
    Page p;
    p.title = f[0];
    if (p.title.empty()) continue;
    if (f.size() > 1) p.icon = f[1];
    p.nav = f.size() < 3 || f[2] != "0";
    pages.push_back(p);
  }
  if (pages.empty()) pages.push_back({"Головна", "home", true});
  g_pages = pages;
  g_nav_stack.clear();
  if (g_page >= (int) g_pages.size()) g_page = 0;
  rebuild_nav();
  render_page();
}

inline void set_header_entity(const std::string &entity) {
  g_header_entity = entity;
  subscribe_entity(entity, true);
  render_header();
}

inline bool ends_with(const std::string &s, const char *suffix) {
  size_t n = strlen(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// "<region>_air[;<sibling with another entity_id>...]" (see the top of the
// file); the bare prefix "binary_sensor.<region>" is accepted too.
inline void set_alarm_entity(const std::string &raw) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= raw.size()) {
    size_t end = raw.find(';', start);
    if (end == std::string::npos) end = raw.size();
    std::string p = raw.substr(start, end - start);
    p.erase(0, p.find_first_not_of(' '));
    p.erase(p.find_last_not_of(' ') + 1);
    if (!p.empty()) parts.push_back(p);
    start = end + 1;
  }
  for (auto &e : g_alarm_entities) e.clear();
  if (!parts.empty()) {
    std::string base = parts[0];
    if (ends_with(base, "_air")) base.resize(base.size() - 4);
    for (size_t i = 0; i < kAlarmKindCount; i++) g_alarm_entities[i] = base + kAlarmKinds[i].suffix;
    // Overrides: the first kind whose suffix the entity ends with
    // (_air_red / _air_yellow are listed before _air).
    for (size_t j = 1; j < parts.size(); j++)
      for (size_t i = 0; i < kAlarmKindCount; i++)
        if (ends_with(parts[j], kAlarmKinds[i].suffix)) {
          g_alarm_entities[i] = parts[j];
          break;
        }
    for (const auto &e : g_alarm_entities) subscribe_entity(e, false);
  }
  render_alarm();
}

// Call every second: closes chart buckets and redraws visible charts.
inline void tick() {
  panel_map::tick();
  panel_airmon::tick();
  // Map cards and the open overlay follow the feed and the home marker blink.
  static uint32_t seen_rev = 0;
  static bool seen_blink = false;
  const bool blink_matters =
      panel_map::g_home >= 0 && panel_map::level_of(panel_map::g_home) != panel_map::LEVEL_NONE;
  const bool map_changed =
      panel_map::g_revision != seen_rev || (blink_matters && panel_map::g_blink != seen_blink);
  seen_rev = panel_map::g_revision;
  seen_blink = panel_map::g_blink;
  if (map_changed) {
    for (int i = 0; i < SLOTS; i++)
      if (g_cards[i].type == "map" && g_cards[i].page == g_page) render_slot(i);
    if (g_map.root != nullptr && !lv_obj_has_flag(g_map.root, LV_OBJ_FLAG_HIDDEN)) map_overlay_refresh();
  }
  // Clocks: redraw when the minute (or the sync state) changes.
  static int last_minute = -2;
  struct tm t;
  int minute = local_now(&t) ? t.tm_hour * 60 + t.tm_min : -1;
  if (minute != last_minute) {
    last_minute = minute;
    for (int i = 0; i < SLOTS; i++)
      if (g_cards[i].type == "clock" && g_cards[i].page == g_page) render_slot(i);
  }
  // airmon cards: redraw on new data and once a minute (ages, outage marker)
  static uint32_t seen_airmon = 0xFFFFFFFFu;
  static int last_airmon_minute = -3;
  if (panel_airmon::g_revision != seen_airmon || minute != last_airmon_minute) {
    seen_airmon = panel_airmon::g_revision;
    last_airmon_minute = minute;
    for (int i = 0; i < SLOTS; i++)
      if (is_airmon_type(g_cards[i].type) && g_cards[i].page == g_page) render_slot(i);
  }
  uint32_t now = esphome::millis();
  for (int i = 0; i < SLOTS; i++) {
    if (g_cards[i].type != "chart") continue;
    if (g_history[i].advance(now) && g_cards[i].page == g_page) render_slot(i);
  }
}

inline void set_small_font(const lv_font_t *font) { g_small_font = font; }

// Time fonts smallest first, then the date fonts for small and big cards.
inline void set_clock_fonts(std::vector<const lv_font_t *> time_fonts, const lv_font_t *date_small,
                            const lv_font_t *date_large) {
  g_clock_fonts = std::move(time_fonts);
  g_clock_date_small = date_small;
  g_clock_date_large = date_large;
}

// ------------------------------------------------------- widget binding

inline void bind_page(lv_obj_t *title, lv_obj_t *back, lv_obj_t *empty_hint, lv_obj_t *grid) {
  g_title = title;
  g_back = back;
  g_empty_hint = empty_hint;
  g_grid = grid;
  g_page_bg = lv_obj_get_parent(grid);
  render_page();
  render_alarm();
}

inline void bind_nav(lv_obj_t *container, const lv_font_t *icon_font, const lv_font_t *text_font) {
  g_nav = container;
  lv_obj_set_layout(container, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(container, LV_FLEX_FLOW_ROW);
  g_icon_font = icon_font;
  g_text_font = text_font;
  rebuild_nav();
}

inline void bind_header(lv_obj_t *label) {
  g_header_label = label;
  render_header();
}

inline void bind(int slot, lv_obj_t *card, lv_obj_t *icon, lv_obj_t *label, lv_obj_t *value) {
  if (slot < 1 || slot > SLOTS) return;
  g_widgets[slot - 1] = Widgets{card, icon, label, value};
  render_slot(slot - 1);
}

inline void on_click(int slot) {
  if (slot < 1 || slot > SLOTS || clicks_blocked()) return;
  const Card &c = g_cards[slot - 1];
  if (!c.valid()) return;
  if (c.type == "subpage") {
    set_page(atoi(c.entity.c_str()));
    return;
  }
  if (c.type == "map") {
    map_overlay_open();
    return;
  }
  if (c.type == "sensor" || c.type == "alarm" || c.type == "clock" || is_airmon_type(c.type)) return;

  std::string domain = domain_of(c.entity);
  std::string service;
  if (c.type == "toggle") {
    if (domain == "cover") {
      service = "cover.toggle";
    } else if (domain == "lock") {
      service = is_active_state(state_of(c.entity)) ? "lock.lock" : "lock.unlock";
    } else {
      service = "homeassistant.toggle";
    }
  } else {  // action
    if (domain == "scene") service = "scene.turn_on";
    else if (domain == "script") service = "script.turn_on";
    else if (domain == "automation") service = "automation.trigger";
    else if (domain == "button") service = "button.press";
    else if (domain == "input_button") service = "input_button.press";
    else service = "homeassistant.turn_on";
  }
  call_action(service, c.entity);
}

}  // namespace panel_cards
