#pragma once
// airmon webhook subscription and No-IP DDNS for the panel.
//
// The panel registers itself with airmon (Prospector-compatible endpoint):
//   POST {airmon}/api/v1/prospector/webhook/subscribe
//   POST {airmon}/api/v1/prospector/webhook/unsubscribe
// Airmon then sends a small HMAC-signed trigger to
//   POST http://<panel>/api/airmon/webhook
// which forces an immediate refresh of the alert map and the airmon cards.
//
// Settings come from text entities (JSON):
//   "Panel Airmon Webhook": {"enabled":true,"url":""}
//     url = optional public callback (No-IP / reverse proxy); empty = LAN IP
//   "Panel Airmon Webhook Secret": secret returned by airmon (internal entity)
//   "Panel Airmon No-IP": {"enabled":false,"host":"","user":"","pass":"","interval":5}
//
// The panel web server has no authentication. For an internet callback, expose
// ONLY /api/airmon/webhook through a reverse proxy or tunnel, never port 80 of
// the panel itself.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

#include <ArduinoJson.h>

#include "esphome/core/application.h"
#include "esphome/core/alloc_helpers.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/components/http_request/http_request.h"
#include "panel_airmon.h"
#include "panel_map.h"

#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif
#ifdef USE_WEBSERVER
#include "esphome/components/web_server_base/web_server_base.h"
#endif
#ifdef USE_ESP32
#include <esp_http_server.h>
#endif
#ifdef USE_WEBSERVER
#include <mbedtls/md.h>
#endif

namespace panel_webhook {

static const char *const TAG = "panel_webhook";
constexpr uint32_t RETRY_MS = 300000UL;  // subscription retry: 5 minutes
constexpr size_t MAX_WEBHOOK_BODY = 8192;
constexpr size_t MAX_HTTP_RESPONSE = 4096;

struct Config {
  // webhook subscription
  bool webhook_enabled = true;
  std::string webhook_url;  // public callback override; empty = LAN IP
  // No-IP DDNS
  bool noip_enabled = false;
  std::string noip_host;
  std::string noip_user;
  std::string noip_pass;
  uint32_t noip_interval_ms = 300000;
};

inline Config &config() {
  static Config cfg;
  return cfg;
}

inline std::string g_secret;
inline std::mutex g_secret_mutex;
inline void set_secret_value(const std::string &s) {
  std::lock_guard<std::mutex> lock(g_secret_mutex);
  g_secret = s;
}
inline std::string secret_copy() {
  std::lock_guard<std::mutex> lock(g_secret_mutex);
  return g_secret;
}
inline bool secret_present() {
  std::lock_guard<std::mutex> lock(g_secret_mutex);
  return !g_secret.empty();
}
inline std::string g_secret_entity;
inline std::string g_pending_secret;
inline std::string g_callback_cache;
inline bool g_registered = false;
inline bool g_force_webhook = false;
inline bool g_unsubscribed = false;
inline uint32_t g_last_attempt = 0;
inline uint32_t g_last_unsub_attempt = 0;
inline uint32_t g_last_ok = 0;
inline uint32_t g_last_event = 0;
inline int g_last_http = 0;
inline uint32_t g_events = 0;
inline std::string g_last_error;

inline bool g_ddns_tried = false;
inline bool g_ddns_ok = false;
inline bool g_force_ddns = false;
inline uint32_t g_ddns_last_attempt = 0;
inline uint32_t g_ddns_last_ok = 0;
inline uint32_t g_ddns_events = 0;
inline int g_ddns_last_http = 0;
inline std::string g_ddns_last_ip;
inline std::string g_ddns_last_error;

inline uint32_t g_last_http_activity = 0;
inline std::atomic<bool> g_refresh_map{false};
inline std::atomic<bool> g_refresh_airmon{false};

inline std::string trim(std::string s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) a++;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
  return s.substr(a, b - a);
}

