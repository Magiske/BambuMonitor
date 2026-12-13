#pragma once
#include <Arduino.h>

// P1-series chamber camera: TLS on port 6000, proprietary framing of JPEG frames.
void camera_begin();
void camera_set_enabled(bool on);   // user setting (Settings > Live camera)
void camera_set_active(bool on);    // stream only while the Camera tab is on screen
float camera_fps();
