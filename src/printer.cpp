// Bambu Lab LAN MQTT client (port 8883, TLS, user "bblp", password = LAN access code)
#include "printer.h"
#include "config.h"
#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <PubSubClient.h>
#include <NetworkUdp.h>
#include "ftps.h"
#include <esp_heap_caps.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>

static PrinterState s_state;
static SemaphoreHandle_t s_mutex;
static QueueHandle_t s_queue;      // String* to publish
static uint32_t s_seq = 1;

// PubSubClient busy-waits on available() for CONNACK / incoming bytes; yield there so the
// idle task (and the task watchdog) are not starved when the printer answers slowly.
class YieldingTlsClient : public NetworkClientSecure {
 public:
  int available() override {
    int a = NetworkClientSecure::available();
    if (a <= 0) vTaskDelay(1);
    return a;
  }
};
static YieldingTlsClient s_tls;
static PubSubClient s_mqtt(s_tls);
static volatile bool s_mqtt_up = false;
TaskHandle_t s_mqtt_task = nullptr;
static volatile uint32_t s_mqtt_first_try_ms = 0;
static String s_report_topic, s_request_topic;

static void ensure_init() {
  if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
  if (!s_queue) s_queue = xQueueCreate(16, sizeof(String *));
}

// ---------------------------------------------------------------- helpers
static int as_int(JsonVariantConst v, int def = 0) {
  if (v.is<int>()) return v.as<int>();
  if (v.is<float>()) return (int)v.as<float>();
  if (v.is<const char *>()) return atoi(v.as<const char *>());
  return def;
}
static float as_float(JsonVariantConst v, float def = 0) {
  if (v.is<float>() || v.is<int>()) return v.as<float>();
  if (v.is<const char *>()) return atof(v.as<const char *>());
  return def;
}
static int fan_pct(JsonVariantConst v) {
  // Bambu reports fan speed in 0..15 steps
  int g = as_int(v);
  int p = (int)lroundf(g * 100.0f / 15.0f / 10.0f) * 10;
  return constrain(p, 0, 100);
}
static uint32_t parse_color(const char *hex) {
  if (!hex || strlen(hex) < 6) return 0x808080;
  char b[7];
  memcpy(b, hex, 6);
  b[6] = 0;
  return strtoul(b, nullptr, 16);
}

static void parse_tray(JsonObjectConst t, Tray &tr) {
  if (t["tray_type"].is<const char *>()) {
    tr.type = t["tray_type"].as<const char *>();
    tr.present = tr.type.length() > 0;
  } else if (!t["remain"].is<int>() && t.size() <= 2) {
    // only {"id":..} -> empty slot
    tr = Tray();
    return;
  }
  if (t["tray_sub_brands"].is<const char *>()) tr.sub = t["tray_sub_brands"].as<const char *>();
  if (t["tray_color"].is<const char *>()) tr.color = parse_color(t["tray_color"]);
  if (!t["remain"].isNull()) tr.remain = as_int(t["remain"], -1);
  if (!t["nozzle_temp_min"].isNull()) tr.tmin = as_int(t["nozzle_temp_min"]);
  if (!t["nozzle_temp_max"].isNull()) tr.tmax = as_int(t["nozzle_temp_max"]);
}

