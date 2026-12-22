#pragma once
// Passive piezo / active buzzer for air-raid and all-clear signals, modelled on
// Prospector (lib/Buzzer/Buzzer.h): non-blocking tunes on one free GPIO using
// LEDC PWM, configurable pin/volume/tunes/threat/quiet hours.
//
// Settings come from the "Panel Buzzer" text entity (JSON):
//   {"pin":6,"volume":60,"alarm_tune":0,"clear_tune":0,
//    "buzz_yellow":false,"quiet":false,"quiet_from":23,"quiet_to":7}
// pin = -1 disables the buzzer; on this board the only free header pin is
// GPIO6 (GP6/GND/3V3). Tunes: alarm 0=siren/1=beeps/2=bell,
// clear 0=C-E-G-C/1=two tones/2=short beep.
//
// Test endpoint (POST): /api/buzzer?play=alarm|clear|threat|stop&tune=-1..2

#include <ArduinoJson.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#ifdef USE_ESP32
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#endif

#ifdef USE_WEBSERVER
#include "esphome/components/web_server_base/web_server_base.h"
#endif

namespace panel_buzzer {

constexpr const char *TAG = "panel_buzzer";

struct Note {
  uint16_t f1, f2, ms;  // f1 -> f2 sweep; f1 == 0 is a pause
};

// Tunes copied from Prospector (lib/Buzzer/Buzzer.h).
static const Note TUNE_SIREN[] = {
    {500, 1400, 1100}, {1400, 500, 1100}, {500, 1400, 1100}, {1400, 500, 1100},
    {500, 1400, 1100}, {1400, 500, 1100}};
static const Note TUNE_BEEPS[] = {
    {1000, 1000, 250}, {0, 0, 150}, {1000, 1000, 250}, {0, 0, 150}, {1000, 1000, 250}, {0, 0, 600},
    {1000, 1000, 250}, {0, 0, 150}, {1000, 1000, 250}, {0, 0, 150}, {1000, 1000, 250}};
static const Note TUNE_BELL[] = {
    {880, 880, 160}, {660, 660, 160}, {880, 880, 160}, {660, 660, 160}, {880, 880, 160}, {660, 660, 160},
    {880, 880, 160}, {660, 660, 160}, {0, 0, 300}, {880, 880, 160}, {660, 660, 160}, {880, 880, 160}, {660, 660, 400}};
static const Note TUNE_CLEAR[] = {
    {523, 523, 160}, {0, 0, 30}, {659, 659, 160}, {0, 0, 30}, {784, 784, 160}, {0, 0, 30}, {1047, 1047, 450}};
static const Note TUNE_TWO[] = {{784, 784, 220}, {0, 0, 60}, {1047, 1047, 350}};
static const Note TUNE_SHORT[] = {{1000, 1000, 150}};
static const Note TUNE_THREAT[] = {{1200, 1200, 90}, {0, 0, 90}, {1200, 1200, 90}};

struct Tune {
  const Note *notes;
  uint8_t n;
};
#define PANEL_TUNE(a) {a, sizeof(a) / sizeof(a[0])}
static const Tune ALARM_TUNES[] = {PANEL_TUNE(TUNE_SIREN), PANEL_TUNE(TUNE_BEEPS), PANEL_TUNE(TUNE_BELL)};
static const Tune CLEAR_TUNES[] = {PANEL_TUNE(TUNE_CLEAR), PANEL_TUNE(TUNE_TWO), PANEL_TUNE(TUNE_SHORT)};
static const Tune THREAT_TUNE = PANEL_TUNE(TUNE_THREAT);
constexpr int ALARM_TUNE_COUNT = 3;
constexpr int CLEAR_TUNE_COUNT = 3;

struct Config {
  int pin = 6;  // -1 = off; only GPIO6 is free on the panel header
  int volume = 60;
  int alarm_tune = 0;
  int clear_tune = 0;
  bool buzz_yellow = false;
  bool quiet = false;
  int quiet_from = 23;
  int quiet_to = 7;
};

inline Config g_cfg;
inline bool g_playing = false;
inline Tune g_tune = {nullptr, 0};
inline uint8_t g_idx = 0;
inline int g_duty = 0;
inline uint32_t g_note_start = 0;
inline uint32_t g_last_sweep = 0;

#ifdef USE_ESP32
inline int g_pin = -2;  // -2 = not initialised
inline SemaphoreHandle_t g_mutex = nullptr;
struct Lock {
  Lock() {
    if (g_mutex == nullptr) g_mutex = xSemaphoreCreateMutex();
    if (g_mutex != nullptr) xSemaphoreTake(g_mutex, portMAX_DELAY);
  }
  ~Lock() {
    if (g_mutex != nullptr) xSemaphoreGive(g_mutex);
  }
};

inline bool pin_allowed(int pin) { return pin == -1 || pin == 6; }

inline void set_freq_locked(uint32_t f) {
  ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, f);
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, static_cast<uint32_t>(g_duty));
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

