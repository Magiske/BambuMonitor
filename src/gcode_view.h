#pragma once
#include <Arduino.h>

// Live preview of the print: fetches the job's .3mf (or .gcode) from the printer's SD card
// over FTPS, parses the toolpath and renders it isometrically, with the layers printed so far
// in filament colour, the current layer highlighted and the rest as a faint outline.
#define PV_W 640
#define PV_H 360

void gcode_view_begin();
const char *gcode_view_status();   // short text for the settings page