static void merge_print(JsonObjectConst p, PrinterState &s) {
  if (p["gcode_state"].is<const char *>()) s.gcode_state = p["gcode_state"].as<const char *>();
  if (!p["mc_percent"].isNull()) s.percent = as_int(p["mc_percent"]);
  if (!p["mc_remaining_time"].isNull()) s.remaining_min = as_int(p["mc_remaining_time"]);
  if (!p["layer_num"].isNull()) s.layer = as_int(p["layer_num"]);
  if (!p["total_layer_num"].isNull()) s.total_layers = as_int(p["total_layer_num"]);
  if (p["gcode_file"].is<const char *>()) s.gcode_file = p["gcode_file"].as<const char *>();
  if (p["subtask_name"].is<const char *>()) s.job_name = p["subtask_name"].as<const char *>();
  else if (p["gcode_file"].is<const char *>() && s.job_name.isEmpty()) s.job_name = p["gcode_file"].as<const char *>();
  if (!p["stg_cur"].isNull()) s.stage = as_int(p["stg_cur"], -1);
  if (!p["nozzle_temper"].isNull()) s.nozzle = as_float(p["nozzle_temper"]);
  if (!p["nozzle_target_temper"].isNull()) s.nozzle_target = as_float(p["nozzle_target_temper"]);
  if (!p["bed_temper"].isNull()) s.bed = as_float(p["bed_temper"]);
  if (!p["bed_target_temper"].isNull()) s.bed_target = as_float(p["bed_target_temper"]);
  if (!p["chamber_temper"].isNull()) s.chamber = as_float(p["chamber_temper"]);
  if (!p["cooling_fan_speed"].isNull()) s.fan_part = fan_pct(p["cooling_fan_speed"]);
  if (!p["big_fan1_speed"].isNull()) s.fan_aux = fan_pct(p["big_fan1_speed"]);
  if (!p["big_fan2_speed"].isNull()) s.fan_chamber = fan_pct(p["big_fan2_speed"]);
  if (!p["heatbreak_fan_speed"].isNull()) s.fan_heatbreak = fan_pct(p["heatbreak_fan_speed"]);
  if (!p["spd_lvl"].isNull()) s.speed_level = as_int(p["spd_lvl"], 2);
  if (p["wifi_signal"].is<const char *>()) s.wifi_signal = p["wifi_signal"].as<const char *>();
  if (!p["print_error"].isNull()) s.print_error = as_int(p["print_error"]);
  if (!p["ams_status"].isNull()) s.ams_status = as_int(p["ams_status"]);
  if (!p["hw_switch_state"].isNull()) s.ext_switch = as_int(p["hw_switch_state"], -1);

  if (p["lights_report"].is<JsonArrayConst>()) {
    for (JsonObjectConst l : p["lights_report"].as<JsonArrayConst>()) {
      if (strcmp(l["node"] | "", "chamber_light") == 0) s.light_on = strcmp(l["mode"] | "", "on") == 0;
    }
  }

  if (p["hms"].is<JsonArrayConst>()) {
    s.hms_count = 0;
    for (JsonObjectConst h : p["hms"].as<JsonArrayConst>()) {
      if (s.hms_count >= MAX_HMS) break;
      s.hms_attr[s.hms_count] = h["attr"] | 0u;
      s.hms_code[s.hms_count] = h["code"] | 0u;
      s.hms_count++;
    }
  }

  if (p["vt_tray"].is<JsonObjectConst>()) parse_tray(p["vt_tray"].as<JsonObjectConst>(), s.ext);

  if (p["ams"].is<JsonObjectConst>()) {
    JsonObjectConst a = p["ams"];
    if (!a["tray_now"].isNull()) s.tray_now = as_int(a["tray_now"], TRAY_NONE);
    if (!a["tray_tar"].isNull()) s.tray_tar = as_int(a["tray_tar"], TRAY_NONE);
    if (a["ams_exist_bits"].is<const char *>()) {
      uint32_t bits = strtoul(a["ams_exist_bits"], nullptr, 16);
      s.ams_count = 0;
      for (int i = 0; i < MAX_AMS; i++) {
        s.ams[i].present = bits & (1u << i);
        if (s.ams[i].present) s.ams_count = i + 1;
      }
    }
    if (a["ams"].is<JsonArrayConst>()) {
      for (JsonObjectConst u : a["ams"].as<JsonArrayConst>()) {
        int id = as_int(u["id"], -1);
        if (id < 0 || id >= MAX_AMS) continue;
        AmsUnit &au = s.ams[id];
        au.present = true;
        if (id + 1 > s.ams_count) s.ams_count = id + 1;
        if (!u["humidity"].isNull()) au.humidity = as_int(u["humidity"], -1);
        if (!u["temp"].isNull()) au.temp = as_float(u["temp"]);
        if (u["tray"].is<JsonArrayConst>()) {
          for (JsonObjectConst t : u["tray"].as<JsonArrayConst>()) {
            int tid = as_int(t["id"], -1);
            if (tid >= 0 && tid < 4) parse_tray(t, au.trays[tid]);
          }
        }
      }
    }
  }
}

static void on_message(char *topic, byte *payload, unsigned int len) {
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) return;
  if (!doc["print"].is<JsonObjectConst>()) return;
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  merge_print(doc["print"].as<JsonObjectConst>(), s_state);
  s_state.last_report_ms = millis();
  s_state.version++;
  xSemaphoreGive(s_mutex);
}

static void set_connected(bool c) {
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_state.mqtt_connected != c) {
    s_state.mqtt_connected = c;
    s_mqtt_up = c;
    if (!c) s_state.gcode_state = "OFFLINE";
    s_state.version++;
  }
  xSemaphoreGive(s_mutex);
}

