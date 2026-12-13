#pragma once
#include <Arduino.h>
#include <mbedtls/ssl.h>

// Minimal implicit-FTPS client (port 990) for the printer's SD card.
// Bambu's FTP server only accepts data connections that resume the control
// connection's TLS session, so this talks to mbedTLS directly.
class Ftps {
 public:
  // return false from the callback to stop the transfer early
  typedef bool (*DataCb)(const uint8_t *data, size_t len, void *user);

  ~Ftps() { close(); }
  bool connect(const String &host, const char *user, const char *pass);
  void close();
  bool size(const String &path, uint32_t &out);
  // modification time as "YYYYMMDDhhmmss" (compares as a string)
  bool mdtm(const String &path, String &out);
  // RETR from byte offset `rest`
  bool retr(const String &path, uint32_t rest, DataCb cb, void *user);
  bool nlst(const String &dir, String &out);
  bool list(const String &dir, String &out);   // LIST: "ls -l" style lines with size and date
  const String &last_error() const { return m_err; }
  bool connected() const { return m_ctrl.inited; }   // false after the printer dropped the control connection
  // TLS handshake only: returns the CN of the server certificate (Bambu printers use their serial), or ""
  static String peer_cn(const String &host, uint16_t port);

 private:
  struct Tls {
    int fd = -1;
    bool inited = false;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
  };
  bool tls_open(Tls &t, int fd, bool resume, uint32_t timeout_ms);
  void tls_close(Tls &t, bool notify);
  int tls_read(Tls &t, uint8_t *buf, size_t n, uint32_t timeout_ms);   // >0 bytes, 0 eof, <0 error
  bool tls_write(Tls &t, const uint8_t *buf, size_t n);
  bool read_line(String &line, uint32_t timeout_ms);
  int reply(String *text = nullptr, uint32_t timeout_ms = 10000);
  int cmd(const String &c, String *text = nullptr, uint32_t timeout_ms = 10000);
  bool transfer(const String &command, uint32_t rest, DataCb cb, void *user);

  String m_host;
  String m_err;
  String m_last;   // last command sent on the control channel (for error messages)
  String m_why;    // why the last read_line failed: timeout / closed / TLS error
  Tls m_ctrl;
  mbedtls_ssl_session m_sess;
  bool m_have_sess = false;
  uint8_t m_rx[512];
  size_t m_rx_len = 0, m_rx_pos = 0;
};
