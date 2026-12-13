// G-code preview: download -> unzip -> parse -> simplify -> isometric render
#include "gcode_view.h"
#include "ftps.h"
#include "printer.h"
#include "config.h"
#include "board.h"
#include "ui.h"
#include <esp_heap_caps.h>
#include <math.h>
#include <stdarg.h>
#include "miniz.h"   // ROM inflate (tinfl)

// ---------------------------------------------------------------- toolpath store
// Records are int16 pairs. Before projection they are XY in 0.01 mm, afterwards screen pixels.
// x == REC_MARK marks a control record: y == MARK_MOVE starts a new polyline at the next record,
// y == MARK_TOOL | n switches the filament.
#define REC_MARK INT16_MIN
#define MARK_MOVE 0
#define MARK_TOOL 0x100
#define MAX_LAYERS 6000
#define MAX_TOOLS 16
#define OVERLAY_H 78   // progress panel covering the bottom of the preview area

struct Rec { int16_t x, y; };

static Rec *s_rec = nullptr;
static uint32_t s_rec_cap = 0, s_rec_n = 0;
static uint32_t *s_layer_start = nullptr;   // first record of each layer
static float *s_layer_z = nullptr;
static uint8_t *s_layer_tool = nullptr;     // filament in use when the layer starts
static int s_max_layer = 0;
static bool s_truncated = false;
static int32_t s_bx0, s_by0, s_bx1, s_by1;  // XY bounding box, 0.01 mm
static float s_z0, s_z1;
static uint32_t s_tool_rgb[MAX_TOOLS];
static int s_tool_cfg = 0;                  // colours found in the file header

static uint16_t *s_pv[2] = {nullptr, nullptr};
static int s_pv_back = 0;
static char s_status[112] = "Waiting for a print";

// ---------------------------------------------------------------- parser state
static struct {
  float x, y, z, e;
  bool abs_xyz, abs_e;
  int layer, marker_layer;
  bool m73;               // file has "M73 L<n>" layer numbers (Bambu) - use them
  int tool;
  bool pen_up, has_pend;
  int16_t ax, ay, px, py; // last stored point (anchor) and pending point
  int tol2;               // max deviation squared, (0.01 mm)^2
  bool lean;              // big file: leave out features hidden inside the part
  bool hidden;            // current ";FEATURE:" is one of those
  int hdr_layers;         // "; total layer number: N" from the file header (0 = unknown)
  char line[200];
  int len;
  bool overlong;
} P;

static void reset_store() {
  s_rec_n = 0;
  s_max_layer = 0;
  s_truncated = false;
  s_bx0 = s_by0 = INT32_MAX;
  s_bx1 = s_by1 = INT32_MIN;
  s_z0 = 1e9f;
  s_z1 = -1e9f;
  s_tool_cfg = 0;
  static const uint32_t def[4] = {0x00AE42, 0x3B82F6, 0xF5A623, 0xE5484D};
  for (int i = 0; i < MAX_TOOLS; i++) s_tool_rgb[i] = def[i & 3];
  memset(&P, 0, sizeof(P));
  P.abs_xyz = true;
  P.abs_e = true;
  P.pen_up = true;
  P.tol2 = 8 * 8;
}

static inline void put(int16_t x, int16_t y) {
  if (s_rec_n >= s_rec_cap) { s_truncated = true; return; }
  s_rec[s_rec_n++] = {x, y};
}

static inline void bbox(int16_t x, int16_t y) {
  if (x < s_bx0) s_bx0 = x;
  if (x > s_bx1) s_bx1 = x;
  if (y < s_by0) s_by0 = y;
  if (y > s_by1) s_by1 = y;
}

static void flush_pending() {
  if (!P.has_pend) return;
  put(P.px, P.py);
  P.ax = P.px;
  P.ay = P.py;
  P.has_pend = false;
}

static void open_layers(int n) {
  if (n >= MAX_LAYERS) n = MAX_LAYERS - 1;
  for (int k = s_max_layer + 1; k <= n; k++) {
    s_layer_start[k] = s_rec_n;
    s_layer_tool[k] = P.tool;
    s_layer_z[k] = P.z;
  }
  if (n > s_max_layer) s_max_layer = n;
  if (P.z < s_z0) s_z0 = P.z;
  if (P.z > s_z1) s_z1 = P.z;
}

static void set_layer(int n) {
  if (n == P.layer) return;
  flush_pending();
  P.pen_up = true;
  P.layer = n;
}

static inline int16_t q(float v) {
  float f = v * 100.0f;
  if (f > 32000) f = 32000;
  if (f < -32000) f = -32000;
  return (int16_t)lroundf(f);
}

