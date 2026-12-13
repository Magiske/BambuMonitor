#pragma once
#include <Arduino.h>

// Over-the-air updates:
//  - ArduinoOTA (espota) for `pio run -e ota -t upload`
//  - browser upload at http://<device>/update (handled in config.cpp, uses the hooks below)
#define OTA_HOSTNAME "bambumonitor"

void ota_begin();
void ota_loop();

// shared progress hooks (call from the task that runs the update)
void ota_started(const char *source);
void ota_progress(size_t done, size_t total);
void ota_finished(bool ok, const char *err = nullptr);
