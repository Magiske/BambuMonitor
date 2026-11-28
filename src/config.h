#pragma once
#include <Arduino.h>

struct AppConfig {
  String wifi_ssid, wifi_pass;
  String printer_ip, printer_serial, access_code;
  String printer_name = "P1S";
  String tz = "CET-1CEST,M3.5.0,M10.5.0/3";
  uint8_t brightness = 100;
  bool camera_enabled = true;
  String ota_pass = "bambumon";   // ArduinoOTA + web /update (user "admin")

  bool wifi_ok() const { return wifi_ssid.length() > 0; }
  bool printer_ok() const {
    return printer_ip.length() > 0 && printer_serial.length() > 0 && access_code.length() > 0;
  }
};

extern AppConfig g_cfg;

void config_load();            // NVS, then SD import (bambumon.json / config.json / printer.json) for missing fields
void config_save();
void web_begin(bool ap_mode);  // config web page (+ captive portal in AP mode)
void web_loop();
extern bool g_ap_mode;