// one extruding XY segment
static void seg(float x0, float y0, float x1, float y1) {
  if (P.layer < 1 || P.layer >= MAX_LAYERS || s_truncated) return;   // layer 0 = start G-code (purge line)
  if (P.layer > s_max_layer) open_layers(P.layer);
  else if (P.z > s_z1) s_z1 = P.z;
  if (P.hidden) {   // not stored; the next visible segment starts a new stroke
    flush_pending();
    P.pen_up = true;
    return;
  }
  int16_t sx = q(x0), sy = q(y0), cx = q(x1), cy = q(y1);
  int16_t lx = P.has_pend ? P.px : P.ax, ly = P.has_pend ? P.py : P.ay;
  if (P.pen_up || abs(lx - sx) > 2 || abs(ly - sy) > 2) {
    flush_pending();
    put(REC_MARK, MARK_MOVE);
    put(sx, sy);
    bbox(sx, sy);
    P.ax = sx;
    P.ay = sy;
    P.pen_up = false;
  }
  bbox(cx, cy);
  if (!P.has_pend) { P.px = cx; P.py = cy; P.has_pend = true; return; }
  // drop the pending point if it lies (almost) on the straight line anchor -> new point
  int32_t dx = cx - P.ax, dy = cy - P.ay;
  int32_t bx = P.px - P.ax, by = P.py - P.ay;
  int64_t l2 = (int64_t)dx * dx + (int64_t)dy * dy;
  bool drop = false;
  if (l2 > 0) {
    int64_t dot = (int64_t)bx * dx + (int64_t)by * dy;
    int64_t cr = (int64_t)bx * dy - (int64_t)by * dx;
    drop = dot >= 0 && dot <= l2 && cr * cr <= (int64_t)P.tol2 * l2;
  }
  if (!drop) {
    put(P.px, P.py);
    P.ax = P.px;
    P.ay = P.py;
  }
  P.px = cx;
  P.py = cy;
}

// ---------------------------------------------------------------- G-code lines
static inline float num(const char *&p) {
  bool neg = false;
  if (*p == '-') { neg = true; p++; }
  else if (*p == '+') p++;
  float v = 0;
  while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
  if (*p == '.') {
    p++;
    float f = 0.1f;
    while (*p >= '0' && *p <= '9') { v += (*p++ - '0') * f; f *= 0.1f; }
  }
  return neg ? -v : v;
}

static uint32_t hexcol(const char *p) {
  uint32_t v = 0;
  for (int i = 0; i < 6; i++) {
    char c = p[i];
    int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
    if (d < 0) return 0xFFFFFFFF;
    v = (v << 4) | d;
  }
  return v;
}

static void parse_comment(const char *p) {
  while (*p == ';' || *p == ' ') p++;
  if (!strncmp(p, "CHANGE_LAYER", 12) || !strncmp(p, "LAYER_CHANGE", 12) || !strncmp(p, "LAYER:", 6)) {
    P.marker_layer++;
    if (!P.m73) set_layer(P.marker_layer);
    return;
  }
  if (!strncmp(p, "FEATURE:", 8)) {
    // Bambu/Orca feature names. Inner walls and infill are covered by the outer wall in the
    // side view but make up about two thirds of the toolpath.
    const char *f = p + 8;
    while (*f == ' ') f++;
    P.hidden = P.lean && (!strncmp(f, "Inner wall", 10) || !strncmp(f, "Sparse infill", 13) ||
                          !strncmp(f, "Internal solid infill", 21) || !strncmp(f, "Gap infill", 10) ||
                          !strncmp(f, "Internal Bridge", 15));
    return;
  }
  if (!strncmp(p, "total layer number", 18)) {
    const char *c = strchr(p, ':');
    if (c) { c++; while (*c == ' ') c++; P.hdr_layers = (int)num(c); }
    return;
  }
  if (!strncmp(p, "filament_colour", 15)) {
    const char *h = strchr(p, '=');
    if (!h) return;
    int n = 0;
    while (*h && n < MAX_TOOLS) {
      h = strchr(h, '#');
      if (!h) break;
      uint32_t c = hexcol(h + 1);
      if (c != 0xFFFFFFFF) s_tool_rgb[n++] = c;
      h++;
    }
    if (n) s_tool_cfg = n;
  }
}

static void move(bool arc, bool cw, const char *p) {
  float nx = P.x, ny = P.y, nz = P.z, I = 0, J = 0;
  bool has_e = false;
  float ev = 0;
  while (*p) {
    char c = *p++;
    if (c == ' ') continue;
    if (c >= 'a' && c <= 'z') c -= 32;
    if ((c < 'A' || c > 'Z')) continue;
    float v = num(p);
    switch (c) {
      case 'X': nx = P.abs_xyz ? v : P.x + v; break;
      case 'Y': ny = P.abs_xyz ? v : P.y + v; break;
      case 'Z': nz = P.abs_xyz ? v : P.z + v; break;
      case 'E': has_e = true; ev = v; break;
      case 'I': I = v; break;
      case 'J': J = v; break;
    }
  }
  float de = 0;
  if (has_e) {
    de = P.abs_e ? ev - P.e : ev;
    P.e = P.abs_e ? ev : P.e + ev;
  }
  P.z = nz;
  bool extrude = de > 0.00001f && (nx != P.x || ny != P.y || arc);
  if (extrude) {
    if (!arc) seg(P.x, P.y, nx, ny);
    else {
      float cx = P.x + I, cy = P.y + J, r = sqrtf(I * I + J * J);
      float a0 = atan2f(P.y - cy, P.x - cx), a1 = atan2f(ny - cy, nx - cx);
      float sw = a1 - a0;
      if (cw) { if (sw >= 0) sw -= 2 * (float)M_PI; }
      else if (sw <= 0) sw += 2 * (float)M_PI;
      int n = (int)ceilf(fabsf(sw) * r / 1.0f);
      n = constrain(n, 1, 72);
      float px = P.x, py = P.y;
      for (int i = 1; i <= n; i++) {
        float a = a0 + sw * i / n;
        float qx = i == n ? nx : cx + r * cosf(a), qy = i == n ? ny : cy + r * sinf(a);
        seg(px, py, qx, qy);
        px = qx;
        py = qy;
      }
    }
  }
  P.x = nx;
  P.y = ny;
}

