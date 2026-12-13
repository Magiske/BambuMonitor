#pragma once
#include <Arduino.h>

// Lists the printable files (.3mf / .gcode) on the printer's SD card over FTPS,
// in a background task so the UI never blocks on the network.
// The list lives in PSRAM: internal RAM is needed by the TLS connections.
#define SD_MAX_FILES 300

struct SdFile {
  char path[124];   // full path on the card, e.g. "/cache/Benchy.gcode.3mf"
  uint32_t size;    // bytes, 0 if unknown
  const char *name() const { return path + 1; }   // display name: "Benchy.3mf", "cache/Benchy.3mf"
  bool is_3mf() const { size_t n = strlen(path); return n > 4 && strcasecmp(path + n - 4, ".3mf") == 0; }
};

void sd_refresh();                 // start a listing (ignored while one runs)
bool sd_busy();
uint32_t sd_version();             // changes whenever the list or status changes
String sd_status();
// copies up to `max` entries (newest first) into `out`, returns how many
int sd_snapshot(SdFile *out, int max, String &status);
