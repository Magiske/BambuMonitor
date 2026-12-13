#include "ftps.h"
#include <WiFi.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/error.h>
#include <psa/crypto.h>
#include <mbedtls/x509_crt.h>
#include <esp_heap_caps.h>

static const uint32_t SOCK_POLL_MS = 250;   // socket receive timeout; reads loop until their own deadline

// ---------------------------------------------------------------- sockets
static int tcp_connect(const String &host, uint16_t port, uint32_t timeout_ms) {
  IPAddress ip;
  if (!ip.fromString(host) && !WiFi.hostByName(host.c_str(), ip)) return -1;
  int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) return -1;
  struct sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = (uint32_t)ip;
  int fl = lwip_fcntl(fd, F_GETFL, 0);
  lwip_fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  int r = lwip_connect(fd, (struct sockaddr *)&a, sizeof(a));
  if (r < 0 && errno != EINPROGRESS) { lwip_close(fd); return -1; }
  fd_set ws;
  FD_ZERO(&ws);
  FD_SET(fd, &ws);
  struct timeval tv = {(time_t)(timeout_ms / 1000), (suseconds_t)((timeout_ms % 1000) * 1000)};
  r = lwip_select(fd + 1, nullptr, &ws, nullptr, &tv);
  int err = 0;
  socklen_t el = sizeof(err);
  if (r <= 0 || lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0 || err) { lwip_close(fd); return -1; }
  lwip_fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
  struct timeval rt = {0, (suseconds_t)(SOCK_POLL_MS * 1000)};
  struct timeval st = {10, 0};
  lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof(rt));
  lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &st, sizeof(st));
  int one = 1;
  lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  return fd;
}

static int bio_send(void *ctx, const unsigned char *b, size_t n) {
  int r = lwip_send(*(int *)ctx, b, n, 0);
  if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
  return r;
}

static int bio_recv(void *ctx, unsigned char *b, size_t n) {
  int r = lwip_recv(*(int *)ctx, b, n, 0);
  if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
  return r;   // 0 = peer closed
}

// ---------------------------------------------------------------- TLS
bool Ftps::tls_open(Tls &t, int fd, bool resume, uint32_t timeout_ms) {
  psa_crypto_init();   // idempotent
  t.fd = fd;
  mbedtls_ssl_init(&t.ssl);
  mbedtls_ssl_config_init(&t.conf);
  t.inited = true;
  int r = mbedtls_ssl_config_defaults(&t.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (r) { m_err = "TLS config " + String(r); return false; }
  mbedtls_ssl_conf_authmode(&t.conf, MBEDTLS_SSL_VERIFY_NONE);   // printer uses a self-signed certificate
  if ((r = mbedtls_ssl_setup(&t.ssl, &t.conf)) != 0) { m_err = "TLS setup " + String(r); return false; }
  mbedtls_ssl_set_hostname(&t.ssl, m_host.c_str());
  if (resume && m_have_sess) mbedtls_ssl_set_session(&t.ssl, &m_sess);
  mbedtls_ssl_set_bio(&t.ssl, &t.fd, bio_send, bio_recv, nullptr);
  uint32_t t0 = millis();
  while ((r = mbedtls_ssl_handshake(&t.ssl)) != 0) {
    if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
      char eb[80];
      mbedtls_strerror(r, eb, sizeof(eb));
      m_err = String("TLS handshake: ") + eb;
      return false;
    }
    if (millis() - t0 > timeout_ms) { m_err = "TLS handshake timeout"; return false; }
  }
  return true;
}

void Ftps::tls_close(Tls &t, bool notify) {
  if (t.inited) {
    if (notify) mbedtls_ssl_close_notify(&t.ssl);
    mbedtls_ssl_free(&t.ssl);
    mbedtls_ssl_config_free(&t.conf);
    t.inited = false;
  }
  if (t.fd >= 0) { lwip_close(t.fd); t.fd = -1; }
}

int Ftps::tls_read(Tls &t, uint8_t *buf, size_t n, uint32_t timeout_ms) {
  uint32_t t0 = millis();
  for (;;) {
    int r = mbedtls_ssl_read(&t.ssl, buf, n);
    if (r > 0) return r;
    if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == MBEDTLS_ERR_SSL_CONN_EOF) return 0;
    if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) return r;
    if (millis() - t0 > timeout_ms) return -1;
  }
}

