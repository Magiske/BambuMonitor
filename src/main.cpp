// BambuMonitor - live view + control panel for a Bambu Lab P1S
// Board: Guition JC8048W550C (ESP32-S3, 5" 800x480)
#include <Arduino.h>
#include <WiFi.h>
#include <lvgl.h>
#include "board.h"
#include "config.h"
#include "printer.h"
#include "camera.h"
#include "ui.h"
#include "ota.h"
#include "gcode_view.h"
#include "version.h"
#include <mbedtls/platform.h>
#include <esp_heap_caps.h>

// TLS sessions (MQTT, camera, FTPS control + data) need ~40 KB each; internal RAM can't hold
// four of them next to WiFi and the LCD bounce buffers, so mbedTLS allocates from PSRAM.
static void *tls_calloc(size_t n, size_t size) {
  void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static const char *AP_SSID = "BambuMonitor-Setup";

static void start_setup_ap() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID);
  Serial.printf("[wifi] setup AP '%s' at %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
  web_begin(true);
  lvgl_lock();
  ui_show_setup(AP_SSID, "http://192.168.4.1");
  lvgl_unlock();
}

void setup() {
  Serial.begin(115200);
  delay(200);
  mbedtls_platform_set_calloc_free(tls_calloc, heap_caps_free);
  Serial.println("\n[BambuMonitor] v" FW_VERSION " starting");

  board_init();
  config_load();
  board_set_brightness(g_cfg.brightness);

  lvgl_lock();
  ui_init();
  lv_timer_handler();
  lvgl_unlock();

  if (!g_cfg.wifi_ok()) {
    start_setup_ap();
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(g_cfg.wifi_ssid.c_str(), g_cfg.wifi_pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    lvgl_lock();
    lv_timer_handler();
    lvgl_unlock();
    delay(20);
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[wifi] could not connect, starting setup AP");
    start_setup_ap();
    return;
  }
  Serial.printf("[wifi] connected, ip %s\n", WiFi.localIP().toString().c_str());
  configTzTime(g_cfg.tz_posix().c_str(), "pool.ntp.org", "time.google.com");
  web_begin(false);
  ota_begin();   // OTA works even before the printer is configured

  if (!g_cfg.printer_ok()) {
    String url = "http://" + WiFi.localIP().toString();
    lvgl_lock();
    ui_show_setup(g_cfg.wifi_ssid.c_str(), url.c_str());
    lvgl_unlock();
    return;
  }
  printer_begin();
  camera_begin();
  gcode_view_begin();
}

void loop() {
  lvgl_lock();
  uint32_t wait = lv_timer_handler();
  lvgl_unlock();
  web_loop();
  ota_loop();
  delay(wait > 10 ? 10 : (wait < 2 ? 2 : wait));
}
