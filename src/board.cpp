#include "board.h"
#include <Wire.h>
#include <lvgl.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_rgb.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static esp_lcd_panel_handle_t s_panel = nullptr;
static SemaphoreHandle_t s_lvgl_mutex = nullptr;

void lvgl_lock() { xSemaphoreTakeRecursive(s_lvgl_mutex, portMAX_DELAY); }
void lvgl_unlock() { xSemaphoreGiveRecursive(s_lvgl_mutex); }

// ---------------------------------------------------------------- display
static SemaphoreHandle_t s_fb_done = nullptr;   // given each time the panel has finished reading a frame buffer
static const uint16_t *s_front = nullptr;        // buffer last handed to the panel

const uint16_t *board_front_buffer() { return s_front; }

static bool IRAM_ATTR on_fb_complete(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *) {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(s_fb_done, &woken);
  return woken == pdTRUE;
}

static void panel_init() {
  esp_lcd_rgb_panel_config_t cfg = {};
  cfg.clk_src = LCD_CLK_SRC_DEFAULT;
  cfg.timings.pclk_hz = 16000000;   // panel drops into its colour self-test at 13 MHz - keep 16
  cfg.timings.h_res = LCD_W;
  cfg.timings.v_res = LCD_H;
  cfg.timings.hsync_pulse_width = 4;
  cfg.timings.hsync_back_porch = 8;
  cfg.timings.hsync_front_porch = 8;
  cfg.timings.vsync_pulse_width = 4;
  cfg.timings.vsync_back_porch = 8;
  cfg.timings.vsync_front_porch = 8;
  cfg.timings.flags.pclk_active_neg = 1;
  cfg.data_width = 16;
  cfg.in_color_format = LCD_COLOR_FMT_RGB565;
  cfg.out_color_format = LCD_COLOR_FMT_RGB565;
  cfg.num_fbs = 2;   // LVGL draws into one while the panel scans out the other
  cfg.bounce_buffer_size_px = LCD_W * 12;  // 2 x 19.2 KB internal; must divide 800x480 evenly
  cfg.dma_burst_size = 64;
  cfg.hsync_gpio_num = (gpio_num_t)39;
  cfg.vsync_gpio_num = (gpio_num_t)41;
  cfg.de_gpio_num = (gpio_num_t)40;
  cfg.pclk_gpio_num = (gpio_num_t)42;
  cfg.disp_gpio_num = GPIO_NUM_NC;
  // D0..D4 = B0..B4, D5..D10 = G0..G5, D11..D15 = R0..R4
  const int pins[16] = {8, 3, 46, 9, 1, 5, 6, 7, 15, 16, 4, 45, 48, 47, 21, 14};
  for (int i = 0; i < 16; i++) cfg.data_gpio_nums[i] = (gpio_num_t)pins[i];
  cfg.flags.fb_in_psram = 1;

  ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&cfg, &s_panel));
  s_fb_done = xSemaphoreCreateBinary();
  esp_lcd_rgb_panel_event_callbacks_t cbs = {};
  cbs.on_frame_buf_complete = on_fb_complete;
  ESP_ERROR_CHECK(esp_lcd_rgb_panel_register_event_callbacks(s_panel, &cbs, nullptr));
  ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
}

// Double-buffered direct mode: LVGL renders into the frame buffer that is NOT on screen
// (and copies the previous frame's dirty areas into it itself). When the frame is complete
// we hand that buffer to the panel; the driver switches at the end of the current scan-out,
// and we wait for that moment so LVGL never draws into the buffer still being shown.
// Half-drawn states (backgrounds painted before images) are therefore never visible.
static void flush_cb(lv_display_t *disp, const lv_area_t *, uint8_t *px) {
  if (lv_display_flush_is_last(disp)) {
    xSemaphoreTake(s_fb_done, 0);   // drop a stale event
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, px);   // px is a panel frame buffer: just a switch
    s_front = (const uint16_t *)px;
    xSemaphoreTake(s_fb_done, pdMS_TO_TICKS(80));                  // old buffer released after this scan-out
  }
  lv_display_flush_ready(disp);
}

