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
#include "panel_weather_icon.h"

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
  bool rotate = true;
  int seconds = 15;  // page display time in rotation mode
};

// Lazily allocated widgets of the weather card (one slot only). Keeping these
// pointers out of Widgets[24] saves ~5 KB of scarce internal RAM.
struct WeatherCardUi {
  lv_obj_t *icon_img = nullptr;
  lv_image_dsc_t *icon_dsc = nullptr;
  uint16_t *icon_buf = nullptr;
  int icon_alloc = 0;
  lv_obj_t *temp = nullptr;
  lv_obj_t *text = nullptr;
  lv_obj_t *det = nullptr;
  lv_obj_t *div = nullptr;
  lv_obj_t *upd = nullptr;
  lv_obj_t *day_icon[3] = {};
  lv_image_dsc_t *day_dsc[3] = {};
  uint16_t *day_buf[3] = {};
  int day_alloc = 0;
  lv_obj_t *day_label[3] = {};
  lv_obj_t *day_temp[3] = {};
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
  // Prospector-style outages card text
  lv_obj_t *out_title = nullptr;
  lv_obj_t *out_hours = nullptr;
  lv_obj_t *out_time = nullptr;
  lv_obj_t *out_next = nullptr;
  lv_obj_t *out_upd = nullptr;
  lv_obj_t *out_labels_box = nullptr;
  std::vector<lv_obj_t *> out_labels;
  // Prospector-style map card legend and home-oblast status
  lv_obj_t *map_legend = nullptr;
  lv_obj_t *map_home = nullptr;
  lv_obj_t *map_home_name = nullptr;
  lv_obj_t *map_home_level = nullptr;
  lv_obj_t *map_home_dot = nullptr;
  // Prospector-style weather card (allocated on demand for that card only)
  WeatherCardUi *wx = nullptr;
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
inline std::vector<Page> g_pages = {{"Головна", "home", true, true, 15}};
inline std::map<std::string, std::string> g_states;  // key: entity or entity|attribute
inline std::set<std::string> g_subscribed;
inline std::vector<int> g_nav_stack;  // previously visited pages, for "back"
inline int g_page = 0;
inline bool g_page_rotation_enabled = false;
inline uint32_t g_page_shown_ms = 0;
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
inline const lv_font_t *g_weather_big_font = nullptr;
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

// Prospector palettes are RGB565 (panel_map / panel_airmon), while LVGL
// lv_color_hex() expects 24-bit RGB888. Convert before passing to styles.
inline uint32_t rgb565_to_rgb888(uint16_t c) {
  const uint32_t r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
  return ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31);
}

// Small LVGL constructors shared by the Prospector-style outages and map cards.
inline lv_obj_t *new_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color) {
  lv_obj_t *label = lv_label_create(parent);
  if (font != nullptr) lv_obj_set_style_text_font(label, font, 0);
  lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
  lv_obj_set_style_bg_opa(label, LV_OPA_TRANSP, 0);
  lv_obj_set_style_pad_all(label, 0, 0);
  lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
  return label;
}

inline lv_obj_t *new_box(lv_obj_t *parent, uint32_t color, int w, int h, int radius = 0) {
  lv_obj_t *box = lv_obj_create(parent);
  lv_obj_remove_style_all(box);
  lv_obj_set_size(box, w, h);
  lv_obj_set_style_bg_color(box, lv_color_hex(rgb565_to_rgb888(color)), 0);
  lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(box, radius, 0);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
  return box;
}

inline const lv_font_t *small_font_or_text() {
  return g_small_font != nullptr ? g_small_font : g_text_font;
}