static void parse_line(char *l) {
  while (*l == ' ' || *l == '\t') l++;
  if (*l == ';') { parse_comment(l); return; }
  char *c = strchr(l, ';');
  if (c) *c = 0;
  char k = *l;
  if (k == 'G' || k == 'g') {
    const char *p = l + 1;
    int g = (int)num(p);
    switch (g) {
      case 0: case 1: move(false, false, p); break;
      case 2: case 3: move(true, g == 2, p); break;
      case 90: P.abs_xyz = true; break;
      case 91: P.abs_xyz = false; break;
      case 92:
        while (*p) {
          char a = *p++;
          if (a == 'E') P.e = num(p);
          else if (a == 'X') P.x = num(p);
          else if (a == 'Y') P.y = num(p);
          else if (a == 'Z') P.z = num(p);
        }
        break;
    }
  } else if (k == 'M' || k == 'm') {
    const char *p = l + 1;
    int m = (int)num(p);
    if (m == 82) P.abs_e = true;
    else if (m == 83) P.abs_e = false;
    else if (m == 73) {
      const char *L = strchr(p, 'L');
      if (L) {
        L++;
        P.m73 = true;
        set_layer((int)num(L));
      }
    }
  } else if (k == 'T' || k == 't') {
    if (l[1] >= '0' && l[1] <= '9') {
      const char *p = l + 1;
      int t = (int)num(p);
      if (t >= 0 && t < MAX_TOOLS && t != P.tool) {
        flush_pending();
        P.tool = t;
        P.pen_up = true;
        if (P.layer >= 1 && s_max_layer >= 1) put(REC_MARK, MARK_TOOL | t);
      }
    }
  }
}

static void feed_text(const char *d, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char ch = d[i];
    if (ch == '\n') {
      if (!P.overlong) { P.line[P.len] = 0; parse_line(P.line); }
      P.len = 0;
      P.overlong = false;
    } else if (ch != '\r') {
      if (P.len < (int)sizeof(P.line) - 1) P.line[P.len++] = ch;
      else if (P.line[0] != ';') P.overlong = true;   // long comments (thumbnails, config) are fine to cut
    }
  }
}

// ---------------------------------------------------------------- status / UI
static void set_status(bool clear, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s_status, sizeof(s_status), fmt, ap);
  va_end(ap);
  lvgl_lock();
  ui_preview_status(s_status, clear);
  lvgl_unlock();
}

const char *gcode_view_status() { return s_status; }

// ---------------------------------------------------------------- download (zip streaming)
static uint32_t le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t le64(const uint8_t *p) { return le32(p) | ((uint64_t)le32(p + 4) << 32); }

struct BufSink { uint8_t *buf; size_t cap, len; };
static bool buf_cb(const uint8_t *d, size_t n, void *u) {
  BufSink *s = (BufSink *)u;
  size_t t = min(n, s->cap - s->len);
  memcpy(s->buf + s->len, d, t);
  s->len += t;
  return s->len < s->cap;
}

struct GcStream {
  int method;              // -1 plain text file, 0 stored, 8 deflate
  bool zipped;
  uint8_t hdr[30];
  uint32_t hdr_got, skip;
  uint32_t left, total, got;
  tinfl_decompressor *inf;
  uint8_t *dict;
  size_t dict_pos;
  bool done, err;
  uint32_t last_ui;
};

static bool inflate_feed(GcStream &s, const uint8_t *p, size_t n, bool last) {
  for (;;) {
    size_t in = n, out = TINFL_LZ_DICT_SIZE - s.dict_pos;
    tinfl_status st = tinfl_decompress(s.inf, p, &in, s.dict, s.dict + s.dict_pos, &out, last ? 0 : TINFL_FLAG_HAS_MORE_INPUT);
    p += in;
    n -= in;
    if (out) feed_text((const char *)s.dict + s.dict_pos, out);
    s.dict_pos = (s.dict_pos + out) & (TINFL_LZ_DICT_SIZE - 1);
    if (st == TINFL_STATUS_DONE) { s.done = true; return true; }
    if (st < 0) { s.err = true; return false; }
    if (st == TINFL_STATUS_NEEDS_MORE_INPUT && n == 0) return true;
  }
}

static bool stream_cb(const uint8_t *d, size_t n, void *u) {
  GcStream &s = *(GcStream *)u;
  while (n > 0 && !s.done && !s.err) {
    if (s.zipped && s.hdr_got < 30) {
      size_t t = min<size_t>(n, 30 - s.hdr_got);
      memcpy(s.hdr + s.hdr_got, d, t);
      s.hdr_got += t; d += t; n -= t;
      if (s.hdr_got == 30) {
        if (le32(s.hdr) != 0x04034b50) { s.err = true; break; }
        s.skip = le16(s.hdr + 26) + le16(s.hdr + 28);
      }
      continue;
    }
    if (s.skip) {
      size_t t = min<size_t>(n, s.skip);
      s.skip -= t; d += t; n -= t;
      continue;
    }
    size_t t = s.zipped ? min<size_t>(n, s.left) : n;
    s.left -= s.zipped ? t : 0;
    s.got += t;
    if (s.method == 8) inflate_feed(s, d, t, s.zipped && s.left == 0);
    else feed_text((const char *)d, t);
    d += t; n -= t;
    if (s.zipped && s.left == 0) s.done = true;
  }
  if (millis() - s.last_ui > 400 && s.total) {
    s.last_ui = millis();
    set_status(false, "Loading print preview... %u%%", (unsigned)((uint64_t)s.got * 100 / s.total));
  }
  return !s.done && !s.err && !s_truncated;
}

