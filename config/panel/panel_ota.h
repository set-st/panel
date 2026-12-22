#pragma once
// HTTP OTA API for the panel: POST /api/update
//
// The body is the raw firmware image (ESPHome *.ota.bin), sent with:
//   curl -u "admin:<API_KEY_BASE64>" -H "Content-Type: application/octet-stream"
//        --data-binary @firmware.ota.bin http://<panel>/api/update
//
// <API_KEY_BASE64> is the API encryption key as shown in Home Assistant
// (the same value used as the native ESPHome OTA password). The endpoint
// writes directly into the next OTA partition, validates the image, switches
// the boot partition and reboots after the HTTP response is sent.
//
// Only available in builds with a provisioned API key (the public panel-s3
// firmware receives it from Home Assistant). The server does not provide TLS;
// do not expose this endpoint directly to the internet — use a trusted LAN,
// VPN or a reverse proxy/tunnel.

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "esphome/core/alloc_helpers.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "panel_map.h"

#ifdef USE_API
#include "esphome/components/api/api_server.h"
#endif
#ifdef USE_WEBSERVER
#include "esphome/components/web_server_base/web_server_base.h"
#endif
#ifdef USE_ESP32
#include <esp_http_server.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#endif

namespace panel_ota {

static const char *const TAG = "panel_ota";
constexpr size_t MIN_IMAGE_SIZE = 64 * 1024;

inline std::atomic<uint32_t> g_reboot_at{0};

#ifdef USE_WEBSERVER

inline bool is_octet_stream(AsyncWebServerRequest *request) {
  auto ct = request->get_header("Content-Type");
  if (!ct.has_value()) return false;
  std::string v = *ct;
  for (auto &c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return v.rfind("application/octet-stream", 0) == 0;
}

inline bool auth_ok(AsyncWebServerRequest *request) {
#if defined(USE_API_NOISE) && (defined(USE_OTA_ENCRYPTION_PROVISIONED) || defined(USE_OTA_ENCRYPTION) || defined(USE_API_NOISE_PSK_FROM_YAML))
  auto h = request->get_header("Authorization");
  if (!h.has_value()) return false;
  const std::string v = *h;
  if (v.size() < 7 || v.compare(0, 6, "Basic ") != 0) return false;
  const std::string got = v.substr(6);
  esphome::noise::psk_t psk;
  bool have_key = false;
#ifdef USE_OTA_ENCRYPTION_PROVISIONED
  have_key = esphome::api::load_saved_noise_psk(psk);
#endif
  if (!have_key && esphome::api::global_api_server != nullptr) {
    auto &ctx = esphome::api::global_api_server->get_noise_ctx();
    if (ctx.has_psk()) {
      ctx.load_psk(psk);
      have_key = !esphome::noise::NoiseContext::is_all_zeros(psk);
    }
  }
  if (!have_key) return false;
  const std::string pass = esphome::base64_encode(psk.data(), psk.size());
  const std::string creds = "admin:" + pass;
  std::vector<uint8_t> raw(creds.begin(), creds.end());
  const std::string want = esphome::base64_encode(raw);
  if (got.size() != want.size()) return false;
  uint8_t diff = 0;
  for (size_t i = 0; i < got.size(); i++) diff |= static_cast<uint8_t>(got[i] ^ want[i]);
  return diff == 0;
#else
  (void) request;
  return false;
#endif
}

class Handler : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest *request) const override {
    if (request->method() != HTTP_POST) return false;
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    return request->url_to(buf) == "/api/update";
  }