// ---------------------------------------------------------------- GT911 touch
static uint8_t s_gt_addr = 0x5D;
static uint16_t s_gt_xmax = LCD_W, s_gt_ymax = LCD_H;
static bool s_gt_ok = false;
static int16_t s_tx = 0, s_ty = 0;
static bool s_tpressed = false;

static bool gt_read(uint16_t reg, uint8_t *buf, size_t n) {
  Wire.beginTransmission(s_gt_addr);
  Wire.write(reg >> 8);
  Wire.write(reg & 0xFF);
  if (Wire.endTransmission(false) != 0) return false;
  size_t got = Wire.requestFrom(s_gt_addr, (uint8_t)n);
  for (size_t i = 0; i < got && i < n; i++) buf[i] = Wire.read();
  return got == n;
}

static void gt_write8(uint16_t reg, uint8_t v) {
  Wire.beginTransmission(s_gt_addr);
  Wire.write(reg >> 8);
  Wire.write(reg & 0xFF);
  Wire.write(v);
  Wire.endTransmission();
}

static void touch_init() {
  pinMode(PIN_TP_RST, OUTPUT);
  digitalWrite(PIN_TP_RST, LOW);
  delay(10);
  digitalWrite(PIN_TP_RST, HIGH);
  delay(80);
  Wire.begin(PIN_TP_SDA, PIN_TP_SCL, 400000);
  const uint8_t addrs[2] = {0x5D, 0x14};
  for (uint8_t a : addrs) {
    s_gt_addr = a;
    uint8_t id[4] = {0};
    if (gt_read(0x8140, id, 4)) {
      uint8_t res[4];
      if (gt_read(0x8048, res, 4)) {
        uint16_t xm = res[0] | (res[1] << 8), ym = res[2] | (res[3] << 8);
        if (xm > 100 && xm < 4096 && ym > 100 && ym < 4096) { s_gt_xmax = xm; s_gt_ymax = ym; }
      }
      Serial.printf("[touch] GT%c%c%c at 0x%02X, %ux%u\n", id[0], id[1], id[2], a, s_gt_xmax, s_gt_ymax);
      s_gt_ok = true;
      return;
    }
  }
  Serial.println("[touch] GT911 not found");
}

static void touch_read_cb(lv_indev_t *, lv_indev_data_t *data) {
  if (s_gt_ok) {
    uint8_t st = 0;
    if (gt_read(0x814E, &st, 1) && (st & 0x80)) {
      uint8_t n = st & 0x0F;
      if (n > 0 && n <= 5) {
        uint8_t p[4];
        if (gt_read(0x8150, p, 4)) {
          uint32_t x = p[0] | (p[1] << 8), y = p[2] | (p[3] << 8);
          s_tx = (int16_t)min<uint32_t>(LCD_W - 1, x * LCD_W / s_gt_xmax);
          s_ty = (int16_t)min<uint32_t>(LCD_H - 1, y * LCD_H / s_gt_ymax);
          s_tpressed = true;
        }
      } else {
        s_tpressed = false;
      }
      gt_write8(0x814E, 0);
    }
  }
  data->point.x = s_tx;
  data->point.y = s_ty;
  data->state = s_tpressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

// ---------------------------------------------------------------- public
void board_set_brightness(uint8_t pct) {
  if (pct < 5) pct = 5;
  if (pct > 100) pct = 100;
  ledcWrite(PIN_BL, (uint32_t)pct * 255 / 100);
}

static uint32_t tick_cb() { return millis(); }

void board_init() {
  s_lvgl_mutex = xSemaphoreCreateRecursiveMutex();
  ledcAttach(PIN_BL, 5000, 8);
  ledcWrite(PIN_BL, 0);

  panel_init();
  touch_init();

  lv_init();
  lv_tick_set_cb(tick_cb);

  lv_display_t *disp = lv_display_create(LCD_W, LCD_H);
  void *fb0 = nullptr, *fb1 = nullptr;
  ESP_ERROR_CHECK(esp_lcd_rgb_panel_get_frame_buffer(s_panel, 2, &fb0, &fb1));
  lv_display_set_buffers(disp, fb0, fb1, LCD_W * LCD_H * 2, LV_DISPLAY_RENDER_MODE_DIRECT);
  lv_display_set_flush_cb(disp, flush_cb);

  lv_indev_t *indev = lv_indev_create();
  lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(indev, touch_read_cb);
}
