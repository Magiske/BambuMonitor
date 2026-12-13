#include "config.h"
#include "sdcard.h"
#include "version.h"
#include "board.h"
#include <Preferences.h>
#include <SPI.h>
#include <SD.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <WiFi.h>
#include <Update.h>
#include "ota.h"
#include "printer.h"
#include "camera.h"
#include "ui.h"
#include <lvgl.h>
#include <esp_heap_caps.h>
extern TaskHandle_t s_cam_task, s_mqtt_task;

AppConfig g_cfg;
bool g_ap_mode = false;
static WebServer s_web(80);
static DNSServer s_dns;

void config_save() {
  Preferences p;
  p.begin("bambumon", false);
  p.putString("ssid", g_cfg.wifi_ssid);
  p.putString("pass", g_cfg.wifi_pass);
  p.putString("ip", g_cfg.printer_ip);
  p.putString("serial", g_cfg.printer_serial);
  p.putString("code", g_cfg.access_code);
  p.putString("name", g_cfg.printer_name);
  p.remove("tz");   // old POSIX string (before 1.1.0)
  p.putShort("tzoff", g_cfg.tz_offset_min);
  p.putUChar("tzdst", g_cfg.tz_dst);
  p.putUChar("bright", g_cfg.brightness);
  p.putBool("cam", g_cfg.camera_enabled);
  p.putBool("bedlvl", g_cfg.bed_leveling);
  p.putBool("tlapse", g_cfg.timelapse);
  p.putString("otapass", g_cfg.ota_pass);
  p.end();
}

// ---------------------------------------------------------------- SD import
// Walks any JSON looking for well known key names. Works with our own
// /bambumon.json as well as other common config.json / printer.json layouts.
struct Found { String ssid, pass, ip, serial, code; };

static bool key_is(const char *k, std::initializer_list<const char *> names) {
  for (auto n : names) if (strcasecmp(k, n) == 0) return true;
  return false;
}

static bool looks_like_serial(const char *s) {
  size_t n = strlen(s);
  if (n < 12 || n > 20 || s[0] != '0') return false;
  for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i])) return false;
  return true;
}

static void scan_json(JsonVariantConst v, Found &f, int depth = 0) {
  if (depth > 6) return;
  if (v.is<JsonObjectConst>()) {
    for (JsonPairConst kv : v.as<JsonObjectConst>()) {
      const char *k = kv.key().c_str();
      JsonVariantConst val = kv.value();
      if (looks_like_serial(k) && f.serial.isEmpty()) f.serial = k;
      if (val.is<const char *>() || val.is<long>()) {
        String s = val.as<String>();
        if (s.isEmpty()) continue;
        if (key_is(k, {"ssid", "wifi_ssid", "wifiSsid"})) f.ssid = s;
        else if (key_is(k, {"pwd", "pass", "password", "wifi_pass", "wifiPassword", "wifi_pwd"})) f.pass = s;
        else if (key_is(k, {"ip", "printer_ip", "printerIp", "printerIP", "host", "dev_ip", "ip_address"})) f.ip = s;
        else if (key_is(k, {"serial", "printer_serial", "dev_id", "devId", "sn", "serialNumber", "serial_number"})) f.serial = s;
        else if (key_is(k, {"accessCode", "access_code", "dev_access_code", "accesscode", "code", "lan_code"})) f.code = s;
      } else {
        scan_json(val, f, depth + 1);
      }
    }
  } else if (v.is<JsonArrayConst>()) {
    for (JsonVariantConst e : v.as<JsonArrayConst>()) scan_json(e, f, depth + 1);
  }
}

static void import_from_sd() {
  SPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
  if (!SD.begin(PIN_SD_CS, SPI, 20000000)) {
    Serial.println("[cfg] no SD card");
    return;
  }
  const char *files[] = {"/bambumon.json", "/config.json", "/printer.json", "/printers.json"};
  Found f;
  for (const char *fn : files) {
    if (!SD.exists(fn)) continue;
    File file = SD.open(fn);
    JsonDocument doc;
    DeserializationError e = deserializeJson(doc, file);
    file.close();
    if (e) { Serial.printf("[cfg] %s: %s\n", fn, e.c_str()); continue; }
    Serial.printf("[cfg] scanning %s\n", fn);
    scan_json(doc.as<JsonVariantConst>(), f);
  }
  SD.end();
  bool changed = false;
  auto take = [&](String &dst, const String &src, const char *what) {
    if (dst.isEmpty() && !src.isEmpty()) { dst = src; changed = true; Serial.printf("[cfg] imported %s\n", what); }
  };
  take(g_cfg.wifi_ssid, f.ssid, "wifi ssid");
  take(g_cfg.wifi_pass, f.pass, "wifi password");
  take(g_cfg.printer_ip, f.ip, "printer ip");
  take(g_cfg.printer_serial, f.serial, "printer serial");
  take(g_cfg.access_code, f.code, "access code");
  if (changed) config_save();
}