inline lv_obj_t *build_legend(lv_obj_t *parent, const lv_font_t *font = nullptr) {
  if (font == nullptr) font = small_font_or_text();
  const int box_sz = font == g_text_font ? 12 : 9;
  lv_obj_t *legend = lv_obj_create(parent);
  lv_obj_remove_style_all(legend);
  lv_obj_set_size(legend, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_style_pad_hor(legend, 6, 0);
  lv_obj_set_style_pad_ver(legend, 2, 0);
  lv_obj_set_layout(legend, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(legend, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(legend, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(legend, font == g_text_font ? 10 : 7, 0);
  lv_obj_remove_flag(legend, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(legend, LV_OBJ_FLAG_SCROLLABLE);
  const uint16_t colors[] = {panel_map::C_CLEAR, panel_map::C_YELLOW, panel_map::C_RED};
  const char *titles[] = {"Спокій", "Загроза", "Тривога"};
  for (int i = 0; i < 3; i++) {
    new_box(legend, colors[i], box_sz, box_sz, 0);
    lv_obj_t *label = new_label(legend, font, 0xFFFFFF);
    lv_label_set_text(label, titles[i]);
  }
  return legend;
}

// "Домашній / <область> / ● <рівень>" block under the western tip of the map,
// exactly like drawHomeRegionStatus on the Prospector display.
inline lv_obj_t *build_home_box(lv_obj_t *parent, lv_obj_t *&name, lv_obj_t *&level, lv_obj_t *&dot,
                                const lv_font_t *font = nullptr) {
  if (font == nullptr) font = small_font_or_text();
  const int name_w = font == g_text_font ? 172 : 118;
  const int dot_sz = font == g_text_font ? 12 : 8;
  lv_obj_t *box = lv_obj_create(parent);
  lv_obj_remove_style_all(box);
  lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_color(box, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_all(box, 4, 0);
  lv_obj_set_layout(box, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(box, 1, 0);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *caption = new_label(box, font, rgb565_to_rgb888(0x8410));
  lv_label_set_text(caption, "Домашній");
  name = new_label(box, font, 0xFFFFFF);
  lv_obj_set_width(name, name_w);
  lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
  lv_obj_t *row = lv_obj_create(box);
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_layout(row, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(row, 5, 0);
  lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
  dot = new_box(row, panel_map::C_CLEAR, dot_sz, dot_sz, dot_sz / 2);
  level = new_label(row, font, rgb565_to_rgb888(panel_map::C_CLEAR));
  lv_label_set_text(level, "Спокій");
  return box;
}

inline void update_home_box(lv_obj_t *box, lv_obj_t *name, lv_obj_t *level, lv_obj_t *dot) {
  if (box == nullptr) return;
  if (panel_map::g_home < 0) {
    set_hidden(box, true);
    return;
  }
  std::string nm = panel_map::home_oblast_name();
  // UTF-8: " обл." is 8 bytes (space + 2 bytes each for о, б, л + dot);
  // erasing fewer bytes leaves a broken continuation byte on screen.
  static const char *const obl_suffix = " обл.";
  const size_t pos = nm.find(obl_suffix);
  if (pos != std::string::npos) nm.erase(pos, strlen(obl_suffix));
  if (name != nullptr) lv_label_set_text(name, nm.c_str());
  const uint8_t lv = panel_map::home_oblast_level();
  const uint16_t color = panel_map::level_color(lv);
  if (level != nullptr) {
    lv_label_set_text(level, panel_map::level_text(lv));
    lv_obj_set_style_text_color(level, lv_color_hex(rgb565_to_rgb888(color)), 0);
  }
  if (dot != nullptr) lv_obj_set_style_bg_color(dot, lv_color_hex(rgb565_to_rgb888(color)), 0);
  set_hidden(box, false);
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
  lv_obj_t *info_dot = nullptr;
  lv_obj_t *home = nullptr;
  lv_obj_t *home_name = nullptr;
  lv_obj_t *home_level = nullptr;
  lv_obj_t *home_dot = nullptr;
  lv_image_dsc_t dsc;
  uint16_t *buf = nullptr;
  int alloc_w = 0, alloc_h = 0;
  int w = 0, h = 0;
  int map_h = 0;  // map image height; bottom band holds the legend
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
  const int hit = panel_map::hromada_at(point.x - area.x1, point.y - area.y1, g_map.w, g_map.map_h, true);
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
  map_render_into(g_map.img, g_map.dsc, g_map.buf, g_map.alloc_w, g_map.alloc_h, g_map.w, g_map.map_h, true, g_map.sel);
  if (g_map.info == nullptr) return;
  if (g_map.sel < 0) {
    lv_obj_add_flag(g_map.info, LV_OBJ_FLAG_HIDDEN);
    if (g_map.legend != nullptr) lv_obj_clear_flag(g_map.legend, LV_OBJ_FLAG_HIDDEN);
    update_home_box(g_map.home, g_map.home_name, g_map.home_level, g_map.home_dot);
    return;
  }
  if (g_map.legend != nullptr) lv_obj_add_flag(g_map.legend, LV_OBJ_FLAG_HIDDEN);
  set_hidden(g_map.home, true);
  const int hi = g_map.sel;
  char dur[40];
  map_duration(hi, dur, sizeof(dur));
  lv_label_set_text(g_map.name, MAP_HROMADA[hi].name);
  const std::string oblast = panel_map::oblast_name(MAP_HROMADA[hi].oblast);
  std::string ob_short = oblast;
  static const char *const obl_suffix = " обл.";
  const size_t pos = ob_short.find(obl_suffix);
  if (pos != std::string::npos) ob_short.erase(pos, strlen(obl_suffix));
  const std::string lvl = panel_map::level_text(panel_map::level_of(hi));
  std::string opts[4];
  opts[0] = oblast + " · " + lvl + (dur[0] ? " " + std::string(dur) : "");
  opts[1] = ob_short + " · " + lvl + (dur[0] ? " " + std::string(dur) : "");
  opts[2] = ob_short + (dur[0] ? " · " + std::string(dur) : " · " + lvl);
  opts[3] = dur[0] ? std::string(dur) : ob_short;
  const lv_font_t *font = small_font_or_text();
  std::string sub = opts[3];
  for (const auto &candidate : opts) {
    if (font == nullptr) {
      sub = candidate;
      break;
    }
    lv_point_t sz;
    lv_text_get_size(&sz, candidate.c_str(), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (sz.x <= 420 - 28 - 16) {
      sub = candidate;
      break;
    }
  }
  lv_label_set_text(g_map.sub, sub.c_str());
  const uint16_t color = panel_map::level_color(panel_map::level_of(hi));
  if (g_map.info_dot != nullptr) lv_obj_set_style_bg_color(g_map.info_dot, lv_color_hex(rgb565_to_rgb888(color)), 0);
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
  lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(root, 0, 0);
  lv_obj_set_style_pad_all(root, 0, 0);
  lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(root, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(root, map_overlay_click, LV_EVENT_CLICKED, nullptr);
  g_map.root = root;
  g_map.w = screen_w;
  g_map.h = screen_h - 100;
  const int legend_h = 34;
  g_map.map_h = g_map.h - legend_h;

  g_map.img = lv_image_create(root);
  lv_obj_remove_flag(g_map.img, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_size(g_map.img, g_map.w, g_map.map_h);
  lv_obj_align(g_map.img, LV_ALIGN_TOP_MID, 0, 0);

  // legend along the bottom black band, centred (no pill, as on Prospector)
  g_map.legend = build_legend(root, g_text_font);
  lv_obj_align(g_map.legend, LV_ALIGN_BOTTOM_MID, 0, -2);

  // home-oblast status at the left side; hidden while a hromada card is open
  g_map.home = build_home_box(root, g_map.home_name, g_map.home_level, g_map.home_dot, g_text_font);
  lv_obj_align(g_map.home, LV_ALIGN_BOTTOM_LEFT, 16, -(legend_h + 14));

  // tapped hromada: bottom-centre card like the Prospector map page
  lv_obj_t *info = lv_obj_create(root);
  lv_obj_remove_style_all(info);
  lv_obj_set_size(info, 420, 78);
  lv_obj_align(info, LV_ALIGN_BOTTOM_MID, 0, -(legend_h + 10));
  lv_obj_set_style_bg_color(info, lv_color_hex(rgb565_to_rgb888(0x18C3)), 0);
  lv_obj_set_style_bg_opa(info, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(info, 10, 0);
  lv_obj_set_style_border_width(info, 2, 0);
  lv_obj_set_style_border_color(info, lv_color_hex(rgb565_to_rgb888(0x4208)), 0);
  lv_obj_set_style_pad_all(info, 0, 0);
  lv_obj_clear_flag(info, LV_OBJ_FLAG_SCROLLABLE);
  g_map.info_dot = new_box(info, panel_map::C_CLEAR, 10, 10, 5);
  lv_obj_align(g_map.info_dot, LV_ALIGN_LEFT_MID, 16, 0);
  g_map.name = new_label(info, g_text_font, 0xFFFFFF);
  lv_obj_set_width(g_map.name, 370);
  lv_label_set_long_mode(g_map.name, LV_LABEL_LONG_DOT);
  lv_obj_align(g_map.name, LV_ALIGN_TOP_LEFT, 32, 10);
  g_map.sub = new_label(info, small_font_or_text(), rgb565_to_rgb888(0x8410));
  lv_obj_set_width(g_map.sub, 380);
  lv_label_set_long_mode(g_map.sub, LV_LABEL_LONG_DOT);
  lv_obj_align(g_map.sub, LV_ALIGN_BOTTOM_LEFT, 14, -12);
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

inline std::string deg_text(float v);
inline std::string age_text(bool valid, uint32_t fetched_ms);
inline void set_weather_image(lv_obj_t *img, lv_image_dsc_t *dsc, uint16_t *&buf, int &alloc, int sz,
                              const std::string &icon, bool is_day);

// ------------------------------------------- outages detail overlay

struct OutagesOverlay {
  lv_obj_t *root = nullptr;
  lv_obj_t *close = nullptr;
  lv_obj_t *left = nullptr;
  lv_obj_t *right = nullptr;
  lv_obj_t *title = nullptr;
  lv_obj_t *sub = nullptr;
  lv_obj_t *attention = nullptr;
  lv_obj_t *hours = nullptr;
  lv_obj_t *time = nullptr;
  lv_obj_t *next = nullptr;
  lv_obj_t *bar_img = nullptr;
  lv_image_dsc_t *bar_dsc = nullptr;
  uint16_t *bar_buf = nullptr;
  int bar_alloc_w = 0, bar_alloc_h = 0;
  lv_obj_t *labels_box = nullptr;
  std::vector<lv_obj_t *> labels;
  lv_obj_t *periods_box = nullptr;
  lv_obj_t *pt_out = nullptr;
  lv_obj_t *pt_on = nullptr;
  lv_obj_t *hist_title = nullptr;
  lv_obj_t *hist_empty = nullptr;
  lv_obj_t *hist_list = nullptr;
  std::vector<lv_obj_t *> hist_rows;
  std::vector<lv_obj_t *> hist_texts;
  int root_w = 0, root_h = 0, left_w = 0, right_w = 0;
  bool close_pending = false;
};
inline OutagesOverlay g_outages_overlay;

struct WeatherOverlay {
  lv_obj_t *root = nullptr;
  lv_obj_t *close = nullptr;
  lv_obj_t *title = nullptr;
  lv_obj_t *sub = nullptr;
  lv_obj_t *cur_img = nullptr;
  lv_image_dsc_t *cur_dsc = nullptr;
  uint16_t *cur_buf = nullptr;
  int cur_alloc = 0;
  lv_obj_t *temp = nullptr;
  lv_obj_t *text = nullptr;
  lv_obj_t *stats = nullptr;
  lv_obj_t *hours_title = nullptr;
  lv_obj_t *hour_strip = nullptr;
  lv_image_dsc_t *hour_dsc = nullptr;
  uint16_t *hour_buf = nullptr;
  int hour_w = 0, hour_h = 0;
  lv_obj_t *hour_lbl[panel_airmon::HOURLY_MAX] = {};
  lv_obj_t *days_title = nullptr;
  lv_obj_t *day_strip = nullptr;
  lv_image_dsc_t *day_dsc = nullptr;
  uint16_t *day_buf = nullptr;
  int day_w = 0, day_h = 0;
  uint16_t *tmp_buf = nullptr;
  int tmp_sz = 0;
  lv_obj_t *day_lbl[panel_airmon::FORECAST_DAYS] = {};
  lv_obj_t *foot = nullptr;
  int root_w = 0, root_h = 0;
  bool close_pending = false;
};
inline WeatherOverlay g_weather_overlay;

inline lv_obj_t *make_overlay_close(lv_obj_t *root, lv_event_cb_t cb) {
  lv_obj_t *close = lv_button_create(root);
  lv_obj_set_size(close, 46, 46);
  lv_obj_align(close, LV_ALIGN_TOP_RIGHT, -14, 14);
  lv_obj_set_style_bg_color(close, lv_color_hex(0x101820), 0);
  lv_obj_set_style_border_color(close, lv_color_hex(0x2A3440), 0);
  lv_obj_set_style_radius(close, 23, 0);
  lv_obj_set_style_shadow_width(close, 0, 0);
  lv_obj_add_event_cb(close, cb, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *x = lv_label_create(close);
  lv_label_set_text(x, "\U000F0156");
  if (g_icon_font != nullptr) lv_obj_set_style_text_font(x, g_icon_font, 0);
  lv_obj_set_style_text_color(x, lv_color_hex(0xFFFFFF), 0);
  lv_obj_center(x);
  return close;
}

inline void outages_overlay_destroy() {
  OutagesOverlay &ui = g_outages_overlay;
  if (ui.root != nullptr) lv_obj_delete(ui.root);
  if (ui.bar_dsc != nullptr) delete ui.bar_dsc;
  if (ui.bar_buf != nullptr) panel_map::pfree(ui.bar_buf);
  ui = OutagesOverlay{};
}

inline void outages_overlay_close_click(lv_event_t *e) {
  // Deleting the root while its button is dispatching LV_EVENT_CLICKED is
  // unsafe; hide it now and let tick() free it.
  if (g_outages_overlay.root != nullptr) lv_obj_add_flag(g_outages_overlay.root, LV_OBJ_FLAG_HIDDEN);
  g_outages_overlay.close_pending = true;
}

inline void outages_overlay_build() {
  if (g_outages_overlay.root != nullptr) return;
  OutagesOverlay &ui = g_outages_overlay;
  ui.root_w = lv_obj_get_width(lv_screen_active());
  ui.root_h = lv_obj_get_height(lv_screen_active()) - 100;
  const int margin = 20, gap = 24;
  ui.right_w = ui.root_w >= 900 ? 360 : ui.root_w / 3;
  ui.left_w = ui.root_w - 2 * margin - gap - ui.right_w;

  lv_obj_t *root = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(root);
  lv_obj_set_size(root, ui.root_w, ui.root_h);
  lv_obj_set_pos(root, 0, 50);
  lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
  ui.root = root;
  ui.close = make_overlay_close(root, outages_overlay_close_click);

  lv_obj_t *left = lv_obj_create(root);
  lv_obj_remove_style_all(left);
  lv_obj_set_size(left, ui.left_w, ui.root_h - 24);
  lv_obj_set_pos(left, margin, 12);
  lv_obj_remove_flag(left, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
  ui.left = left;
  const lv_font_t *small = small_font_or_text();

  ui.title = new_label(left, g_text_font, 0x3BA7FF);
  lv_label_set_text(ui.title, "Відключення");
  ui.sub = new_label(left, small, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(ui.sub, ui.left_w);
  lv_label_set_long_mode(ui.sub, LV_LABEL_LONG_DOT);
  ui.attention = new_label(left, small, rgb565_to_rgb888(0xFE40));
  lv_obj_set_width(ui.attention, ui.left_w);
  lv_obj_set_height(ui.attention, 38);
  lv_label_set_long_mode(ui.attention, LV_LABEL_LONG_WRAP);
  ui.hours = new_label(left, g_text_font, 0xFFFFFF);
  ui.time = new_label(left, g_text_font, rgb565_to_rgb888(0xFE40));
  ui.next = new_label(left, g_text_font, 0xFFFFFF);
  lv_obj_set_width(ui.next, ui.left_w);
  lv_label_set_long_mode(ui.next, LV_LABEL_LONG_DOT);
  ui.bar_img = lv_image_create(left);
  lv_obj_remove_flag(ui.bar_img, LV_OBJ_FLAG_CLICKABLE);
  ui.bar_dsc = new lv_image_dsc_t();
  ui.labels_box = lv_obj_create(left);
  lv_obj_remove_style_all(ui.labels_box);
  lv_obj_set_width(ui.labels_box, ui.left_w);
  lv_obj_set_height(ui.labels_box, 26);
  lv_obj_set_layout(ui.labels_box, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(ui.labels_box, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(ui.labels_box, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
  lv_obj_remove_flag(ui.labels_box, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(ui.labels_box, LV_OBJ_FLAG_SCROLLABLE);
  for (int k = 0; k < 5; k++) {
    lv_obj_t *l = new_label(ui.labels_box, g_text_font, rgb565_to_rgb888(0x8410));
    ui.labels.push_back(l);
  }
  ui.periods_box = lv_obj_create(left);
  lv_obj_remove_style_all(ui.periods_box);
  lv_obj_set_width(ui.periods_box, ui.left_w);
  lv_obj_set_layout(ui.periods_box, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(ui.periods_box, LV_FLEX_FLOW_ROW);
  lv_obj_set_style_pad_column(ui.periods_box, 16, 0);
  lv_obj_remove_flag(ui.periods_box, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(ui.periods_box, LV_OBJ_FLAG_SCROLLABLE);
  const int col_w = (ui.left_w - 16) / 2;
  ui.pt_out = new_label(ui.periods_box, small, rgb565_to_rgb888(0xFA69));
  lv_obj_set_width(ui.pt_out, col_w);
  lv_label_set_long_mode(ui.pt_out, LV_LABEL_LONG_WRAP);
  ui.pt_on = new_label(ui.periods_box, small, rgb565_to_rgb888(0x4F2D));
  lv_obj_set_width(ui.pt_on, col_w);
  lv_label_set_long_mode(ui.pt_on, LV_LABEL_LONG_WRAP);

  lv_obj_t *right = lv_obj_create(root);
  lv_obj_remove_style_all(right);
  lv_obj_set_size(right, ui.right_w, ui.root_h - 24);
  lv_obj_set_pos(right, margin + ui.left_w + gap, 12);
  lv_obj_set_layout(right, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(right, 8, 0);
  lv_obj_remove_flag(right, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
  ui.right = right;
  ui.hist_title = new_label(right, g_text_font, 0xFFFFFF);
  lv_label_set_text(ui.hist_title, "Історія змін");
  ui.hist_empty = new_label(right, small, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(ui.hist_empty, ui.right_w);
  lv_label_set_long_mode(ui.hist_empty, LV_LABEL_LONG_WRAP);
  lv_label_set_text(ui.hist_empty, "");
  ui.hist_list = lv_obj_create(right);
  lv_obj_remove_style_all(ui.hist_list);
  lv_obj_set_width(ui.hist_list, LV_PCT(100));
  lv_obj_set_height(ui.hist_list, LV_SIZE_CONTENT);
  lv_obj_set_layout(ui.hist_list, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(ui.hist_list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(ui.hist_list, 6, 0);
  lv_obj_remove_flag(ui.hist_list, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(ui.hist_list, LV_OBJ_FLAG_SCROLLABLE);
  for (int k = 0; k < panel_airmon::HISTORY_MAX; k++) {
    lv_obj_t *row = lv_obj_create(ui.hist_list);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(row, 3, 0);
    lv_obj_set_style_pad_left(row, 8, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *lbl = new_label(row, small, 0xFFFFFF);
    lv_obj_set_width(lbl, ui.right_w - 26);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    ui.hist_rows.push_back(row);
    ui.hist_texts.push_back(lbl);
  }
  lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
}

inline std::string outage_period_column(const char *title, const uint8_t *slots, int n, int slot_minutes,
                                        uint8_t kind, bool add_title) {
  std::string out;
  if (add_title) {
    if (!out.empty()) out += "\n";
    out += title;
    out += "\n";
  }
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
  if (add_title && !any) out += "—\n";
  return out;
}

// The history API summary uses U+2192 ("→"), which is not in the Roboto
// glyphset shipped with ESPHome; LVGL would draw a square. Use a plain arrow.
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

inline void outages_overlay_refresh() {
  OutagesOverlay &ui = g_outages_overlay;
  if (ui.root == nullptr || ui.bar_img == nullptr) return;
  using namespace panel_airmon;
  const Outages &o = g_outages;
  const lv_font_t *small = small_font_or_text();
  bool have_time = false;
  struct tm t;
  have_time = local_now(&t);
  char now_time[8] = "";
  if (have_time) snprintf(now_time, sizeof(now_time), "%02d:%02d", t.tm_hour, t.tm_min);

  std::string sub = o.group;
  const char *reg = panel_airmon::g_history.region_name[0] ? panel_airmon::g_history.region_name : o.region.c_str();
  if (reg && *reg) sub += std::string(" · ") + reg;
  if (!o.date.empty()) sub += " · " + o.date;
  lv_label_set_text(ui.sub, sub.c_str());

  bool has_att = o.valid && !o.attention.empty();
  lv_obj_align(ui.title, LV_ALIGN_TOP_LEFT, 0, 0);
  lv_obj_align(ui.sub, LV_ALIGN_TOP_LEFT, 0, 28);
  int y = 50;
  if (has_att) {
    lv_label_set_text(ui.attention, ("Повідомлення ДТЕК: " + o.attention).c_str());
    lv_obj_align(ui.attention, LV_ALIGN_TOP_LEFT, 0, y);
    set_hidden(ui.attention, false);
    y += 42;
  } else {
    set_hidden(ui.attention, true);
  }

  if (!o.valid) {
    lv_label_set_text(ui.hours, configured() ? "Завантаження..." : "Не налаштовано");
    lv_obj_set_style_text_color(ui.hours, lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
    lv_obj_align(ui.hours, LV_ALIGN_TOP_LEFT, 0, y);
    set_hidden(ui.time, true);
    lv_label_set_text(ui.next, "Графік відключень ще не завантажено");
    lv_obj_set_style_text_color(ui.next, lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
    lv_obj_align(ui.next, LV_ALIGN_TOP_LEFT, 0, y + 30);
    set_hidden(ui.next, false);
    set_hidden(ui.bar_img, true);
    set_hidden(ui.labels_box, true);
    set_hidden(ui.periods_box, true);
  } else {
    lv_obj_set_style_text_color(ui.hours, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(ui.hours, ("Без світла: " + format_number(o.outage_hours) + " год").c_str());
    lv_obj_align(ui.hours, LV_ALIGN_TOP_LEFT, 0, y);
    if (have_time) {
      lv_label_set_text(ui.time, now_time);
      lv_obj_align(ui.time, LV_ALIGN_TOP_RIGHT, 0, y);
      set_hidden(ui.time, false);
    } else {
      set_hidden(ui.time, true);
    }
    std::string next = "Світло є";
    if (!o.next_start.empty()) {
      next = (o.next_active ? "Зараз " : "Наступне ") + o.next_start;
      if (!o.next_end.empty()) next += "–" + o.next_end;
    }
    lv_label_set_text(ui.next, next.c_str());
    lv_obj_set_style_text_color(ui.next, lv_color_hex(rgb565_to_rgb888(o.next_active ? 0xFA69 : 0xFFFF)), 0);
    lv_obj_align(ui.next, LV_ALIGN_TOP_LEFT, 0, y + 30);
    set_hidden(ui.next, false);
    const int bar_y = y + 62;
    const int bar_h = 64;
    const int img_h = bar_image_height(bar_h);
    const int bw = ui.left_w;
    const size_t bytes = static_cast<size_t>(bw) * img_h * 2;
    if (ui.bar_buf == nullptr || ui.bar_alloc_w != bw || ui.bar_alloc_h != img_h) {
      if (ui.bar_buf != nullptr) panel_map::pfree(ui.bar_buf);
      ui.bar_buf = static_cast<uint16_t *>(panel_map::pmalloc(bytes));
      ui.bar_alloc_w = bw;
      ui.bar_alloc_h = img_h;
      if (ui.bar_buf == nullptr) {
        ESP_LOGE("panel_cards", "no PSRAM for outage detail bar");
        set_hidden(ui.bar_img, true);
      }
    }
    if (ui.bar_buf != nullptr) {
      const int now_sec = have_time ? t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec : -1;
      render_bar(ui.bar_buf, bw, bar_h, now_sec, o.tomorrow_n > 0);
      memset(ui.bar_dsc, 0, sizeof(*ui.bar_dsc));
      ui.bar_dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
      ui.bar_dsc->header.w = bw;
      ui.bar_dsc->header.h = img_h;
      ui.bar_dsc->header.cf = LV_COLOR_FORMAT_RGB565;
      ui.bar_dsc->header.stride = bw * 2;
      ui.bar_dsc->data = reinterpret_cast<const uint8_t *>(ui.bar_buf);
      ui.bar_dsc->data_size = static_cast<uint32_t>(bytes);
      lv_image_set_src(ui.bar_img, ui.bar_dsc);
      lv_obj_set_size(ui.bar_img, bw, img_h);
      lv_obj_align(ui.bar_img, LV_ALIGN_TOP_LEFT, 0, bar_y);
      set_hidden(ui.bar_img, false);
    }
    const int labels_y = bar_y + img_h + 4;
    const int n = o.today_n > 0 ? o.today_n : 24;
    const int step = n >= 48 ? 12 : 6;
    for (int k = 0; k < 5 && k < static_cast<int>(ui.labels.size()); k++) {
      std::string label = k == 4 ? std::string("24:00") : slot_label(std::min(k * step, n - 1), o.slot_minutes);
      lv_label_set_text(ui.labels[k], label.c_str());
    }
    lv_obj_align(ui.labels_box, LV_ALIGN_TOP_LEFT, 0, labels_y);
    set_hidden(ui.labels_box, false);
    const int per_y = labels_y + 26 + 10;
    const int per_h = ui.root_h - 24 - per_y;
    if (per_h >= 40) {
      lv_obj_set_height(ui.periods_box, per_h);
      lv_obj_align(ui.periods_box, LV_ALIGN_TOP_LEFT, 0, per_y);
      std::string out_txt, on_txt;
      out_txt += outage_period_column("Сьогодні · відключення", o.today, o.today_n, o.slot_minutes, ST_OUTAGE, true);
      on_txt += outage_period_column("Сьогодні · світло", o.today, o.today_n, o.slot_minutes, ST_POWER, true);
      if (o.tomorrow_n > 0) {
        out_txt += "\n";
        out_txt += outage_period_column("Завтра · відключення", o.tomorrow, o.tomorrow_n, o.slot_minutes, ST_OUTAGE, true);
        on_txt += "\n";
        on_txt += outage_period_column("Завтра · світло", o.tomorrow, o.tomorrow_n, o.slot_minutes, ST_POWER, true);
      } else {
        on_txt += "\nЗавтра · графік не опубліковано";
      }
      // trim trailing newline for tidy labels
      while (!out_txt.empty() && out_txt.back() == '\n') out_txt.pop_back();
      while (!on_txt.empty() && on_txt.back() == '\n') on_txt.pop_back();
      lv_label_set_text(ui.pt_out, out_txt.c_str());
      lv_label_set_text(ui.pt_on, on_txt.c_str());
      set_hidden(ui.periods_box, false);
    } else {
      set_hidden(ui.periods_box, true);
    }
  }

  // History rows
  const bool hv = panel_airmon::g_history.valid;
  if (!hv) {
    lv_label_set_text(ui.hist_empty, panel_airmon::g_history.http != 0 ? "Історія змін недоступна"
                                                                       : "Історія змін завантажується...");
    set_hidden(ui.hist_empty, false);
  } else if (panel_airmon::g_history.count == 0) {
    lv_label_set_text(ui.hist_empty, "Історія змін порожня");
    set_hidden(ui.hist_empty, false);
  } else {
    set_hidden(ui.hist_empty, true);
  }
  for (int k = 0; k < static_cast<int>(ui.hist_rows.size()); k++) {
    lv_obj_t *row = ui.hist_rows[k];
    lv_obj_t *lbl = ui.hist_texts[k];
    if (!hv || k >= panel_airmon::g_history.count) {
      set_hidden(row, true);
      continue;
    }
    const panel_airmon::HistoryItem &it = panel_airmon::g_history.items[k];
    uint16_t color = 0xFE40;
    const char *kind = "змінено";
    if (!strcmp(it.kind, "appeared")) { color = 0x4F2D; kind = "з'явився"; }
    else if (!strcmp(it.kind, "removed")) { color = 0xFA69; kind = "зник"; }
    lv_obj_set_style_border_color(row, lv_color_hex(rgb565_to_rgb888(color)), 0);
    char meta[80];
    time_t ts = parse_iso_epoch(it.changed_at);
    if (ts > 0) {
      struct tm lt;
      localtime_r(&ts, &lt);
      snprintf(meta, sizeof(meta), "%02d.%02d %02d:%02d · %s", lt.tm_mday, lt.tm_mon + 1, lt.tm_hour, lt.tm_min, kind);
    } else {
      snprintf(meta, sizeof(meta), "%s · %s", it.day[0] ? it.day : "—", kind);
    }
    std::string summary = safe_history_summary(it.summary);
    if (summary.empty()) summary = "—";
    std::string body = summary + "\n" + meta;
    lv_label_set_text(lbl, body.c_str());
    set_hidden(row, false);
  }
  (void) small;
}

inline void outages_overlay_open() {
  if (g_outages_overlay.close_pending) outages_overlay_destroy();
  outages_overlay_build();
  g_outages_overlay.close_pending = false;
  outages_overlay_refresh();
  lv_obj_clear_flag(g_outages_overlay.root, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(g_outages_overlay.root);
  g_clicks_blocked_until = esphome::millis() + 250;
}

// ------------------------------------------- weather detail overlay

inline void weather_overlay_destroy() {
  WeatherOverlay &ui = g_weather_overlay;
  if (ui.root != nullptr) lv_obj_delete(ui.root);
  if (ui.cur_dsc != nullptr) delete ui.cur_dsc;
  if (ui.cur_buf != nullptr) panel_map::pfree(ui.cur_buf);
  if (ui.hour_dsc != nullptr) delete ui.hour_dsc;
  if (ui.hour_buf != nullptr) panel_map::pfree(ui.hour_buf);
  if (ui.day_dsc != nullptr) delete ui.day_dsc;
  if (ui.day_buf != nullptr) panel_map::pfree(ui.day_buf);
  if (ui.tmp_buf != nullptr) panel_map::pfree(ui.tmp_buf);
  ui = WeatherOverlay{};
}

inline void weather_overlay_close_click(lv_event_t *e) {
  if (g_weather_overlay.root != nullptr) lv_obj_add_flag(g_weather_overlay.root, LV_OBJ_FLAG_HIDDEN);
  g_weather_overlay.close_pending = true;
}

inline void draw_weather_strip_icon(uint16_t *strip, int sw, int sh, int x, int y, int sz,
                                    const std::string &icon, bool is_day, uint16_t *tmp) {
  if (strip == nullptr || tmp == nullptr) return;
  panel_wx::draw(tmp, sz, sz, icon, is_day, 0x0000);
  for (int yy = 0; yy < sz && y + yy < sh; yy++)
    for (int xx = 0; xx < sz && x + xx < sw; xx++)
      strip[(y + yy) * sw + x + xx] = tmp[yy * sz + xx];
}

inline void weather_overlay_build() {
  if (g_weather_overlay.root != nullptr) return;
  WeatherOverlay &ui = g_weather_overlay;
  ui.root_w = lv_obj_get_width(lv_screen_active());
  ui.root_h = lv_obj_get_height(lv_screen_active()) - 100;
  lv_obj_t *root = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(root);
  lv_obj_set_size(root, ui.root_w, ui.root_h);
  lv_obj_set_pos(root, 0, 50);
  lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
  ui.root = root;
  ui.close = make_overlay_close(root, weather_overlay_close_click);
  const lv_font_t *small = small_font_or_text();
  ui.title = new_label(root, g_text_font, 0x3BA7FF);
  lv_label_set_text(ui.title, "Погода");
  lv_obj_align(ui.title, LV_ALIGN_TOP_LEFT, 20, 10);
  ui.sub = new_label(root, small, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(ui.sub, ui.root_w - 100);
  lv_label_set_long_mode(ui.sub, LV_LABEL_LONG_DOT);
  lv_obj_align(ui.sub, LV_ALIGN_TOP_LEFT, 20, 36);

  ui.cur_img = lv_image_create(root);
  lv_obj_remove_flag(ui.cur_img, LV_OBJ_FLAG_CLICKABLE);
  ui.cur_dsc = new lv_image_dsc_t();
  lv_obj_align(ui.cur_img, LV_ALIGN_TOP_LEFT, 20, 62);
  const lv_font_t *big = g_weather_big_font != nullptr ? g_weather_big_font
                           : (g_clock_date_large != nullptr ? g_clock_date_large : g_text_font);
  ui.temp = new_label(root, big, 0xFFFFFF);
  lv_obj_align(ui.temp, LV_ALIGN_TOP_LEFT, 104, 52);
  ui.text = new_label(root, g_text_font, 0xFFFFFF);
  lv_obj_align(ui.text, LV_ALIGN_TOP_LEFT, 222, 62);
  ui.stats = new_label(root, small, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(ui.stats, ui.root_w - 250);
  lv_label_set_long_mode(ui.stats, LV_LABEL_LONG_WRAP);
  lv_obj_align(ui.stats, LV_ALIGN_TOP_LEFT, 222, 92);
  ui.hours_title = new_label(root, small, rgb565_to_rgb888(0x8410));
  lv_label_set_text(ui.hours_title, "Найближчі 12 годин");
  lv_obj_align(ui.hours_title, LV_ALIGN_TOP_LEFT, 20, 146);
  ui.hour_strip = lv_image_create(root);
  lv_obj_remove_flag(ui.hour_strip, LV_OBJ_FLAG_CLICKABLE);
  ui.hour_dsc = new lv_image_dsc_t();
  const int span = ui.root_w - 40;
  const int col_w = span / panel_airmon::HOURLY_MAX;
  for (int k = 0; k < panel_airmon::HOURLY_MAX; k++) {
    ui.hour_lbl[k] = new_label(root, small, 0xFFFFFF);
    lv_obj_set_width(ui.hour_lbl[k], col_w - 4);
    lv_label_set_long_mode(ui.hour_lbl[k], LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(ui.hour_lbl[k], LV_TEXT_ALIGN_CENTER, 0);
  }
  ui.days_title = new_label(root, small, rgb565_to_rgb888(0x8410));
  lv_label_set_text(ui.days_title, "Прогноз на 4 дні");
  lv_obj_align(ui.days_title, LV_ALIGN_TOP_LEFT, 20, 256);
  ui.day_strip = lv_image_create(root);
  lv_obj_remove_flag(ui.day_strip, LV_OBJ_FLAG_CLICKABLE);
  ui.day_dsc = new lv_image_dsc_t();
  const int day_span = ui.root_w - 40;
  const int day_w = day_span / panel_airmon::FORECAST_DAYS;
  for (int k = 0; k < panel_airmon::FORECAST_DAYS; k++) {
    ui.day_lbl[k] = new_label(root, small, 0xFFFFFF);
    lv_obj_set_width(ui.day_lbl[k], day_w - 24);
    lv_label_set_long_mode(ui.day_lbl[k], LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(ui.day_lbl[k], LV_TEXT_ALIGN_CENTER, 0);
  }
  ui.foot = new_label(root, small, rgb565_to_rgb888(0x8410));
  lv_obj_align(ui.foot, LV_ALIGN_BOTTOM_LEFT, 20, -12);
  lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
}

inline void weather_overlay_refresh() {
  WeatherOverlay &ui = g_weather_overlay;
  if (ui.root == nullptr) return;
  using namespace panel_airmon;
  const Weather &wx = g_weather;
  const lv_font_t *small = small_font_or_text();
  const int sw = ui.root_w;
  const int span = sw - 40;
  if (!wx.valid) {
    lv_label_set_text(ui.sub, configured() ? "Завантаження..." : "Не налаштовано");
    lv_obj_set_style_text_color(ui.text, lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
    lv_label_set_text(ui.text, "Немає даних погоди");
    set_hidden(ui.text, false);
    set_hidden(ui.cur_img, true);
    set_hidden(ui.temp, true);
    set_hidden(ui.stats, true);
    set_hidden(ui.hours_title, true);
    set_hidden(ui.hour_strip, true);
    set_hidden(ui.days_title, true);
    set_hidden(ui.day_strip, true);
    set_hidden(ui.foot, true);
    for (int k = 0; k < HOURLY_MAX; k++) set_hidden(ui.hour_lbl[k], true);
    for (int k = 0; k < FORECAST_DAYS; k++) set_hidden(ui.day_lbl[k], true);
    return;
  }
  std::string sub = wx.point_name.empty() ? std::string("Погода") : wx.point_name;
  lv_label_set_text(ui.sub, sub.c_str());
  set_weather_image(ui.cur_img, ui.cur_dsc, ui.cur_buf, ui.cur_alloc, 72, wx.icon, wx.is_day);
  lv_obj_align(ui.cur_img, LV_ALIGN_TOP_LEFT, 20, 58);
  set_hidden(ui.cur_img, false);
  const lv_font_t *big = g_weather_big_font != nullptr ? g_weather_big_font
                           : (g_clock_date_large != nullptr ? g_clock_date_large : g_text_font);
  lv_obj_set_style_text_font(ui.temp, big, 0);
  lv_obj_set_style_text_color(ui.temp, lv_color_hex(0xFFFFFF), 0);
  lv_label_set_text(ui.temp, deg_text(wx.temp).c_str());
  lv_obj_align(ui.temp, LV_ALIGN_TOP_LEFT, 104, 52);
  set_hidden(ui.temp, false);
  lv_obj_set_style_text_color(ui.text, lv_color_hex(0xFFFFFF), 0);
  lv_label_set_text(ui.text, wx.text.c_str());
  lv_obj_align(ui.text, LV_ALIGN_TOP_LEFT, 222, 62);
  set_hidden(ui.text, false);
  std::string stats = "Відчувається " + deg_text(wx.feels) + "   Вологість " +
                      (wx.humidity >= 0 ? std::to_string(wx.humidity) + "%" : std::string("—")) + "   Вітер " +
                      (std::isnan(wx.wind) ? std::string("—") : format_number(wx.wind)) + " м/с\nСхід " +
                      (wx.sunrise.empty() ? std::string("—") : wx.sunrise) + "   Захід " +
                      (wx.sunset.empty() ? std::string("—") : wx.sunset);
  lv_obj_set_style_text_color(ui.stats, lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
  lv_label_set_text(ui.stats, stats.c_str());
  lv_obj_align(ui.stats, LV_ALIGN_TOP_LEFT, 222, 92);
  set_hidden(ui.stats, false);
  lv_obj_align(ui.hours_title, LV_ALIGN_TOP_LEFT, 20, 146);
  set_hidden(ui.hours_title, false);

  // One PSRAM strip with all hourly icons (saves 11 LVGL image widgets/dscs).
  if (ui.tmp_buf == nullptr) {
    ui.tmp_buf = static_cast<uint16_t *>(panel_map::pmalloc(sizeof(uint16_t) * 40 * 40));
    ui.tmp_sz = 40 * 40;
  }
  const int hsz = 26;
  if (ui.hour_buf == nullptr || ui.hour_w != span || ui.hour_h != hsz) {
    if (ui.hour_buf != nullptr) panel_map::pfree(ui.hour_buf);
    ui.hour_buf = static_cast<uint16_t *>(panel_map::pmalloc(static_cast<size_t>(span) * hsz * 2));
    ui.hour_w = span;
    ui.hour_h = hsz;
  }
  const int col_w = span / HOURLY_MAX;
  if (ui.hour_buf != nullptr && ui.tmp_buf != nullptr) {
    memset(ui.hour_buf, 0, static_cast<size_t>(span) * hsz * 2);
    for (int k = 0; k < wx.nhours && k < HOURLY_MAX; k++) {
      const Hour &h = wx.hours[k];
      const int ix = k * col_w + (col_w - hsz) / 2;
      draw_weather_strip_icon(ui.hour_buf, span, hsz, ix, 0, hsz, h.icon, h.is_day, ui.tmp_buf);
    }
    memset(ui.hour_dsc, 0, sizeof(*ui.hour_dsc));
    ui.hour_dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    ui.hour_dsc->header.w = span;
    ui.hour_dsc->header.h = hsz;
    ui.hour_dsc->header.cf = LV_COLOR_FORMAT_RGB565;
    ui.hour_dsc->header.stride = span * 2;
    ui.hour_dsc->data = reinterpret_cast<const uint8_t *>(ui.hour_buf);
    ui.hour_dsc->data_size = static_cast<uint32_t>(span * hsz * 2);
    lv_image_set_src(ui.hour_strip, ui.hour_dsc);
    lv_obj_set_size(ui.hour_strip, span, hsz);
    lv_obj_align(ui.hour_strip, LV_ALIGN_TOP_LEFT, 20, 163);
    set_hidden(ui.hour_strip, false);
  } else {
    set_hidden(ui.hour_strip, true);
  }
  for (int k = 0; k < HOURLY_MAX; k++) {
    if (k >= wx.nhours) {
      set_hidden(ui.hour_lbl[k], true);
      continue;
    }
    const Hour &h = wx.hours[k];
    std::string lbl = h.time + "\n" + deg_text(h.temp) + "\n" + (h.pop >= 0 ? std::to_string(h.pop) + "%" : "—");
    lv_label_set_text(ui.hour_lbl[k], lbl.c_str());
    lv_obj_align(ui.hour_lbl[k], LV_ALIGN_TOP_MID, (k * col_w + col_w / 2) + 20 - sw / 2, 192);
    set_hidden(ui.hour_lbl[k], false);
  }
  lv_obj_align(ui.days_title, LV_ALIGN_TOP_LEFT, 20, 256);
  set_hidden(ui.days_title, false);
  const int dsz = 34;
  if (ui.day_buf == nullptr || ui.day_w != span || ui.day_h != dsz) {
    if (ui.day_buf != nullptr) panel_map::pfree(ui.day_buf);
    ui.day_buf = static_cast<uint16_t *>(panel_map::pmalloc(static_cast<size_t>(span) * dsz * 2));
    ui.day_w = span;
    ui.day_h = dsz;
  }
  const int day_w = span / FORECAST_DAYS;
  if (ui.day_buf != nullptr && ui.tmp_buf != nullptr) {
    memset(ui.day_buf, 0, static_cast<size_t>(span) * dsz * 2);
    for (int k = 0; k < wx.ndays && k < FORECAST_DAYS; k++) {
      const int ix = k * day_w + (day_w - dsz) / 2;
      draw_weather_strip_icon(ui.day_buf, span, dsz, ix, 0, dsz, wx.days[k].icon, true, ui.tmp_buf);
    }
    memset(ui.day_dsc, 0, sizeof(*ui.day_dsc));
    ui.day_dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    ui.day_dsc->header.w = span;
    ui.day_dsc->header.h = dsz;
    ui.day_dsc->header.cf = LV_COLOR_FORMAT_RGB565;
    ui.day_dsc->header.stride = span * 2;
    ui.day_dsc->data = reinterpret_cast<const uint8_t *>(ui.day_buf);
    ui.day_dsc->data_size = static_cast<uint32_t>(span * dsz * 2);
    lv_image_set_src(ui.day_strip, ui.day_dsc);
    lv_obj_set_size(ui.day_strip, span, dsz);
    lv_obj_align(ui.day_strip, LV_ALIGN_TOP_LEFT, 20, 280);
    set_hidden(ui.day_strip, false);
  } else {
    set_hidden(ui.day_strip, true);
  }
  for (int k = 0; k < FORECAST_DAYS; k++) {
    if (k >= wx.ndays) {
      set_hidden(ui.day_lbl[k], true);
      continue;
    }
    const Day &d = wx.days[k];
    std::string lbl = d.label + "\n" + deg_text(d.tmax) + " / " + deg_text(d.tmin) + "\n" + d.text;
    if (d.pop >= 0) lbl += "\nопади " + std::to_string(d.pop) + "%";
    lv_label_set_text(ui.day_lbl[k], lbl.c_str());
    lv_obj_align(ui.day_lbl[k], LV_ALIGN_TOP_MID, (k * day_w + day_w / 2) + 20 - sw / 2, 318);
    set_hidden(ui.day_lbl[k], false);
  }
  lv_label_set_text(ui.foot, ("Оновлено " + age_text(true, wx.fetched_ms) + " · Open-Meteo (CC BY 4.0)").c_str());
  lv_obj_align(ui.foot, LV_ALIGN_BOTTOM_LEFT, 20, -12);
  set_hidden(ui.foot, false);
  (void) small;
}

inline void weather_overlay_open() {
  if (g_weather_overlay.close_pending) weather_overlay_destroy();
  weather_overlay_build();
  g_weather_overlay.close_pending = false;
  weather_overlay_refresh();
  lv_obj_clear_flag(g_weather_overlay.root, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(g_weather_overlay.root);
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

inline void hide_outage_ui(int i) {
  Widgets &w = g_widgets[i];
  set_hidden(w.out_title, true);
  set_hidden(w.out_hours, true);
  set_hidden(w.out_time, true);
  set_hidden(w.out_next, true);
  set_hidden(w.out_upd, true);
  set_hidden(w.out_labels_box, true);
  set_hidden(w.bar_img, true);
}

inline void ensure_outage_ui(int i) {
  Widgets &w = g_widgets[i];
  if (w.out_title != nullptr) return;
  const lv_font_t *font = small_font_or_text();
  w.out_title = new_label(w.card, font, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(w.out_title, lv_pct(100));
  lv_label_set_long_mode(w.out_title, LV_LABEL_LONG_DOT);
  w.out_hours = new_label(w.card, font, 0xFFFFFF);
  lv_label_set_long_mode(w.out_hours, LV_LABEL_LONG_DOT);
  w.out_time = new_label(w.card, font, rgb565_to_rgb888(0xFE40));
  w.out_next = new_label(w.card, font, 0xFFFFFF);
  lv_obj_set_width(w.out_next, lv_pct(100));
  lv_label_set_long_mode(w.out_next, LV_LABEL_LONG_DOT);
  w.out_upd = new_label(w.card, font, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(w.out_upd, lv_pct(100));
  lv_label_set_long_mode(w.out_upd, LV_LABEL_LONG_DOT);
  w.out_labels_box = lv_obj_create(w.card);
  lv_obj_remove_style_all(w.out_labels_box);
  lv_obj_set_width(w.out_labels_box, lv_pct(100));
  lv_obj_set_height(w.out_labels_box, LV_SIZE_CONTENT);
  lv_obj_set_layout(w.out_labels_box, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(w.out_labels_box, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(w.out_labels_box, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  lv_obj_remove_flag(w.out_labels_box, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(w.out_labels_box, LV_OBJ_FLAG_SCROLLABLE);
  for (int k = 0; k < 5; k++) {
    lv_obj_t *label = new_label(w.out_labels_box, font, rgb565_to_rgb888(0x8410));
    lv_label_set_text(label, "");
    w.out_labels.push_back(label);
  }
}

// Prospector-style outage bar image: thick today bar, thin tomorrow strip,
// yellow triangle at the current time. now_sec < 0 hides the triangle.
inline void render_bar_image(int i, int bw, int bar_h, int now_sec, bool has_tomorrow) {
  Widgets &w = g_widgets[i];
  if (w.bar_img == nullptr) {
    w.bar_img = lv_image_create(w.card);
    lv_obj_remove_flag(w.bar_img, LV_OBJ_FLAG_CLICKABLE);
    w.bar_dsc = new lv_image_dsc_t();
  }
  const int bh = panel_airmon::bar_image_height(bar_h);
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
  panel_airmon::render_bar(w.bar_buf, bw, bar_h, now_sec, has_tomorrow);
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
  set_hidden(w.bar_img, false);
}

inline void hide_map_card_ui(int i) {
  Widgets &w = g_widgets[i];
  set_hidden(w.map_legend, true);
  set_hidden(w.map_home, true);
}

inline void ensure_map_card_ui(int i, const lv_font_t *font) {
  Widgets &w = g_widgets[i];
  if (w.map_legend == nullptr) w.map_legend = build_legend(w.card, font);
  if (w.map_home == nullptr) w.map_home = build_home_box(w.card, w.map_home_name, w.map_home_level, w.map_home_dot, font);
}

inline void hide_weather_ui(int i) {
  Widgets &w = g_widgets[i];
  if (w.wx == nullptr) return;
  WeatherCardUi &u = *w.wx;
  set_hidden(u.icon_img, true);
  set_hidden(u.temp, true);
  set_hidden(u.text, true);
  set_hidden(u.det, true);
  set_hidden(u.div, true);
  set_hidden(u.upd, true);
  for (int k = 0; k < 3; k++) {
    set_hidden(u.day_icon[k], true);
    set_hidden(u.day_label[k], true);
    set_hidden(u.day_temp[k], true);
  }
}

inline void set_weather_image(lv_obj_t *img, lv_image_dsc_t *dsc, uint16_t *&buf, int &alloc, int sz,
                              const std::string &icon, bool is_day) {
  if (img == nullptr || dsc == nullptr) return;
  const int px = sz * sz;
  if (buf == nullptr || alloc != px) {
    if (buf != nullptr) panel_map::pfree(buf);
    buf = static_cast<uint16_t *>(panel_map::pmalloc(sizeof(uint16_t) * px));
    alloc = px;
    if (buf == nullptr) {
      ESP_LOGE("panel_cards", "no PSRAM for a %dx%d weather icon", sz, sz);
      return;
    }
  }
  panel_wx::draw(buf, sz, sz, icon, is_day, 0x0000);
  memset(dsc, 0, sizeof(*dsc));
  dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
  dsc->header.w = sz;
  dsc->header.h = sz;
  dsc->header.cf = LV_COLOR_FORMAT_RGB565;
  dsc->header.stride = sz * 2;
  dsc->data = reinterpret_cast<const uint8_t *>(buf);
  dsc->data_size = static_cast<uint32_t>(px * 2);
  lv_image_set_src(img, dsc);
  lv_obj_set_size(img, sz, sz);
}

inline void ensure_weather_ui(int i) {
  Widgets &w = g_widgets[i];
  if (w.wx != nullptr) return;
  w.wx = new WeatherCardUi();
  WeatherCardUi &u = *w.wx;
  const lv_font_t *small = small_font_or_text();
  u.icon_img = lv_image_create(w.card);
  lv_obj_remove_flag(u.icon_img, LV_OBJ_FLAG_CLICKABLE);
  u.icon_dsc = new lv_image_dsc_t();
  u.temp = new_label(w.card, g_weather_big_font != nullptr ? g_weather_big_font : g_text_font, 0xFFFFFF);
  u.text = new_label(w.card, g_text_font, 0xFFFFFF);
  lv_obj_set_width(u.text, lv_pct(100));
  lv_label_set_long_mode(u.text, LV_LABEL_LONG_DOT);
  u.det = new_label(w.card, small, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(u.det, lv_pct(100));
  lv_label_set_long_mode(u.det, LV_LABEL_LONG_DOT);
  u.div = new_box(w.card, 0x4208, 100, 1, 0);
  u.upd = new_label(w.card, small, rgb565_to_rgb888(0x8410));
  lv_obj_set_width(u.upd, lv_pct(100));
  lv_label_set_long_mode(u.upd, LV_LABEL_LONG_DOT);
  for (int k = 0; k < 3; k++) {
    u.day_icon[k] = lv_image_create(w.card);
    lv_obj_remove_flag(u.day_icon[k], LV_OBJ_FLAG_CLICKABLE);
    u.day_dsc[k] = new lv_image_dsc_t();
    u.day_label[k] = new_label(w.card, g_text_font, 0xFFFFFF);
    u.day_temp[k] = new_label(w.card, small, rgb565_to_rgb888(0x8410));
  }
}

inline void render_weather_card(int i) {
  using namespace panel_airmon;
  Widgets &w = g_widgets[i];
  ensure_weather_ui(i);
  WeatherCardUi &u = *w.wx;
  lv_label_set_text(w.label, "");
  lv_label_set_text(w.icon, "");
  lv_label_set_text(w.value, "");
  const lv_style_selector_t sel = LV_PART_MAIN | LV_STATE_DEFAULT;
  lv_obj_set_style_bg_color(w.card, lv_color_hex(0x000000), sel);
  lv_obj_set_style_border_color(w.card, lv_color_hex(0x1A1D23), sel);
  lv_obj_update_layout(w.card);
  const int cw = lv_obj_get_content_width(w.card), ch = lv_obj_get_content_height(w.card);
  if (cw <= 0 || ch <= 0) return;
  const Weather &wx = g_weather;
  const lv_font_t *small = small_font_or_text();
  if (!wx.valid) {
    lv_obj_set_style_text_font(u.text, g_text_font, 0);
    lv_label_set_text(u.text, configured() ? "Завантаження..." : "Не налаштовано");
    lv_obj_set_style_text_color(u.text, lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
    lv_obj_align(u.text, LV_ALIGN_TOP_LEFT, 0, 0);
    set_hidden(u.text, false);
    return;
  }
  const bool large = cw >= 300 && ch >= 230;
  if (!large) {
    const int isz = std::max(28, std::min(44, ch / 2));
    set_weather_image(u.icon_img, u.icon_dsc, u.icon_buf, u.icon_alloc, isz, wx.icon, wx.is_day);
    lv_obj_align(u.icon_img, LV_ALIGN_TOP_LEFT, 0, 0);
    set_hidden(u.icon_img, false);
    const lv_font_t *tf = g_clock_date_large != nullptr ? g_clock_date_large : g_text_font;
    lv_obj_set_style_text_font(u.temp, tf, 0);
    lv_label_set_text(u.temp, deg_text(wx.temp).c_str());
    lv_obj_align(u.temp, LV_ALIGN_TOP_RIGHT, 0, -4);
    set_hidden(u.temp, false);
    lv_obj_set_style_text_font(u.text, g_text_font, 0);
    lv_obj_set_style_text_color(u.text, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(u.text, wx.text.c_str());
    lv_obj_align(u.text, LV_ALIGN_TOP_LEFT, 0, isz + 2);
    set_hidden(u.text, false);
    lv_obj_set_style_text_font(u.det, small, 0);
    std::string det = "Відчувається " + deg_text(wx.feels) + " · " +
                      (wx.humidity >= 0 ? std::to_string(wx.humidity) + "%" : std::string("—")) + " · " +
                      (std::isnan(wx.wind) ? std::string("—") : format_number(wx.wind)) + " м/с";
    lv_label_set_text(u.det, det.c_str());
    lv_obj_align(u.det, LV_ALIGN_TOP_LEFT, 0, isz + 26);
    set_hidden(u.det, ch >= isz + 44);
    return;
  }
  const int icon_sz = ch >= 360 ? 88 : 64;
  set_weather_image(u.icon_img, u.icon_dsc, u.icon_buf, u.icon_alloc, icon_sz, wx.icon, wx.is_day);
  lv_obj_align(u.icon_img, LV_ALIGN_TOP_LEFT, 0, 0);
  set_hidden(u.icon_img, false);
  const lv_font_t *big = g_weather_big_font != nullptr ? g_weather_big_font
                           : (g_clock_date_large != nullptr ? g_clock_date_large : g_text_font);
  lv_obj_set_style_text_font(u.temp, big, 0);
  lv_label_set_text(u.temp, deg_text(wx.temp).c_str());
  lv_obj_align(u.temp, LV_ALIGN_TOP_RIGHT, 0, -6);
  set_hidden(u.temp, false);
  const int lh22 = g_text_font != nullptr ? lv_font_get_line_height(g_text_font) : 26;
  const int lh14 = small != nullptr ? lv_font_get_line_height(small) : 18;
  int y = icon_sz + 4;
  lv_obj_set_style_text_font(u.text, g_text_font, 0);
  lv_obj_set_style_text_color(u.text, lv_color_hex(0xFFFFFF), 0);
  lv_label_set_text(u.text, wx.text.c_str());
  lv_obj_align(u.text, LV_ALIGN_TOP_LEFT, 0, y);
  set_hidden(u.text, false);
  y += lh22 + 2;
  std::string det = "Відчувається " + deg_text(wx.feels) + " · " +
                    (wx.humidity >= 0 ? std::to_string(wx.humidity) + "%" : std::string("—")) + " · " +
                    (std::isnan(wx.wind) ? std::string("—") : format_number(wx.wind)) + " м/с";
  lv_obj_set_style_text_color(u.det, lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
  lv_label_set_text(u.det, det.c_str());
  lv_obj_align(u.det, LV_ALIGN_TOP_LEFT, 0, y);
  set_hidden(u.det, false);
  y += lh14 + 8;
  lv_obj_set_size(u.div, cw, 1);
  lv_obj_align(u.div, LV_ALIGN_TOP_LEFT, 0, y);
  set_hidden(u.div, false);
  y += 10;
  const int dsz = ch >= 360 ? 40 : 32;
  for (int k = 0; k < 3; k++) {
    const int d = k + 1;
    if (d >= wx.ndays) {
      set_hidden(u.day_icon[k], true);
      set_hidden(u.day_label[k], true);
      set_hidden(u.day_temp[k], true);
      continue;
    }
    const Day &day = wx.days[d];
    set_weather_image(u.day_icon[k], u.day_dsc[k], u.day_buf[k], u.day_alloc, dsz, day.icon, true);
    lv_obj_align(u.day_icon[k], LV_ALIGN_TOP_MID, (k - 1) * cw / 3, y);
    set_hidden(u.day_icon[k], false);
    lv_obj_set_style_text_font(u.day_label[k], g_text_font, 0);
    lv_obj_set_style_text_color(u.day_label[k], lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(u.day_label[k], day.label.c_str());
    lv_obj_align(u.day_label[k], LV_ALIGN_TOP_MID, (k - 1) * cw / 3, y + dsz + 2);
    set_hidden(u.day_label[k], false);
    lv_obj_set_style_text_font(u.day_temp[k], small, 0);
    lv_obj_set_style_text_color(u.day_temp[k], lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
    std::string temps = deg_text(day.tmax) + " " + deg_text(day.tmin);
    lv_label_set_text(u.day_temp[k], temps.c_str());
    lv_obj_align(u.day_temp[k], LV_ALIGN_TOP_MID, (k - 1) * cw / 3, y + dsz + 2 + lh22);
    set_hidden(u.day_temp[k], false);
  }
  lv_obj_set_style_text_font(u.upd, small, 0);
  lv_obj_set_style_text_color(u.upd, lv_color_hex(rgb565_to_rgb888(0x8410)), 0);
  std::string upd = "Погода · оновлено " + age_text(true, wx.fetched_ms) + " · Open-Meteo";
  lv_label_set_text(u.upd, upd.c_str());
  lv_obj_align(u.upd, LV_ALIGN_BOTTOM_LEFT, 0, 0);
  set_hidden(u.upd, false);
}

inline void render_airmon(int i) {
  using namespace panel_airmon;
  Widgets &w = g_widgets[i];
  const Card &c = g_cards[i];
  lv_label_set_text(w.label, airmon_title(c).c_str());
  lv_label_set_text(w.value, "");
  lv_label_set_text(w.icon, "");
  hide_outage_ui(i);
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
    render_weather_card(i);
    return;
  }

  if (c.type == "outages") {
    // Prospector display's outage page, laid out inside the card: group/region,
    // "Без світла: X год" + current time, today bar with a tomorrow strip,
    // 00–24 labels, next-window line and the "Оновлено …" freshness line.
    lv_label_set_text(w.label, "");
    lv_label_set_text(w.icon, "");
    lv_label_set_text(w.value, "");
    if (!g_outages.valid) {
      std::vector<LineSpec> lines = {
          {small, configured() ? "Завантаження..." : "Не налаштовано", rgb565_to_rgb888(0x8410)},
      };
      if (configured() && g_outages.http != 0)
        lines.push_back({small, "HTTP " + std::to_string(g_outages.http), rgb565_to_rgb888(0x8410)});
      render_lines(i, lines, nullptr);
      return;
    }
    ensure_outage_ui(i);
    lv_obj_set_style_bg_color(w.card, lv_color_hex(0x000000), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(w.card, lv_color_hex(0x1A1D23), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_update_layout(w.card);
    const int cw = lv_obj_get_content_width(w.card), ch = lv_obj_get_content_height(w.card);
    if (cw <= 0 || ch <= 0) return;
    const Outages &o = g_outages;
    // On a 2x2 card the page is closest to the Prospector display's 320x240
    // screen scaled up: use Roboto 22 like the other big cards. Compact cards
    // use Roboto 14 so all key lines still fit.
    const bool large = cw >= 360 && ch >= 170;
    const lv_font_t *font = (large && g_text_font != nullptr) ? g_text_font : small_font_or_text();
    if (font == nullptr) font = g_text_font;
    lv_obj_set_style_text_font(w.out_title, font, 0);
    lv_obj_set_style_text_font(w.out_hours, font, 0);
    lv_obj_set_style_text_font(w.out_time, font, 0);
    lv_obj_set_style_text_font(w.out_next, font, 0);
    lv_obj_set_style_text_font(w.out_upd, font, 0);
    for (lv_obj_t *label : w.out_labels) lv_obj_set_style_text_font(label, font, 0);
    const int lh = font != nullptr ? lv_font_get_line_height(font) : 16;

    struct tm t;
    const bool have_time = local_now(&t);
    const int now_sec = have_time ? t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec : -1;
    bool show_title = ch >= 115 && cw >= 180;
    bool show_next = ch >= 100;
    bool show_labels = ch >= 190;
    bool show_upd = ch >= 205;
    const bool show_time = cw >= 280;

    int y = 0;
    const int y_title = y;
    if (show_title) {
      std::string title = o.group;
      if (!o.region.empty()) title += " · " + o.region;
      lv_label_set_text(w.out_title, title.c_str());
      y += lh + 2;
    }
    const int y_hours = y;
    y += lh + 6;
    const int bar_y = y;
    auto total_extra = [&]() {
      int used = panel_airmon::BAR_MARKER_H + panel_airmon::BAR_TOMORROW_GAP + panel_airmon::BAR_TOMORROW_H + 4;
      if (show_labels) used += lh + 4;
      if (show_next) used += lh + 4;
      if (show_upd) used += lh;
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
      lv_obj_align(w.out_title, LV_ALIGN_TOP_LEFT, 0, y_title + shift);
      set_hidden(w.out_title, false);
    } else {
      set_hidden(w.out_title, true);
    }
    lv_label_set_text(w.out_hours, ("Без світла: " + format_number(o.outage_hours) + " год").c_str());
    lv_obj_set_width(w.out_hours, show_time ? std::max(40, cw - 60) : cw);
    lv_obj_align(w.out_hours, LV_ALIGN_TOP_LEFT, 0, y_hours + shift);
    set_hidden(w.out_hours, false);
    if (show_time && have_time) {
      char tb[8];
      snprintf(tb, sizeof(tb), "%02d:%02d", t.tm_hour, t.tm_min);
      lv_label_set_text(w.out_time, tb);
      lv_obj_align(w.out_time, LV_ALIGN_TOP_RIGHT, 0, y_hours + shift);
      set_hidden(w.out_time, false);
    } else {
      set_hidden(w.out_time, true);
    }
    render_bar_image(i, cw, bar_h, now_sec, o.tomorrow_n > 0);
    lv_obj_align(w.bar_img, LV_ALIGN_TOP_LEFT, 0, bar_y + shift);
    int y_after = bar_y + shift + panel_airmon::bar_image_height(bar_h) + 4;

    if (show_labels) {
      const int n = o.today_n > 0 ? o.today_n : 24;
      const int step = n >= 48 ? 12 : 6;
      for (int k = 0; k < 5 && k < (int) w.out_labels.size(); k++) {
        std::string label = k == 4 ? std::string("24:00")
                                   : panel_airmon::slot_label(std::min(k * step, n - 1), o.slot_minutes);
        lv_label_set_text(w.out_labels[k], label.c_str());
      }
      lv_obj_align(w.out_labels_box, LV_ALIGN_TOP_LEFT, 0, y_after);
      set_hidden(w.out_labels_box, false);
      y_after += lh + 4;
    } else {
      set_hidden(w.out_labels_box, true);
    }

    if (show_next) {
      std::string next = "Світло є";
      if (!o.next_start.empty()) {
        next = (o.next_active ? "Зараз " : "Наступне ") + o.next_start;
        if (!o.next_end.empty()) next += "–" + o.next_end;
      }
      lv_label_set_text(w.out_next, next.c_str());
      lv_obj_set_style_text_color(w.out_next, lv_color_hex(rgb565_to_rgb888(o.next_active ? 0xFA69 : 0xFFFF)), 0);
      lv_obj_align(w.out_next, LV_ALIGN_TOP_LEFT, 0, y_after);
      set_hidden(w.out_next, false);
      y_after += lh + 4;
    } else {
      set_hidden(w.out_next, true);
    }

    if (show_upd) {
      const long age_min = (long) (panel_airmon::age_s(o.fetched_ms) / 60);
      const long stale = std::max(3L, (long) (config().outages_ms / 60000UL * 2UL));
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
      lv_label_set_text(w.out_upd, upd.c_str());
      lv_obj_set_style_text_color(w.out_upd, lv_color_hex(rgb565_to_rgb888(stale_now ? 0xFE40 : 0x8410)), 0);
      lv_obj_align(w.out_upd, LV_ALIGN_TOP_LEFT, 0, y_after);
      set_hidden(w.out_upd, false);
    } else {
      set_hidden(w.out_upd, true);
    }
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
  // reset per-type colours and hide widgets that belong to other card types
  lv_obj_remove_local_style_prop(w.card, LV_STYLE_BG_COLOR, LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_remove_local_style_prop(w.card, LV_STYLE_BG_OPA, LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_remove_local_style_prop(w.card, LV_STYLE_BORDER_COLOR, LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_remove_local_style_prop(w.card, LV_STYLE_BORDER_OPA, LV_PART_MAIN | LV_STATE_DEFAULT);
  hide_outage_ui(i);
  hide_map_card_ui(i);
  hide_weather_ui(i);
  // the map fills the card but keeps a small inset so it never covers the border
  lv_obj_set_style_pad_all(w.card, c.type == "map" ? 3 : 14, 0);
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
    lv_obj_set_style_bg_color(w.card, lv_color_hex(0x000000), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(w.card, lv_color_hex(0x1A1D23), LV_PART_MAIN | LV_STATE_DEFAULT);
    if (w.map_img == nullptr) {
      w.map_img = lv_image_create(w.card);
      lv_obj_remove_flag(w.map_img, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_center(w.map_img);
      w.map_dsc = new lv_image_dsc_t();
    }
    // a flex child's new size is only real after a layout pass; use the
    // content area (inside border + padding) so the map cannot cover the border
    lv_obj_update_layout(w.card);
    const int cw = lv_obj_get_content_width(w.card), ch = lv_obj_get_content_height(w.card);
    const int legend_h = (cw >= 180 && ch >= 120) ? 26 : 0;
    const int mh = ch - legend_h;
    if (cw > 0 && mh > 0) {
      const bool big = map_wants_big(cw);
      if (w.map_w != cw || w.map_h != mh || w.map_rev != panel_map::g_revision || w.map_blink != panel_map::g_blink) {
        map_render_into(w.map_img, *w.map_dsc, w.map_buf, w.map_alloc_w, w.map_alloc_h, cw, mh, big, -1);
        lv_obj_set_size(w.map_img, cw, mh);
        lv_obj_align(w.map_img, LV_ALIGN_TOP_MID, 0, 0);
        w.map_w = cw;
        w.map_h = mh;
        w.map_rev = panel_map::g_revision;
        w.map_blink = panel_map::g_blink;
      }
      set_hidden(w.map_img, false);
      if (legend_h > 0) {
        ensure_map_card_ui(i, cw >= 360 ? g_text_font : small_font_or_text());
        lv_obj_align(w.map_legend, LV_ALIGN_BOTTOM_MID, 0, -2);
        set_hidden(w.map_legend, false);
        if (cw >= 300) {
          update_home_box(w.map_home, w.map_home_name, w.map_home_level, w.map_home_dot);
          lv_obj_align(w.map_home, LV_ALIGN_BOTTOM_LEFT, 4, -(legend_h + 4));
        } else {
          set_hidden(w.map_home, true);
        }
      } else {
        hide_map_card_ui(i);
      }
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
  g_page_shown_ms = esphome::millis();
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
    p.rotate = f.size() < 4 || f[3] != "0";
    p.seconds = f.size() > 4 ? atoi(f[4].c_str()) : 15;
    if (p.seconds < 3 || p.seconds > 3600) p.seconds = 15;
    pages.push_back(p);
  }
  if (pages.empty()) pages.push_back({"Головна", "home", true, true, 15});
  g_pages = pages;
  g_nav_stack.clear();
  if (g_page >= (int) g_pages.size()) g_page = 0;
  g_page_shown_ms = esphome::millis();
  rebuild_nav();
  render_page();
}

inline void set_page_rotation(bool enabled) {
  if (enabled != g_page_rotation_enabled) {
    g_page_rotation_enabled = enabled;
    g_page_shown_ms = esphome::millis();
  }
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
  if (g_outages_overlay.close_pending) outages_overlay_destroy();
  if (g_weather_overlay.close_pending) weather_overlay_destroy();
  // airmon cards: redraw on new data and once a minute (ages, outage marker)
  static uint32_t seen_airmon = 0xFFFFFFFFu;
  static int last_airmon_minute = -3;
  if (panel_airmon::g_revision != seen_airmon || minute != last_airmon_minute) {
    seen_airmon = panel_airmon::g_revision;
    last_airmon_minute = minute;
    for (int i = 0; i < SLOTS; i++)
      if (is_airmon_type(g_cards[i].type) && g_cards[i].page == g_page) render_slot(i);
    if (g_outages_overlay.root != nullptr && !lv_obj_has_flag(g_outages_overlay.root, LV_OBJ_FLAG_HIDDEN))
      outages_overlay_refresh();
    if (g_weather_overlay.root != nullptr && !lv_obj_has_flag(g_weather_overlay.root, LV_OBJ_FLAG_HIDDEN))
      weather_overlay_refresh();
  }
  uint32_t now = esphome::millis();
  for (int i = 0; i < SLOTS; i++) {
    if (g_cards[i].type != "chart") continue;
    if (g_history[i].advance(now) && g_cards[i].page == g_page) render_slot(i);
  }
  // Same alarm/clear buzzer notifications as the canvas UI.
  static int last_alarm = -99;
  const int al = alarm_level();
  if (al != last_alarm) {
    if (last_alarm >= 0 && al >= 0) panel_buzzer::on_alarm_change(last_alarm, al);
    last_alarm = al;
  }
  // Auto page rotation (legacy profile): skip excluded pages and pause while
  // any detail overlay is open.
  const bool overlay_open =
      (g_map.root != nullptr && !lv_obj_has_flag(g_map.root, LV_OBJ_FLAG_HIDDEN)) ||
      (g_outages_overlay.root != nullptr && !lv_obj_has_flag(g_outages_overlay.root, LV_OBJ_FLAG_HIDDEN)) ||
      (g_weather_overlay.root != nullptr && !lv_obj_has_flag(g_weather_overlay.root, LV_OBJ_FLAG_HIDDEN));
  const int page_count = static_cast<int>(g_pages.size());
  const bool rotatable = g_page >= 0 && g_page < page_count && g_pages[g_page].rotate;
  if (g_page_rotation_enabled && !overlay_open && rotatable) {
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
    g_page_shown_ms = esphome::millis();
  }
}

inline void set_small_font(const lv_font_t *font) { g_small_font = font; }
inline void set_weather_big_font(const lv_font_t *font) { g_weather_big_font = font; }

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
  if (c.type == "outages") {
    outages_overlay_open();
    return;
  }
  if (c.type == "weather") {
    weather_overlay_open();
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