inline std::string airmon_base() {
  std::string u = panel_airmon::config().url;
  while (!u.empty() && u.back() == '/') u.pop_back();
  size_t api = u.find("/api/");
  if (api != std::string::npos) u.resize(api);
  return u;
}

inline std::string local_ip() {
#ifdef USE_WIFI
  if (esphome::wifi::global_wifi_component != nullptr &&
      esphome::wifi::global_wifi_component->is_connected()) {
    auto ips = esphome::wifi::global_wifi_component->wifi_sta_ip_addresses();
    for (auto &ip : ips) {
      if (ip.is_set() && ip.is_ip4()) {
        char buf[esphome::network::IP_ADDRESS_BUFFER_SIZE];
        ip.str_to(buf);
        if (buf[0] != '\0') return std::string(buf);
      }
    }
  }
#endif
  return "";
}

inline std::string callback_url() {
  std::string u = trim(config().webhook_url);
  if (!u.empty()) return u;
  std::string ip = local_ip();
  if (ip.empty()) return "";
  return "http://" + ip + "/api/airmon/webhook";
}

inline std::string read_response(const std::shared_ptr<esphome::http_request::HttpContainer> &c,
                                 size_t max_len = MAX_HTTP_RESPONSE) {
  if (c == nullptr || c->content_length == 0) return "";
  const size_t want = std::min<size_t>(c->content_length, max_len);
  std::vector<uint8_t> buf(want);
  auto res = esphome::http_request::http_read_fully(c.get(), buf.data(), want, 512, 5000);
  if (res.status != esphome::http_request::HttpReadStatus::OK) return "";
  size_t got = c->get_bytes_read();
  if (got > want) got = want;
  if (got == 0) return "";
  return std::string(reinterpret_cast<const char *>(buf.data()), got);
}

inline bool http_request(esphome::http_request::HttpRequestComponent *http, const std::string &method,
                         const std::string &url, const std::string &body,
                         const std::vector<esphome::http_request::Header> &extra_headers, std::string &response,
                         int &code) {
  response.clear();
  code = -1;
  if (http == nullptr) return false;
  std::vector<esphome::http_request::Header> headers = extra_headers;
  std::shared_ptr<esphome::http_request::HttpContainer> c;
  if (method == "POST") {
    headers.push_back({"Content-Type", "application/json"});
    headers.push_back({"Accept", "application/json"});
    c = http->post(url, body, headers);
  } else {
    c = http->get(url, headers);
  }
  if (c == nullptr) return false;
  code = c->status_code;
  response = read_response(c);
  c->end();
  return code >= 200 && code < 300;
}

inline std::string status_json() {
  const uint32_t now = esphome::millis();
  JsonDocument doc;
  JsonObject w = doc["webhook"].to<JsonObject>();
  w["enabled"] = config().webhook_enabled;
  w["registered"] = g_registered;
  w["callback"] = g_callback_cache.c_str();
  w["last_http"] = g_last_http;
  w["last_attempt_age"] = g_last_attempt ? (int32_t) ((now - g_last_attempt) / 1000) : -1;
  w["last_ok_age"] = g_last_ok ? (int32_t) ((now - g_last_ok) / 1000) : -1;
  w["last_event_age"] = g_last_event ? (int32_t) ((now - g_last_event) / 1000) : -1;
  w["events"] = g_events;
  w["secret_present"] = secret_present();
  w["last_error"] = g_last_error.c_str();
  JsonObject n = doc["noip"].to<JsonObject>();
  n["enabled"] = config().noip_enabled;
  n["host"] = config().noip_host.c_str();
  n["user_set"] = !config().noip_user.empty();
  n["pass_set"] = !config().noip_pass.empty();
  n["interval"] = (uint32_t) (config().noip_interval_ms / 60000UL);
  n["ok"] = g_ddns_ok;
  n["tried"] = g_ddns_tried;
  n["last_http"] = g_ddns_last_http;
  n["last_attempt_age"] = g_ddns_last_attempt ? (int32_t) ((now - g_ddns_last_attempt) / 1000) : -1;
  n["last_ok_age"] = g_ddns_last_ok ? (int32_t) ((now - g_ddns_last_ok) / 1000) : -1;
  n["last_ip"] = g_ddns_last_ip.c_str();
  n["last_error"] = g_ddns_last_error.c_str();
  n["events"] = g_ddns_events;
  std::string out;
  serializeJson(doc, out);
  return out;
}