void config_load() {
  Preferences p;
  p.begin("bambumon", true);
  g_cfg.wifi_ssid = p.getString("ssid", "");
  g_cfg.wifi_pass = p.getString("pass", "");
  g_cfg.printer_ip = p.getString("ip", "");
  g_cfg.printer_serial = p.getString("serial", "");
  g_cfg.access_code = p.getString("code", "");
  g_cfg.printer_name = p.getString("name", "P1S");
  g_cfg.tz_offset_min = p.getShort("tzoff", 60);
  g_cfg.tz_dst = p.getUChar("tzdst", TZ_DST_EU);
  if (g_cfg.tz_offset_min < -720 || g_cfg.tz_offset_min > 840) g_cfg.tz_offset_min = 0;
  if (g_cfg.tz_dst > TZ_DST_US) g_cfg.tz_dst = TZ_DST_NONE;
  g_cfg.brightness = p.getUChar("bright", 100);
  g_cfg.camera_enabled = p.getBool("cam", true);
  g_cfg.bed_leveling = p.getBool("bedlvl", true);
  g_cfg.timelapse = p.getBool("tlapse", false);
  g_cfg.ota_pass = p.getString("otapass", "bambumon");
  bool skip_sd = p.getBool("nosd", false);   // set by a factory reset: start clean once
  p.end();
  if (skip_sd) {
    p.begin("bambumon", false);
    p.remove("nosd");
    p.end();
    Serial.println("[cfg] factory reset: SD import skipped this boot");
  } else if (!g_cfg.wifi_ok() || !g_cfg.printer_ok()) {
    import_from_sd();
  }
  Serial.printf("[cfg] wifi='%s' printer=%s serial=%s tz=%s code=%s\n", g_cfg.wifi_ssid.c_str(),
                g_cfg.printer_ip.c_str(), g_cfg.printer_serial.length() ? g_cfg.printer_serial.c_str() : "(from printer)",
                g_cfg.tz_posix().c_str(),
                g_cfg.access_code.isEmpty() ? "(none)" : "(set)");
}

// ---------------------------------------------------------------- time zone
String tz_label(int m) {
  if (m == 0) return "UTC";
  String s = m > 0 ? "UTC+" : "UTC-";
  int a = abs(m);
  s += String(a / 60);
  if (a % 60) { char b[4]; snprintf(b, sizeof(b), ":%02d", a % 60); s += b; }
  return s;
}

// POSIX offsets are west-positive: UTC+1 is "<+01>-1".
static String posix_off(int m) {
  int a = abs(m);
  String s = m > 0 ? "-" : "";
  s += String(a / 60);
  if (a % 60) { char b[4]; snprintf(b, sizeof(b), ":%02d", a % 60); s += b; }
  return s;
}

static String posix_name(int m) {
  char b[12];
  int a = abs(m);
  if (a % 60) snprintf(b, sizeof(b), "<%c%02d%02d>", m < 0 ? '-' : '+', a / 60, a % 60);
  else snprintf(b, sizeof(b), "<%c%02d>", m < 0 ? '-' : '+', a / 60);
  return b;
}

String AppConfig::tz_posix() const {
  int m = tz_offset_min;
  String s = posix_name(m) + posix_off(m);
  if (tz_dst == TZ_DST_NONE) return s;
  s += posix_name(m + 60);   // DST is one hour ahead; its offset is implied
  if (tz_dst == TZ_DST_US) return s + ",M3.2.0,M11.1.0";   // 2nd Sunday March - 1st Sunday Nov, 02:00 local
  // EU: last Sunday March - last Sunday October, both at 01:00 UTC
  int start_h = max(0, 60 + m), end_h = max(0, 120 + m);   // local minutes
  auto hm = [](int v) { String r = String(v / 60); if (v % 60) { char b[4]; snprintf(b, sizeof(b), ":%02d", abs(v % 60)); r += b; } return r; };
  return s + ",M3.5.0/" + hm(start_h) + ",M10.5.0/" + hm(end_h);
}

static bool check_auth();

