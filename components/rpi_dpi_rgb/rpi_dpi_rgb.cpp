#ifdef USE_ESP32_VARIANT_ESP32S3
#include "rpi_dpi_rgb.h"
#include "esphome/core/gpio.h"
#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include <driver/gpio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace esphome::rpi_dpi_rgb {

void RpiDpiRgb::setup() {
  this->reset_display_();
  global_rpi_dpi_rgb = this;
  esp_lcd_rgb_panel_config_t config{};
  config.flags.fb_in_psram = 1;
  config.bounce_buffer_size_px = this->width_ * 30;
  config.num_fbs = 2;  // front + back framebuffer for tear-free canvas updates
  config.timings.h_res = this->width_;
  config.timings.v_res = this->height_;
  config.timings.hsync_pulse_width = this->hsync_pulse_width_;
  config.timings.hsync_back_porch = this->hsync_back_porch_;
  config.timings.hsync_front_porch = this->hsync_front_porch_;
  config.timings.vsync_pulse_width = this->vsync_pulse_width_;
  config.timings.vsync_back_porch = this->vsync_back_porch_;
  config.timings.vsync_front_porch = this->vsync_front_porch_;
  config.timings.flags.pclk_active_neg = this->pclk_inverted_;
  config.timings.pclk_hz = this->pclk_frequency_;
  config.clk_src = LCD_CLK_SRC_PLL160M;
  size_t data_pin_count = sizeof(this->data_pins_) / sizeof(this->data_pins_[0]);
  for (size_t i = 0; i != data_pin_count; i++) {
    config.data_gpio_nums[i] = static_cast<gpio_num_t>(this->data_pins_[i]->get_pin());
  }
  config.data_width = data_pin_count;
  config.disp_gpio_num = GPIO_NUM_NC;
  config.hsync_gpio_num = static_cast<gpio_num_t>(this->hsync_pin_->get_pin());
  config.vsync_gpio_num = static_cast<gpio_num_t>(this->vsync_pin_->get_pin());
  config.de_gpio_num = static_cast<gpio_num_t>(this->de_pin_->get_pin());
  config.pclk_gpio_num = static_cast<gpio_num_t>(this->pclk_pin_->get_pin());
  esp_err_t err = esp_lcd_new_rgb_panel(&config, &this->handle_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "lcd_new_rgb_panel failed: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  void *f0 = nullptr, *f1 = nullptr;
  if (esp_lcd_rgb_panel_get_frame_buffer(this->handle_, 2, &f0, &f1) == ESP_OK && f0 != nullptr && f1 != nullptr) {
    this->fb_[0] = static_cast<uint8_t *>(f0);
    this->fb_[1] = static_cast<uint8_t *>(f1);
    this->active_fb_ = 0;
  } else {
    ESP_LOGE(TAG, "failed to get both RGB frame buffers");
  }
  esp_lcd_rgb_panel_event_callbacks_t cbs{};
  cbs.on_frame_buf_complete = frame_complete_cb;
  esp_err_t cb_err = esp_lcd_rgb_panel_register_event_callbacks(this->handle_, &cbs, this);
  if (cb_err != ESP_OK) {
    ESP_LOGW(TAG, "rgb frame callback registration failed: %s", esp_err_to_name(cb_err));
  }
  ESP_ERROR_CHECK(esp_lcd_panel_reset(this->handle_));
  ESP_ERROR_CHECK(esp_lcd_panel_init(this->handle_));
}
const uint8_t *RpiDpiRgb::get_framebuffer(uint16_t &width, uint16_t &height) const {
  width = this->width_;
  height = this->height_;
  if (this->fb_[this->active_fb_] != nullptr) return this->fb_[this->active_fb_];
  if (this->handle_ == nullptr) return nullptr;
  void *fb = nullptr;
  if (esp_lcd_rgb_panel_get_frame_buffer(this->handle_, 1, &fb) != ESP_OK) return nullptr;
  return static_cast<const uint8_t *>(fb);
}

uint8_t *RpiDpiRgb::get_framebuffer_mutable(uint16_t &width, uint16_t &height) const {
  return const_cast<uint8_t *>(this->get_framebuffer(width, height));
}

uint8_t *RpiDpiRgb::get_framebuffer_slot(int idx, uint16_t &width, uint16_t &height) const {
  width = this->width_;
  height = this->height_;
  if (idx < 0 || idx > 1) return nullptr;
  return this->fb_[idx];
}

bool IRAM_ATTR RpiDpiRgb::frame_complete_cb(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *context) {
  auto *self = static_cast<RpiDpiRgb *>(context);
  if (self != nullptr) self->frame_seq_ = self->frame_seq_ + 1;
  return false;
}

bool RpiDpiRgb::wait_frame_complete(uint32_t timeout_ms) {
  const uint32_t start = this->frame_seq_;
  const uint32_t deadline = esphome::millis() + timeout_ms;
  while (this->frame_seq_ == start) {
    if (static_cast<int32_t>(esphome::millis() - deadline) >= 0) {
      static uint32_t last_warn = 0;
      if (esphome::millis() - last_warn > 5000) {
        last_warn = esphome::millis();
        ESP_LOGW(TAG, "RGB frame complete timeout (seq=%u)", static_cast<unsigned>(start));
      }
      return false;
    }
    vTaskDelay(1);
  }
  return true;
}

bool RpiDpiRgb::flip_to(int idx) {
  if (this->handle_ == nullptr || idx < 0 || idx > 1 || this->fb_[idx] == nullptr) return false;
  const esp_err_t err = esp_lcd_panel_draw_bitmap(this->handle_, 0, 0, this->width_, this->height_, this->fb_[idx]);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "flip failed: %s", esp_err_to_name(err));
    return false;
  }
  this->active_fb_ = idx;
  return true;
}

