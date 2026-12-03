// BambuMonitor UI - 800x480, LVGL 9
// Layout: top status bar (44) | content (376) | bottom nav (60)
#include "ui.h"
#include "board.h"
#include "config.h"
#include "printer.h"
#include "camera.h"
#include "gcode_view.h"
#include "version.h"
#include "sdcard.h"
#include <esp_heap_caps.h>
#include <lvgl.h>
#include <WiFi.h>
#include <time.h>

// ---------------------------------------------------------------- theme
#define C_BG      0x0E1115
#define C_CARD    0x1A1F25
#define C_CARD2   0x242B33
#define C_ACCENT  0x00AE42
#define C_TEXT    0xE8EAED
#define C_MUTED   0x8A939B
#define C_WARN    0xF5A623
#define C_ERR     0xE5484D
#define C_BLUE    0x3B82F6

#define TOP_H 44
#define NAV_H 60
#define CONTENT_H (LCD_H - TOP_H - NAV_H)

static lv_color_t col(uint32_t c) { return lv_color_hex(c); }

// ---------------------------------------------------------------- widgets
static lv_obj_t *mk_box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg = C_CARD, int radius = 12) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_set_style_bg_color(o, col(bg), 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(o, radius, 0);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  return o;
}

static lv_obj_t *mk_label(lv_obj_t *parent, const char *txt, const lv_font_t *font = &lv_font_montserrat_16,
                          uint32_t color = C_TEXT) {
  lv_obj_t *l = lv_label_create(parent);
  lv_label_set_text(l, txt);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, col(color), 0);
  return l;
}

static lv_obj_t *mk_btn(lv_obj_t *parent, const char *txt, int x, int y, int w, int h, lv_event_cb_t cb,
                        intptr_t user = 0, uint32_t bg = C_CARD2, const lv_font_t *font = &lv_font_montserrat_16) {
  lv_obj_t *b = lv_button_create(parent);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_bg_color(b, col(bg), 0);
  lv_obj_set_style_radius(b, 10, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)user);
  lv_obj_t *l = mk_label(b, txt, font);
  lv_obj_center(l);
  return b;
}

static void btn_set_text(lv_obj_t *btn, const char *txt) { lv_label_set_text(lv_obj_get_child(btn, 0), txt); }
static intptr_t ev_user(lv_event_t *e) { return (intptr_t)lv_event_get_user_data(e); }

static void toast(const char *msg, uint32_t color = C_CARD2) {
  lv_obj_t *t = mk_box(lv_layer_top(), 0, 0, LV_SIZE_CONTENT, LV_SIZE_CONTENT, color, 10);
  lv_obj_set_style_pad_all(t, 14, 0);
  lv_obj_set_style_border_color(t, col(C_MUTED), 0);
  lv_obj_set_style_border_width(t, 1, 0);
  mk_label(t, msg, &lv_font_montserrat_20);
  lv_obj_align(t, LV_ALIGN_BOTTOM_MID, 0, -NAV_H - 12);
  lv_obj_delete_delayed(t, 2600);
}

// confirmation dialog -------------------------------------------------
typedef void (*confirm_fn)(intptr_t);
static lv_obj_t *s_mbox = nullptr;
static confirm_fn s_confirm_fn = nullptr;
static intptr_t s_confirm_arg = 0;

static void mbox_cb(lv_event_t *e) {
  bool ok = ev_user(e) == 1;
  confirm_fn fn = s_confirm_fn;
  intptr_t arg = s_confirm_arg;
  if (s_mbox) { lv_msgbox_close(s_mbox); s_mbox = nullptr; }
  if (ok && fn) fn(arg);
}

static void confirm(const char *title, const char *text, confirm_fn fn, intptr_t arg, const char *ok_txt = "OK",
                    uint32_t ok_color = C_ACCENT) {
  if (s_mbox) lv_msgbox_close(s_mbox);
  s_confirm_fn = fn;
  s_confirm_arg = arg;
  s_mbox = lv_msgbox_create(nullptr);
  lv_obj_set_width(s_mbox, 460);
  lv_obj_set_style_bg_color(s_mbox, col(C_CARD), 0);
  lv_obj_set_style_text_font(s_mbox, &lv_font_montserrat_20, 0);
  lv_msgbox_add_title(s_mbox, title);
  lv_msgbox_add_text(s_mbox, text);
  lv_obj_t *c = lv_msgbox_add_footer_button(s_mbox, "Cancel");
  lv_obj_add_event_cb(c, mbox_cb, LV_EVENT_CLICKED, (void *)0);
  lv_obj_set_style_bg_color(c, col(C_CARD2), 0);
  lv_obj_t *o = lv_msgbox_add_footer_button(s_mbox, ok_txt);
  lv_obj_add_event_cb(o, mbox_cb, LV_EVENT_CLICKED, (void *)1);
  lv_obj_set_style_bg_color(o, col(ok_color), 0);
}

// ---------------------------------------------------------------- state
static PrinterState S;              // UI copy of the printer state
static uint32_t s_seen_version = 0xFFFFFFFF;

enum { PG_HOME, PG_CAMERA, PG_CONTROL, PG_FILAMENT, PG_FILES, PG_SETTINGS, NPAGES };
static lv_obj_t *s_pages[NPAGES];
static lv_obj_t *s_nav_btns[NPAGES];
static int s_page = 0;
static lv_obj_t *cam_full = nullptr;
static void update_camera_active() { camera_set_active(s_page == PG_CAMERA || cam_full != nullptr); }

// top bar
static lv_obj_t *l_name, *l_state_chip, *l_state, *l_clock, *l_wifi, *l_link;

// home
static lv_obj_t *pv_img, *pv_msg;
static lv_image_dsc_t s_pv_dsc[2];
static int s_pv_dsc_idx = 0;
static lv_obj_t *cam_img, *cam_msg, *l_job, *bar_prog, *l_pct, *l_layer, *l_eta, *l_stage;
static lv_obj_t *l_h_noz, *l_h_bed, *l_h_fan, *btn_h_light, *btn_pause, *btn_stop, *l_h_speed;
static lv_obj_t *cam_full_img = nullptr;
static lv_image_dsc_t s_cam_dsc[2];
static int s_cam_dsc_idx = 0;
static bool s_have_frame = false;

// control
static lv_obj_t *l_c_noz, *l_c_bed, *sl_fan[3], *l_fan[3], *sw_light, *bm_speed, *bm_step, *l_move_note;
static uint32_t s_fan_touch_ms[3] = {0, 0, 0};
static int s_pend_noz = -1, s_pend_bed = -1;
static lv_timer_t *t_noz = nullptr, *t_bed = nullptr;
static int s_step = 10;

// filament
static lv_obj_t *bm_units, *tray_tiles[4], *tray_sw[4], *tray_type[4], *tray_sub[4], *tray_rem[4], *tray_tag[4];
static lv_obj_t *l_f_status, *l_f_noz, *btn_load, *btn_unload, *btn_retry, *btn_done, *l_f_unit;
static int s_unit = 0;            // 0..3 AMS, 4 = external
static int s_sel = -1;            // selected tray index within unit
static int s_unit_map[5];         // button index -> unit
static int s_unit_btns = 0;
static char s_unit_btn_txt[6][12];
static const char *s_unit_map_txt[7];

// settings
static lv_obj_t *l_s_info, *l_s_hms, *sw_cam;

// ---------------------------------------------------------------- helpers
static String fmt_dur(int min) {
  if (min <= 0) return "--";
  char b[24];
  if (min >= 60) snprintf(b, sizeof(b), "%dh %02dm", min / 60, min % 60);
  else snprintf(b, sizeof(b), "%dm", min);
  return b;
}

static uint32_t state_color(const String &st) {
  if (st == "RUNNING") return C_ACCENT;
  if (st == "PREPARE" || st == "SLICING") return C_BLUE;
  if (st == "PAUSE") return C_WARN;
  if (st == "FAILED") return C_ERR;
  if (st == "FINISH") return C_ACCENT;
  if (st == "OFFLINE") return C_ERR;
  return C_MUTED;
}

static const char *state_text(const String &st) {
  if (st == "RUNNING") return "Printing";
  if (st == "PREPARE") return "Preparing";
  if (st == "SLICING") return "Slicing";
  if (st == "PAUSE") return "Paused";
  if (st == "FAILED") return "Failed";
  if (st == "FINISH") return "Finished";
  if (st == "IDLE") return "Idle";
  if (st == "OFFLINE") return "Offline";
  return st.c_str();
}

static bool guard_not_printing() {
  if (!S.mqtt_connected) { toast("Printer is not connected", C_ERR); return false; }
  if (S.is_printing()) { toast("Not available while printing", C_WARN); return false; }
  return true;
}

static bool guard_connected() {
  if (!S.mqtt_connected) { toast("Printer is not connected", C_ERR); return false; }
  return true;
}