void config_factory_reset() {
  Serial.println("[cfg] factory reset");
  Preferences p;
  p.begin("bambumon", false);
  p.clear();
  p.putBool("nosd", true);
  p.end();
  WiFi.disconnect(true, true);   // also drop the credentials the WiFi driver keeps in its own NVS
  delay(300);
  ESP.restart();
}

static void handle_factory_reset() {
  if (!g_ap_mode && !check_auth()) return;
  s_web.send(200, "text/html", "<html><body style='font-family:sans-serif;background:#101418;color:#e8e8e8'>"
                               "<h2>All settings erased. Restarting into setup&hellip;</h2>"
                               "<p>Connect to the WiFi network <b>BambuMonitor-Setup</b> and open http://192.168.4.1</p></body></html>");
  delay(800);
  config_factory_reset();
}

// ---------------------------------------------------------------- web config
static String html_escape(const String &s) {
  String o;
  for (char c : s) {
    if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;"; else if (c == '&') o += "&amp;"; else o += c;
  }
  return o;
}

static bool check_auth();

static void handle_root() {
  if (!g_ap_mode && !check_auth()) return;
  String h = F("<!doctype html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<title>BambuMonitor setup</title><style>body{font-family:sans-serif;background:#101418;color:#e8e8e8;"
               "max-width:480px;margin:auto;padding:16px}input{width:100%;padding:8px;margin:4px 0 12px;box-sizing:border-box;"
               "background:#1c2228;color:#fff;border:1px solid #333;border-radius:6px}button{background:#00ae42;color:#fff;"
               "border:0;padding:12px;width:100%;border-radius:6px;font-size:16px}h2{color:#00ae42}small{color:#8a939b}</style>"
               "</head><body><h2>BambuMonitor setup</h2><small>Firmware v" FW_VERSION "</small><form method=post action=/save>");
  auto field = [&](const char *label, const char *name, const String &val, const char *type = "text", const char *hint = "") {
    h += "<label>"; h += label; h += "</label><input type="; h += type; h += " name="; h += name;
    h += " value=\""; h += html_escape(val); h += "\">";
    if (*hint) { h += "<small>"; h += hint; h += "</small><br><br>"; }
  };
  field("WiFi SSID", "ssid", g_cfg.wifi_ssid);
  field("WiFi password", "pass", "", "password", "Leave empty to keep the current password");
  field("Printer IP address", "ip", g_cfg.printer_ip, "text", "Printer screen: Settings &rarr; Network");
  field("LAN access code", "code", g_cfg.access_code, "text", "Printer screen: Settings &rarr; LAN only / Access code");
  field("Printer name", "name", g_cfg.printer_name);
  static const char *SEL = " style='width:100%;padding:8px;margin:4px 0 12px;background:#1c2228;color:#fff;border:1px solid #333;border-radius:6px'>";
  static const int16_t OFFS[] = {-720, -660, -600, -570, -540, -480, -420, -360, -300, -240, -210, -180, -120, -60, 0,
                                 60, 120, 180, 210, 240, 270, 300, 330, 345, 360, 390, 420, 480, 525, 540, 570, 600,
                                 630, 660, 720, 765, 780, 840};
  h += "<label>Time zone</label><select name=tzoff"; h += SEL;
  for (int16_t o : OFFS) {
    h += "<option value="; h += String(o); if (o == g_cfg.tz_offset_min) h += " selected"; h += ">"; h += tz_label(o); h += "</option>";
  }
  h += "</select><label>Daylight saving time</label><select name=tzdst"; h += SEL;
  const char *dst[] = {"None", "Europe (last Sun Mar - last Sun Oct)", "North America (2nd Sun Mar - 1st Sun Nov)"};
  for (int i = 0; i < 3; i++) {
    h += "<option value="; h += String(i); if (i == g_cfg.tz_dst) h += " selected"; h += ">"; h += dst[i]; h += "</option>";
  }
  h += "</select>";
  if (g_cfg.printer_serial.length()) { h += "<small>Printer serial (read from the printer): "; h += html_escape(g_cfg.printer_serial); h += "</small><br><br>"; }
  field("Update password", "otapass", "", "password", "For firmware updates (user: admin). Leave empty to keep the current one");
  h += "<label>Live camera</label><select name=cam style='width:100%;padding:8px;margin:4px 0 16px;background:#1c2228;"
       "color:#fff;border:1px solid #333;border-radius:6px'><option value=1";
  h += g_cfg.camera_enabled ? " selected" : "";
  h += ">On</option><option value=0";
  h += g_cfg.camera_enabled ? "" : " selected";
  h += ">Off</option></select>";
  const char *sel_style = " style='width:100%;padding:8px;margin:4px 0 16px;background:#1c2228;color:#fff;border:1px solid #333;border-radius:6px'>";
  h += "<label>Bed leveling (SD card prints)</label><select name=bedlvl"; h += sel_style;
  h += g_cfg.bed_leveling ? "<option value=1 selected>On</option><option value=0>Off</option>" : "<option value=1>On</option><option value=0 selected>Off</option>";
  h += "</select><label>Timelapse (SD card prints)</label><select name=tlapse"; h += sel_style;
  h += g_cfg.timelapse ? "<option value=1 selected>On</option><option value=0>Off</option>" : "<option value=1>On</option><option value=0 selected>Off</option>";
  h += "</select>";
  h += F("<button type=submit>Save &amp; restart</button></form><br><a href=/update style='color:#00ae42'>Firmware update &rarr;</a>"
         " &nbsp; <a href=/status style='color:#00ae42'>Printer status &rarr;</a>"
         "<br><br><form method=post action=/reset onsubmit=\"return confirm('Erase ALL settings (WiFi, printer, passwords) and restart into setup?')\">"
         "<button type=submit style='background:#c0392b'>Factory reset</button></form></body></html>");
  s_web.send(200, "text/html", h);
}