inline std::string take_pending_secret() {
  if (g_pending_secret.empty()) return "";
  set_secret_value(g_pending_secret);
  std::string out = g_pending_secret;
  g_pending_secret.clear();
  return out;
}

#ifdef USE_WEBSERVER

inline void send_json_response(AsyncWebServerRequest *request, int code, const std::string &json) {
  request->send(code, "application/json", json.c_str());
}

class Handler : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest *request) const override {
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    if (request->method() == HTTP_GET) return request->url_to(buf) == "/api/airmon/webhook/status";
    if (request->method() == HTTP_POST) {
      const auto url = request->url_to(buf);
      return url == "/api/airmon/webhook" || url == "/api/airmon/webhook/refresh";
    }
    return false;
  }

  bool isRequestHandlerTrivial() const override { return false; }

  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override {
    if (index == 0) {
      body_.clear();
      too_large_ = false;
    }
    if (too_large_) return;
    if (body_.size() + len > MAX_WEBHOOK_BODY) {
      too_large_ = true;
      body_.clear();
      return;
    }
    body_.append(reinterpret_cast<const char *>(data), len);
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    const auto url = request->url_to(buf);
    if (request->method() == HTTP_GET) {
      send_json_response(request, 200, status_json());
      return;
    }
    if (url == "/api/airmon/webhook/refresh") {
      g_force_webhook = true;
      g_last_attempt = 0;
      g_force_ddns = true;
      g_ddns_tried = false;
      g_ddns_last_attempt = 0;
      send_json_response(request, 200, "{\"ok\":true}");
      return;
    }
    handle_webhook(request);
  }

 protected:
  std::string body_;
  bool too_large_ = false;

  static bool hmac_equals(const std::string &hex, const uint8_t *mac) {
    const char *p = hex.c_str();
    if (hex.rfind("sha256=", 0) == 0) p += 7;
    if (strlen(p) != 64) return false;
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) {
      auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      int hi = nibble(p[i * 2]), lo = nibble(p[i * 2 + 1]);
      if (hi < 0 || lo < 0) return false;
      diff |= (uint8_t) ((hi << 4 | lo) ^ mac[i]);
    }
    return diff == 0;
  }

  void handle_webhook(AsyncWebServerRequest *request) {
    const std::string secret = secret_copy();
    if (!config().webhook_enabled || secret.empty()) {
      request->send(403, "text/plain", "webhook disabled");
      return;
    }
    if (too_large_ || body_.empty() || body_.size() > MAX_WEBHOOK_BODY) {
      request->send(413, "text/plain", "payload too large");
      return;
    }
    auto ts = request->get_header("X-Airmon-Timestamp");
    auto sig = request->get_header("X-Airmon-Signature");
    if (!ts.has_value() || !sig.has_value()) {
      request->send(401, "text/plain", "missing signature");
      return;
    }
    const std::string timestamp = *ts;
    const long now = (long) ::time(nullptr);
    const long stamp = strtol(timestamp.c_str(), nullptr, 10);
    if (now > 1700000000L && (stamp < now - 300 || stamp > now + 300)) {
      request->send(401, "text/plain", "stale timestamp");
      return;
    }
    const std::string signed_text = timestamp + "." + body_;
    uint8_t mac[32];
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                    reinterpret_cast<const unsigned char *>(secret.c_str()), secret.size(),
                    reinterpret_cast<const unsigned char *>(signed_text.c_str()), signed_text.size(), mac);
    if (!hmac_equals(*sig, mac)) {
      request->send(401, "text/plain", "invalid signature");
      return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, body_)) {
      request->send(400, "text/plain", "bad json");
      return;
    }
    const std::string event = doc["event"] | "";
    if (event != "alerts" && event != "test") {
      request->send(400, "text/plain", "unknown event");
      return;
    }
    g_last_event = esphome::millis();
    g_events++;
    g_refresh_map.store(true);
    g_refresh_airmon.store(true);
    const unsigned regions = doc["regions"].is<JsonArray>() ? (unsigned) doc["regions"].as<JsonArray>().size() : 0;
    ESP_LOGI(TAG, "webhook %s accepted, %u region(s), refreshing", event.c_str(), regions);
    const std::string res = "{\"ok\":true,\"event\":\"" + event + "\",\"accepted\":true}";
    send_json_response(request, 200, res);
  }
};