static String basename(const String &p) {
  int i = p.lastIndexOf('/');
  return i >= 0 ? p.substring(i + 1) : p;
}

// The P1S keeps LAN/cloud jobs on the SD card; where depends on how the job was sent.
static String find_file(Ftps &f, const String &gcode_file, const String &job, uint32_t &size) {
  String cands[12];
  int n = 0;
  String gf = gcode_file;
  // When a job starts the printer extracts the plate's G-code to /cache/<job>_plate_<N>.gcode.
  // Use that first: it is plain text, and the printer's FTP server has no REST (502), so the
  // .3mf (whose zip directory sits at the end) cannot be read without downloading all of it.
  String plate;
  int pi = gf.lastIndexOf("plate_");
  if (pi >= 0) {
    int e = pi + 6;
    while (e < (int)gf.length() && isdigit((unsigned char)gf[e])) e++;
    if (e > pi + 6) plate = gf.substring(pi + 6, e);
  }
  if (job.length() && plate.isEmpty()) {
    // The printer reports only the .3mf name, not which plate it prints, and older
    // plates of the same project stay in /cache. Take the most recently extracted one.
    String best_path, best_time;
    for (int k = 1; k <= 16; k++) {
      String p = "/cache/" + job + "_plate_" + String(k) + ".gcode";
      uint32_t sz;
      if (!f.size(p, sz)) continue;
      String t;
      if (!f.mdtm(p, t)) t = "";
      Serial.printf("[gcode] candidate %s (%u bytes, %s)\n", p.c_str(), (unsigned)sz, t.c_str());
      if (best_path.isEmpty() || t > best_time) { best_path = p; best_time = t; size = sz; }
    }
    if (best_path.length()) return best_path;
  }
  if (job.length() && plate.length()) cands[n++] = "/cache/" + job + "_plate_" + plate + ".gcode";
  bool gf_file = (gf.endsWith(".3mf") || gf.endsWith(".gcode")) && gf.indexOf("/Metadata/") < 0 && !gf.startsWith("/data/");
  if (gf_file) {
    cands[n++] = gf.startsWith("/") ? gf : "/" + gf;
    cands[n++] = "/cache/" + basename(gf);
  }
  if (job.length()) {
    cands[n++] = "/cache/" + job + ".3mf";
    cands[n++] = "/" + job + ".3mf";
    cands[n++] = "/cache/" + job + ".gcode.3mf";
    cands[n++] = "/" + job + ".gcode.3mf";
    cands[n++] = "/" + job + ".gcode";
  }
  for (int i = 0; i < n; i++) {
    if (f.size(cands[i], size)) return cands[i];
  }
  // fall back to a directory listing: a .3mf whose name contains the job name
  if (job.length()) {
    const char *dirs[2] = {"/cache", "/"};
    for (const char *dir : dirs) {
      String list;
      if (!f.nlst(dir, list)) continue;
      int s = 0;
      while (s < (int)list.length()) {
        int e = list.indexOf('\n', s);
        if (e < 0) e = list.length();
        String name = list.substring(s, e);
        name.trim();
        s = e + 1;
        String bn = basename(name);
        bool extracted = name.endsWith(".gcode") && bn.startsWith(job + "_plate_");
        if (!extracted && (!name.endsWith(".3mf") || bn.indexOf(job) < 0)) continue;
        String path = name.startsWith("/") ? name : (strcmp(dir, "/") ? String(dir) + "/" + name : "/" + name);
        if (f.size(path, size)) return path;
      }
    }
  }
  return "";
}

struct ZipEntry { String name; uint32_t method; uint64_t comp, uncomp, offset; };