static void handle_save() {
  if (!g_ap_mode && !check_auth()) return;
  if (s_web.hasArg("ssid")) g_cfg.wifi_ssid = s_web.arg("ssid");
  if (s_web.arg("pass").length()) g_cfg.wifi_pass = s_web.arg("pass");
  if (s_web.hasArg("ip")) {
    String ip = s_web.arg("ip");
    ip.trim();
    if (ip != g_cfg.printer_ip) g_cfg.printer_serial = "";   // maybe another printer: read its serial again
    g_cfg.printer_ip = ip;
  }
  if (s_web.hasArg("serial")) g_cfg.printer_serial = s_web.arg("serial");   // still accepted, not shown
  if (s_web.hasArg("code")) g_cfg.access_code = s_web.arg("code");
  if (s_web.arg("name").length()) g_cfg.printer_name = s_web.arg("name");
  if (s_web.hasArg("tzoff")) g_cfg.tz_offset_min = constrain(s_web.arg("tzoff").toInt(), -720, 840);
  if (s_web.hasArg("tzdst")) g_cfg.tz_dst = constrain(s_web.arg("tzdst").toInt(), 0, 2);
  if (s_web.arg("otapass").length()) g_cfg.ota_pass = s_web.arg("otapass");
  if (s_web.hasArg("cam")) g_cfg.camera_enabled = s_web.arg("cam") == "1";
  if (s_web.hasArg("bedlvl")) g_cfg.bed_leveling = s_web.arg("bedlvl") == "1";
  if (s_web.hasArg("tlapse")) g_cfg.timelapse = s_web.arg("tlapse") == "1";
  g_cfg.wifi_ssid.trim(); g_cfg.printer_ip.trim(); g_cfg.printer_serial.trim(); g_cfg.access_code.trim();
  config_save();
  s_web.send(200, "text/html", "<html><body style='font-family:sans-serif;background:#101418;color:#e8e8e8'>"
                               "<h2>Saved. Restarting&hellip;</h2></body></html>");
  delay(800);
  ESP.restart();
}

// ---------------------------------------------------------------- web OTA
static bool s_upload_denied = false;

static bool check_auth() {
  if (g_cfg.ota_pass.isEmpty() || s_web.authenticate("admin", g_cfg.ota_pass.c_str())) return true;
  s_web.requestAuthentication(BASIC_AUTH, "BambuMonitor");
  return false;
}