inline bool g_installed = false;

inline void web_poll() {
  if (g_installed) return;
  if (esphome::web_server_base::global_web_server_base == nullptr) return;
  esphome::web_server_base::global_web_server_base->add_handler(new Handler());  // NOLINT
  g_installed = true;
  ESP_LOGI(TAG, "Webhook endpoints: /api/airmon/webhook, /api/airmon/webhook/status");
}

#else  // no web server (simulator)

inline void web_poll() {}

#endif  // USE_WEBSERVER

inline void request_webhook_refresh() {
  g_force_webhook = true;
  g_registered = false;
  g_unsubscribed = false;
  g_last_attempt = 0;
  g_last_unsub_attempt = 0;
}

inline void apply_webhook_config(const std::string &json) {
  if (json.empty()) return;
  JsonDocument doc;
  if (deserializeJson(doc, json)) {
    ESP_LOGW(TAG, "bad webhook settings JSON");
    return;
  }
  Config &cfg = config();
  if (doc["enabled"].is<bool>()) cfg.webhook_enabled = doc["enabled"].as<bool>();
  if (doc["url"].is<const char *>()) cfg.webhook_url = trim(doc["url"].as<const char *>());
  g_force_webhook = true;
  g_registered = false;
  g_unsubscribed = false;
  g_last_attempt = 0;
  g_last_unsub_attempt = 0;
  g_last_error.clear();
  ESP_LOGI(TAG, "webhook settings: %s, callback %s", cfg.webhook_enabled ? "on" : "off",
           cfg.webhook_url.empty() ? "(LAN IP)" : cfg.webhook_url.c_str());
}

inline void apply_noip_config(const std::string &json) {
  if (json.empty()) return;
  JsonDocument doc;
  if (deserializeJson(doc, json)) {
    ESP_LOGW(TAG, "bad No-IP settings JSON");
    return;
  }
  Config &cfg = config();
  if (doc["enabled"].is<bool>()) cfg.noip_enabled = doc["enabled"].as<bool>();
  if (doc["host"].is<const char *>()) cfg.noip_host = trim(doc["host"].as<const char *>());
  if (doc["user"].is<const char *>()) cfg.noip_user = trim(doc["user"].as<const char *>());
  if (doc["pass"].is<const char *>()) cfg.noip_pass = doc["pass"].as<const char *>();
  const uint32_t interval = doc["interval"] | 0;
  if (interval > 0) cfg.noip_interval_ms = (uint32_t) std::min<uint32_t>(1440, std::max<uint32_t>(5, interval)) * 60000UL;
  g_force_ddns = true;
  g_ddns_tried = false;
  g_ddns_last_attempt = 0;
  if (!cfg.noip_enabled) g_ddns_last_error = "";
  else g_ddns_last_error.clear();
  ESP_LOGI(TAG, "No-IP settings: %s %s every %u min", cfg.noip_enabled ? "on" : "off", cfg.noip_host.c_str(),
           (unsigned) (cfg.noip_interval_ms / 60000UL));
}

