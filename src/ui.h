#pragma once
#include <Arduino.h>

void ui_init();
void ui_show_setup(const char *ssid, const char *url);   // first-run / config needed screen
// switch tab by name ("home", "camera", "control", "filament", "settings"); LVGL lock held. false if unknown
bool ui_show_page_named(const char *name);
// called with the LVGL lock held
void ui_camera_frame(const uint16_t *rgb565, int w, int h);
void ui_camera_status(const char *msg);
// G-code preview on the home page (LVGL lock held); clear = hide the current render
void ui_preview_frame(const uint16_t *rgb565, int w, int h);
void ui_preview_status(const char *msg, bool clear);
// firmware update overlay (LVGL lock held)
void ui_ota_show(const char *source);
void ui_ota_progress(int pct);
void ui_ota_done(bool ok, const char *err);