bool Ftps::tls_write(Tls &t, const uint8_t *buf, size_t n) {
  size_t sent = 0;
  uint32_t t0 = millis();
  while (sent < n) {
    int r = mbedtls_ssl_write(&t.ssl, buf + sent, n - sent);
    if (r > 0) { sent += r; continue; }
    if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
    if (millis() - t0 > 10000) return false;
  }
  return true;
}

// ---------------------------------------------------------------- control channel
bool Ftps::read_line(String &line, uint32_t timeout_ms) {
  line = "";
  uint32_t t0 = millis();
  for (;;) {
    while (m_rx_pos < m_rx_len) {
      char c = (char)m_rx[m_rx_pos++];
      if (c == '\n') return true;
      if (c != '\r' && line.length() < 600) line += c;
    }
    uint32_t el = millis() - t0;
    if (el > timeout_ms) { m_why = "timeout " + String(timeout_ms / 1000) + "s"; return false; }
    int r = tls_read(m_ctrl, m_rx, sizeof(m_rx), timeout_ms - el);
    if (r == 0) { m_why = "connection closed by printer"; return false; }
    if (r == -1) { m_why = "timeout " + String(timeout_ms / 1000) + "s"; return false; }
    if (r < 0) {
      char eb[64];
      mbedtls_strerror(r, eb, sizeof(eb));
      m_why = String("TLS -0x") + String(-r, HEX) + " " + eb;
      return false;
    }
    m_rx_len = r;
    m_rx_pos = 0;
  }
}

int Ftps::reply(String *text, uint32_t timeout_ms) {
  String line;
  int code = -1;
  bool multi = false;
  if (text) *text = "";
  for (;;) {
    if (!read_line(line, timeout_ms)) {
      String what = m_last.length() ? m_last.substring(0, m_last.indexOf(' ') < 0 ? m_last.length() : m_last.indexOf(' ')) : String("greeting");
      m_err = "no reply to " + what + " (" + m_why + ")";
      Serial.printf("[ftps] %s\n", m_err.c_str());
      return -1;
    }
    bool numbered = line.length() >= 3 && isdigit(line[0]) && isdigit(line[1]) && isdigit(line[2]);
    if (code < 0) {
      if (!numbered) continue;
      code = line.substring(0, 3).toInt();
      multi = line.length() > 3 && line[3] == '-';
      if (text) *text = line;
      if (!multi) return code;
    } else {
      if (text) { *text += "\n"; *text += line; }
      if (numbered && line.substring(0, 3).toInt() == code && (line.length() == 3 || line[3] == ' ')) return code;
    }
  }
}

int Ftps::cmd(const String &c, String *text, uint32_t timeout_ms) {
  String l = c + "\r\n";
  m_last = c;
  if (!tls_write(m_ctrl, (const uint8_t *)l.c_str(), l.length())) { m_err = "send failed: " + c; Serial.printf("[ftps] %s\n", m_err.c_str()); return -1; }
  int r = reply(text, timeout_ms);
  if (r >= 400) m_err = c.startsWith("PASS") ? String("login refused (") + r + ")" : c + " -> " + r;
  return r;
}

bool Ftps::connect(const String &host, const char *user, const char *pass) {
  close();
  m_host = host;
  m_err = "";
  m_last = "";
  int fd = tcp_connect(host, 990, 8000);
  if (fd < 0) { m_err = "cannot reach printer FTP (port 990)"; return false; }
  if (!tls_open(m_ctrl, fd, false, 15000)) { tls_close(m_ctrl, false); return false; }
  mbedtls_ssl_session_init(&m_sess);
  m_have_sess = mbedtls_ssl_get_session(&m_ctrl.ssl, &m_sess) == 0;
  m_rx_len = m_rx_pos = 0;
  if (reply() != 220) { close(); return false; }
  int r = cmd(String("USER ") + user);
  if (r == 331) r = cmd(String("PASS ") + pass);
  if (r != 230) { close(); return false; }
  if (cmd("PBSZ 0") != 200 || cmd("PROT P") != 200 || cmd("TYPE I") != 200) { close(); return false; }
  return true;
}

void Ftps::close() {
  if (m_ctrl.inited) {
    const char *q = "QUIT\r\n";
    tls_write(m_ctrl, (const uint8_t *)q, strlen(q));
  }
  tls_close(m_ctrl, true);
  if (m_have_sess) { mbedtls_ssl_session_free(&m_sess); m_have_sess = false; }
  m_rx_len = m_rx_pos = 0;
}

bool Ftps::size(const String &path, uint32_t &out) {
  String t;
  if (cmd("SIZE " + path, &t) != 213) return false;
  out = strtoul(t.c_str() + 4, nullptr, 10);
  return true;
}