inline void register_webhook(esphome::http_request::HttpRequestComponent *http) {
  g_last_attempt = esphome::millis();
  const std::string base = airmon_base();
  const std::string callback = callback_url();
  if (base.empty() || callback.empty()) {
    g_registered = false;
    g_last_http = 0;
    g_last_attempt = 0;  // retry on the next tick once Wi-Fi gets an IP / airmon URL is set
    g_last_error = base.empty() ? "немає адреси airmon" : "немає IP панелі";
    return;
  }
  JsonDocument req;
  req["url"] = callback.c_str();
  req["name"] = esphome::App.get_name().c_str();
  req["firmware"] = "panel";
  req["regions"].to<JsonArray>();
  std::string body;
  serializeJson(req, body);
  std::string response;
  int code = -1;
  std::vector<esphome::http_request::Header> headers;
  if (!panel_airmon::config().key.empty()) headers.push_back({"X-Api-Key", panel_airmon::config().key});
  const uint32_t now = esphome::millis();
  g_last_http_activity = now;
  panel_airmon::g_last_fetch = now;
  const bool http_ok = http_request(http, "POST", base + "/api/v1/prospector/webhook/subscribe", body, headers,
                                    response, code);
  g_last_http = code;
  if (!http_ok) {
    g_registered = false;
    g_last_error = code > 0 ? "HTTP " + std::to_string(code) : "мережа";
    if (!response.empty()) {
      JsonDocument err;
      if (!deserializeJson(err, response) && err["detail"].is<const char *>())
        g_last_error += ": " + std::string(err["detail"].as<const char *>());
    }
    ESP_LOGW(TAG, "subscribe failed: %s", g_last_error.c_str());
    return;
  }
  JsonDocument doc;
  const bool parsed = !deserializeJson(doc, response);
  const std::string secret = parsed ? (doc["secret"] | "") : "";
  if (!parsed || !(doc["ok"] | false) || secret.empty()) {
    g_registered = false;
    g_last_error = "відповідь airmon без secret";
    ESP_LOGW(TAG, "subscribe: %s", g_last_error.c_str());
    return;
  }
  g_registered = true;
  g_last_ok = esphome::millis();
  g_last_error.clear();
  g_unsubscribed = false;
  if (secret != secret_copy()) g_pending_secret = secret;
  ESP_LOGI(TAG, "subscribed %s (HTTP %d), id %d", callback.c_str(), code, doc["id"] | 0);
}

inline void unregister_webhook(esphome::http_request::HttpRequestComponent *http) {
  g_last_unsub_attempt = esphome::millis();
  const std::string base = airmon_base();
  const std::string callback = callback_url();
  if (base.empty() || callback.empty()) {
    g_last_error = base.empty() ? "немає адреси airmon" : "немає IP панелі";
    return;
  }
  JsonDocument req;
  req["url"] = callback.c_str();
  std::string body;
  serializeJson(req, body);
  std::string response;
  int code = -1;
  std::vector<esphome::http_request::Header> headers;
  if (!panel_airmon::config().key.empty()) headers.push_back({"X-Api-Key", panel_airmon::config().key});
  const uint32_t now = esphome::millis();
  g_last_http_activity = now;
  panel_airmon::g_last_fetch = now;
  if (http_request(http, "POST", base + "/api/v1/prospector/webhook/unsubscribe", body, headers, response, code)) {
    g_unsubscribed = true;
    g_registered = false;
    g_last_error.clear();
    ESP_LOGI(TAG, "unsubscribed (HTTP %d)", code);
  } else {
    g_registered = false;
    g_last_error = code > 0 ? "HTTP " + std::to_string(code) : "мережа";
    ESP_LOGW(TAG, "unsubscribe failed: %s", g_last_error.c_str());
  }
}