  bool isRequestHandlerTrivial() const override { return false; }

  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override {
    if (index == 0) {
      reset_state();
      total_len_ = total;
      authorized_ = auth_ok(request);
      if (!authorized_) return;
      if (!is_octet_stream(request)) {
        bad_type_ = true;
        return;
      }
      if (total < MIN_IMAGE_SIZE) {
        too_small_ = true;
        return;
      }
      start_ota(total);
      if (error_) return;
    }
    if (!authorized_ || bad_type_ || too_small_ || error_ || update_handle_ == 0) return;
    const esp_err_t err = esp_ota_write(update_handle_, data, len);
    if (err != ESP_OK) {
      fail("esp_ota_write failed: " + std::string(esp_err_to_name(err)));
      return;
    }
    written_ += len;
    if (written_ / (256 * 1024) != logged_chunks_) {
      logged_chunks_ = written_ / (256 * 1024);
      ESP_LOGI(TAG, "OTA progress: %u / %u bytes", (unsigned) written_, (unsigned) total_len_);
    }
    esphome::App.feed_wdt();
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    httpd_req_t *req = *request;
    if (!authorized_) {
      httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"panel\"");
      request->send(401, "application/json", "{\"ok\":false,\"error\":\"unauthorized\"}");
      reset_state();
      return;
    }
    if (bad_type_) {
      request->send(415, "application/json", "{\"ok\":false,\"error\":\"use Content-Type: application/octet-stream\"}");
      reset_state();
      return;
    }
    if (too_small_) {
      request->send(400, "application/json", "{\"ok\":false,\"error\":\"firmware too small\"}");
      reset_state();
      return;
    }
    if (error_ || update_handle_ == 0 || written_ != total_len_) {
      const std::string msg = error_msg_.empty() ? "upload incomplete" : error_msg_;
      const std::string body = "{\"ok\":false,\"error\":\"" + msg + "\"}";
      request->send(400, "application/json", body.c_str());
      reset_state();
      return;
    }
    const esp_err_t end_err = esp_ota_end(update_handle_);
    update_handle_ = 0;
    if (end_err != ESP_OK) {
      request->send(500, "application/json", "{\"ok\":false,\"error\":\"invalid firmware image\"}");
      reset_state();
      return;
    }
    const esp_err_t boot_err = esp_ota_set_boot_partition(partition_);
    if (boot_err != ESP_OK) {
      request->send(500, "application/json", "{\"ok\":false,\"error\":\"failed to select boot partition\"}");
      reset_state();
      return;
    }
    ESP_LOGI(TAG, "OTA image accepted (%u bytes), rebooting", (unsigned) total_len_);
    g_reboot_at.store(esphome::millis() + 1500);
    request->send(200, "application/json", "{\"ok\":true,\"message\":\"Firmware updated. Rebooting...\"}");
    reset_state();
  }

 protected:
  const esp_partition_t *partition_ = nullptr;
  esp_ota_handle_t update_handle_ = 0;
  size_t total_len_ = 0;
  size_t written_ = 0;
  size_t logged_chunks_ = 0;
  bool authorized_ = false;
  bool bad_type_ = false;
  bool too_small_ = false;
  bool error_ = false;
  std::string error_msg_;

  void start_ota(size_t total) {
    partition_ = esp_ota_get_next_update_partition(nullptr);
    if (partition_ == nullptr) {
      fail("no OTA partition");
      return;
    }
    if (total > partition_->size) {
      fail("firmware larger than OTA partition");
      return;
    }
    const esp_err_t err = esp_ota_begin(partition_, OTA_WITH_SEQUENTIAL_WRITES, &update_handle_);
    if (err != ESP_OK) {
      update_handle_ = 0;
      fail("esp_ota_begin failed: " + std::string(esp_err_to_name(err)));
      return;
    }
    ESP_LOGI(TAG, "OTA start: %u bytes -> %s", (unsigned) total, partition_->label);
  }

  void fail(const std::string &why) {
    error_ = true;
    error_msg_ = why;
    ESP_LOGE(TAG, "OTA failed: %s", why.c_str());
    abort_ota();
  }

  void abort_ota() {
    if (update_handle_ != 0) {
      esp_ota_abort(update_handle_);
      update_handle_ = 0;
    }
  }

  void reset_state() {
    abort_ota();
    partition_ = nullptr;
    total_len_ = 0;
    written_ = 0;
    logged_chunks_ = 0;
    authorized_ = false;
    bad_type_ = false;
    too_small_ = false;
    error_ = false;
    error_msg_.clear();
  }
};

inline bool g_installed = false;

inline void web_poll() {
  if (g_installed) return;
  if (esphome::web_server_base::global_web_server_base == nullptr) return;
  esphome::web_server_base::global_web_server_base->add_handler(new Handler());  // NOLINT
  g_installed = true;
  ESP_LOGI(TAG, "OTA endpoint: POST /api/update (Basic auth, application/octet-stream)");
}

#else  // no web server (simulator)

inline void web_poll() {}

#endif  // USE_WEBSERVER

inline void tick() {
#ifdef USE_WEBSERVER
  web_poll();
#endif
#ifdef USE_ESP32
  const uint32_t at = g_reboot_at.load();
  if (at != 0 && static_cast<int32_t>(esphome::millis() - at) >= 0) {
    g_reboot_at.store(0);
    ESP_LOGI(TAG, "rebooting after OTA update");
    esp_restart();
  }
#endif
}

}  // namespace panel_ota