void RpiDpiRgb::loop() {
  // Do not call esp_lcd_rgb_panel_restart() on every loop: it sets
  // need_restart and resets the GDMA channel at every VSync, which (per the
  // IDF driver comment and CircuitPython PR #11522) causes per-frame
  // horizontal jitter. With bounce buffers the IDF driver counts DMA
  // completions per frame and auto-restarts only when a real underrun occurs
  // (bb_eof_count < expect_eof_count).
}

void RpiDpiRgb::draw_pixels_at(int x_start, int y_start, int w, int h, const uint8_t *ptr, display::ColorOrder order,
                               display::ColorBitness bitness, bool big_endian, int x_offset, int y_offset, int x_pad) {
  if (w <= 0 || h <= 0)
    return;
  // if color mapping is required, pass the buck.
  // note that endianness is not considered here - it is assumed to match!
  if (bitness != display::COLOR_BITNESS_565) {
    display::Display::draw_pixels_at(x_start, y_start, w, h, ptr, order, bitness, big_endian, x_offset, y_offset,
                                     x_pad);
    return;
  }
  x_start += this->offset_x_;
  y_start += this->offset_y_;
  esp_err_t err = ESP_OK;
  // x_ and y_offset are offsets into the source buffer, unrelated to our own offsets into the display.
  if (x_offset == 0 && x_pad == 0 && y_offset == 0) {
    // we could deal here with a non-zero y_offset, but if x_offset is zero, y_offset probably will be so don't bother
    err = esp_lcd_panel_draw_bitmap(this->handle_, x_start, y_start, x_start + w, y_start + h, ptr);
  } else {
    // draw line by line
    auto stride = x_offset + w + x_pad;
    for (int y = 0; y != h; y++) {
      err = esp_lcd_panel_draw_bitmap(this->handle_, x_start, y + y_start, x_start + w, y + y_start + 1,
                                      ptr + ((y + y_offset) * stride + x_offset) * 2);
      if (err != ESP_OK)
        break;
    }
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "lcd_lcd_panel_draw_bitmap failed: %s", esp_err_to_name(err));
  }
}

int RpiDpiRgb::get_width() {
  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_90_DEGREES:
    case display::DISPLAY_ROTATION_270_DEGREES:
      return this->get_height_internal();
    default:
      return this->get_width_internal();
  }
}

int RpiDpiRgb::get_height() {
  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_90_DEGREES:
    case display::DISPLAY_ROTATION_270_DEGREES:
      return this->get_width_internal();
    default:
      return this->get_height_internal();
  }
}

void RpiDpiRgb::draw_pixel_at(int x, int y, Color color) {
  if (!this->get_clipping().inside(x, y))
    return;  // NOLINT

  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_0_DEGREES:
      break;
    case display::DISPLAY_ROTATION_90_DEGREES:
      std::swap(x, y);
      x = this->width_ - x - 1;
      break;
    case display::DISPLAY_ROTATION_180_DEGREES:
      x = this->width_ - x - 1;
      y = this->height_ - y - 1;
      break;
    case display::DISPLAY_ROTATION_270_DEGREES:
      std::swap(x, y);
      y = this->height_ - y - 1;
      break;
  }
  auto pixel = convert_big_endian(display::ColorUtil::color_to_565(color));

  this->draw_pixels_at(x, y, 1, 1, (const uint8_t *) &pixel, display::COLOR_ORDER_RGB, display::COLOR_BITNESS_565, true,
                       0, 0, 0);
  App.feed_wdt();
}

void RpiDpiRgb::dump_config() {
  ESP_LOGCONFIG("", "RPI_DPI_RGB LCD");
  ESP_LOGCONFIG(TAG,
                "  Height: %u\n"
                "  Width: %u",
                this->height_, this->width_);
  LOG_PIN("  DE Pin: ", this->de_pin_);
  LOG_PIN("  Enable Pin: ", this->enable_pin_);
  LOG_PIN("  Reset Pin: ", this->reset_pin_);
  size_t data_pin_count = sizeof(this->data_pins_) / sizeof(this->data_pins_[0]);
  char pin_summary[GPIO_SUMMARY_MAX_LEN];
  for (size_t i = 0; i != data_pin_count; i++) {
    this->data_pins_[i]->dump_summary(pin_summary, sizeof(pin_summary));
    ESP_LOGCONFIG(TAG, "  Data pin %d: %s", i, pin_summary);
  }
}

void RpiDpiRgb::reset_display_() const {
  if (this->reset_pin_ != nullptr) {
    this->reset_pin_->setup();
    this->reset_pin_->digital_write(false);
    if (this->enable_pin_ != nullptr) {
      this->enable_pin_->setup();
      this->enable_pin_->digital_write(false);
    }
    delay(1);
    this->reset_pin_->digital_write(true);
    if (this->enable_pin_ != nullptr) {
      delay(11);
      this->enable_pin_->digital_write(true);
    }
  }
}

}  // namespace esphome::rpi_dpi_rgb

#endif  // USE_ESP32_VARIANT_ESP32S3