static void handle_update_page() {
  if (!check_auth()) return;
  String h = F("<!doctype html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<title>BambuMonitor update</title><style>body{font-family:sans-serif;background:#101418;color:#e8e8e8;"
               "max-width:480px;margin:auto;padding:16px}h2{color:#00ae42}button{background:#00ae42;color:#fff;border:0;"
               "padding:12px;width:100%;border-radius:6px;font-size:16px}input{margin:16px 0}progress{width:100%;height:20px}"
               "small{color:#8a939b}</style></head><body><h2>Firmware update</h2>"
               "<p><small>Running: built " __DATE__ " " __TIME__ "</small></p>"
               "<p>Choose <b>firmware.bin</b> (in <code>.pio/build/jc8048w550/</code>).</p>"
               "<form id=f><input type=file id=file accept='.bin' required><button>Upload &amp; install</button></form>"
               "<progress id=p value=0 max=100 hidden></progress><p id=s></p>"
               "<script>f.onsubmit=e=>{e.preventDefault();const x=new XMLHttpRequest(),d=new FormData();"
               "d.append('firmware',file.files[0]);p.hidden=false;"
               "x.upload.onprogress=e=>{p.value=e.loaded*100/e.total;s.textContent=Math.round(p.value)+'%'};"
               "x.onload=()=>{s.textContent=x.status==200?'Installed. Restarting...':'Failed: '+x.responseText};"
               "x.onerror=()=>{s.textContent='Upload failed'};x.open('POST','/update');x.send(d)}</script>"
               "<p><a href=/ style='color:#00ae42'>&larr; Settings</a></p></body></html>");
  s_web.send(200, "text/html", h);
}

static void handle_update_upload() {
  HTTPUpload &up = s_web.upload();
  if (up.status == UPLOAD_FILE_START) {
    s_upload_denied = !g_cfg.ota_pass.isEmpty() && !s_web.authenticate("admin", g_cfg.ota_pass.c_str());
    if (s_upload_denied) return;
    ota_started("browser upload");
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) ota_finished(false, Update.errorString());
  } else if (s_upload_denied || Update.hasError()) {
    return;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) ota_finished(false, Update.errorString());
    else ota_progress(up.totalSize, s_web.clientContentLength());
  } else if (up.status == UPLOAD_FILE_END) {
    if (Update.end(true)) ota_finished(true);
    else ota_finished(false, Update.errorString());
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    ota_finished(false, "upload aborted");
  }
}

static void handle_update_done() {
  if (s_upload_denied) { s_web.requestAuthentication(BASIC_AUTH, "BambuMonitor"); return; }
  s_web.sendHeader("Connection", "close");
  if (Update.hasError() || !Update.isFinished()) {
    s_web.send(500, "text/plain", Update.errorString());
    return;
  }
  s_web.send(200, "text/plain", "OK");
  delay(800);
  ESP.restart();
}

// ---------------------------------------------------------------- screenshot
// GET /screenshot.bmp[?page=home|camera|control|filament|settings][&wait=ms]
// Returns what is on the display as a 16-bit (RGB565) BMP.
static void pump_ui(uint32_t ms) {   // keep LVGL rendering while this handler blocks the loop task
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    lvgl_lock();
    lv_timer_handler();
    lvgl_unlock();
    delay(10);
  }
}

static void handle_screenshot() {
  if (!check_auth()) return;
  if (s_web.hasArg("page")) {
    lvgl_lock();
    bool ok = ui_show_page_named(s_web.arg("page").c_str());
    lvgl_unlock();
    if (!ok) { s_web.send(400, "text/plain", "unknown page"); return; }
    pump_ui(s_web.hasArg("wait") ? constrain(s_web.arg("wait").toInt(), 0, 10000) : 800);
  } else {
    pump_ui(100);
  }
  const size_t N = LCD_W * LCD_H * 2;
  uint8_t *copy = (uint8_t *)heap_caps_malloc(N, MALLOC_CAP_SPIRAM);
  if (!copy) { s_web.send(500, "text/plain", "out of memory"); return; }
  lvgl_lock();
  const uint16_t *fb = board_front_buffer();
  if (fb) memcpy(copy, fb, N);
  lvgl_unlock();
  if (!fb) { free(copy); s_web.send(503, "text/plain", "no frame yet"); return; }

  uint8_t h[66] = {0};
  auto le32 = [&](int o, uint32_t v) { h[o] = v; h[o + 1] = v >> 8; h[o + 2] = v >> 16; h[o + 3] = v >> 24; };
  h[0] = 'B'; h[1] = 'M';
  le32(2, sizeof(h) + N);
  le32(10, sizeof(h));
  le32(14, 40);                         // BITMAPINFOHEADER
  le32(18, LCD_W);
  le32(22, (uint32_t)(-(int32_t)LCD_H)); // negative height = top-down rows
  h[26] = 1; h[28] = 16;
  le32(30, 3);                          // BI_BITFIELDS
  le32(34, N);
  le32(54, 0xF800); le32(58, 0x07E0); le32(62, 0x001F);   // RGB565 masks
  s_web.setContentLength(sizeof(h) + N);
  s_web.send(200, "image/bmp", "");
  s_web.sendContent((const char *)h, sizeof(h));
  for (size_t o = 0; o < N; o += 8192) s_web.sendContent((const char *)copy + o, min((size_t)8192, N - o));
  free(copy);
}