inline void ddns_update(esphome::http_request::HttpRequestComponent *http) {
  g_ddns_last_attempt = esphome::millis();
  g_ddns_tried = true;
  const Config &cfg = config();
  if (cfg.noip_host.empty() || cfg.noip_user.empty() || cfg.noip_pass.empty()) {
    g_ddns_ok = false;
    g_ddns_last_error = "заповніть hostname, логін і пароль";
    return;
  }
  const std::string credentials = cfg.noip_user + ":" + cfg.noip_pass;
  std::vector<uint8_t> raw(credentials.begin(), credentials.end());
  const std::string auth = esphome::base64_encode(raw);
  std::vector<esphome::http_request::Header> headers;
  headers.push_back({"Authorization", "Basic " + auth});
  headers.push_back({"User-Agent", "AirmonPanel/1.0 " + cfg.noip_host});
  headers.push_back({"Accept", "text/plain"});
  const std::string url = "https://dynupdate.no-ip.com/nic/update?hostname=" + cfg.noip_host;
  std::string response;
  int code = -1;
  const uint32_t now = esphome::millis();
  g_last_http_activity = now;
  panel_airmon::g_last_fetch = now;
  const bool ok = http_request(http, "GET", url, "", headers, response, code);
  g_ddns_last_http = code;
  response = trim(response);
  const size_t nl = response.find('\n');
  const std::string line = trim(nl == std::string::npos ? response : response.substr(0, nl));
  const bool good = ok && code == 200 && (line.rfind("good", 0) == 0 || line.rfind("nochg", 0) == 0);
  if (good) {
    g_ddns_ok = true;
    g_ddns_last_ok = esphome::millis();
    g_ddns_events++;
    g_ddns_last_error.clear();
    const size_t sp = line.find(' ');
    g_ddns_last_ip = sp == std::string::npos ? "" : trim(line.substr(sp + 1));
    ESP_LOGI(TAG, "No-IP %s -> %s (HTTP %d)", cfg.noip_host.c_str(), g_ddns_last_ip.c_str(), code);
  } else {
    g_ddns_ok = false;
    std::string reason = line.substr(0, 80);
    g_ddns_last_error = code > 0 ? "HTTP " + std::to_string(code) + (reason.empty() ? "" : ": " + reason) : "мережа";
    ESP_LOGW(TAG, "No-IP %s failed: %s", cfg.noip_host.c_str(), g_ddns_last_error.c_str());
  }
}

inline bool http_slot_free(uint32_t now) {
  if (now - g_last_http_activity < 3000) return false;
  if (now - panel_map::g_last_try < 3000) return false;
  if (now - panel_airmon::g_last_fetch < 2000) return false;
  return true;
}

// Called from the 1 s interval. `entity_secret` is the persisted secret from
// the internal text entity; returns a newly received secret that the YAML
// lambda must save with make_call().set_value(...).perform().
inline std::string tick(esphome::http_request::HttpRequestComponent *http, const std::string &entity_secret) {
  const uint32_t now = esphome::millis();
  if (entity_secret != g_secret_entity) {
    g_secret_entity = entity_secret;
    if (!entity_secret.empty() || !secret_present()) set_secret_value(entity_secret);
  }
  g_callback_cache = callback_url();
  web_poll();
  if (g_refresh_map.exchange(false)) panel_map::request_refresh();
  if (g_refresh_airmon.exchange(false)) panel_airmon::request_refresh();

  if (http != nullptr && http_slot_free(now)) {
    if (config().webhook_enabled) {
      g_unsubscribed = false;
      if (g_force_webhook || (!g_registered && (g_last_attempt == 0 || now - g_last_attempt > RETRY_MS))) {
        g_force_webhook = false;
        register_webhook(http);
        return take_pending_secret();
      }
    } else if (!g_unsubscribed && (g_force_webhook || g_last_unsub_attempt == 0 || now - g_last_unsub_attempt > RETRY_MS)) {
      g_force_webhook = false;
      unregister_webhook(http);
    }
    if (config().noip_enabled) {
      if (g_force_ddns || !g_ddns_tried || now - g_ddns_last_attempt >= config().noip_interval_ms) {
        g_force_ddns = false;
        ddns_update(http);
      }
    } else if (g_ddns_tried || g_ddns_ok) {
      g_ddns_tried = false;
      g_ddns_ok = false;
      g_ddns_last_error.clear();
    }
  }
  return take_pending_secret();
}

}  // namespace panel_webhook
