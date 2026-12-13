#include "camera.h"
#include "config.h"
#include "board.h"
#include "ui.h"
#include "printer.h"
#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <JPEGDEC.h>
#include <new>
#include <esp_heap_caps.h>

#define CAM_MAX_W 640
#define CAM_MAX_H 360
#define JPEG_MAX_BYTES (400 * 1024)

static volatile bool s_enabled = true;
static volatile bool s_active = false;
static volatile float s_fps = 0;
TaskHandle_t s_cam_task = nullptr;
static uint8_t *s_jpeg = nullptr;
static uint16_t *s_fb[2] = {nullptr, nullptr};
static int s_back = 0;
static JPEGDEC *s_dec = nullptr;   // ~20 KB object, kept in PSRAM to leave internal RAM for TLS

struct DecodeTarget { uint16_t *buf; int w, h; };

static int jpeg_draw(JPEGDRAW *d) {
  DecodeTarget *t = (DecodeTarget *)d->pUser;
  for (int row = 0; row < d->iHeight; row++) {
    int y = d->y + row;
    if (y >= t->h) break;
    int w = d->iWidth;
    if (d->x + w > t->w) w = t->w - d->x;
    if (w <= 0) continue;
    memcpy(t->buf + y * t->w + d->x, d->pPixels + row * d->iWidth, w * 2);
  }
  return 1;
}

static bool read_exact(NetworkClientSecure &c, uint8_t *buf, size_t n, uint32_t timeout_ms) {
  size_t got = 0;
  uint32_t t0 = millis();
  while (got < n) {
    if (!c.connected() && !c.available()) return false;
    int a = c.available();
    if (a > 0) {
      int r = c.read(buf + got, min((size_t)a, n - got));
      if (r > 0) { got += r; t0 = millis(); }
    } else {
      if (millis() - t0 > timeout_ms) return false;
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  return true;
}

static void put_le32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get_le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static bool decode_frame(size_t len) {
  if (!s_dec->openRAM(s_jpeg, len, jpeg_draw)) return false;
  int sw = s_dec->getWidth(), sh = s_dec->getHeight();
  int opt = 0, w = sw, h = sh;
  if (sw > CAM_MAX_W * 4 || sh > CAM_MAX_H * 4) { opt = JPEG_SCALE_EIGHTH; w = sw / 8; h = sh / 8; }
  else if (sw > CAM_MAX_W * 2 || sh > CAM_MAX_H * 2) { opt = JPEG_SCALE_QUARTER; w = sw / 4; h = sh / 4; }
  else if (sw > CAM_MAX_W || sh > CAM_MAX_H) { opt = JPEG_SCALE_HALF; w = sw / 2; h = sh / 2; }
  w = min(w, CAM_MAX_W);
  h = min(h, CAM_MAX_H);
  DecodeTarget t = {s_fb[s_back], w, h};
  s_dec->setUserPointer(&t);
  s_dec->setPixelType(RGB565_LITTLE_ENDIAN);
  int ok = s_dec->decode(0, 0, opt);
  s_dec->close();
  if (!ok) return false;
  lvgl_lock();
  ui_camera_frame(s_fb[s_back], w, h);
  lvgl_unlock();
  s_back ^= 1;
  return true;
}

static void set_status(const char *msg) {
  lvgl_lock();
  ui_camera_status(msg);
  lvgl_unlock();
}

static void camera_task(void *) {
  NetworkClientSecure c;
  c.setInsecure();
  uint32_t backoff = 2000;
  Serial.printf("[cam] task started, enabled=%d\n", (int)s_enabled);
  for (;;) {
    if (!s_enabled || !s_active || WiFi.status() != WL_CONNECTED || !g_cfg.printer_ok()) {
      s_fps = 0;
      if (!s_enabled) set_status("Camera off");
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    // don't run our TLS handshake while the MQTT one is in flight: both need ~40 KB internal RAM
    if (!printer_mqtt_settled()) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    set_status("Connecting to camera...");
    Serial.printf("[cam] connecting, internal free %u largest %u\n",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    String host = printer_host();
    if (!c.connect(host.c_str(), 6000, 8000)) {
      Serial.println("[cam] connect failed");
      set_status("Camera unavailable - retrying");
      vTaskDelay(pdMS_TO_TICKS(backoff));
      backoff = min<uint32_t>(backoff * 2, 30000);
      continue;
    }
    // 80 byte auth packet: size, type, 0, 0, user[32], pass[32]
    uint8_t auth[80] = {0};
    put_le32(auth + 0, 0x40);
    put_le32(auth + 4, 0x3000);
    strncpy((char *)auth + 16, "bblp", 32);
    strncpy((char *)auth + 48, g_cfg.access_code.c_str(), 32);
    c.write(auth, sizeof(auth));
    Serial.println("[cam] connected");

    uint32_t frames = 0, t0 = millis();
    while (s_enabled && s_active && c.connected()) {
      uint8_t hdr[16];
      if (!read_exact(c, hdr, 16, 15000)) break;
      uint32_t len = get_le32(hdr);
      if (len == 0 || len > JPEG_MAX_BYTES) { Serial.printf("[cam] bad frame len %u\n", len); break; }
      if (!read_exact(c, s_jpeg, len, 10000)) break;
      if (s_jpeg[0] != 0xFF || s_jpeg[1] != 0xD8) continue;
      if (decode_frame(len)) {
        backoff = 2000;
        frames++;
        uint32_t dt = millis() - t0;
        if (dt > 5000) { s_fps = frames * 1000.0f / dt; frames = 0; t0 = millis(); }
      }
    }
    c.stop();
    s_fps = 0;
    Serial.println("[cam] disconnected");
    if (!s_enabled || !s_active) continue;   // tab closed / switched off: not an error
    set_status("Camera disconnected - retrying");
    vTaskDelay(pdMS_TO_TICKS(backoff));
    backoff = min<uint32_t>(backoff * 2, 30000);
  }
}

void camera_begin() {
  s_enabled = g_cfg.camera_enabled;
  s_jpeg = (uint8_t *)heap_caps_malloc(JPEG_MAX_BYTES, MALLOC_CAP_SPIRAM);
  s_dec = new (heap_caps_malloc(sizeof(JPEGDEC), MALLOC_CAP_SPIRAM)) JPEGDEC();
  for (int i = 0; i < 2; i++)
    s_fb[i] = (uint16_t *)heap_caps_calloc(CAM_MAX_W * CAM_MAX_H, 2, MALLOC_CAP_SPIRAM);
  BaseType_t r = xTaskCreatePinnedToCore(camera_task, "camera", 8192, nullptr, 2, &s_cam_task, 0);
  Serial.printf("[cam] begin: enabled=%d task=%d jpeg=%p fb=%p,%p dec=%p\n", (int)s_enabled, (int)r, s_jpeg, s_fb[0], s_fb[1], s_dec);
}

void camera_set_enabled(bool on) { s_enabled = on; }
void camera_set_active(bool on) { s_active = on; }
float camera_fps() { return s_fps; }