// ---------------------------------------------------------------- recent serial log
static void handle_log() {
  if (!check_auth()) return;
  s_web.send(200, "text/plain; charset=utf-8", g_logtee.snapshot());
}

// ---------------------------------------------------------------- status JSON
static void handle_status() {
  if (!check_auth()) return;
  PrinterState s;
  printer_snapshot(s);
  JsonDocument d;
  d["mqtt"] = s.mqtt_connected;
  d["state"] = s.gcode_state;
  d["stage"] = s.stage;
  d["percent"] = s.percent;
  d["remaining_min"] = s.remaining_min;
  d["layer"] = s.layer;
  d["total_layers"] = s.total_layers;
  d["job"] = s.job_name;
  d["nozzle"] = s.nozzle;
  d["nozzle_target"] = s.nozzle_target;
  d["bed"] = s.bed;
  d["bed_target"] = s.bed_target;
  d["fan_part"] = s.fan_part;
  d["fan_aux"] = s.fan_aux;
  d["fan_chamber"] = s.fan_chamber;
  d["speed_level"] = s.speed_level;
  d["light"] = s.light_on;
  d["wifi_signal"] = s.wifi_signal;
  d["tray_now"] = s.tray_now;
  d["tray_tar"] = s.tray_tar;
  d["ext_switch"] = s.ext_switch;
  d["ams_status"] = s.ams_status;
  d["print_error"] = s.print_error;
  d["hms_count"] = s.hms_count;
  d["camera_fps"] = camera_fps();
  d["camera_enabled"] = g_cfg.camera_enabled;
  d["bed_leveling"] = g_cfg.bed_leveling;
  d["timelapse"] = g_cfg.timelapse;
  d["sd_status"] = sd_status();
  d["sd_busy"] = sd_busy();
  d["heap_internal"] = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  d["heap_psram"] = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  d["heap_internal_min"] = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  if (s_cam_task) d["stack_free_cam"] = (uint32_t)uxTaskGetStackHighWaterMark(s_cam_task);
  if (s_mqtt_task) d["stack_free_mqtt"] = (uint32_t)uxTaskGetStackHighWaterMark(s_mqtt_task);
  auto tray_json = [](JsonObject o, const Tray &t) {
    o["present"] = t.present;
    o["type"] = t.type;
    o["sub"] = t.sub;
    char c[8];
    snprintf(c, sizeof(c), "%06X", (unsigned)t.color);
    o["color"] = c;
    o["remain"] = t.remain;
    o["tmin"] = t.tmin;
    o["tmax"] = t.tmax;
  };
  JsonArray ams = d["ams"].to<JsonArray>();
  for (int i = 0; i < MAX_AMS; i++) {
    if (!s.ams[i].present) continue;
    JsonObject u = ams.add<JsonObject>();
    u["id"] = i;
    u["humidity"] = s.ams[i].humidity;
    u["temp"] = s.ams[i].temp;
    JsonArray tr = u["trays"].to<JsonArray>();
    for (int k = 0; k < 4; k++) tray_json(tr.add<JsonObject>(), s.ams[i].trays[k]);
  }
  tray_json(d["external"].to<JsonObject>(), s.ext);
  String out;
  serializeJsonPretty(d, out);
  s_web.send(200, "application/json", out);
}

void web_begin(bool ap_mode) {
  g_ap_mode = ap_mode;
  if (ap_mode) s_dns.start(53, "*", WiFi.softAPIP());
  s_web.on("/", HTTP_GET, handle_root);
  s_web.on("/save", HTTP_POST, handle_save);
  s_web.on("/reset", HTTP_POST, handle_factory_reset);
  s_web.on("/update", HTTP_GET, handle_update_page);
  s_web.on("/status", HTTP_GET, handle_status);
  s_web.on("/log", HTTP_GET, handle_log);
  s_web.on("/screenshot.bmp", HTTP_GET, handle_screenshot);
  s_web.on("/update", HTTP_POST, handle_update_done, handle_update_upload);
  s_web.onNotFound([]() {
    if (g_ap_mode) { s_web.sendHeader("Location", "http://192.168.4.1/"); s_web.send(302); }
    else s_web.send(404, "text/plain", "not found");
  });
  s_web.begin();
}

void web_loop() {
  if (g_ap_mode) s_dns.processNextRequest();
  s_web.handleClient();
}