inline void silence_locked() {
  g_playing = false;
  if (g_pin >= 0) {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
  }
}

inline void begin_pin_locked(int pin) {
  if (pin == g_pin) return;
  silence_locked();
  if (g_pin >= 0) {
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    gpio_reset_pin(static_cast<gpio_num_t>(g_pin));
    gpio_set_direction(static_cast<gpio_num_t>(g_pin), GPIO_MODE_INPUT);
    gpio_pullup_dis(static_cast<gpio_num_t>(g_pin));
    gpio_pulldown_en(static_cast<gpio_num_t>(g_pin));
  }
  g_pin = pin;
  if (g_pin < 0) return;
  ledc_timer_config_t timer{};
  timer.speed_mode = LEDC_LOW_SPEED_MODE;
  timer.duty_resolution = LEDC_TIMER_10_BIT;
  timer.timer_num = LEDC_TIMER_0;
  timer.freq_hz = 2000;
  timer.clk_cfg = LEDC_AUTO_CLK;
  esp_err_t err = ledc_timer_config(&timer);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "ledc timer config failed: %s", esp_err_to_name(err));
    g_pin = -1;
    return;
  }
  ledc_channel_config_t ch{};
  ch.gpio_num = pin;
  ch.speed_mode = LEDC_LOW_SPEED_MODE;
  ch.channel = LEDC_CHANNEL_0;
  ch.intr_type = LEDC_INTR_DISABLE;
  ch.timer_sel = LEDC_TIMER_0;
  ch.duty = 0;
  ch.hpoint = 0;
  err = ledc_channel_config(&ch);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "ledc channel config failed: %s", esp_err_to_name(err));
    g_pin = -1;
    return;
  }
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
  ESP_LOGI(TAG, "attached LEDC on GPIO%d", g_pin);
}

inline void play_locked(const Tune &t, int volume_pct) {
  if (g_pin < 0 || volume_pct <= 0 || t.notes == nullptr || t.n == 0) {
    ESP_LOGW(TAG, "play ignored: pin=%d volume=%d%s", g_pin, volume_pct,
             g_pin < 0 ? " (pin not configured/off)" : "");
    return;
  }
  ESP_LOGI(TAG, "play tune notes=%u volume=%d%% pin=%d", (unsigned) t.n, volume_pct, g_pin);
  g_tune = t;
  g_idx = 0;
  // Perceived loudness: square the volume; 100 % = 50 % duty (512/1023).
  g_duty = std::max(1, static_cast<int>(512L * volume_pct * volume_pct / 10000));
  const Note &n = t.notes[0];
  g_playing = true;
  g_note_start = g_last_sweep = esphome::millis();
  if (n.f1) set_freq_locked(n.f1);
  else {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
  }
}

inline void start_next_note_locked() {
  const Note &n = g_tune.notes[g_idx];
  g_note_start = g_last_sweep = esphome::millis();
  if (n.f1) set_freq_locked(n.f1);
  else {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
  }
}

inline void tick_locked() {
  if (!g_playing) return;
  const uint32_t now = esphome::millis();
  const Note &n = g_tune.notes[g_idx];
  const uint32_t t = now - g_note_start;
  if (t >= n.ms) {
    if (++g_idx >= g_tune.n) {
      silence_locked();
      return;
    }
    start_next_note_locked();
    return;
  }
  if (n.f1 && n.f1 != n.f2 && now - g_last_sweep >= 15) {
    g_last_sweep = now;
    set_freq_locked(static_cast<uint32_t>(n.f1 + (long)(n.f2 - n.f1) * (long)t / n.ms));
  }
}
#else  // host / simulator
inline SemaphoreHandle_t g_mutex = nullptr;
struct Lock {
  Lock() {}
  ~Lock() {}
};
inline bool pin_allowed(int pin) { (void)pin; return true; }
inline void begin_pin_locked(int) {}
inline void play_locked(const Tune &, int) {}
inline void silence_locked() { g_playing = false; }
inline void tick_locked() { g_playing = false; }
#endif

inline std::string status_json() {
#ifdef USE_ESP32
  Lock lock;
  char buf[160];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"pin_cfg\":%d,\"pin_attached\":%d,\"volume\":%d,\"playing\":%s,\"alarm_tune\":%d,\"clear_tune\":%d,\"quiet\":%s}",
           g_cfg.pin, g_pin, g_cfg.volume, g_playing ? "true" : "false", g_cfg.alarm_tune, g_cfg.clear_tune,
           g_cfg.quiet ? "true" : "false");
  return buf;
#else
  return "{\"ok\":true,\"pin_cfg\":-1,\"pin_attached\":-1,\"playing\":false}";
#endif
}

inline bool quiet_now() {
  if (!g_cfg.quiet) return false;
  const time_t now = ::time(nullptr);
  if (now < 1700000000) return false;  // time not synced yet
  struct tm t;
  localtime_r(&now, &t);
  const int h = t.tm_hour, a = g_cfg.quiet_from, b = g_cfg.quiet_to;
  return a <= b ? (h >= a && h < b) : (h >= a || h < b);
}