// ---------------------------------------------------------------- discovery
// Bambu printers broadcast SSDP NOTIFY packets on UDP 2021 with their IP
// (Location:) and serial (USN:). Follow the printer if DHCP moves it.
static String s_pending_ip;
static String s_host;            // current printer IP, guarded by s_mutex
static String s_serial;          // printer serial ("" until known), guarded by s_mutex
static String s_pending_serial;  // serial seen in an SSDP packet from our printer

String printer_host() {
  ensure_init();
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  String h = s_host;
  xSemaphoreGive(s_mutex);
  return h;
}

static String header_value(const String &pkt, const char *name) {
  int i = pkt.indexOf(name);
  if (i < 0) return "";
  i += strlen(name);
  int e = pkt.indexOf('\r', i);
  if (e < 0) e = pkt.indexOf('\n', i);
  String v = pkt.substring(i, e < 0 ? pkt.length() : e);
  v.trim();
  return v;
}

static void discovery_task(void *) {
  NetworkUDP udp;
  bool bound = false;
  char buf[1024];
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    if (!bound) bound = udp.begin(2021);
    int n = udp.parsePacket();
    if (n <= 0) { vTaskDelay(pdMS_TO_TICKS(200)); continue; }
    n = udp.read(buf, sizeof(buf) - 1);
    if (n <= 0) continue;
    buf[n] = 0;
    String pkt(buf);
    String usn = header_value(pkt, "USN:");
    String loc = header_value(pkt, "Location:");
    if (usn.isEmpty() || loc.isEmpty()) continue;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_serial.isEmpty()) {
      if (loc == s_host) s_pending_serial = usn;   // our printer announcing itself: learn its serial
    } else if (usn.equalsIgnoreCase(s_serial) && loc != s_host) {
      s_pending_ip = loc;
    }
    xSemaphoreGive(s_mutex);
  }
}

static void apply_pending_ip() {
  String ip;
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_pending_ip.length()) { ip = s_pending_ip; s_pending_ip = ""; s_host = ip; }
  xSemaphoreGive(s_mutex);
  if (ip.isEmpty()) return;
  IPAddress a;
  if (!a.fromString(ip)) return;
  Serial.printf("[disc] printer found at %s, updating\n", ip.c_str());
  if (s_mqtt.connected()) s_mqtt.disconnect();
  s_mqtt.setServer(a, 8883);
  g_cfg.printer_ip = ip;
  config_save();
}

static bool plausible_serial(const String &s) {
  if (s.length() < 8 || s.length() > 24) return false;
  for (size_t i = 0; i < s.length(); i++) if (!isalnum((unsigned char)s[i])) return false;
  return true;
}

static void set_serial(const String &sn, const char *how) {
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_serial = sn;
  s_pending_serial = "";
  xSemaphoreGive(s_mutex);
  s_report_topic = "device/" + sn + "/report";
  s_request_topic = "device/" + sn + "/request";
  Serial.printf("[mqtt] printer serial %s (%s)\n", sn.c_str(), how);
  if (g_cfg.printer_serial != sn) {
    g_cfg.printer_serial = sn;
    config_save();
  }
}

// The serial is needed for the MQTT topics. Learn it from the printer's SSDP announcement
// or, failing that, from its TLS certificate (Bambu printers use the serial as the CN).
static bool ensure_serial() {
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  bool have = s_serial.length() > 0;
  String pend = s_pending_serial;
  xSemaphoreGive(s_mutex);
  if (have) return true;
  if (plausible_serial(pend)) { set_serial(pend, "SSDP"); return true; }
  static uint32_t last_probe = 0;
  if (last_probe && millis() - last_probe < 15000) return false;
  last_probe = millis();
  String cn = Ftps::peer_cn(printer_host(), 8883);
  if (plausible_serial(cn)) { set_serial(cn, "certificate"); return true; }
  Serial.printf("[mqtt] waiting for the printer serial (certificate CN '%s')\n", cn.c_str());
  return false;
}