static bool zip_find_gcode(Ftps &f, const String &path, uint32_t size, const String &gcode_file, ZipEntry &out) {
  const size_t TAIL = 64 * 1024;
  BufSink t = {(uint8_t *)heap_caps_malloc(TAIL, MALLOC_CAP_SPIRAM), min<size_t>(TAIL, size), 0};
  if (!t.buf) return false;
  uint32_t tail_off = size - t.cap;
  bool ok = f.retr(path, tail_off, buf_cb, &t) && t.len == t.cap;
  uint8_t *cd = nullptr;
  size_t cd_len = 0;
  bool cd_alloc = false;
  if (ok) {
    ok = false;
    for (int i = (int)t.len - 22; i >= 0 && i >= (int)t.len - 22 - 65535; i--) {
      if (le32(t.buf + i) != 0x06054b50) continue;
      uint64_t cd_size = le32(t.buf + i + 12), cd_off = le32(t.buf + i + 16);
      if (cd_off == 0xFFFFFFFF && i >= 20 && le32(t.buf + i - 20) == 0x07064b50) {
        uint64_t z = le64(t.buf + i - 20 + 8);
        if (z >= tail_off && z - tail_off + 56 <= t.len && le32(t.buf + (z - tail_off)) == 0x06064b50) {
          cd_size = le64(t.buf + (z - tail_off) + 40);
          cd_off = le64(t.buf + (z - tail_off) + 48);
        }
      }
      if (cd_size > 2 * 1024 * 1024 || cd_off + cd_size > size) break;
      if (cd_off >= tail_off) {
        cd = t.buf + (cd_off - tail_off);
        cd_len = cd_size;
      } else {
        BufSink c = {(uint8_t *)heap_caps_malloc(cd_size, MALLOC_CAP_SPIRAM), (size_t)cd_size, 0};
        if (!c.buf || !f.retr(path, cd_off, buf_cb, &c) || c.len != cd_size) { free(c.buf); break; }
        cd = c.buf;
        cd_len = cd_size;
        cd_alloc = true;
      }
      ok = true;
      break;
    }
  }
  // which plate: gcode_file often names it (".../Metadata/plate_2.gcode")
  String want;
  int pi = gcode_file.indexOf("plate_");
  if (pi >= 0 && gcode_file.endsWith(".gcode")) want = "Metadata/" + gcode_file.substring(pi);
  bool found = false;
  if (ok) {
    size_t p = 0;
    while (p + 46 <= cd_len && le32(cd + p) == 0x02014b50) {
      uint32_t nl = le16(cd + p + 28), el = le16(cd + p + 30), cl = le16(cd + p + 32);
      if (p + 46 + nl + el > cd_len) break;
      ZipEntry e;
      e.method = le16(cd + p + 10);
      e.comp = le32(cd + p + 20);
      e.uncomp = le32(cd + p + 24);
      e.offset = le32(cd + p + 42);
      e.name = String((const char *)cd + p + 46, nl);
      // zip64 extra field
      const uint8_t *x = cd + p + 46 + nl, *xe = x + el;
      while (x + 4 <= xe) {
        uint32_t id = le16(x), sz = le16(x + 2);
        if (id == 1) {
          const uint8_t *v = x + 4;
          if (e.uncomp == 0xFFFFFFFF) { e.uncomp = le64(v); v += 8; }
          if (e.comp == 0xFFFFFFFF) { e.comp = le64(v); v += 8; }
          if (e.offset == 0xFFFFFFFF) { e.offset = le64(v); }
        }
        x += 4 + sz;
      }
      bool is_gcode = e.name.startsWith("Metadata/plate_") && e.name.endsWith(".gcode");
      if (is_gcode && (want.isEmpty() || e.name == want || !found)) {
        out = e;
        found = true;
        if (want.isEmpty() || e.name == want) break;
      }
      p += 46 + nl + el + cl;
    }
  }
  if (cd_alloc) free(cd);
  free(t.buf);
  return found;
}

// ---------------------------------------------------------------- projection + render
static const float AZ = 30.0f * (float)M_PI / 180.0f;   // view rotation around Z
static const float EL = 15.0f * (float)M_PI / 180.0f;   // camera elevation: low, a side view

// After projection a record holds screen pixels: y as is, x in bits 0-10 and, in bits 11-14,
// the light level (0-15) of the segment that ends at this point. The level comes from the
// segment's direction against a light from the front left (walls facing it are bright),
// scaled down a little towards the bottom of the model. A depth buffer hides the far side.
#define REC_X(r) ((r).x & 0x7FF)
#define REC_SHADE(r) (((r).x >> 11) & 0xF)
static const float AMBIENT = 0.28f;
static float s_sc, s_oy, s_tmin, s_tscale;   // screen scale/offset and depth -> 0..254 mapping
static uint8_t *s_zbuf = nullptr;            // PV_W x PV_H depth, 255 = empty

static void project() {
  float ca = cosf(AZ), sa = sinf(AZ), ce = cosf(EL), se = sinf(EL);
  float x0 = s_bx0 * 0.01f, x1 = s_bx1 * 0.01f, y0 = s_by0 * 0.01f, y1 = s_by1 * 0.01f;
  float umin = 1e9f, umax = -1e9f, vmin = 1e9f, vmax = -1e9f, tmin = 1e9f, tmax = -1e9f;
  for (int i = 0; i < 8; i++) {
    float x = (i & 1) ? x1 : x0, y = (i & 2) ? y1 : y0, z = (i & 4) ? s_z1 : s_z0;
    float d = x * sa + y * ca;
    float u = x * ca - y * sa, v = z * ce + d * se, t = d * ce - z * se;
    umin = min(umin, u); umax = max(umax, u);
    vmin = min(vmin, v); vmax = max(vmax, v);
    tmin = min(tmin, t); tmax = max(tmax, t);
  }
  const float M = 14;
  float aw = PV_W - 2 * M, ah = PV_H - OVERLAY_H - 2 * M;
  float sc = min(aw / max(umax - umin, 1.0f), ah / max(vmax - vmin, 1.0f));
  sc = min(sc, 14.0f);   // tiny parts: don't blow up past 14 px/mm
  float ox = PV_W / 2 - sc * (umin + umax) / 2;
  float oy = M + (ah - sc * (vmax - vmin)) / 2 + sc * vmax;   // sy = oy - sc * v
  s_sc = sc;
  s_oy = oy;
  s_tmin = tmin;
  s_tscale = 254.0f / max(tmax - tmin, 0.01f);
  // light from the front left, in the (u, d) plane: d < 0 is towards the viewer
  const float LU = -0.51f, LD = -0.86f;
  float zr = max(s_z1 - s_z0, 0.01f);
  for (int L = 1; L <= s_max_layer; L++) {
    uint32_t a = s_layer_start[L], b = L < s_max_layer ? s_layer_start[L + 1] : s_rec_n;
    float z = s_layer_z[L], zc = z * ce;
    float hgt = 0.8f + 0.2f * (z - s_z0) / zr;
    bool pen = false;
    float pu = 0, pd = 0;
    for (uint32_t i = a; i < b; i++) {
      Rec &r = s_rec[i];
      if (r.x == REC_MARK) {
        if (!(r.y & MARK_TOOL)) pen = false;
        continue;
      }
      float x = r.x * 0.01f, y = r.y * 0.01f;
      float u = x * ca - y * sa, d = x * sa + y * ca;
      int shade = 15;
      if (pen) {
        float du = u - pu, dd = d - pd, l = sqrtf(du * du + dd * dd);
        if (l > 1e-4f) {
          float lam = fabsf((dd * LU - du * LD) / l);   // |normal . light|, normal = (dd, -du)
          shade = (int)lroundf((AMBIENT + (1 - AMBIENT) * lam) * hgt * 15);
        }
      }
      pu = u;
      pd = d;
      pen = true;
      int sx = constrain((int)lroundf(ox + sc * u), 0, 0x7FF);
      r.x = (int16_t)((constrain(shade, 0, 15) << 11) | sx);
      r.y = (int16_t)lroundf(oy - sc * (zc + d * se));
    }
  }
}

