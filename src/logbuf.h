#pragma once
// Force-included into every project source (build_src_flags in platformio.ini).
// Redirects `Serial` to a tee that still writes to the UART and also keeps the
// most recent output in a RAM ring buffer, served at http://<device>/log, so the
// log can be read without a USB cable.
#include <Arduino.h>

class LogTee : public Print {
 public:
  void begin(unsigned long baud);
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *buf, size_t len) override;
  using Print::write;
  String snapshot();   // buffered output, oldest first
};

extern LogTee g_logtee;

#undef Serial
#define Serial g_logtee