static void mqtt_task(void *) {
  uint32_t last_attempt = 0, last_pushall = 0;
  for (;;) {
    apply_pending_ip();
    if (WiFi.status() != WL_CONNECTED || !g_cfg.printer_ok() || !ensure_serial()) {
      set_connected(false);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!s_mqtt.connected()) {
      set_connected(false);
      if (millis() - last_attempt > 5000 || last_attempt == 0) {
        last_attempt = millis();
        if (!s_mqtt_first_try_ms) s_mqtt_first_try_ms = millis();
        String cid = "bambumon-" + String((uint32_t)ESP.getEfuseMac(), HEX);
        Serial.printf("[mqtt] connecting to %s, internal free %u\n", printer_host().c_str(),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        if (s_mqtt.connect(cid.c_str(), "bblp", g_cfg.access_code.c_str())) {
          Serial.println("[mqtt] connected");
          s_mqtt.subscribe(s_report_topic.c_str());
          set_connected(true);
          printer_pushall();
          last_pushall = millis();
        } else {
          Serial.printf("[mqtt] failed, rc=%d\n", s_mqtt.state());
        }
      }
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    s_mqtt.loop();
    String *msg;
    while (xQueueReceive(s_queue, &msg, 0) == pdTRUE) {
      bool ok = s_mqtt.publish(s_request_topic.c_str(), msg->c_str());
      Serial.printf("[mqtt] -> %s %s\n", ok ? "ok" : "FAIL", msg->c_str());
      delete msg;
    }
    // P1 series only sends deltas; refresh the full state every 10 minutes
    if (millis() - last_pushall > 600000) {
      last_pushall = millis();
      printer_pushall();
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ---------------------------------------------------------------- public
void printer_begin() {
  ensure_init();
  if (g_cfg.printer_serial.length()) set_serial(g_cfg.printer_serial, "saved");
  s_tls.setInsecure();   // printer uses a self-signed certificate
  s_host = g_cfg.printer_ip;
  IPAddress addr;
  addr.fromString(g_cfg.printer_ip);
  s_mqtt.setServer(addr, 8883);
  s_mqtt.setBufferSize(48 * 1024);
  s_mqtt.setKeepAlive(30);
  s_mqtt.setSocketTimeout(10);
  s_mqtt.setCallback(on_message);
  xTaskCreatePinnedToCore(mqtt_task, "mqtt", 8192, nullptr, 3, &s_mqtt_task, 0);
  xTaskCreatePinnedToCore(discovery_task, "disc", 4096, nullptr, 1, nullptr, 0);
}

void printer_snapshot(PrinterState &out) {
  ensure_init();
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  out = s_state;
  xSemaphoreGive(s_mutex);
}

uint32_t printer_version() { return s_state.version; }

bool printer_mqtt_settled() {
  // true once MQTT is up, or after it has been trying for 20 s (so the camera still works without MQTT)
  return s_mqtt_up || (s_mqtt_first_try_ms && millis() - s_mqtt_first_try_ms > 20000);
}

void printer_send_raw(const String &json) {
  ensure_init();
  String *m = new String(json);
  if (xQueueSend(s_queue, &m, 0) != pdTRUE) delete m;
}

static void send_doc(JsonDocument &doc) {
  String out;
  serializeJson(doc, out);
  printer_send_raw(out);
}

static JsonObject print_cmd(JsonDocument &doc, const char *cmd) {
  JsonObject p = doc["print"].to<JsonObject>();
  p["sequence_id"] = String(s_seq++);
  p["command"] = cmd;
  return p;
}

void printer_pushall() {
  JsonDocument d;
  JsonObject p = d["pushing"].to<JsonObject>();
  p["sequence_id"] = String(s_seq++);
  p["command"] = "pushall";
  p["version"] = 1;
  p["push_target"] = 1;
  send_doc(d);
}

void printer_pause()  { JsonDocument d; print_cmd(d, "pause"); send_doc(d); }
void printer_resume() { JsonDocument d; print_cmd(d, "resume"); send_doc(d); }
void printer_stop()   { JsonDocument d; print_cmd(d, "stop"); send_doc(d); }

void printer_set_speed(int level) {
  JsonDocument d;
  print_cmd(d, "print_speed")["param"] = String(constrain(level, 1, 4));
  send_doc(d);
}

void printer_gcode(const String &gcode) {
  JsonDocument d;
  JsonObject p = print_cmd(d, "gcode_line");
  p["param"] = gcode;
  p["user_id"] = "0";
  send_doc(d);
}

void printer_light(bool on) {
  JsonDocument d;
  JsonObject s = d["system"].to<JsonObject>();
  s["sequence_id"] = String(s_seq++);
  s["command"] = "ledctrl";
  s["led_node"] = "chamber_light";
  s["led_mode"] = on ? "on" : "off";
  s["led_on_time"] = 500;
  s["led_off_time"] = 500;
  s["loop_times"] = 0;
  s["interval_time"] = 0;
  send_doc(d);
  // optimistic update; the printer confirms via lights_report
  ensure_init();
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_state.light_on = on;
  s_state.version++;
  xSemaphoreGive(s_mutex);
}

void printer_set_fan(int which, int pct) {
  int v = constrain(pct, 0, 100) * 255 / 100;
  printer_gcode("M106 P" + String(which) + " S" + String(v) + "\n");
}

void printer_load_tray(int tray_id, int cur_temp, int tar_temp) {
  JsonDocument d;
  JsonObject p = print_cmd(d, "ams_change_filament");
  p["target"] = tray_id;
  p["curr_temp"] = cur_temp;
  p["tar_temp"] = tar_temp;
  send_doc(d);
}

void printer_unload(int cur_temp) { printer_load_tray(TRAY_NONE, cur_temp, cur_temp); }

void printer_print_file(const String &path, int plate, bool bed_leveling, bool timelapse, bool use_ams) {
  String rel = path.startsWith("/") ? path.substring(1) : path;
  String base = rel.substring(rel.lastIndexOf('/') + 1);
  JsonDocument d;
  if (rel.endsWith(".3mf")) {
    String name = base;
    if (name.endsWith(".gcode.3mf")) name.remove(name.length() - 10);
    else name.remove(name.length() - 4);
    JsonObject p = print_cmd(d, "project_file");
    p["param"] = "Metadata/plate_" + String(max(plate, 1)) + ".gcode";
    p["url"] = "file:///sdcard/" + rel;
    p["subtask_name"] = name;
    p["md5"] = "";
    p["profile_id"] = "0";
    p["project_id"] = "0";
    p["subtask_id"] = "0";
    p["task_id"] = "0";
    p["bed_type"] = "auto";
    p["timelapse"] = timelapse;
    p["bed_leveling"] = bed_leveling;
    p["flow_cali"] = false;
    p["vibration_cali"] = false;
    p["layer_inspect"] = false;
    p["use_ams"] = use_ams;
    if (use_ams) {
      // filament N -> AMS slot N (the slicer's own mapping is not available here)
      JsonArray m = p["ams_mapping"].to<JsonArray>();
      for (int i = 0; i < 4; i++) m.add(i);
    }
  } else {
    print_cmd(d, "gcode_file")["param"] = "/sdcard/" + rel;
  }
  send_doc(d);
}

void printer_ams_retry() {
  JsonDocument d;
  print_cmd(d, "ams_control")["param"] = "resume";
  send_doc(d);
}

void printer_ams_done() {
  JsonDocument d;
  print_cmd(d, "ams_control")["param"] = "done";
  send_doc(d);
}

const char *stage_text(int s) {
  switch (s) {
    case 0: return "Printing";
    case 1: return "Auto bed leveling";
    case 2: return "Heatbed preheating";
    case 3: return "Sweeping XY mech mode";
    case 4: return "Changing filament";
    case 5: return "M400 pause";
    case 6: return "Paused: filament runout";
    case 7: return "Heating hotend";
    case 8: return "Calibrating extrusion";
    case 9: return "Scanning bed surface";
    case 10: return "Inspecting first layer";
    case 11: return "Identifying build plate";
    case 12: return "Calibrating micro lidar";
    case 13: return "Homing toolhead";
    case 14: return "Cleaning nozzle tip";
    case 15: return "Checking extruder temp";
    case 16: return "Paused by user";
    case 17: return "Paused: front cover fell";
    case 18: return "Calibrating micro lidar";
    case 19: return "Calibrating extrusion flow";
    case 20: return "Paused: nozzle temp error";
    case 21: return "Paused: bed temp error";
    case 22: return "Unloading filament";
    case 23: return "Paused: skip step";
    case 24: return "Loading filament";
    case 25: return "Calibrating motor noise";
    case 26: return "Paused: AMS lost";
    case 27: return "Paused: heatbreak fan slow";
    case 28: return "Paused: chamber temp error";
    case 29: return "Cooling chamber";
    case 30: return "Paused by G-code";
    case 31: return "Motor noise showoff";
    case 32: return "Paused: nozzle filament covered";
    case 33: return "Paused: cutter error";
    case 34: return "Paused: first layer error";
    case 35: return "Paused: nozzle clog";
    default: return "";
  }
}