static inline uint16_t rgb565(uint32_t c) {
  return ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
}
static uint32_t scale_rgb(uint32_t c, float f) {
  int r = min(255, (int)(((c >> 16) & 255) * f)), g = min(255, (int)(((c >> 8) & 255) * f)), b = min(255, (int)((c & 255) * f));
  return (r << 16) | (g << 8) | b;
}
static uint32_t mix_rgb(uint32_t a, uint32_t b, float t) {
  int r = ((a >> 16) & 255) * (1 - t) + ((b >> 16) & 255) * t;
  int g = ((a >> 8) & 255) * (1 - t) + ((b >> 8) & 255) * t;
  int bb = (a & 255) * (1 - t) + (b & 255) * t;
  return (r << 16) | (g << 8) | bb;
}

#define SHADES 16
static uint16_t s_lut[MAX_TOOLS][SHADES], s_hi[MAX_TOOLS][SHADES], s_ghost[SHADES];
static const uint16_t BG565 = 0x0882;        // ~#0E1115
static const uint32_t GHOST_RGB = 0x8C96AA;  // not printed yet: cool grey

static void build_lut() {
  for (int s = 0; s < SHADES; s++) s_ghost[s] = rgb565(scale_rgb(GHOST_RGB, 0.12f + 0.88f * s / (SHADES - 1)));
  for (int t = 0; t < MAX_TOOLS; t++) {
    uint32_t c = s_tool_rgb[t];
    int lum = (((c >> 16) & 255) * 3 + ((c >> 8) & 255) * 6 + (c & 255)) / 10;
    if (lum < 90) c = mix_rgb(c, 0x9AA3AD, (90 - lum) / 90.0f);   // keep black/dark filament visible
    uint32_t hi = mix_rgb(c, 0xFFFFFF, 0.6f);
    for (int s = 0; s < SHADES; s++) {
      float f = 0.15f + 0.95f * s / (SHADES - 1);
      s_lut[t][s] = rgb565(scale_rgb(c, f));
      s_hi[t][s] = rgb565(scale_rgb(hi, 0.55f + 0.5f * s / (SHADES - 1)));
    }
  }
}

// depth (0 near .. 254 far) of a projected point on layer z
static inline int depth_q(int sy, float z, float ce, float se) {
  float v = (s_oy - sy) / s_sc;
  float d = (v - z * ce) / se;
  int q = (int)((d * ce - z * se - s_tmin) * s_tscale);
  return constrain(q, 0, 254);
}

// Bresenham with depth test; two pixels tall so layers close up. Farther pixels get darker.
static void line_z(uint16_t *b, int x0, int y0, int q0, int x1, int y1, int q1, const uint16_t *lut, int shade) {
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
  int n = max(dx, -dy), i = 0;
  for (;;) {
    int q = n ? q0 + (q1 - q0) * i / n : q0;
    int s = shade - (shade * q * 5) / (254 * 16);   // up to ~30% darker at the back
    uint16_t c = lut[s < 0 ? 0 : s];
    for (int k = 0; k < 2; k++) {
      int yy = y0 + k;
      if ((unsigned)x0 < PV_W && (unsigned)yy < PV_H) {
        uint8_t &zb = s_zbuf[yy * PV_W + x0];
        if (q <= zb) { zb = (uint8_t)q; b[yy * PV_W + x0] = c; }
      }
    }
    if (x0 == x1 && y0 == y1) break;
    int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
    i++;
  }
}

enum { M_GHOST, M_DONE, M_CURRENT };
static void draw_layer(uint16_t *b, int L, int mode) {
  float ce = cosf(EL), se = sinf(EL), z = s_layer_z[L];
  uint32_t from = s_layer_start[L], to = L < s_max_layer ? s_layer_start[L + 1] : s_rec_n;
  int tool = s_layer_tool[L];
  bool pen = false;
  int lx = 0, ly = 0, lq = 0;
  for (uint32_t i = from; i < to; i++) {
    Rec r = s_rec[i];
    if (r.x == REC_MARK) {
      if (r.y & MARK_TOOL) tool = r.y & 0xFF;
      else pen = false;
      continue;
    }
    int x = REC_X(r), q = depth_q(r.y, z, ce, se);
    if (pen) {
      const uint16_t *lut = mode == M_GHOST ? s_ghost : mode == M_CURRENT ? s_hi[tool] : s_lut[tool];
      line_z(b, lx, ly, lq, x, r.y, q, lut, REC_SHADE(r));
    }
    lx = x;
    ly = r.y;
    lq = q;
    pen = true;
  }
}