// ---------------------------------------------------------------- navigation
static void update_settings();
static void files_shown();
static void fl_update_detail();
static void show_page(int i) {
  s_page = i;
  update_camera_active();
  if (i == PG_SETTINGS) update_settings();   // fill it now, not on the next 1 s tick
  if (i == PG_FILES) { files_shown(); fl_update_detail(); }
  for (int k = 0; k < NPAGES; k++) {
    if (k == i) lv_obj_remove_flag(s_pages[k], LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_pages[k], LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_color(lv_obj_get_child(s_nav_btns[k], 0), col(k == i ? C_ACCENT : C_MUTED), 0);
    lv_obj_set_style_bg_color(s_nav_btns[k], col(k == i ? C_CARD2 : C_CARD), 0);
  }
}
static void nav_cb(lv_event_t *e) { show_page((int)ev_user(e)); }

bool ui_show_page_named(const char *name) {
  static const char *names[NPAGES] = {"home", "camera", "control", "filament", "files", "settings"};
  for (int i = 0; i < NPAGES; i++) {
    if (strcasecmp(name, names[i]) == 0) {
      if (cam_full) { lv_obj_delete(cam_full); cam_full = nullptr; cam_full_img = nullptr; }
      show_page(i);
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------- top bar
static void build_topbar(lv_obj_t *scr) {
  lv_obj_t *bar = mk_box(scr, 0, 0, LCD_W, TOP_H, C_CARD, 0);
  l_name = mk_label(bar, g_cfg.printer_name.c_str(), &lv_font_montserrat_20);
  lv_obj_align(l_name, LV_ALIGN_LEFT_MID, 14, 0);

  l_state_chip = mk_box(bar, 0, 0, LV_SIZE_CONTENT, 28, C_MUTED, 14);
  lv_obj_set_style_pad_hor(l_state_chip, 12, 0);
  l_state = mk_label(l_state_chip, "Offline", &lv_font_montserrat_16, 0xFFFFFF);
  lv_obj_center(l_state);
  lv_obj_align_to(l_state_chip, l_name, LV_ALIGN_OUT_RIGHT_MID, 14, 0);

  l_clock = mk_label(bar, "--:--", &lv_font_montserrat_20);
  lv_obj_align(l_clock, LV_ALIGN_RIGHT_MID, -14, 0);
  l_wifi = mk_label(bar, LV_SYMBOL_WIFI, &lv_font_montserrat_16, C_MUTED);
  lv_obj_align(l_wifi, LV_ALIGN_RIGHT_MID, -90, 0);
  l_link = mk_label(bar, LV_SYMBOL_REFRESH " MQTT", &lv_font_montserrat_14, C_MUTED);
  lv_obj_align(l_link, LV_ALIGN_RIGHT_MID, -190, 0);
}

static void build_nav(lv_obj_t *scr) {
  lv_obj_t *bar = mk_box(scr, 0, LCD_H - NAV_H, LCD_W, NAV_H, C_CARD, 0);
  const char *names[NPAGES] = {LV_SYMBOL_HOME " Home", LV_SYMBOL_VIDEO " Camera", LV_SYMBOL_SETTINGS " Control",
                               LV_SYMBOL_SHUFFLE " Filament", LV_SYMBOL_SD_CARD " Files", LV_SYMBOL_LIST " Settings"};
  int w = LCD_W / NPAGES;
  for (int i = 0; i < NPAGES; i++) {
    s_nav_btns[i] = mk_btn(bar, names[i], i * w + 3, 4, w - 6, NAV_H - 8, nav_cb, i, C_CARD, &lv_font_montserrat_16);
  }
}

// ---------------------------------------------------------------- home
static void cam_full_close(lv_event_t *) {
  if (cam_full) { lv_obj_delete(cam_full); cam_full = nullptr; cam_full_img = nullptr; }
  update_camera_active();
}

static void cam_open_full(lv_event_t *) {
  if (!s_have_frame || cam_full) return;
  cam_full = mk_box(lv_layer_top(), 0, 0, LCD_W, LCD_H, 0x000000, 0);
  lv_obj_add_flag(cam_full, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(cam_full, cam_full_close, LV_EVENT_CLICKED, nullptr);
  cam_full_img = lv_image_create(cam_full);
  lv_image_set_src(cam_full_img, &s_cam_dsc[s_cam_dsc_idx]);
  lv_obj_center(cam_full_img);
  const lv_image_dsc_t &d = s_cam_dsc[s_cam_dsc_idx];
  // scale to fit 800x480
  uint32_t sx = LCD_W * 256 / d.header.w, sy = LCD_H * 256 / d.header.h;
  lv_image_set_scale(cam_full_img, min(sx, sy));
  lv_obj_t *hint = mk_label(cam_full, "Tap to close", &lv_font_montserrat_14, C_MUTED);
  lv_obj_align(hint, LV_ALIGN_BOTTOM_RIGHT, -10, -6);
}

static void build_camera(lv_obj_t *page) {
  // 640x360 stream centred in the 800x376 content area; tap for full screen
  lv_obj_t *cam = mk_box(page, (LCD_W - 640) / 2, 8, 640, 360, 0x000000, 0);
  lv_obj_add_flag(cam, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(cam, cam_open_full, LV_EVENT_CLICKED, nullptr);
  cam_img = lv_image_create(cam);
  lv_obj_center(cam_img);
  lv_obj_add_flag(cam_img, LV_OBJ_FLAG_EVENT_BUBBLE);
  cam_msg = mk_label(cam, LV_SYMBOL_IMAGE "  Waiting for camera...", &lv_font_montserrat_20, C_MUTED);
  lv_obj_align(cam_msg, LV_ALIGN_CENTER, 0, 0);
}

static void home_light_cb(lv_event_t *) {
  if (guard_connected()) printer_light(!S.light_on);
}

static void do_pause(intptr_t) { printer_pause(); toast("Pausing..."); }
static void do_resume(intptr_t) { printer_resume(); toast("Resuming..."); }
static void do_stop(intptr_t) { printer_stop(); toast("Stopping print", C_ERR); }

static void pause_cb(lv_event_t *) {
  if (!guard_connected()) return;
  if (S.gcode_state == "PAUSE") confirm("Resume print", "Resume the current print?", do_resume, 0, "Resume");
  else if (S.gcode_state == "RUNNING" || S.gcode_state == "PREPARE")
    confirm("Pause print", "Pause the current print?", do_pause, 0, "Pause", C_WARN);
  else toast("No active print");
}

static void stop_cb(lv_event_t *) {
  if (!guard_connected()) return;
  if (!S.is_printing()) { toast("No active print"); return; }
  confirm("Stop print", "Stop the current print?\nThis cannot be undone.", do_stop, 0, "Stop", C_ERR);
}

static lv_obj_t *mk_stat(lv_obj_t *parent, int y, const char *title, lv_obj_t **value) {
  lv_obj_t *b = mk_box(parent, 0, y, 140, 62, C_CARD);
  lv_obj_t *t = mk_label(b, title, &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(t, 10, 6);
  *value = mk_label(b, "--", &lv_font_montserrat_20);
  lv_obj_set_pos(*value, 10, 28);
  return b;
}

static void build_home(lv_obj_t *page) {
  // G-code preview area 640x360 (square corners: clip_corner would force a full redraw per frame)
  lv_obj_t *cam = mk_box(page, 6, 8, PV_W, PV_H, 0x0E1115, 0);
  pv_img = lv_image_create(cam);
  lv_obj_center(pv_img);
  lv_obj_add_flag(pv_img, LV_OBJ_FLAG_HIDDEN);
  pv_msg = mk_label(cam, LV_SYMBOL_IMAGE "  Waiting for a print", &lv_font_montserrat_20, C_MUTED);
  lv_obj_set_width(pv_msg, 600);
  lv_obj_set_style_text_align(pv_msg, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(pv_msg, LV_ALIGN_CENTER, 0, -40);

  // overlay progress panel at bottom of the camera
  lv_obj_t *ov = mk_box(cam, 0, 360 - 78, 640, 78, 0x000000, 0);
  lv_obj_set_style_bg_opa(ov, LV_OPA_70, 0);
  lv_obj_add_flag(ov, LV_OBJ_FLAG_EVENT_BUBBLE);
  l_job = mk_label(ov, "No active print", &lv_font_montserrat_16);
  lv_label_set_long_mode(l_job, LV_LABEL_LONG_DOT);
  lv_obj_set_width(l_job, 420);
  lv_obj_set_pos(l_job, 12, 6);
  l_stage = mk_label(ov, "", &lv_font_montserrat_14, C_MUTED);
  lv_obj_set_pos(l_stage, 440, 8);
  lv_obj_set_width(l_stage, 190);
  lv_obj_set_style_text_align(l_stage, LV_TEXT_ALIGN_RIGHT, 0);
  lv_label_set_long_mode(l_stage, LV_LABEL_LONG_DOT);
  bar_prog = lv_bar_create(ov);
  lv_obj_set_size(bar_prog, 540, 12);
  lv_obj_set_pos(bar_prog, 12, 32);
  lv_obj_set_style_bg_color(bar_prog, col(0x333A42), 0);
  lv_obj_set_style_bg_color(bar_prog, col(C_ACCENT), LV_PART_INDICATOR);
  lv_bar_set_range(bar_prog, 0, 100);
  l_pct = mk_label(ov, "0%", &lv_font_montserrat_24);
  lv_obj_set_pos(l_pct, 564, 24);
  l_layer = mk_label(ov, "Layer --", &lv_font_montserrat_14, C_MUTED);
  lv_obj_set_pos(l_layer, 12, 52);
  l_eta = mk_label(ov, "", &lv_font_montserrat_14, C_MUTED);
  lv_obj_set_pos(l_eta, 200, 52);

  // right column
  lv_obj_t *col_r = mk_box(page, 654, 8, 140, 360, C_BG, 0);
  mk_stat(col_r, 0, "NOZZLE", &l_h_noz);
  mk_stat(col_r, 68, "BED", &l_h_bed);
  mk_stat(col_r, 136, "PART FAN / SPEED", &l_h_fan);
  l_h_speed = l_h_fan;
  btn_h_light = mk_btn(col_r, LV_SYMBOL_CHARGE " Light", 0, 204, 140, 46, home_light_cb);
  btn_pause = mk_btn(col_r, LV_SYMBOL_PAUSE " Pause", 0, 256, 140, 48, pause_cb, 0, C_WARN);
  btn_stop = mk_btn(col_r, LV_SYMBOL_STOP " Stop", 0, 310, 140, 48, stop_cb, 0, C_ERR);
}

static const char *speed_name(int lvl) {
  switch (lvl) { case 1: return "Silent"; case 2: return "Standard"; case 3: return "Sport"; case 4: return "Ludicrous"; }
  return "?";
}

static void update_home() {
  char b[64];
  bool active = S.is_printing() || S.gcode_state == "FINISH" || S.gcode_state == "FAILED";
  lv_label_set_text(l_job, active && S.job_name.length() ? S.job_name.c_str() : (S.mqtt_connected ? "No active print" : "Printer offline"));
  lv_bar_set_value(bar_prog, active ? S.percent : 0, LV_ANIM_ON);
  snprintf(b, sizeof(b), "%d%%", active ? S.percent : 0);
  lv_label_set_text(l_pct, b);
  if (active && S.total_layers > 0) snprintf(b, sizeof(b), "Layer %d / %d", S.layer, S.total_layers);
  else snprintf(b, sizeof(b), "Layer --");
  lv_label_set_text(l_layer, b);
  if (S.is_printing() && S.remaining_min > 0) {
    time_t now = time(nullptr) + S.remaining_min * 60;
    struct tm tm;
    localtime_r(&now, &tm);
    snprintf(b, sizeof(b), "Remaining %s   " LV_SYMBOL_BELL " %02d:%02d", fmt_dur(S.remaining_min).c_str(), tm.tm_hour, tm.tm_min);
  } else b[0] = 0;
  lv_label_set_text(l_eta, b);
  lv_label_set_text(l_stage, S.is_printing() ? stage_text(S.stage) : "");

  snprintf(b, sizeof(b), "%.0f / %.0f", S.nozzle, S.nozzle_target);
  lv_label_set_text(l_h_noz, b);
  lv_obj_set_style_text_color(l_h_noz, col(S.nozzle_target > 0 ? C_WARN : C_TEXT), 0);
  snprintf(b, sizeof(b), "%.0f / %.0f", S.bed, S.bed_target);
  lv_label_set_text(l_h_bed, b);
  lv_obj_set_style_text_color(l_h_bed, col(S.bed_target > 0 ? C_WARN : C_TEXT), 0);
  snprintf(b, sizeof(b), "%d%%  %s", S.fan_part, speed_name(S.speed_level));
  lv_label_set_text(l_h_speed, b);
  lv_obj_set_style_text_font(l_h_speed, &lv_font_montserrat_16, 0);

  lv_obj_set_style_bg_color(btn_h_light, col(S.light_on ? 0x8A6D00 : C_CARD2), 0);
  btn_set_text(btn_h_light, S.light_on ? LV_SYMBOL_CHARGE " Light on" : LV_SYMBOL_CHARGE " Light off");
  btn_set_text(btn_pause, S.gcode_state == "PAUSE" ? LV_SYMBOL_PLAY " Resume" : LV_SYMBOL_PAUSE " Pause");
  lv_obj_set_style_bg_color(btn_pause, col(S.gcode_state == "PAUSE" ? C_ACCENT : C_WARN), 0);
  if (S.is_printing()) {
    lv_obj_remove_state(btn_pause, LV_STATE_DISABLED);
    lv_obj_remove_state(btn_stop, LV_STATE_DISABLED);
  } else {
    lv_obj_add_state(btn_pause, LV_STATE_DISABLED);
    lv_obj_add_state(btn_stop, LV_STATE_DISABLED);
  }
}

// ---------------------------------------------------------------- control
// After a load is confirmed with Done the printer goes back to the load temperature and stays there.
// Switch the nozzle off once the load has really ended. Anything that needs heat cancels this.
static uint32_t s_cool_start = 0, s_cool_ok = 0, s_cool_sent = 0;   // s_cool_start 0 = not armed
static void cool_cancel() { s_cool_start = 0; }
static void cool_arm() {
  s_cool_start = millis() | 1;
  s_cool_ok = s_cool_sent = 0;
}
static void cool_tick() {
  if (!s_cool_start) return;
  uint32_t now = millis();
  if (!S.mqtt_connected || S.is_printing() || now - s_cool_start > 120000) { cool_cancel(); return; }
  bool changing = S.asks_extruded() || ((S.ams_status >> 8) & 0xFF) == 1 || S.stage == 4 || S.stage == 22 || S.stage == 24;
  if (changing) { s_cool_ok = 0; return; }
  if (!s_cool_ok) s_cool_ok = now | 1;
  if (now - s_cool_ok < 4000) return;   // settled for 4 s
  if (S.nozzle_target > 0) {
    if (!s_cool_sent || now - s_cool_sent > 5000) {
      printer_gcode("M104 S0\n");
      s_cool_sent = now | 1;
    }
  } else if (now - s_cool_ok > 20000) {
    cool_cancel();   // stayed off
  }
}

static void send_noz_cb(lv_timer_t *) {
  t_noz = nullptr;
  if (s_pend_noz >= 0) printer_gcode("M104 S" + String(s_pend_noz) + "\n");
}
static void send_bed_cb(lv_timer_t *) {
  t_bed = nullptr;
  if (s_pend_bed >= 0) printer_gcode("M140 S" + String(s_pend_bed) + "\n");
}

static void set_noz_target(int v) {
  cool_cancel();   // the user decides
  s_pend_noz = constrain(v, 0, 300);
  if (t_noz) lv_timer_reset(t_noz);
  else { t_noz = lv_timer_create(send_noz_cb, 900, nullptr); lv_timer_set_repeat_count(t_noz, 1); }
}
static void set_bed_target(int v) {
  s_pend_bed = constrain(v, 0, 110);
  if (t_bed) lv_timer_reset(t_bed);
  else { t_bed = lv_timer_create(send_bed_cb, 900, nullptr); lv_timer_set_repeat_count(t_bed, 1); }
}

static int cur_noz_target() { return t_noz ? s_pend_noz : (int)S.nozzle_target; }
static int cur_bed_target() { return t_bed ? s_pend_bed : (int)S.bed_target; }

static void noz_cb(lv_event_t *e) {
  if (!guard_connected()) return;
  int d = (int)ev_user(e);
  if (d == 0) set_noz_target(0);
  else {
    int base = cur_noz_target();
    if (base < 150 && d > 0) base = 150;   // first tap jumps into a sensible range
    set_noz_target(base + d);
  }
}
static void bed_cb(lv_event_t *e) {
  if (!guard_connected()) return;
  int d = (int)ev_user(e);
  if (d == 0) set_bed_target(0);
  else {
    int base = cur_bed_target();
    if (base < 35 && d > 0) base = 35;
    set_bed_target(base + d);
  }
}

static void preset_cb(lv_event_t *e) {
  if (!guard_connected()) return;
  static const int presets[4][2] = {{220, 55}, {250, 70}, {260, 100}, {0, 0}};
  int i = (int)ev_user(e);
  set_noz_target(presets[i][0]);
  set_bed_target(presets[i][1]);
}

static void fan_cb(lv_event_t *e) {
  int i = (int)ev_user(e);
  lv_obj_t *sl = (lv_obj_t *)lv_event_get_target(e);
  int v = lv_slider_get_value(sl);
  char b[16];
  snprintf(b, sizeof(b), "%d%%", v);
  lv_label_set_text(l_fan[i], b);
  s_fan_touch_ms[i] = millis();
  if (lv_event_get_code(e) == LV_EVENT_RELEASED && guard_connected()) printer_set_fan(i + 1, v);
}

static void light_sw_cb(lv_event_t *e) {
  if (!guard_connected()) return;
  printer_light(lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED));
}

static void speed_cb(lv_event_t *e) {
  if (!guard_connected()) return;
  uint32_t i = lv_buttonmatrix_get_selected_button(bm_speed);
  if (i < 4) {
    printer_set_speed(i + 1);
    char b[48];
    snprintf(b, sizeof(b), "Speed: %s", speed_name(i + 1));
    toast(b);
  }
}

static void step_cb(lv_event_t *) {
  static const int steps[3] = {1, 10, 50};
  uint32_t i = lv_buttonmatrix_get_selected_button(bm_step);
  if (i < 3) s_step = steps[i];
}

enum { J_XM, J_XP, J_YM, J_YP, J_ZM, J_ZP, J_HOME, J_EXT, J_RET };
static void jog_cb(lv_event_t *e) {
  if (!guard_not_printing()) return;
  int j = (int)ev_user(e);
  String g;
  int st = s_step;
  switch (j) {
    case J_XM: g = "G91\nG1 X-" + String(st) + " F3000\nG90\n"; break;
    case J_XP: g = "G91\nG1 X" + String(st) + " F3000\nG90\n"; break;
    case J_YM: g = "G91\nG1 Y-" + String(st) + " F3000\nG90\n"; break;
    case J_YP: g = "G91\nG1 Y" + String(st) + " F3000\nG90\n"; break;
    case J_ZM: g = "G91\nG1 Z-" + String(min(st, 10)) + " F600\nG90\n"; break;
    case J_ZP: g = "G91\nG1 Z" + String(min(st, 10)) + " F600\nG90\n"; break;
    case J_HOME: g = "G28\n"; toast("Homing all axes"); break;
    case J_EXT:
    case J_RET:
      if (S.nozzle < 170) { toast("Heat the nozzle to 170+ first", C_WARN); return; }
      g = String("M83\nG1 E") + (j == J_EXT ? "10" : "-10") + " F300\n";
      break;
  }
  printer_gcode(g);
}

static void build_control(lv_obj_t *page) {
  // temperature card
  lv_obj_t *tc = mk_box(page, 6, 8, 384, 196);
  mk_label(tc, "TEMPERATURE", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(lv_obj_get_child(tc, 0), 12, 8);

  lv_obj_t *t = mk_label(tc, "Nozzle", &lv_font_montserrat_16, C_MUTED);
  lv_obj_set_pos(t, 12, 34);
  l_c_noz = mk_label(tc, "--", &lv_font_montserrat_24);
  lv_obj_set_pos(l_c_noz, 12, 54);
  mk_btn(tc, "-5", 170, 36, 62, 46, noz_cb, -5);
  mk_btn(tc, "+5", 238, 36, 62, 46, noz_cb, 5);
  mk_btn(tc, "Off", 306, 36, 66, 46, noz_cb, 0);

  t = mk_label(tc, "Bed", &lv_font_montserrat_16, C_MUTED);
  lv_obj_set_pos(t, 12, 90);
  l_c_bed = mk_label(tc, "--", &lv_font_montserrat_24);
  lv_obj_set_pos(l_c_bed, 12, 110);
  mk_btn(tc, "-5", 170, 92, 62, 46, bed_cb, -5);
  mk_btn(tc, "+5", 238, 92, 62, 46, bed_cb, 5);
  mk_btn(tc, "Off", 306, 92, 66, 46, bed_cb, 0);

  const char *pn[4] = {"PLA", "PETG", "ABS", "Cool"};
  for (int i = 0; i < 4; i++) mk_btn(tc, pn[i], 12 + i * 92, 146, 84, 40, preset_cb, i, i == 3 ? C_BLUE : C_CARD2);

  // fans + light + speed card
  lv_obj_t *fc = mk_box(page, 6, 212, 384, 158);
  const char *fn[3] = {"Part", "Aux", "Chamber"};
  for (int i = 0; i < 3; i++) {
    int y = 10 + i * 34;
    lv_obj_t *l = mk_label(fc, fn[i], &lv_font_montserrat_16, C_MUTED);
    lv_obj_set_pos(l, 12, y + 4);
    sl_fan[i] = lv_slider_create(fc);
    lv_obj_set_size(sl_fan[i], 210, 14);
    lv_obj_set_pos(sl_fan[i], 96, y + 8);
    lv_slider_set_range(sl_fan[i], 0, 100);
    lv_obj_set_style_bg_color(sl_fan[i], col(C_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl_fan[i], col(C_ACCENT), LV_PART_KNOB);
    lv_obj_set_ext_click_area(sl_fan[i], 12);
    lv_obj_add_event_cb(sl_fan[i], fan_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
    lv_obj_add_event_cb(sl_fan[i], fan_cb, LV_EVENT_RELEASED, (void *)(intptr_t)i);
    l_fan[i] = mk_label(fc, "0%", &lv_font_montserrat_16);
    lv_obj_set_pos(l_fan[i], 322, y + 4);
  }
  lv_obj_t *ll = mk_label(fc, "Light", &lv_font_montserrat_16, C_MUTED);
  lv_obj_set_pos(ll, 12, 118);
  sw_light = lv_switch_create(fc);
  lv_obj_set_pos(sw_light, 70, 112);
  lv_obj_set_style_bg_color(sw_light, col(C_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw_light, light_sw_cb, LV_EVENT_VALUE_CHANGED, nullptr);

  static const char *speed_map[] = {"Silent", "Std", "Sport", "Ludi", ""};
  bm_speed = lv_buttonmatrix_create(fc);
  lv_buttonmatrix_set_map(bm_speed, speed_map);
  lv_buttonmatrix_set_button_ctrl_all(bm_speed, LV_BUTTONMATRIX_CTRL_CHECKABLE);
  lv_buttonmatrix_set_one_checked(bm_speed, true);
  lv_obj_set_size(bm_speed, 250, 44);
  lv_obj_set_pos(bm_speed, 128, 106);
  lv_obj_set_style_pad_all(bm_speed, 2, 0);
  lv_obj_set_style_text_font(bm_speed, &lv_font_montserrat_14, 0);
  lv_obj_set_style_bg_color(bm_speed, col(C_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
  lv_obj_add_event_cb(bm_speed, speed_cb, LV_EVENT_VALUE_CHANGED, nullptr);

  // motion card
  lv_obj_t *mc = mk_box(page, 398, 8, 396, 362);
  lv_obj_t *mt = mk_label(mc, "MOVE", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(mt, 12, 8);
  l_move_note = mk_label(mc, "", &lv_font_montserrat_12, C_WARN);
  lv_obj_set_pos(l_move_note, 70, 8);

  static const char *step_map[] = {"1 mm", "10 mm", "50 mm", ""};
  bm_step = lv_buttonmatrix_create(mc);
  lv_buttonmatrix_set_map(bm_step, step_map);
  lv_buttonmatrix_set_button_ctrl_all(bm_step, LV_BUTTONMATRIX_CTRL_CHECKABLE);
  lv_buttonmatrix_set_one_checked(bm_step, true);
  lv_buttonmatrix_set_button_ctrl(bm_step, 1, LV_BUTTONMATRIX_CTRL_CHECKED);
  lv_obj_set_size(bm_step, 372, 46);
  lv_obj_set_pos(bm_step, 12, 30);
  lv_obj_set_style_pad_all(bm_step, 2, 0);
  lv_obj_set_style_bg_color(bm_step, col(C_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
  lv_obj_add_event_cb(bm_step, step_cb, LV_EVENT_VALUE_CHANGED, nullptr);

  // XY pad
  int px = 12, py = 88, s = 70, g = 6;
  mk_btn(mc, "Y+", px + s + g, py, s, s, jog_cb, J_YP);
  mk_btn(mc, "X-", px, py + s + g, s, s, jog_cb, J_XM);
  mk_btn(mc, LV_SYMBOL_HOME, px + s + g, py + s + g, s, s, jog_cb, J_HOME, C_BLUE);
  mk_btn(mc, "X+", px + 2 * (s + g), py + s + g, s, s, jog_cb, J_XP);
  mk_btn(mc, "Y-", px + s + g, py + 2 * (s + g), s, s, jog_cb, J_YM);
  // Z
  int zx = 250;
  mk_label(mc, "Bed", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(lv_obj_get_child(mc, lv_obj_get_child_count(mc) - 1), zx + 4, py - 16);
  mk_btn(mc, LV_SYMBOL_UP " Z-", zx, py, 62, s, jog_cb, J_ZM);
  mk_btn(mc, LV_SYMBOL_DOWN " Z+", zx, py + 2 * (s + g), 62, s, jog_cb, J_ZP);
  // extruder
  mk_label(mc, "Extruder", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(lv_obj_get_child(mc, lv_obj_get_child_count(mc) - 1), 318, py - 16);
  mk_btn(mc, LV_SYMBOL_DOWN, 322, py, 62, s, jog_cb, J_EXT);
  mk_btn(mc, LV_SYMBOL_UP, 322, py + 2 * (s + g), 62, s, jog_cb, J_RET);
  lv_obj_t *en = mk_label(mc, "Z/E moves are capped at 10 mm.\nExtrude/retract needs nozzle >= 170.", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(en, 12, 322);
}

static void update_control() {
  char b[48];
  snprintf(b, sizeof(b), "%.0f / %d", S.nozzle, cur_noz_target());
  lv_label_set_text(l_c_noz, b);
  snprintf(b, sizeof(b), "%.0f / %d", S.bed, cur_bed_target());
  lv_label_set_text(l_c_bed, b);
  int fans[3] = {S.fan_part, S.fan_aux, S.fan_chamber};
  for (int i = 0; i < 3; i++) {
    if (lv_obj_has_state(sl_fan[i], LV_STATE_PRESSED) || millis() - s_fan_touch_ms[i] < 4000) continue;
    lv_slider_set_value(sl_fan[i], fans[i], LV_ANIM_OFF);
    snprintf(b, sizeof(b), "%d%%", fans[i]);
    lv_label_set_text(l_fan[i], b);
  }
  if (S.light_on) lv_obj_add_state(sw_light, LV_STATE_CHECKED);
  else lv_obj_remove_state(sw_light, LV_STATE_CHECKED);
  if (S.speed_level >= 1 && S.speed_level <= 4)
    lv_buttonmatrix_set_button_ctrl(bm_speed, S.speed_level - 1, LV_BUTTONMATRIX_CTRL_CHECKED);
  lv_label_set_text(l_move_note, S.is_printing() ? "Locked while printing" : "");
}

// ---------------------------------------------------------------- filament
static const Tray *sel_tray(int unit, int idx) {
  if (unit == 4) return &S.ext;
  if (unit < 0 || unit >= MAX_AMS || idx < 0 || idx > 3) return nullptr;
  return &S.ams[unit].trays[idx];
}
static int tray_gid(int unit, int idx) { return unit == 4 ? TRAY_EXTERNAL : unit * 4 + idx; }

static String tray_name(int gid) {
  if (gid == TRAY_EXTERNAL) return "External spool";
  if (gid == TRAY_NONE || gid < 0) return "none";
  char b[24];
  snprintf(b, sizeof(b), "AMS %c slot %d", 'A' + gid / 4, gid % 4 + 1);
  return b;
}

static void rebuild_unit_buttons();

static void unit_cb(lv_event_t *) {
  uint32_t i = lv_buttonmatrix_get_selected_button(bm_units);
  if ((int)i < s_unit_btns) {
    s_unit = s_unit_map[i];
    s_sel = -1;
    s_seen_version = 0xFFFFFFFF;   // force refresh
  }
}

static void tray_cb(lv_event_t *e) {
  s_sel = (int)ev_user(e);
  s_seen_version = 0xFFFFFFFF;
}

static int current_temp_for_unload() {
  int gid = S.tray_now;
  if (gid == TRAY_EXTERNAL) return S.ext.load_temp();
  if (gid >= 0 && gid < MAX_AMS * 4) return S.ams[gid / 4].trays[gid % 4].load_temp();
  return S.ext.load_temp();
}

static void do_load(intptr_t gid) {
  cool_cancel();
  const Tray *t = gid == TRAY_EXTERNAL ? &S.ext : &S.ams[gid / 4].trays[gid % 4];
  int tar = t->load_temp();
  int cur = S.loaded_tray() != TRAY_NONE ? current_temp_for_unload() : tar;
  printer_load_tray((int)gid, cur, tar);
  toast("Loading filament...", C_ACCENT);
}
static void do_unload(intptr_t) {
  cool_cancel();
  printer_unload(current_temp_for_unload());
  toast("Unloading filament...", C_ACCENT);
}

static void load_cb(lv_event_t *) {
  if (!guard_not_printing()) return;
  const Tray *t = sel_tray(s_unit, s_unit == 4 ? 0 : s_sel);
  if (!t || (s_unit != 4 && s_sel < 0)) { toast("Select a slot first"); return; }
  if (!t->present && s_unit != 4) { toast("That slot is empty", C_WARN); return; }
  int gid = tray_gid(s_unit, s_sel < 0 ? 0 : s_sel);
  int now = S.loaded_tray();
  // External spool: the sensor also sees filament that was only pushed in by hand, so never refuse, just ask.
  if (gid == now && gid != TRAY_EXTERNAL) { toast("That filament is already loaded"); return; }
  static char msg[160];
  snprintf(msg, sizeof(msg), "Load %s from %s?\nNozzle heats to %d.%s", t->present ? t->type.c_str() : "filament",
           tray_name(gid).c_str(), t->load_temp(),
           now == TRAY_NONE ? "" : now == gid ? "\nThe printer reports filament in the extruder."
                                              : "\nThe current filament is unloaded first.");
  confirm("Load filament", msg, do_load, gid, "Load");
}

static void unload_cb(lv_event_t *) {
  if (!guard_not_printing()) return;
  if (S.loaded_tray() == TRAY_NONE && S.ext_switch != 1) { toast("No filament is loaded"); return; }
  static char msg[128];
  snprintf(msg, sizeof(msg), "Unload filament from %s?\nNozzle heats to %d.", tray_name(S.tray_now).c_str(),
           current_temp_for_unload());
  confirm("Unload filament", msg, do_unload, 0, "Unload");
}

static void retry_cb(lv_event_t *) {
  if (!guard_connected()) return;
  cool_cancel();
  printer_ams_retry();
  toast(S.asks_extruded() ? "Extruding again..." : "Retrying AMS step");
}

static void done_cb(lv_event_t *) {
  if (!guard_connected() || !S.asks_extruded()) return;
  printer_ams_done();
  if (S.is_printing()) toast("Sent: filament extruded", C_ACCENT);
  else {
    cool_arm();
    toast("Filament loaded, nozzle switches off", C_ACCENT);
  }
}

static void build_filament(lv_obj_t *page) {
  bm_units = lv_buttonmatrix_create(page);
  lv_obj_set_size(bm_units, 520, 48);
  lv_obj_set_pos(bm_units, 6, 8);
  lv_obj_set_style_pad_all(bm_units, 3, 0);
  lv_obj_set_style_bg_color(bm_units, col(C_CARD), 0);
  lv_obj_set_style_border_width(bm_units, 0, 0);
  lv_obj_set_style_text_font(bm_units, &lv_font_montserrat_16, 0);
  lv_obj_set_style_bg_color(bm_units, col(C_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
  lv_obj_add_event_cb(bm_units, unit_cb, LV_EVENT_VALUE_CHANGED, nullptr);
  l_f_unit = mk_label(page, "", &lv_font_montserrat_14, C_MUTED);
  lv_obj_set_pos(l_f_unit, 540, 22);

  for (int i = 0; i < 4; i++) {
    lv_obj_t *b = lv_button_create(page);
    tray_tiles[i] = b;
    lv_obj_set_pos(b, 6 + i * 197, 64);
    lv_obj_set_size(b, 188, 206);
    lv_obj_set_style_bg_color(b, col(C_CARD), 0);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_border_color(b, col(C_ACCENT), 0);
    lv_obj_add_event_cb(b, tray_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    tray_sw[i] = mk_box(b, 0, 0, 150, 70, 0x808080, 10);
    lv_obj_align(tray_sw[i], LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_set_style_border_color(tray_sw[i], col(0x000000), 0);
    lv_obj_set_style_border_width(tray_sw[i], 1, 0);
    lv_obj_add_flag(tray_sw[i], LV_OBJ_FLAG_EVENT_BUBBLE);
    tray_tag[i] = mk_label(tray_sw[i], "", &lv_font_montserrat_14, 0xFFFFFF);
    lv_obj_center(tray_tag[i]);
    tray_type[i] = mk_label(b, "", &lv_font_montserrat_24);
    lv_obj_align(tray_type[i], LV_ALIGN_TOP_MID, 0, 86);
    tray_sub[i] = mk_label(b, "", &lv_font_montserrat_14, C_MUTED);
    lv_obj_set_width(tray_sub[i], 170);
    lv_obj_set_style_text_align(tray_sub[i], LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(tray_sub[i], LV_LABEL_LONG_DOT);
    lv_obj_align(tray_sub[i], LV_ALIGN_TOP_MID, 0, 118);
    tray_rem[i] = mk_label(b, "", &lv_font_montserrat_16);
    lv_obj_align(tray_rem[i], LV_ALIGN_TOP_MID, 0, 146);
  }

  lv_obj_t *act = mk_box(page, 6, 278, 788, 92);
  l_f_status = mk_label(act, "", &lv_font_montserrat_16);
  lv_obj_set_pos(l_f_status, 14, 12);
  lv_obj_set_width(l_f_status, 380);
  lv_label_set_long_mode(l_f_status, LV_LABEL_LONG_DOT);
  l_f_noz = mk_label(act, "", &lv_font_montserrat_14, C_MUTED);
  lv_obj_set_pos(l_f_noz, 14, 40);
  lv_obj_set_width(l_f_noz, 380);
  btn_retry = mk_btn(act, LV_SYMBOL_REFRESH " Retry", 400, 16, 116, 60, retry_cb, 0, C_CARD2);
  btn_unload = mk_btn(act, LV_SYMBOL_UPLOAD " Unload", 524, 16, 124, 60, unload_cb, 0, C_CARD2);
  btn_load = mk_btn(act, LV_SYMBOL_DOWNLOAD " Load", 656, 16, 120, 60, load_cb, 0, C_ACCENT);
  // takes the place of Load/Unload while the printer asks whether filament came out of the nozzle
  btn_done = mk_btn(act, LV_SYMBOL_OK " Done", 524, 16, 252, 60, done_cb, 0, C_ACCENT);
  lv_obj_add_flag(btn_done, LV_OBJ_FLAG_HIDDEN);
}

static void rebuild_unit_buttons() {
  int n = 0;
  for (int i = 0; i < MAX_AMS; i++) {
    if (!S.ams[i].present) continue;
    snprintf(s_unit_btn_txt[n], sizeof(s_unit_btn_txt[n]), "AMS %c", 'A' + i);
    s_unit_map[n] = i;
    s_unit_map_txt[n] = s_unit_btn_txt[n];
    n++;
  }
  snprintf(s_unit_btn_txt[n], sizeof(s_unit_btn_txt[n]), "External");
  s_unit_map[n] = 4;
  s_unit_map_txt[n] = s_unit_btn_txt[n];
  n++;
  s_unit_map_txt[n] = "";
  bool changed = n != s_unit_btns;
  s_unit_btns = n;
  bool valid = false;
  for (int i = 0; i < n; i++) if (s_unit_map[i] == s_unit) valid = true;
  if (!valid) { s_unit = s_unit_map[0]; s_sel = -1; changed = true; }
  if (changed) {
    lv_buttonmatrix_set_map(bm_units, s_unit_map_txt);
    lv_buttonmatrix_set_button_ctrl_all(bm_units, LV_BUTTONMATRIX_CTRL_CHECKABLE);
    lv_buttonmatrix_set_one_checked(bm_units, true);
  }
  for (int i = 0; i < n; i++)
    if (s_unit_map[i] == s_unit) lv_buttonmatrix_set_button_ctrl(bm_units, i, LV_BUTTONMATRIX_CTRL_CHECKED);
}

static void update_filament() {
  rebuild_unit_buttons();
  char b[128];
  int tiles = s_unit == 4 ? 1 : 4;
  if (s_unit == 4 && s_sel < 0) s_sel = 0;
  for (int i = 0; i < 4; i++) {
    if (i >= tiles) { lv_obj_add_flag(tray_tiles[i], LV_OBJ_FLAG_HIDDEN); continue; }
    lv_obj_remove_flag(tray_tiles[i], LV_OBJ_FLAG_HIDDEN);
    const Tray *t = sel_tray(s_unit, i);
    int gid = tray_gid(s_unit, i);
    bool loaded = gid == S.loaded_tray();
    if (t && t->present) {
      lv_obj_set_style_bg_color(tray_sw[i], col(t->color), 0);
      lv_obj_set_style_bg_opa(tray_sw[i], LV_OPA_COVER, 0);
      lv_label_set_text(tray_type[i], t->type.c_str());
      lv_label_set_text(tray_sub[i], t->sub.length() ? t->sub.c_str() : " ");
      if (t->remain >= 0) snprintf(b, sizeof(b), "%d%% left", t->remain);
      else snprintf(b, sizeof(b), "%d-%d", t->tmin, t->tmax);
      lv_label_set_text(tray_rem[i], b);
      // readable tag text on light colors
      uint32_t c = t->color;
      int lum = ((c >> 16) & 0xFF) * 3 + ((c >> 8) & 0xFF) * 6 + (c & 0xFF);
      lv_obj_set_style_text_color(tray_tag[i], col(lum > 1400 ? 0x000000 : 0xFFFFFF), 0);
    } else {
      lv_obj_set_style_bg_color(tray_sw[i], col(C_CARD2), 0);
      lv_label_set_text(tray_type[i], s_unit == 4 ? "External" : "Empty");
      lv_label_set_text(tray_sub[i], s_unit == 4 ? "no filament info" : " ");
      lv_label_set_text(tray_rem[i], "");
    }
    lv_label_set_text(tray_tag[i], loaded ? LV_SYMBOL_OK " LOADED" : (S.tray_tar == gid && S.tray_tar != S.tray_now ? "TARGET" : ""));
    lv_obj_set_style_border_width(tray_tiles[i], i == s_sel ? 3 : 0, 0);
  }
  if (s_unit < 4) {
    const AmsUnit &u = S.ams[s_unit];
    if (u.humidity >= 0) snprintf(b, sizeof(b), "Humidity lvl %d   %.0f C", u.humidity, u.temp);
    else b[0] = 0;
  } else b[0] = 0;
  lv_label_set_text(l_f_unit, b);

  bool ask = S.asks_extruded();
  lv_obj_set_flag(btn_done, LV_OBJ_FLAG_HIDDEN, !ask);
  lv_obj_set_flag(btn_load, LV_OBJ_FLAG_HIDDEN, ask);
  lv_obj_set_flag(btn_unload, LV_OBJ_FLAG_HIDDEN, ask);

  int main_st = (S.ams_status >> 8) & 0xFF;
  if (ask) {
    snprintf(b, sizeof(b), "Did filament come out of the nozzle?");
    lv_obj_set_style_text_color(l_f_status, col(C_WARN), 0);
  } else if (main_st == 1 || S.stage == 22 || S.stage == 24 || S.stage == 4) {
    snprintf(b, sizeof(b), LV_SYMBOL_REFRESH " %s", S.stage == 22 ? "Unloading filament..." : S.stage == 24 ? "Loading filament..." : "Changing filament...");
    lv_obj_set_style_text_color(l_f_status, col(C_WARN), 0);
  } else {
    int now = S.loaded_tray();
    String n = tray_name(now);
    snprintf(b, sizeof(b), "Loaded: %s", now == TRAY_NONE ? "nothing" : n.c_str());
    lv_obj_set_style_text_color(l_f_status, col(C_TEXT), 0);
  }
  lv_label_set_text(l_f_status, b);
  if (ask) snprintf(b, sizeof(b), "Nozzle %.0f / %.0f\nYes: Done.   No: push it in slightly, then Retry", S.nozzle, S.nozzle_target);
  else if (S.print_error) snprintf(b, sizeof(b), "Nozzle %.0f / %.0f    Error 0x%08X", S.nozzle, S.nozzle_target, S.print_error);
  else snprintf(b, sizeof(b), "Nozzle %.0f / %.0f", S.nozzle, S.nozzle_target);
  lv_label_set_text(l_f_noz, b);
  lv_obj_set_style_text_color(l_f_noz, col(S.print_error && !ask ? C_ERR : C_MUTED), 0);
}

// ---------------------------------------------------------------- files (print from SD card)
// A fixed set of rows that pages through the list: LVGL objects live in internal RAM, which the
// TLS connections need, so the list must not grow with the number of files on the card.
#define FL_ROWS 6
static lv_obj_t *l_fl_status, *l_fl_page, *l_fl_sel, *l_fl_plate, *l_fl_opts, *sw_fl_ams, *btn_fl_print, *btn_fl_refresh,
    *row_fl_plate, *btn_fl_prev, *btn_fl_next;
static lv_obj_t *fl_row[FL_ROWS], *fl_row_name[FL_ROWS], *fl_row_size[FL_ROWS];
static SdFile *s_fl_files = nullptr;   // PSRAM copy of the list
static int s_fl_n = 0, s_fl_top = 0;
static int s_fl_sel = -1, s_fl_plate = 1;
static uint32_t s_fl_seen = 0;
static bool s_fl_loaded = false;

static String fmt_size(uint32_t b) {
  char s[16];
  if (b == 0) return "";
  if (b >= 1024 * 1024) snprintf(s, sizeof(s), "%.1f MB", b / 1048576.0f);
  else snprintf(s, sizeof(s), "%u KB", (unsigned)((b + 1023) / 1024));
  return s;
}

static bool fl_is_3mf() { return s_fl_sel >= 0 && s_fl_files[s_fl_sel].is_3mf(); }

static void fl_update_rows() {
  for (int r = 0; r < FL_ROWS; r++) {
    int i = s_fl_top + r;
    if (i >= s_fl_n) { lv_obj_add_flag(fl_row[r], LV_OBJ_FLAG_HIDDEN); continue; }
    lv_obj_remove_flag(fl_row[r], LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text_fmt(fl_row_name[r], "%s  %s", s_fl_files[i].is_3mf() ? LV_SYMBOL_FILE : LV_SYMBOL_LIST, s_fl_files[i].name());
    lv_label_set_text(fl_row_size[r], fmt_size(s_fl_files[i].size).c_str());
    lv_obj_set_style_bg_color(fl_row[r], col(i == s_fl_sel ? 0x1F4D33 : C_CARD2), 0);
  }
  int pages = (s_fl_n + FL_ROWS - 1) / FL_ROWS;
  if (pages > 1) lv_label_set_text_fmt(l_fl_page, "%d / %d", s_fl_top / FL_ROWS + 1, pages);
  else lv_label_set_text(l_fl_page, "");
  if (s_fl_top > 0) lv_obj_remove_state(btn_fl_prev, LV_STATE_DISABLED);
  else lv_obj_add_state(btn_fl_prev, LV_STATE_DISABLED);
  if (s_fl_top + FL_ROWS < s_fl_n) lv_obj_remove_state(btn_fl_next, LV_STATE_DISABLED);
  else lv_obj_add_state(btn_fl_next, LV_STATE_DISABLED);
}

static void fl_update_detail() {
  if (s_fl_sel < 0) {
    lv_label_set_text(l_fl_sel, "Select a file");
    lv_obj_set_style_text_color(l_fl_sel, col(C_MUTED), 0);
    lv_obj_add_state(btn_fl_print, LV_STATE_DISABLED);
  } else {
    lv_label_set_text(l_fl_sel, s_fl_files[s_fl_sel].name());
    lv_obj_set_style_text_color(l_fl_sel, col(C_TEXT), 0);
    lv_obj_remove_state(btn_fl_print, LV_STATE_DISABLED);
  }
  // plate and AMS options only apply to .3mf projects
  if (fl_is_3mf() || s_fl_sel < 0) lv_obj_remove_flag(row_fl_plate, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(row_fl_plate, LV_OBJ_FLAG_HIDDEN);
  lv_label_set_text_fmt(l_fl_plate, "%d", s_fl_plate);
  lv_label_set_text_fmt(l_fl_opts, "Bed leveling %s, timelapse %s\n(change in Settings)", g_cfg.bed_leveling ? "on" : "off",
                        g_cfg.timelapse ? "on" : "off");
  fl_update_rows();
}

static void fl_row_cb(lv_event_t *e) {
  int i = s_fl_top + (int)ev_user(e);
  if (i >= s_fl_n) return;
  if (i != s_fl_sel) {
    // the slicer names exported plates "<name>_plate_<N>.gcode.3mf": start on that plate
    const char *p = strstr(s_fl_files[i].path, "_plate_");
    s_fl_plate = p && isdigit((unsigned char)p[7]) ? constrain(atoi(p + 7), 1, 50) : 1;
  }
  s_fl_sel = i;
  fl_update_detail();
}

static void fl_page_cb(lv_event_t *e) {
  int top = s_fl_top + (int)ev_user(e) * FL_ROWS;
  if (top < 0 || top >= s_fl_n) return;
  s_fl_top = top;
  fl_update_rows();
}

static void update_files() {
  if (!s_fl_files) return;
  uint32_t v = sd_version();
  if (v == s_fl_seen) return;
  s_fl_seen = v;
  bool busy = sd_busy();
  if (busy) {
    lv_label_set_text_fmt(l_fl_status, LV_SYMBOL_REFRESH "  %s", sd_status().c_str());
    lv_obj_add_state(btn_fl_refresh, LV_STATE_DISABLED);
    return;
  }
  char sel[sizeof(s_fl_files[0].path)] = "";
  if (s_fl_sel >= 0) strcpy(sel, s_fl_files[s_fl_sel].path);
  String st;
  s_fl_n = sd_snapshot(s_fl_files, SD_MAX_FILES, st);
  lv_label_set_text(l_fl_status, st.c_str());
  lv_obj_remove_state(btn_fl_refresh, LV_STATE_DISABLED);
  s_fl_sel = -1;
  for (int i = 0; i < s_fl_n; i++)
    if (sel[0] && strcmp(s_fl_files[i].path, sel) == 0) s_fl_sel = i;
  s_fl_top = s_fl_sel >= 0 ? s_fl_sel / FL_ROWS * FL_ROWS : 0;
  fl_update_detail();
}

static void fl_refresh_cb(lv_event_t *) {
  if (!guard_connected()) return;
  s_fl_loaded = true;
  sd_refresh();
}

static void files_shown() {
  if (!s_fl_loaded && S.mqtt_connected) {
    s_fl_loaded = true;
    if (S.ams_count == 0) lv_obj_remove_state(sw_fl_ams, LV_STATE_CHECKED);
    sd_refresh();
  }
}

static void fl_plate_cb(lv_event_t *e) {
  s_fl_plate = constrain(s_fl_plate + (int)ev_user(e), 1, 50);
  lv_label_set_text_fmt(l_fl_plate, "%d", s_fl_plate);
}

static void do_print_file(intptr_t) {
  if (s_fl_sel < 0) return;
  cool_cancel();
  bool ams = lv_obj_has_state(sw_fl_ams, LV_STATE_CHECKED);
  printer_print_file(s_fl_files[s_fl_sel].path, s_fl_plate, g_cfg.bed_leveling, g_cfg.timelapse, ams);
  toast("Starting print...", C_ACCENT);
  show_page(PG_HOME);
}

static void fl_print_cb(lv_event_t *) {
  if (s_fl_sel < 0 || !guard_not_printing()) return;
  static char msg[200];
  if (fl_is_3mf())
    snprintf(msg, sizeof(msg), "%s\nPlate %d%s", s_fl_files[s_fl_sel].name(), s_fl_plate,
             lv_obj_has_state(sw_fl_ams, LV_STATE_CHECKED) ? ", AMS" : ", external spool");
  else snprintf(msg, sizeof(msg), "%s", s_fl_files[s_fl_sel].name());
  confirm("Start print", msg, do_print_file, 0, LV_SYMBOL_PLAY " Print");
}

static lv_obj_t *fl_switch(lv_obj_t *parent, int y, const char *txt, bool on) {
  lv_obj_t *t = mk_label(parent, txt, &lv_font_montserrat_16, C_MUTED);
  lv_obj_set_pos(t, 12, y + 6);
  lv_obj_t *sw = lv_switch_create(parent);
  lv_obj_set_pos(sw, 190, y);
  lv_obj_set_style_bg_color(sw, col(C_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (on) lv_obj_add_state(sw, LV_STATE_CHECKED);
  return sw;
}

static void build_files(lv_obj_t *page) {
  lv_obj_t *lc = mk_box(page, 6, 8, 500, 360);
  s_fl_files = (SdFile *)heap_caps_calloc(SD_MAX_FILES, sizeof(SdFile), MALLOC_CAP_SPIRAM);
  l_fl_status = mk_label(lc, "Tap Refresh to list the SD card", &lv_font_montserrat_14, C_MUTED);
  lv_label_set_long_mode(l_fl_status, LV_LABEL_LONG_DOT);
  lv_obj_set_width(l_fl_status, 300);
  lv_obj_set_pos(l_fl_status, 12, 12);
  l_fl_page = mk_label(lc, "", &lv_font_montserrat_14, C_MUTED);
  lv_obj_set_width(l_fl_page, 70);
  lv_obj_set_style_text_align(l_fl_page, LV_TEXT_ALIGN_RIGHT, 0);
  lv_obj_set_pos(l_fl_page, 312, 12);
  btn_fl_prev = mk_btn(lc, LV_SYMBOL_UP, 390, 4, 48, 32, fl_page_cb, -1);
  btn_fl_next = mk_btn(lc, LV_SYMBOL_DOWN, 444, 4, 48, 32, fl_page_cb, 1);
  lv_obj_set_style_bg_opa(btn_fl_prev, LV_OPA_30, LV_STATE_DISABLED);
  lv_obj_set_style_bg_opa(btn_fl_next, LV_OPA_30, LV_STATE_DISABLED);
  for (int r = 0; r < FL_ROWS; r++) {
    fl_row[r] = mk_btn(lc, "", 8, 42 + r * 52, 484, 46, fl_row_cb, r);
    lv_obj_set_style_radius(fl_row[r], 8, 0);
    fl_row_name[r] = lv_obj_get_child(fl_row[r], 0);
    lv_label_set_long_mode(fl_row_name[r], LV_LABEL_LONG_DOT);
    lv_obj_set_size(fl_row_name[r], 360, 20);   // one line, "..." when too long
    lv_obj_align(fl_row_name[r], LV_ALIGN_LEFT_MID, 0, 0);
    fl_row_size[r] = mk_label(fl_row[r], "", &lv_font_montserrat_14, C_MUTED);
    lv_obj_align(fl_row_size[r], LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_flag(fl_row[r], LV_OBJ_FLAG_HIDDEN);
  }

  lv_obj_t *rc = mk_box(page, 514, 8, 280, 360);
  lv_obj_t *t = mk_label(rc, "PRINT FROM SD CARD", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(t, 12, 8);
  l_fl_sel = mk_label(rc, "Select a file", &lv_font_montserrat_16, C_MUTED);
  lv_label_set_long_mode(l_fl_sel, LV_LABEL_LONG_DOT);
  lv_obj_set_size(l_fl_sel, 256, 42);
  lv_obj_set_pos(l_fl_sel, 12, 28);

  row_fl_plate = mk_box(rc, 0, 76, 280, 44, C_CARD, 0);
  t = mk_label(row_fl_plate, "Plate", &lv_font_montserrat_16, C_MUTED);
  lv_obj_set_pos(t, 12, 12);
  mk_btn(row_fl_plate, LV_SYMBOL_MINUS, 132, 2, 44, 40, fl_plate_cb, -1);
  l_fl_plate = mk_label(row_fl_plate, "1", &lv_font_montserrat_20);
  lv_obj_set_width(l_fl_plate, 40);
  lv_obj_set_style_text_align(l_fl_plate, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_pos(l_fl_plate, 178, 10);
  mk_btn(row_fl_plate, LV_SYMBOL_PLUS, 222, 2, 44, 40, fl_plate_cb, 1);

  sw_fl_ams = fl_switch(rc, 132, "Use AMS", true);
  l_fl_opts = mk_label(rc, "", &lv_font_montserrat_14, C_MUTED);
  lv_obj_set_pos(l_fl_opts, 12, 182);
  lv_obj_set_width(l_fl_opts, 256);

  btn_fl_refresh = mk_btn(rc, LV_SYMBOL_REFRESH " Refresh", 12, 258, 256, 40, fl_refresh_cb);
  btn_fl_print = mk_btn(rc, LV_SYMBOL_PLAY " Print", 12, 306, 256, 44, fl_print_cb, 0, C_ACCENT, &lv_font_montserrat_20);
  lv_obj_set_style_bg_opa(btn_fl_refresh, LV_OPA_40, LV_STATE_DISABLED);
  lv_obj_set_style_bg_opa(btn_fl_print, LV_OPA_40, LV_STATE_DISABLED);
  fl_update_detail();
}

// ---------------------------------------------------------------- settings
static void bright_cb(lv_event_t *e) {
  lv_obj_t *sl = (lv_obj_t *)lv_event_get_target(e);
  g_cfg.brightness = lv_slider_get_value(sl);
  board_set_brightness(g_cfg.brightness);
  if (lv_event_get_code(e) == LV_EVENT_RELEASED) config_save();
}

static void cam_sw_cb(lv_event_t *e) {
  g_cfg.camera_enabled = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
  camera_set_enabled(g_cfg.camera_enabled);
  config_save();
}

static void print_opt_cb(lv_event_t *e) {
  bool on = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
  if (ev_user(e) == 0) g_cfg.bed_leveling = on;
  else g_cfg.timelapse = on;
  config_save();
}

static void refresh_cb(lv_event_t *) {
  if (!guard_connected()) return;
  printer_pushall();
  toast("Requested full status");
}

static void do_restart(intptr_t) { ESP.restart(); }
static void restart_cb(lv_event_t *) { confirm("Restart", "Restart BambuMonitor?", do_restart, 0, "Restart"); }
static void do_factory_reset(intptr_t) { config_factory_reset(); }
static void factory_reset_cb(lv_event_t *) {
  confirm("Factory reset",
          "Erase ALL settings (WiFi, printer, access code, passwords, brightness) and restart into setup?",
          do_factory_reset, 0, "Erase", C_ERR);
}

static void build_settings(lv_obj_t *page) {
  lv_obj_t *ic = mk_box(page, 6, 8, 420, 224);
  lv_obj_t *t = mk_label(ic, "CONNECTION", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(t, 12, 8);
  l_s_info = mk_label(ic, "", &lv_font_montserrat_16);
  lv_obj_set_pos(l_s_info, 12, 30);
  lv_obj_set_style_text_line_space(l_s_info, 3, 0);

  lv_obj_t *dc = mk_box(page, 434, 8, 360, 224);
  t = mk_label(dc, "DEVICE", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(t, 12, 8);
  t = mk_label(dc, "Brightness", &lv_font_montserrat_16, C_MUTED);
  lv_obj_set_pos(t, 12, 36);
  lv_obj_t *sl = lv_slider_create(dc);
  lv_obj_set_size(sl, 200, 14);
  lv_obj_set_pos(sl, 136, 42);
  lv_slider_set_range(sl, 5, 100);
  lv_slider_set_value(sl, g_cfg.brightness, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(sl, col(C_ACCENT), LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(sl, col(C_ACCENT), LV_PART_KNOB);
  lv_obj_set_ext_click_area(sl, 12);
  lv_obj_add_event_cb(sl, bright_cb, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(sl, bright_cb, LV_EVENT_RELEASED, nullptr);

  t = mk_label(dc, "Live camera", &lv_font_montserrat_16, C_MUTED);
  lv_obj_set_pos(t, 12, 74);
  sw_cam = lv_switch_create(dc);
  lv_obj_set_pos(sw_cam, 136, 68);
  lv_obj_set_style_bg_color(sw_cam, col(C_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (g_cfg.camera_enabled) lv_obj_add_state(sw_cam, LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw_cam, cam_sw_cb, LV_EVENT_VALUE_CHANGED, nullptr);

  // print options for files started from the SD card (Files tab)
  const char *opt_txt[2] = {"Bed leveling", "Timelapse"};
  bool opt_on[2] = {g_cfg.bed_leveling, g_cfg.timelapse};
  for (int i = 0; i < 2; i++) {
    t = mk_label(dc, opt_txt[i], &lv_font_montserrat_16, C_MUTED);
    lv_obj_set_pos(t, 12, 110 + i * 36);
    lv_obj_t *sw = lv_switch_create(dc);
    lv_obj_set_pos(sw, 136, 104 + i * 36);
    lv_obj_set_style_bg_color(sw, col(C_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (opt_on[i]) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, print_opt_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
  }
  t = mk_label(dc, "for SD card prints", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(t, 210, 128);

  mk_btn(dc, LV_SYMBOL_REFRESH " Refresh", 12, 178, 98, 38, refresh_cb, 0, C_CARD2, &lv_font_montserrat_14);
  mk_btn(dc, LV_SYMBOL_POWER " Restart", 116, 178, 98, 38, restart_cb, 0, C_CARD2, &lv_font_montserrat_14);
  mk_btn(dc, LV_SYMBOL_TRASH " Factory reset", 220, 178, 128, 38, factory_reset_cb, 0, C_ERR, &lv_font_montserrat_14);

  lv_obj_t *hc = mk_box(page, 6, 240, 788, 130);
  t = mk_label(hc, "PRINTER MESSAGES (HMS)", &lv_font_montserrat_12, C_MUTED);
  lv_obj_set_pos(t, 12, 8);
  l_s_hms = mk_label(hc, "", &lv_font_montserrat_14);
  lv_obj_set_pos(l_s_hms, 12, 30);
  lv_obj_set_width(l_s_hms, 764);
}

static void update_settings() {
  char b[480];
  String ip = WiFi.isConnected() ? WiFi.localIP().toString() : String("not connected");
  snprintf(b, sizeof(b),
           "Firmware: v" FW_VERSION "\nWiFi: %s (%d dBm)\nThis device: %s\nConfigure: http://%s/\nFirmware update: http://%s/update\n"
           "Printer: %s\nSerial: %s\nMQTT: %s   Camera: %.1f fps\nPreview: %.60s",
           g_cfg.wifi_ssid.c_str(), WiFi.isConnected() ? WiFi.RSSI() : 0, ip.c_str(), ip.c_str(), ip.c_str(),
           g_cfg.printer_ip.c_str(), g_cfg.printer_serial.c_str(), S.mqtt_connected ? "connected" : "disconnected",
           camera_fps(), gcode_view_status());
  lv_label_set_text(l_s_info, b);
  if (S.hms_count == 0) {
    lv_label_set_text(l_s_hms, "No messages");
    lv_obj_set_style_text_color(l_s_hms, col(C_MUTED), 0);
  } else {
    String h;
    for (int i = 0; i < S.hms_count && i < 5; i++) {
      char line[64];
      uint32_t a = S.hms_attr[i], c = S.hms_code[i];
      snprintf(line, sizeof(line), LV_SYMBOL_WARNING " HMS_%04X_%04X_%04X_%04X\n", (unsigned)(a >> 16),
               (unsigned)(a & 0xFFFF), (unsigned)(c >> 16), (unsigned)(c & 0xFFFF));
      h += line;
    }
    h += "Look up codes at wiki.bambulab.com";
    lv_label_set_text(l_s_hms, h.c_str());
    lv_obj_set_style_text_color(l_s_hms, col(C_WARN), 0);
  }
}

// ---------------------------------------------------------------- top bar update
static void update_topbar() {
  const char *st = state_text(S.gcode_state);
  char b[48];
  if (S.gcode_state == "RUNNING") snprintf(b, sizeof(b), "%s %d%%", st, S.percent);
  else snprintf(b, sizeof(b), "%s", st);
  lv_label_set_text(l_state, b);
  lv_obj_set_style_bg_color(l_state_chip, col(state_color(S.gcode_state)), 0);
  lv_obj_set_style_text_color(l_link, col(S.mqtt_connected ? C_ACCENT : C_ERR), 0);
  lv_label_set_text(l_link, S.mqtt_connected ? LV_SYMBOL_OK " Printer" : LV_SYMBOL_CLOSE " Printer");
  lv_obj_set_style_text_color(l_wifi, col(WiFi.isConnected() ? C_TEXT : C_ERR), 0);
  if (S.hms_count > 0) {
    lv_label_set_text_fmt(l_name, "%s  " LV_SYMBOL_WARNING, g_cfg.printer_name.c_str());
    lv_obj_set_style_text_color(l_name, col(C_WARN), 0);
  } else {
    lv_label_set_text(l_name, g_cfg.printer_name.c_str());
    lv_obj_set_style_text_color(l_name, col(C_TEXT), 0);
  }
  lv_obj_align_to(l_state_chip, l_name, LV_ALIGN_OUT_RIGHT_MID, 14, 0);
}

static void ui_tick(lv_timer_t *) {
  static uint32_t last_slow = 0;
  uint32_t v = printer_version();
  bool slow = millis() - last_slow > 1000;
  if (v != s_seen_version || slow) {
    printer_snapshot(S);
    s_seen_version = S.version;
    update_topbar();
    update_home();
    update_control();
    update_filament();
  }
  cool_tick();
  if (slow) {
    last_slow = millis();
    time_t now = time(nullptr);
    if (now > 1700000000) {
      struct tm tm;
      localtime_r(&now, &tm);
      lv_label_set_text_fmt(l_clock, "%02d:%02d", tm.tm_hour, tm.tm_min);
    }
    if (s_page == PG_SETTINGS) update_settings();
  }
  update_files();
}

// ---------------------------------------------------------------- preview hooks
void ui_preview_frame(const uint16_t *px, int w, int h) {
  if (!pv_img) return;
  int i = s_pv_dsc_idx ^ 1;
  lv_image_dsc_t &d = s_pv_dsc[i];
  memset(&d, 0, sizeof(d));
  d.header.magic = LV_IMAGE_HEADER_MAGIC;
  d.header.cf = LV_COLOR_FORMAT_RGB565;
  d.header.w = w;
  d.header.h = h;
  d.header.stride = w * 2;
  d.data_size = w * h * 2;
  d.data = (const uint8_t *)px;
  s_pv_dsc_idx = i;
  lv_image_set_src(pv_img, &d);
  lv_obj_center(pv_img);
  lv_obj_remove_flag(pv_img, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(pv_msg, LV_OBJ_FLAG_HIDDEN);
}

void ui_preview_status(const char *msg, bool clear) {
  if (!pv_msg) return;
  if (clear) lv_obj_add_flag(pv_img, LV_OBJ_FLAG_HIDDEN);
  if (!lv_obj_has_flag(pv_img, LV_OBJ_FLAG_HIDDEN)) return;   // a render is showing; keep it
  lv_label_set_text_fmt(pv_msg, LV_SYMBOL_IMAGE "  %s", msg);
  lv_obj_remove_flag(pv_msg, LV_OBJ_FLAG_HIDDEN);
}

// ---------------------------------------------------------------- camera hooks
void ui_camera_frame(const uint16_t *px, int w, int h) {
  if (!cam_img) return;
  int i = s_cam_dsc_idx ^ 1;
  lv_image_dsc_t &d = s_cam_dsc[i];
  memset(&d, 0, sizeof(d));
  d.header.magic = LV_IMAGE_HEADER_MAGIC;
  d.header.cf = LV_COLOR_FORMAT_RGB565;
  d.header.w = w;
  d.header.h = h;
  d.header.stride = w * 2;
  d.data_size = w * h * 2;
  d.data = (const uint8_t *)px;
  s_cam_dsc_idx = i;
  lv_image_set_src(cam_img, &d);
  lv_obj_center(cam_img);
  if (cam_full_img) lv_image_set_src(cam_full_img, &d);
  if (!s_have_frame) { s_have_frame = true; lv_obj_add_flag(cam_msg, LV_OBJ_FLAG_HIDDEN); }
}

void ui_camera_status(const char *msg) {
  if (!cam_msg) return;
  if (s_have_frame && strncmp(msg, "Connecting", 10) == 0) return;   // keep last frame while reconnecting
  if (strncmp(msg, "Camera off", 10) == 0) {
    s_have_frame = false;
    lv_image_set_src(cam_img, nullptr);
    cam_full_close(nullptr);
  }
  if (!s_have_frame) {
    lv_label_set_text_fmt(cam_msg, LV_SYMBOL_IMAGE "  %s", msg);
    lv_obj_remove_flag(cam_msg, LV_OBJ_FLAG_HIDDEN);
  }
}

// ---------------------------------------------------------------- OTA overlay
static lv_obj_t *s_ota = nullptr, *s_ota_bar = nullptr, *s_ota_lbl = nullptr, *s_ota_title = nullptr;

void ui_ota_show(const char *source) {
  if (s_mbox) { lv_msgbox_close(s_mbox); s_mbox = nullptr; }
  cam_full_close(nullptr);
  if (s_ota) lv_obj_delete(s_ota);
  s_ota = mk_box(lv_layer_top(), 0, 0, LCD_W, LCD_H, C_BG, 0);
  lv_obj_add_flag(s_ota, LV_OBJ_FLAG_CLICKABLE);   // swallow touches
  s_ota_title = mk_label(s_ota, LV_SYMBOL_DOWNLOAD "  Updating firmware", &lv_font_montserrat_40, C_ACCENT);
  lv_obj_align(s_ota_title, LV_ALIGN_CENTER, 0, -90);
  lv_obj_t *src = mk_label(s_ota, source, &lv_font_montserrat_20, C_MUTED);
  lv_obj_align(src, LV_ALIGN_CENTER, 0, -40);
  s_ota_bar = lv_bar_create(s_ota);
  lv_obj_set_size(s_ota_bar, 600, 24);
  lv_obj_align(s_ota_bar, LV_ALIGN_CENTER, 0, 20);
  lv_obj_set_style_bg_color(s_ota_bar, col(C_CARD2), 0);
  lv_obj_set_style_bg_color(s_ota_bar, col(C_ACCENT), LV_PART_INDICATOR);
  lv_bar_set_range(s_ota_bar, 0, 100);
  s_ota_lbl = mk_label(s_ota, "0%   Do not power off", &lv_font_montserrat_24);
  lv_obj_align(s_ota_lbl, LV_ALIGN_CENTER, 0, 70);
}

void ui_ota_progress(int pct) {
  if (!s_ota) ui_ota_show("");
  lv_bar_set_value(s_ota_bar, pct, LV_ANIM_OFF);
  lv_label_set_text_fmt(s_ota_lbl, "%d%%   Do not power off", pct);
}

void ui_ota_done(bool ok, const char *err) {
  if (!s_ota) ui_ota_show("");
  if (ok) {
    lv_bar_set_value(s_ota_bar, 100, LV_ANIM_OFF);
    lv_label_set_text(s_ota_lbl, "Update installed - restarting...");
  } else {
    lv_label_set_text(s_ota_title, LV_SYMBOL_WARNING "  Update failed");
    lv_obj_set_style_text_color(s_ota_title, col(C_ERR), 0);
    lv_label_set_text_fmt(s_ota_lbl, "%s - current firmware kept", err ? err : "error");
    lv_obj_align(s_ota_lbl, LV_ALIGN_CENTER, 0, 70);
    lv_obj_delete_delayed(s_ota, 5000);
    s_ota = nullptr;
  }
}

// ---------------------------------------------------------------- setup screen
void ui_show_setup(const char *ssid, const char *url) {
  lv_obj_t *o = mk_box(lv_layer_top(), 0, 0, LCD_W, LCD_H, C_BG, 0);
  lv_obj_t *t = mk_label(o, "BambuMonitor setup", &lv_font_montserrat_40, C_ACCENT);
  lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 50);
  char b[300];
  snprintf(b, sizeof(b),
           "1.  On your phone, join the WiFi network\n        %s\n\n"
           "2.  Open  %s  in a browser\n\n"
           "3.  Enter your WiFi, the printer IP address\n     and LAN access code (printer: Settings > Network)",
           ssid, url);
  lv_obj_t *l = mk_label(o, b, &lv_font_montserrat_24);
  lv_obj_align(l, LV_ALIGN_TOP_LEFT, 90, 140);
}

// ---------------------------------------------------------------- init
void ui_init() {
  lv_obj_t *scr = lv_screen_active();
  lv_obj_set_style_bg_color(scr, col(C_BG), 0);
  lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  build_topbar(scr);
  build_nav(scr);
  for (int i = 0; i < NPAGES; i++) s_pages[i] = mk_box(scr, 0, TOP_H, LCD_W, CONTENT_H, C_BG, 0);
  build_home(s_pages[PG_HOME]);
  build_camera(s_pages[PG_CAMERA]);
  build_control(s_pages[PG_CONTROL]);
  build_filament(s_pages[PG_FILAMENT]);
  build_files(s_pages[PG_FILES]);
  build_settings(s_pages[PG_SETTINGS]);
  show_page(PG_HOME);
  lv_timer_create(ui_tick, 250, nullptr);
}
