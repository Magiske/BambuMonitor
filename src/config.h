#pragma once
#include <Arduino.h>

enum { TZ_DST_NONE = 0, TZ_DST_EU = 1, TZ_DST_US = 2 };

struct AppConfig {
  String wifi_ssid, wifi_pass;
  String printer_ip, printer_serial, access_code;
  String printer_name = "P1S";
  int16_t tz_offset_min = 60;   // UTC offset in minutes (east positive), e.g. 60 = UTC+1
  uint8_t tz_dst = TZ_DST_EU;    // daylight saving rule
  uint8_t brightness = 100;
  bool camera_enabled = true;
  bool bed_leveling = true;      // print options used when starting a file from the SD card
  bool timelapse = false;
  String ota_pass = "bambumon";   // ArduinoOTA + web /update (user "admin")

  bool wifi_ok() const { return wifi_ssid.length() > 0; }
  // The serial number is not needed up front: it is read from the printer (SSDP / TLS certificate).
  bool printer_ok() const { return printer_ip.length() > 0 && access_code.length() > 0; }
  String tz_posix() const;       // POSIX TZ string built from the offset and DST rule
};

extern AppConfig g_cfg;

void config_load();            // NVS, then SD import (bambumon.json / config.json / printer.json) for missing fields
void config_save();
String tz_label(int offset_min);   // "UTC+1", "UTC-3:30", "UTC"
void config_factory_reset();   // erase every saved setting (and WiFi credentials), then restart into setup
void web_begin(bool ap_mode);  // config web page (+ captive portal in AP mode)
void web_loop();
extern bool g_ap_mode;