static void render(uint16_t *b, int layer, bool finished) {
  for (int i = 0; i < PV_W * PV_H; i++) b[i] = BG565;
  memset(s_zbuf, 255, PV_W * PV_H);
  int upto = finished ? s_max_layer : min(layer, s_max_layer);
  for (int L = 1; L <= s_max_layer; L++)
    draw_layer(b, L, L > upto ? M_GHOST : (!finished && L == layer) ? M_CURRENT : M_DONE);
}

// ---------------------------------------------------------------- job loading
// How to fit a G-code file of this size into the toolpath buffer on the first download
// (running out of space means downloading it again, ~1 minute per 5 MB).
// A Bambu G-code needs 26-45 records per KB with everything kept (more for detailed parts),
// and 9-18 per KB without the hidden features. Tolerance helps little: walls are curves.
// Plan for the dense case: a lean preview of a small file looks almost the same.
static void plan_fit(uint64_t gcode_bytes) {
  uint64_t kb = gcode_bytes / 1024, room = (uint64_t)s_rec_cap * 85 / 100;
  P.lean = kb * 48 > room;
  P.tol2 = kb * 18 > room ? 16 * 16 : 8 * 8;
}

enum { LOAD_FAIL = 0, LOAD_OK = 1, LOAD_INCOMPLETE = -1 };
static int load_job(const String &gcode_file, const String &job, int expect_layers) {
  bool incomplete = false;
  reset_store();
  set_status(true, "Loading print preview...");
  Ftps *f = new Ftps();
  bool ok = false;
  GcStream *st = nullptr;
  do {
    if (!f->connect(printer_host(), "bblp", g_cfg.access_code.c_str())) {
      set_status(true, "Preview: %s", f->last_error().c_str());
      break;
    }
    uint32_t size = 0;
    String path = find_file(*f, gcode_file, job, size);
    if (path.isEmpty()) { set_status(true, "Preview: print file not found on the printer's SD card"); break; }
    Serial.printf("[gcode] %s (%u bytes)\n", path.c_str(), (unsigned)size);
    st = (GcStream *)heap_caps_calloc(1, sizeof(GcStream), MALLOC_CAP_SPIRAM);
    if (!st) break;
    uint32_t start = 0;
    if (path.endsWith(".3mf")) {
      ZipEntry e;
      if (!zip_find_gcode(*f, path, size, gcode_file, e)) {
        if (f->last_error().indexOf("REST") >= 0) set_status(true, "Preview: printer cannot seek in %s", basename(path).c_str());
        else set_status(true, "Preview: no G-code inside %s", basename(path).c_str());
        break;
      }
      Serial.printf("[gcode] entry %s method %u, %llu -> %llu bytes\n", e.name.c_str(), (unsigned)e.method, e.comp, e.uncomp);
      if (e.method != 0 && e.method != 8) { set_status(true, "Preview: unsupported compression"); break; }
      st->zipped = true;
      st->method = e.method;
      st->left = st->total = (uint32_t)e.comp;
      start = (uint32_t)e.offset;
      plan_fit(e.uncomp);
      if (st->method == 8) {
        st->inf = (tinfl_decompressor *)heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM);
        st->dict = (uint8_t *)heap_caps_malloc(TINFL_LZ_DICT_SIZE, MALLOC_CAP_SPIRAM);
        if (!st->inf || !st->dict) break;
        tinfl_init(st->inf);
      }
    } else {
      st->method = -1;
      st->total = size;
      plan_fit(size);
    }
    // If the toolpath still doesn't fit, start over leaner (then coarser) rather than
    // showing a model with its top cut off.
    GcStream tmpl = *st;
    bool r = false;
    for (int attempt = 0; attempt < 3; attempt++) {
      int tol2 = P.tol2;
      bool lean = P.lean;
      reset_store();
      P.tol2 = tol2;
      P.lean = lean;
      *st = tmpl;
      if (st->inf) tinfl_init(st->inf);
      st->dict_pos = 0;
      // The printer drops the control connection when a download is cut short, so start fresh.
      if ((attempt > 0 || !f->connected()) && !f->connect(printer_host(), "bblp", g_cfg.access_code.c_str())) { r = false; break; }
      uint32_t t0 = millis();
      r = f->retr(path, start, stream_cb, st);
      if (st->err || (!r && !st->done)) break;
      feed_text("\n", 1);
      flush_pending();
      Serial.printf("[gcode] parsed in %u ms: %u records, %d layers, tol %.2f mm%s%s\n", (unsigned)(millis() - t0),
                    (unsigned)s_rec_n, s_max_layer, sqrtf((float)P.tol2) / 100, P.lean ? ", outer surfaces only" : "",
                    s_truncated ? " (full)" : "");
      if (!s_truncated) break;
      if (!P.lean) P.lean = true;   // drop hidden features first: that frees about two thirds
      else P.tol2 *= 4;            // then double the tolerance
    }
    if (st->err) { set_status(true, "Preview: file is damaged"); break; }
    if (!r && !st->done) { set_status(true, "Preview: %s", f->last_error().c_str()); break; }
    // The printer unpacks /cache/<job>_plate_N.gcode while the print starts; reading it too early
    // gives only the first layers. Compare with the layer count the file (or the printer) announces.
    int want = P.hdr_layers > 0 ? P.hdr_layers : expect_layers - 1;   // printer count: allow off-by-one
    if (!s_truncated && want > 0 && s_max_layer < want) {
      Serial.printf("[gcode] file incomplete: %d of %d layers\n", s_max_layer, want);
      set_status(true, "Loading print preview... (printer is still preparing the file)");
      incomplete = true;
      break;
    }
    if (s_rec_n == 0 || s_max_layer == 0) { set_status(true, "Preview: no toolpath found in the file"); break; }
    ok = true;
  } while (false);
  if (st) { free(st->inf); free(st->dict); free(st); }
  delete f;
  if (!ok) return incomplete ? LOAD_INCOMPLETE : LOAD_FAIL;
  project();
  build_lut();
  return LOAD_OK;
}