inline bool apply_config(const std::string &raw) {
  if (raw.empty()) return false;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, raw);
  if (err) {
    ESP_LOGW(TAG, "invalid config JSON: %s", err.c_str());
    return false;
  }
  Lock lock;
  if (doc["pin"].is<int>()) {
    int p = doc["pin"].as<int>();
    if (pin_allowed(p)) {
      g_cfg.pin = p;
      // g_pin starts as -2; begin_pin_locked() attaches on the first call
      // even when the configured pin equals the default (6). Comparing with
      // g_cfg.pin here skipped the initial LEDC/GPIO setup.
      begin_pin_locked(p);
    } else {
      ESP_LOGW(TAG, "pin %d is not allowed (free header pin is GPIO6; -1 = off)", p);
    }
  }
  if (doc["volume"].is<int>()) g_cfg.volume = std::clamp(doc["volume"].as<int>(), 0, 100);
  if (doc["alarm_tune"].is<int>())
    g_cfg.alarm_tune = std::clamp(doc["alarm_tune"].as<int>(), 0, ALARM_TUNE_COUNT - 1);
  if (doc["clear_tune"].is<int>())
    g_cfg.clear_tune = std::clamp(doc["clear_tune"].as<int>(), 0, CLEAR_TUNE_COUNT - 1);
  if (doc["buzz_yellow"].is<bool>()) g_cfg.buzz_yellow = doc["buzz_yellow"].as<bool>();
  if (doc["quiet"].is<bool>()) g_cfg.quiet = doc["quiet"].as<bool>();
  if (doc["quiet_from"].is<int>()) g_cfg.quiet_from = std::clamp(doc["quiet_from"].as<int>(), 0, 23);
  if (doc["quiet_to"].is<int>()) g_cfg.quiet_to = std::clamp(doc["quiet_to"].as<int>(), 0, 23);
  ESP_LOGI(TAG, "config: pin %d, volume %d%%, alarm %d, clear %d, yellow %s, quiet %s %02d-%02d",
           g_cfg.pin, g_cfg.volume, g_cfg.alarm_tune, g_cfg.clear_tune,
           g_cfg.buzz_yellow ? "on" : "off", g_cfg.quiet ? "on" : "off", g_cfg.quiet_from, g_cfg.quiet_to);
  return true;
}

inline void play_alarm(int tune = -1) {
  Lock lock;
  const int t = tune >= 0 ? std::clamp(tune, 0, ALARM_TUNE_COUNT - 1) : g_cfg.alarm_tune;
  play_locked(ALARM_TUNES[t], g_cfg.volume);
}
inline void play_clear(int tune = -1) {
  Lock lock;
  const int t = tune >= 0 ? std::clamp(tune, 0, CLEAR_TUNE_COUNT - 1) : g_cfg.clear_tune;
  play_locked(CLEAR_TUNES[t], g_cfg.volume);
}
inline void play_threat() {
  Lock lock;
  play_locked(THREAT_TUNE, g_cfg.volume);
}
inline void stop() {
  Lock lock;
  silence_locked();
}
inline void tick() {
  Lock lock;
  tick_locked();
}

// Called from panel_ui::tick() when the alarm level changes. Levels:
// 0 = clear, 1 = yellow (drones), 2 = red (air raid / threats).
inline void on_alarm_change(int prev, int now) {
  if (quiet_now()) return;
  if (now == 2) play_alarm();
  else if (prev == 2) play_clear();
  else if (now == 1 && g_cfg.buzz_yellow) play_threat();
}

#ifdef USE_WEBSERVER
namespace web {
class Handler : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest *request) const override {
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_POST && request->url_to(buf) == "/api/buzzer";
  }
  void handleRequest(AsyncWebServerRequest *request) override {
    std::string what = request->hasArg("play") ? request->arg("play") : "alarm";
    int tune = -1;
    if (request->hasArg("tune")) tune = atoi(request->arg("tune").c_str());
    if (request->hasArg("status") || what == "status") {
      std::string st = status_json();
      request->send(200, "application/json", st.c_str());
      return;
    }
    if (what == "stop") stop();
    else if (what == "clear") play_clear(tune);
    else if (what == "threat") play_threat();
    else play_alarm(tune);
    request->send(200, "application/json", "{\"ok\":true}");
  }
};
inline bool g_installed = false;
inline void poll() {
  if (g_installed) return;
  if (esphome::web_server_base::global_web_server_base == nullptr) return;
  esphome::web_server_base::global_web_server_base->add_handler(new Handler());  // NOLINT
  g_installed = true;
  ESP_LOGI(TAG, "Buzzer endpoint: /api/buzzer");
}
}  // namespace web
inline void web_poll() { web::poll(); }
#else
inline void web_poll() {}
#endif

}  // namespace panel_buzzer
