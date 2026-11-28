#include "ota.h"
#include "config.h"
#include "board.h"
#include "camera.h"
#include "ui.h"
#include <ArduinoOTA.h>
#include <lvgl.h>

static int s_last_pct = -1;

void ota_started(const char *source) {
  Serial.printf("[ota] update started (%s)\n", source);
  camera_set_enabled(false);   // free bandwidth and PSRAM traffic during the update
  s_last_pct = -1;
  lvgl_lock();
  ui_ota_show(source);
  lv_timer_handler();
  lvgl_unlock();
}

void ota_progress(size_t done, size_t total) {
  int pct = total ? (int)(done * 100 / total) : 0;
  if (pct == s_last_pct) return;
  s_last_pct = pct;
  lvgl_lock();
  ui_ota_progress(pct);
  lv_timer_handler();   // the main loop is blocked while an update runs
  lvgl_unlock();
}

void ota_finished(bool ok, const char *err) {
  Serial.printf("[ota] %s %s\n", ok ? "done" : "FAILED", err ? err : "");
  lvgl_lock();
  ui_ota_done(ok, err);
  lv_timer_handler();
  lvgl_unlock();
  if (!ok) camera_set_enabled(g_cfg.camera_enabled);
}

void ota_begin() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  if (g_cfg.ota_pass.length()) ArduinoOTA.setPassword(g_cfg.ota_pass.c_str());
  ArduinoOTA.setRebootOnSuccess(true);
  ArduinoOTA.onStart([]() { ota_started("network upload"); });
  ArduinoOTA.onProgress([](unsigned int d, unsigned int t) { ota_progress(d, t); });
  ArduinoOTA.onEnd([]() { ota_finished(true); });
  ArduinoOTA.onError([](ota_error_t e) {
    const char *m = e == OTA_AUTH_ERROR ? "wrong password" : e == OTA_BEGIN_ERROR ? "begin failed"
                  : e == OTA_CONNECT_ERROR ? "connect failed" : e == OTA_RECEIVE_ERROR ? "receive failed"
                  : "end failed";
    ota_finished(false, m);
  });
  ArduinoOTA.begin();   // also announces bambumonitor.local via mDNS
  Serial.printf("[ota] ready: %s.local\n", OTA_HOSTNAME);
}

void ota_loop() { ArduinoOTA.handle(); }