// ---------------------------------------------------------------- task
static void push_frame(uint16_t *b) {
  lvgl_lock();
  ui_preview_frame(b, PV_W, PV_H);
  lvgl_unlock();
}

static void view_task(void *) {
  String loaded_key, failed_key;
  int fails = 0, waits = 0;
  uint32_t next_try = 0;
  int shown_layer = -1;
  bool shown_fin = false, shown = false;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(700));
    PrinterState s;
    printer_snapshot(s);
    if (!s.mqtt_connected) continue;
    bool active = s.is_printing() || s.gcode_state == "FINISH" || s.gcode_state == "FAILED";
    if (!active || (s.gcode_file.isEmpty() && s.job_name.isEmpty())) {
      if (shown || strcmp(s_status, "No active print")) { shown = false; set_status(true, "No active print"); }
      continue;
    }
    // Another plate of the same project has the same file and job name; the layer count tells them apart.
    // It arrives a little after the job starts: wait for it rather than download the file twice.
    if (s.total_layers <= 0 && s.gcode_state == "PREPARE") continue;
    String key = s.gcode_file + "|" + s.job_name + "|" + String(s.total_layers);
    if (key != loaded_key) {
      if (key == failed_key && (fails >= 4 || (int32_t)(millis() - next_try) < 0)) continue;
      if (key != failed_key) { fails = 0; waits = 0; }
      shown = false;
      int r = load_job(s.gcode_file, s.job_name, s.total_layers);
      if (r == LOAD_OK) {
        loaded_key = key;
        failed_key = "";
        shown_layer = -1;
      } else {
        loaded_key = "";
        failed_key = key;
        if (r == LOAD_INCOMPLETE && ++waits <= 60) {
          next_try = millis() + 8000;   // printer still writing the file: try again soon
        } else {
          fails++;
          next_try = millis() + 30000 * fails;
        }
        continue;
      }
    }
    bool fin = s.gcode_state == "FINISH";
    if (!shown || s.layer != shown_layer || fin != shown_fin) {
      uint32_t t0 = millis();
      uint16_t *b = s_pv[s_pv_back];
      render(b, s.layer, fin);
      push_frame(b);
      s_pv_back ^= 1;
      shown = true;
      shown_layer = s.layer;
      shown_fin = fin;
      snprintf(s_status, sizeof(s_status), "Layer %d of %d%s", s.layer, s_max_layer, s_truncated ? " (simplified)" : "");
      Serial.printf("[gcode] rendered layer %d in %u ms\n", s.layer, (unsigned)(millis() - t0));
    }
  }
}

void gcode_view_begin() {
  for (int i = 0; i < 2; i++) s_pv[i] = (uint16_t *)heap_caps_malloc(PV_W * PV_H * 2, MALLOC_CAP_SPIRAM);
  s_zbuf = (uint8_t *)heap_caps_malloc(PV_W * PV_H, MALLOC_CAP_SPIRAM);
  s_layer_start = (uint32_t *)heap_caps_calloc(MAX_LAYERS + 1, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
  s_layer_z = (float *)heap_caps_calloc(MAX_LAYERS + 1, sizeof(float), MALLOC_CAP_SPIRAM);
  s_layer_tool = (uint8_t *)heap_caps_calloc(MAX_LAYERS + 1, 1, MALLOC_CAP_SPIRAM);
  // toolpath: whatever PSRAM is left, keeping 1.5 MB for everything else, at most 3 MB
  size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  size_t want = big > 2 * 1024 * 1024 ? min<size_t>(big - 1536 * 1024, 3 * 1024 * 1024) : big / 2;
  s_rec = (Rec *)heap_caps_malloc(want, MALLOC_CAP_SPIRAM);
  s_rec_cap = s_rec ? want / sizeof(Rec) : 0;
  Serial.printf("[gcode] toolpath buffer %u records\n", (unsigned)s_rec_cap);
  if (!s_pv[0] || !s_pv[1] || !s_zbuf || !s_rec || !s_layer_start || !s_layer_z || !s_layer_tool) {
    set_status(true, "Preview: out of memory");
    return;
  }
  xTaskCreatePinnedToCore(view_task, "gcode", 12288, nullptr, 1, nullptr, 0);
}
