#include "logbuf.h"
#undef Serial   // this file talks to the real UART
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>

static const size_t LOG_CAP = 16 * 1024;
static char *s_buf = nullptr;      // PSRAM: internal RAM is reserved for TLS
static size_t s_head = 0;          // next write position
static bool s_wrapped = false;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

LogTee g_logtee;

void LogTee::begin(unsigned long baud) { Serial0.begin(baud); }

size_t LogTee::write(const uint8_t *buf, size_t len) {
  Serial0.write(buf, len);
  if (!s_buf) {
    char *b = (char *)heap_caps_malloc(LOG_CAP, MALLOC_CAP_SPIRAM);
    if (!b) return len;
    bool used = false;
    portENTER_CRITICAL(&s_mux);
    if (!s_buf) { s_buf = b; used = true; }
    portEXIT_CRITICAL(&s_mux);
    if (!used) free(b);   // another task got there first
  }
  portENTER_CRITICAL(&s_mux);
  for (size_t i = 0; i < len; i++) {
    s_buf[s_head++] = (char)buf[i];
    if (s_head == LOG_CAP) { s_head = 0; s_wrapped = true; }
  }
  portEXIT_CRITICAL(&s_mux);
  return len;
}

String LogTee::snapshot() {
  String out;
  if (!s_buf) return out;
  char *copy = (char *)heap_caps_malloc(LOG_CAP, MALLOC_CAP_SPIRAM);
  if (!copy) return out;
  size_t n;
  portENTER_CRITICAL(&s_mux);
  if (s_wrapped) {
    memcpy(copy, s_buf + s_head, LOG_CAP - s_head);
    memcpy(copy + (LOG_CAP - s_head), s_buf, s_head);
    n = LOG_CAP;
  } else {
    memcpy(copy, s_buf, s_head);
    n = s_head;
  }
  portEXIT_CRITICAL(&s_mux);
  out.reserve(n + 1);
  out.concat(copy, n);
  free(copy);
  return out;
}
