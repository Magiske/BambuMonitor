#include "sdcard.h"
#include "ftps.h"
#include "config.h"
#include "printer.h"
#include <algorithm>
#include <time.h>
#include <esp_heap_caps.h>

static SemaphoreHandle_t s_mx = nullptr;
static SdFile *s_files = nullptr;   // PSRAM, SD_MAX_FILES entries
static int s_count = 0;
static String s_status = "Tap Refresh to list the SD card";
static volatile bool s_busy = false;
static volatile uint32_t s_ver = 1;

static void init_mx() {
  if (!s_mx) s_mx = xSemaphoreCreateMutex();
}

static void set_status(const String &st) {
  xSemaphoreTake(s_mx, portMAX_DELAY);
  s_status = st;
  s_ver++;
  xSemaphoreGive(s_mx);
}

static bool printable(const String &n) {
  String l = n;
  l.toLowerCase();
  return l.endsWith(".3mf") || l.endsWith(".gcode");
}

// "Jan 02 13:45" (this year) or "Jan 02  2024" -> sortable number, 0 if unknown
static uint32_t date_key(const char *mon, int day, const char *ty) {
  static const char *M = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *p = strstr(M, mon);
  if (!p || strlen(mon) != 3) return 0;
  int m = (p - M) / 3 + 1, y, hh = 0, mm = 0;
  if (strchr(ty, ':')) {
    sscanf(ty, "%d:%d", &hh, &mm);
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    y = now > 1700000000 ? tm.tm_year + 1900 : 2000;
    if (now > 1700000000 && m > tm.tm_mon + 1) y--;   // a future month means last year
  } else {
    y = atoi(ty);
  }
  return ((((uint32_t)(y - 2000) * 13 + m) * 32 + day) * 24 + hh) * 60 + mm;
}

// One LIST line. Unix style: "-rw-r--r-- 1 user group 12345 Jan 02 13:45 name with spaces"
static bool parse_line(const String &line, String &name, uint32_t &size, uint32_t &key) {
  size = 0;
  key = 0;
  if (line.length() < 2) return false;
  char c = line[0];
  if (c == 'd' || c == 'l') return false;   // folders, links
  if (c != '-') { name = line; return true; }   // not ls -l: treat as a bare name
  const char *s = line.c_str();
  const char *f[8];
  int n = 0;
  const char *q = s;
  while (*q && n < 8) {
    while (*q == ' ') q++;
    f[n++] = q;
    while (*q && *q != ' ') q++;
  }
  while (*q == ' ') q++;
  if (n < 8 || !*q) return false;
  name = q;
  size = strtoul(f[4], nullptr, 10);
  char mon[4] = {0}, ty[8] = {0};
  strncpy(mon, f[5], 3);
  int i = 0;
  while (f[7][i] && f[7][i] != ' ' && i < 7) { ty[i] = f[7][i]; i++; }
  key = date_key(mon, atoi(f[6]), ty);
  return true;
}

static void list_task(void *) {
  SdFile *tmp = (SdFile *)heap_caps_calloc(SD_MAX_FILES, sizeof(SdFile), MALLOC_CAP_SPIRAM);
  uint32_t *keys = (uint32_t *)heap_caps_calloc(SD_MAX_FILES, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
  uint16_t *idx = (uint16_t *)heap_caps_calloc(SD_MAX_FILES, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  int n = 0;
  Ftps *f = nullptr;
  if (!tmp || !keys || !idx || !s_files) {
    set_status("SD card: out of memory");
  } else {
    set_status("Connecting to the printer...");
    f = new Ftps();
    if (!f->connect(printer_host(), "bblp", g_cfg.access_code.c_str())) {
      set_status("SD card: " + f->last_error());
    } else {
      // Files sent from the slicer land in / (Send) or /cache (LAN print); some firmware also uses /model.
      const char *dirs[] = {"/", "/cache", "/model"};
      bool any_dir = false;
      for (const char *dir : dirs) {
        set_status(String("Reading ") + dir + " ...");
        String list;
        if (!f->list(dir, list)) {
          Serial.printf("[sd] LIST %s failed: %s\n", dir, f->last_error().c_str());
          continue;
        }
        any_dir = true;
        int s = 0, count = 0;
        while (s < (int)list.length() && n < SD_MAX_FILES) {
          int e = list.indexOf('\n', s);
          if (e < 0) e = list.length();
          String line = list.substring(s, e);
          line.trim();
          s = e + 1;
          String nm;
          uint32_t size, key;
          if (!parse_line(line, nm, size, key) || !printable(nm)) continue;
          int sl = nm.lastIndexOf('/');
          String base = sl >= 0 ? nm.substring(sl + 1) : nm;
          if (base.startsWith(".")) continue;
          // the printer unpacks each started job to /cache/<job>_plate_N.gcode: temporary, not a print file
          if (strcmp(dir, "/cache") == 0 && base.endsWith(".gcode") && base.indexOf("_plate_") > 0) continue;
          String path = strcmp(dir, "/") ? String(dir) + "/" + base : "/" + base;
          if (path.length() >= sizeof(tmp[0].path)) continue;   // too long to pass on anyway
          strcpy(tmp[n].path, path.c_str());
          tmp[n].size = size;
          keys[n] = key;
          n++;
          count++;
        }
        Serial.printf("[sd] %s: %d printable files (%u bytes listed)\n", dir, count, (unsigned)list.length());
      }
      // newest first; files without a date sorted by name at the end
      for (int i = 0; i < n; i++) idx[i] = i;
      std::sort(idx, idx + n, [&](uint16_t a, uint16_t b) {
        if (keys[a] != keys[b]) return keys[a] > keys[b];
        return strcasecmp(tmp[a].path, tmp[b].path) < 0;
      });
      xSemaphoreTake(s_mx, portMAX_DELAY);
      for (int i = 0; i < n; i++) s_files[i] = tmp[idx[i]];
      s_count = n;
      if (!any_dir) s_status = "SD card: " + f->last_error();
      else if (n == 0) s_status = "No .3mf or .gcode files on the SD card";
      else s_status = String(n) + " file" + (n == 1 ? "" : "s") + ", newest first";
      xSemaphoreGive(s_mx);
    }
  }
  delete f;
  free(tmp);
  free(keys);
  free(idx);
  s_busy = false;   // before the version bump, so the UI sees the finished state
  s_ver++;
  vTaskDelete(nullptr);
}

void sd_refresh() {
  init_mx();
  if (s_busy) return;
  if (!s_files) s_files = (SdFile *)heap_caps_calloc(SD_MAX_FILES, sizeof(SdFile), MALLOC_CAP_SPIRAM);
  s_busy = true;
  s_ver++;
  if (xTaskCreatePinnedToCore(list_task, "sdlist", 8192, nullptr, 1, nullptr, 0) != pdPASS) {
    s_busy = false;
    set_status("SD card: out of memory");
  }
}

bool sd_busy() { return s_busy; }
uint32_t sd_version() { return s_ver; }

String sd_status() {
  init_mx();
  xSemaphoreTake(s_mx, portMAX_DELAY);
  String st = s_status;
  xSemaphoreGive(s_mx);
  return st;
}

int sd_snapshot(SdFile *out, int max, String &status) {
  init_mx();
  xSemaphoreTake(s_mx, portMAX_DELAY);
  int n = min(max, s_count);
  if (n > 0) memcpy(out, s_files, n * sizeof(SdFile));
  status = s_status;
  xSemaphoreGive(s_mx);
  return n;
}