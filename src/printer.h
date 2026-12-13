#pragma once
#include <Arduino.h>

#define MAX_AMS 4
#define MAX_HMS 8
#define TRAY_EXTERNAL 254
#define TRAY_NONE 255

struct Tray {
  bool present = false;
  String type, sub;
  uint32_t color = 0x808080;
  int remain = -1;           // %, -1 unknown
  int tmin = 0, tmax = 0;    // recommended nozzle temp
  int load_temp() const {
    if (tmin > 0 && tmax > 0) return (tmin + tmax) / 2;
    return tmax > 0 ? tmax : 220;
  }
};

struct AmsUnit {
  bool present = false;
  int humidity = -1;
  float temp = 0;
  Tray trays[4];
};

struct PrinterState {
  bool mqtt_connected = false;
  uint32_t version = 0;          // bumps on every change
  uint32_t last_report_ms = 0;

  String gcode_state = "OFFLINE"; // IDLE, PREPARE, RUNNING, PAUSE, FINISH, FAILED
  int percent = 0;
  int remaining_min = 0;
  int layer = 0, total_layers = 0;
  String job_name;
  String gcode_file;             // file the printer is running (path or name on its SD card)
  int stage = -1;

  float nozzle = 0, nozzle_target = 0, bed = 0, bed_target = 0, chamber = 0;
  int fan_part = 0, fan_aux = 0, fan_chamber = 0, fan_heatbreak = 0; // percent
  int speed_level = 2;
  bool light_on = false;
  String wifi_signal;

  int ams_count = 0;
  AmsUnit ams[MAX_AMS];
  Tray ext;
  int tray_now = TRAY_NONE, tray_tar = TRAY_NONE;
  int ams_status = 0;
  int print_error = 0;
  int ext_switch = -1;           // filament sensor in the extruder: 1 filament, 0 empty, -1 not reported

  // What is really loaded: the printer can keep reporting the external spool as tray_now after it was
  // unloaded, so for that one the extruder's filament sensor decides.
  int loaded_tray() const { return tray_now == TRAY_EXTERNAL && ext_switch == 0 ? TRAY_NONE : tray_now; }
  // 07FF-8007 / 07FF-C00A are a question, not a fault: "has the filament been extruded? Done / Retry".
  // The printer waits, nozzle hot, until it is answered.
  bool asks_extruded() const { return print_error == 0x07FF8007 || print_error == 0x07FFC00A; }

  int hms_count = 0;
  uint32_t hms_attr[MAX_HMS], hms_code[MAX_HMS];

  bool is_printing() const {
    return gcode_state == "RUNNING" || gcode_state == "PREPARE" || gcode_state == "PAUSE" || gcode_state == "SLICING";
  }
};

void printer_begin();
bool printer_mqtt_settled();                 // MQTT up (or given up for now) - camera waits for this
String printer_host();                       // current printer IP (follows SSDP discovery)
void printer_snapshot(PrinterState &out);   // thread-safe copy
uint32_t printer_version();

// commands (thread-safe, queued)
void printer_send_raw(const String &json);
void printer_pushall();
void printer_pause();
void printer_resume();
void printer_stop();
void printer_set_speed(int level);          // 1..4
void printer_gcode(const String &gcode);
void printer_light(bool on);
void printer_set_fan(int which, int pct);   // 1 part, 2 aux, 3 chamber
void printer_load_tray(int tray_id, int cur_temp, int tar_temp); // 0..15 AMS, 254 external
void printer_unload(int cur_temp);
void printer_ams_retry();
void printer_ams_done();                    // answer "has the filament been extruded?" with Done
// start a print from a file on the printer's SD card (.3mf: plate N; .gcode: plate ignored)
void printer_print_file(const String &path, int plate, bool bed_leveling, bool timelapse, bool use_ams);

const char *stage_text(int stg);