bool Ftps::mdtm(const String &path, String &out) {
  String t;
  if (cmd("MDTM " + path, &t) != 213) return false;
  out = t.substring(4);
  out.trim();
  return out.length() >= 14;
}

// ---------------------------------------------------------------- data channel
bool Ftps::transfer(const String &command, uint32_t rest, DataCb cb, void *user) {
  String t;
  if (cmd("PASV", &t) != 227) return false;
  int p = t.indexOf('(');
  int v[6] = {0};
  if (p < 0 || sscanf(t.c_str() + p + 1, "%d,%d,%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
    m_err = "bad PASV reply";
    return false;
  }
  uint16_t port = (v[4] << 8) | v[5];
  int fd = tcp_connect(m_host, port, 8000);   // the printer's own address, whatever PASV says
  if (fd < 0) { m_err = "data connection failed"; return false; }
  Tls d;
  d.fd = fd;
  if (rest && cmd("REST " + String(rest)) != 350) { tls_close(d, false); return false; }
  String l = command + "\r\n";
  m_last = command;
  if (!tls_write(m_ctrl, (const uint8_t *)l.c_str(), l.length())) { m_err = "send failed: " + command; tls_close(d, false); return false; }
  int r = reply(&t);
  if (r != 150 && r != 125) { m_err = command + " -> " + r; tls_close(d, false); return false; }
  if (!tls_open(d, fd, true, 15000)) { tls_close(d, false); reply(nullptr, 3000); return false; }

  static const size_t BUF = 8192;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(BUF, MALLOC_CAP_SPIRAM);
  bool aborted = false, failed = !buf;
  uint32_t t0 = millis(), total = 0;
  while (buf) {
    int n = tls_read(d, buf, BUF, 15000);
    if (n == 0) break;
    if (n < 0) {
      failed = true;
      m_err = n == -1 ? String("download stalled") : String("download TLS error -0x") + String(-n, HEX);
      break;
    }
    total += n;
    if (!cb(buf, n, user)) { aborted = true; break; }
  }
  free(buf);
  tls_close(d, !aborted && !failed);
  r = reply(nullptr, aborted ? 5000 : 15000);   // 226 when complete, 426/451 after an early close
  Serial.printf("[ftps] %s: %u bytes in %u ms, %s, reply %d\n", command.c_str(), (unsigned)total,
                (unsigned)(millis() - t0), aborted ? "aborted" : failed ? m_err.c_str() : "complete", r);
  if (r < 0) {
    // No final reply: the control connection is dead (the P1S closes it when a download is
    // cut short) or out of step. Drop it so the caller reconnects instead of misreading replies.
    tls_close(m_ctrl, false);
    if (m_have_sess) { mbedtls_ssl_session_free(&m_sess); m_have_sess = false; }
    m_rx_len = m_rx_pos = 0;
  }
  if (aborted) return true;
  if (failed) return false;
  if (r != 226 && r != 250) { m_err = "transfer ended with " + String(r); return false; }
  return true;
}

bool Ftps::retr(const String &path, uint32_t rest, DataCb cb, void *user) { return transfer("RETR " + path, rest, cb, user); }

static bool collect_cb(const uint8_t *d, size_t n, void *u) {
  String *s = (String *)u;
  if (s->length() > 128 * 1024) return false;   // the printer's /cache can hold hundreds of files
  s->concat((const char *)d, n);
  return true;
}

bool Ftps::nlst(const String &dir, String &out) {
  out = "";
  return transfer("NLST " + dir, 0, collect_cb, &out);
}

bool Ftps::list(const String &dir, String &out) {
  out = "";
  return transfer("LIST " + dir, 0, collect_cb, &out);
}

String Ftps::peer_cn(const String &host, uint16_t port) {
  Ftps f;
  f.m_host = host;
  int fd = tcp_connect(host, port, 5000);
  if (fd < 0) return "";
  Tls t;
  String cn;
  if (f.tls_open(t, fd, false, 10000)) {
    const mbedtls_x509_crt *c = mbedtls_ssl_get_peer_cert(&t.ssl);
    char b[256];
    if (c && mbedtls_x509_dn_gets(b, sizeof(b), &c->subject) > 0) {
      String dn(b);
      int i = dn.indexOf("CN=");
      if (i >= 0) {
        int e = dn.indexOf(',', i);
        cn = dn.substring(i + 3, e < 0 ? dn.length() : e);
        cn.trim();
      }
    }
  }
  f.tls_close(t, true);
  return cn;
}
