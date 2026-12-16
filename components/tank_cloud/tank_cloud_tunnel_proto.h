#pragma once

// The pure half of the camera tunnel (docs/device-protocol.md in
// tank-monitor-server, "tunnel/open"): validating the command, and a minimal
// RFC 6455 WebSocket client's framing and handshake. Nothing here touches
// ESPHome, FreeRTOS or a socket, so tools/tank_cloud_proto_test.cpp builds it
// on a laptop and pins down the parts that must never be wrong:
//
//   * the tunnel reaches ONLY a literal private IPv4 address on the tank's
//     LAN -- never a name, never a public address, never something like
//     "10.0.0.1.evil.example" or an octal "010.0.0.1" that a resolver would
//     read differently from this check;
//   * the WebSocket goes ONLY to the host (and port) of the API this board
//     is already configured for, so a command cannot point the camera's
//     stream, or this board's key, anywhere else;
//   * client frames are masked, server frames are not, and every length
//     encoding (7-bit, 16-bit, 64-bit) round-trips.
//
// Only compiled into a build with `tank_cloud: tunnel: true`.

#include <ArduinoJson.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace esphome {
namespace tank_cloud {
namespace tunnel {

// ------------------------------------------------------------ limits

// The server asks for max_s; the device never stays open longer than this.
static constexpr uint32_t MAX_SECONDS = 1800;
// No payload byte either way for this long and the tunnel closes.
static constexpr uint32_t IDLE_MS = 60 * 1000;
// TCP connect to the camera.
static constexpr uint32_t CAMERA_CONNECT_MS = 5000;
// Concurrent tunnels per device; a third request is refused "busy".
static constexpr int MAX_TUNNELS = 2;

// ------------------------------------------------------- address checks

// A literal dotted-quad IPv4 address, strictly: four decimal octets 0-255,
// no leading zeros (inet_aton would read "010" as octal 8), no spaces, no
// trailing anything. Writes the four octets.
inline bool parse_ipv4(const char *s, uint8_t out[4]) {
  if (s == nullptr)
    return false;
  for (int part = 0; part < 4; part++) {
    if (*s < '0' || *s > '9')
      return false;
    uint32_t v = 0;
    int digits = 0;
    const char *start = s;
    while (*s >= '0' && *s <= '9') {
      v = v * 10 + static_cast<uint32_t>(*s - '0');
      digits++;
      s++;
      if (digits > 3)
        return false;
    }
    if (v > 255 || (digits > 1 && *start == '0'))
      return false;
    out[part] = static_cast<uint8_t>(v);
    if (part < 3) {
      if (*s != '.')
        return false;
      s++;
    }
  }
  return *s == '\0';
}

// RFC 1918: 10/8, 172.16/12, 192.168/16. Nothing else -- not loopback, not
// link-local, not CGNAT, not public.
inline bool is_rfc1918(const uint8_t a[4]) {
  if (a[0] == 10)
    return true;
  if (a[0] == 172 && a[1] >= 16 && a[1] <= 31)
    return true;
  if (a[0] == 192 && a[1] == 168)
    return true;
  return false;
}

// ------------------------------------------------------------- URLs

struct Url {
  bool secure;      // https / wss
  bool websocket;   // ws / wss
  char host[96];    // lowercased
  uint16_t port;    // explicit, or the scheme's default
  char path[192];   // from the first '/', query included; "/" if none
};

inline char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

// scheme://host[:port][/path[?query]]. Refuses userinfo ('@'), IPv6
// literals, fragments, and any character in the path that could end the
// HTTP request line or a header (controls, space, DEL, non-ASCII).
inline bool parse_url(const char *url, Url *out) {
  memset(out, 0, sizeof(*out));
  if (url == nullptr)
    return false;
  const char *p;
  if (strncmp(url, "wss://", 6) == 0) {
    out->secure = out->websocket = true;
    p = url + 6;
  } else if (strncmp(url, "ws://", 5) == 0) {
    out->websocket = true;
    p = url + 5;
  } else if (strncmp(url, "https://", 8) == 0) {
    out->secure = true;
    p = url + 8;
  } else if (strncmp(url, "http://", 7) == 0) {
    p = url + 7;
  } else {
    return false;
  }
  size_t h = 0;
  while (*p != '\0' && *p != ':' && *p != '/' && *p != '?') {
    const char c = lower(*p);
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
    if (!ok || h + 1 >= sizeof(out->host))
      return false;  // '@' (userinfo), '[' (IPv6), '#', '%', ...
    out->host[h++] = c;
    p++;
  }
  if (h == 0)
    return false;
  out->host[h] = '\0';
  out->port = out->secure ? 443 : 80;
  if (*p == ':') {
    p++;
    uint32_t port = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
      port = port * 10 + static_cast<uint32_t>(*p - '0');
      if (++digits > 5)
        return false;
      p++;
    }
    if (digits == 0 || port == 0 || port > 65535)
      return false;
    out->port = static_cast<uint16_t>(port);
  }
  if (*p == '\0') {
    snprintf(out->path, sizeof(out->path), "/");
    return true;
  }
  if (*p != '/')
    return false;  // "host?query" with no path
  size_t n = 0;
  for (; *p != '\0'; p++) {
    const uint8_t c = static_cast<uint8_t>(*p);
    if (c <= 0x20 || c >= 0x7F || c == '#')
      return false;
    if (n + 1 >= sizeof(out->path))
      return false;
    out->path[n++] = static_cast<char>(c);
  }
  out->path[n] = '\0';
  return true;
}

// ------------------------------------------------------------- command

// One tunnel, as the device runs it.
struct Request {
  char id[48];      // the command id, for the result
  char tunnel[48];  // the server's tunnel id, for the log
  uint8_t ip[4];
  uint16_t port;
  Url ws;
  uint32_t max_s;
};

// The command's "value" object:
//   {"tunnel":"<32hex>","host":"192.168.1.50","port":554,
//    "url":"wss://<api host>/v1/device/tunnel/<tunnel>","max_s":900}
// Returns nullptr and fills *out, or the refusal the result carries.
// api is the device's own configured API URL, already parsed.
inline const char *check_request(JsonObjectConst v, const Url &api, Request *out) {
  if (v.isNull())
    return "bad request";
  const char *tunnel = v["tunnel"] | "";
  if (tunnel[0] == '\0' || strlen(tunnel) >= sizeof(out->tunnel))
    return "bad request";
  for (const char *c = tunnel; *c != '\0'; c++) {
    const bool ok = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                    *c == '-' || *c == '_';
    if (!ok)
      return "bad request";
  }
  snprintf(out->tunnel, sizeof(out->tunnel), "%s", tunnel);

  // A name is refused even if it would resolve somewhere private: the
  // resolver is not under this check's control, and a DNS answer can change
  // between the check and the connect.
  const JsonVariantConst host = v["host"];
  if (!host.is<const char *>() || !parse_ipv4(host.as<const char *>(), out->ip) || !is_rfc1918(out->ip))
    return "bad host";

  // An integer, not 554.5 and not "554".
  const JsonVariantConst port = v["port"];
  if (!port.is<long long>() || port.is<bool>())
    return "bad port";
  const long long pv = port.as<long long>();
  if (pv < 1 || pv > 65535)
    return "bad port";
  out->port = static_cast<uint16_t>(pv);

  const JsonVariantConst url = v["url"];
  if (!url.is<const char *>() || !parse_url(url.as<const char *>(), &out->ws))
    return "bad url";
  // wss:// only, and only to the API this board already talks to.
  if (!out->ws.websocket || !out->ws.secure || !api.secure)
    return "bad url";
  if (strcmp(out->ws.host, api.host) != 0 || out->ws.port != api.port)
    return "bad url";

  // Clamped, not refused: a server asking for longer gets the device's cap.
  uint32_t max_s = MAX_SECONDS;
  const JsonVariantConst ms = v["max_s"];
  if (ms.is<long long>() && !ms.is<bool>()) {
    const long long m = ms.as<long long>();
    if (m < 1)
      return "bad request";
    if (m < static_cast<long long>(MAX_SECONDS))
      max_s = static_cast<uint32_t>(m);
  } else if (!ms.isNull()) {
    return "bad request";
  }
  out->max_s = max_s;
  return nullptr;
}

// Finds the command with this id in a commands reply and checks its value.
inline const char *parse_request(const char *json, size_t len, const char *id, const Url &api, Request *out) {
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "%s", id);
  JsonDocument doc;
  if (deserializeJson(doc, json, len) != DeserializationError::Ok)
    return "bad request";
  const JsonArrayConst arr = doc.as<JsonArrayConst>();
  for (JsonVariantConst item : arr) {
    const JsonObjectConst obj = item.as<JsonObjectConst>();
    if (obj.isNull())
      continue;
    const char *cid = obj["id"] | "";
    if (strcmp(cid, id) != 0)
      continue;
    const char *action = obj["action"] | "";
    if (strcmp(action, "open") != 0)
      return "unknown action";
    return check_request(obj["value"].as<JsonObjectConst>(), api, out);
  }
  return "bad request";
}

// ------------------------------------------------------ SHA-1, base64

// Only for Sec-WebSocket-Accept, which RFC 6455 defines with SHA-1. Here
// rather than mbedTLS so the handshake check is host-testable and does not
// depend on which digests a given ESPHome release leaves in mbedTLS.
inline void sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
  const uint64_t bits = static_cast<uint64_t>(len) * 8;
  const size_t total = ((len + 8) / 64 + 1) * 64;
  uint8_t block[64];
  for (size_t off = 0; off < total; off += 64) {
    for (size_t i = 0; i < 64; i++) {
      const size_t k = off + i;
      if (k < len) {
        block[i] = data[k];
      } else if (k == len) {
        block[i] = 0x80;
      } else if (k >= total - 8) {
        block[i] = static_cast<uint8_t>(bits >> (8 * (total - 1 - k)));
      } else {
        block[i] = 0;
      }
    }
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
      w[i] = (static_cast<uint32_t>(block[4 * i]) << 24) | (static_cast<uint32_t>(block[4 * i + 1]) << 16) |
             (static_cast<uint32_t>(block[4 * i + 2]) << 8) | block[4 * i + 3];
    for (int i = 16; i < 80; i++)
      w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5A827999;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDC;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6;
      }
      const uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  for (int i = 0; i < 5; i++) {
    out[4 * i] = static_cast<uint8_t>(h[i] >> 24);
    out[4 * i + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[4 * i + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[4 * i + 3] = static_cast<uint8_t>(h[i]);
  }
}

// Standard base64 with padding. out needs 4 * ceil(n / 3) + 1 bytes.
inline size_t base64(const uint8_t *in, size_t n, char *out) {
  static const char *const tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i = 0; i < n; i += 3) {
    const uint32_t v = (static_cast<uint32_t>(in[i]) << 16) | (i + 1 < n ? static_cast<uint32_t>(in[i + 1]) << 8 : 0) |
                       (i + 2 < n ? in[i + 2] : 0);
    out[o++] = tbl[(v >> 18) & 63];
    out[o++] = tbl[(v >> 12) & 63];
    out[o++] = i + 1 < n ? tbl[(v >> 6) & 63] : '=';
    out[o++] = i + 2 < n ? tbl[v & 63] : '=';
  }
  out[o] = '\0';
  return o;
}

// --------------------------------------------------------- handshake

// Sec-WebSocket-Key: base64 of 16 random bytes (24 characters).
inline void ws_key(const uint8_t nonce[16], char out[25]) { base64(nonce, 16, out); }

// Sec-WebSocket-Accept the server must answer with: base64(SHA-1(key + GUID)).
inline void ws_accept(const char *key, char out[29]) {
  static const char *const guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t buf[24 + 36];
  const size_t kl = strlen(key);
  if (kl > 24) {
    out[0] = '\0';
    return;
  }
  memcpy(buf, key, kl);
  memcpy(buf + kl, guid, 36);
  uint8_t digest[20];
  sha1(buf, kl + 36, digest);
  base64(digest, 20, out);
}

// The upgrade request. Returns its length, or 0 if it does not fit.
inline size_t build_upgrade(char *buf, size_t n, const Url &ws, const char *key, const char *device_key,
                            const char *user_agent) {
  char host[sizeof(ws.host) + 8];
  if (ws.port == (ws.secure ? 443 : 80)) {
    snprintf(host, sizeof(host), "%s", ws.host);
  } else {
    snprintf(host, sizeof(host), "%s:%u", ws.host, static_cast<unsigned>(ws.port));
  }
  const int len = snprintf(buf, n,
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\n"
                           "Sec-WebSocket-Version: 13\r\n"
                           "X-Device-Key: %s\r\n"
                           "User-Agent: %s\r\n"
                           "\r\n",
                           ws.path, host, key, device_key, user_agent);
  return (len < 0 || static_cast<size_t>(len) >= n) ? 0 : static_cast<size_t>(len);
}

// Index just past the "\r\n\r\n" that ends the response headers, or 0.
inline size_t header_end(const char *buf, size_t n) {
  for (size_t i = 3; i < n; i++) {
    if (buf[i - 3] == '\r' && buf[i - 2] == '\n' && buf[i - 1] == '\r' && buf[i] == '\n')
      return i + 1;
  }
  return 0;
}

inline bool ieq_n(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (lower(a[i]) != lower(b[i]))
      return false;
  }
  return true;
}

// Does any comma-separated token of the value [v, v+n) equal tok (case-insensitively)?
inline bool has_token(const char *v, size_t n, const char *tok) {
  const size_t tl = strlen(tok);
  size_t i = 0;
  while (i < n) {
    while (i < n && (v[i] == ' ' || v[i] == '\t' || v[i] == ','))
      i++;
    size_t j = i;
    while (j < n && v[j] != ',')
      j++;
    size_t end = j;
    while (end > i && (v[end - 1] == ' ' || v[end - 1] == '\t'))
      end--;
    if (end - i == tl && ieq_n(v + i, tok, tl))
      return true;
    i = j;
  }
  return false;
}

// Checks the server's reply to the upgrade (headers only, [0, len)). nullptr
// if it is a proper 101 for this key; otherwise the reason, written to err.
inline const char *check_upgrade(const char *resp, size_t len, const char *accept, char *err, size_t errn) {
  // "HTTP/1.1 101 ..."
  if (len < 12 || strncmp(resp, "HTTP/1.", 7) != 0 || resp[8] != ' ') {
    snprintf(err, errn, "bad reply");
    return err;
  }
  int status = 0;
  for (size_t i = 9; i < 12; i++) {
    if (resp[i] < '0' || resp[i] > '9') {
      snprintf(err, errn, "bad reply");
      return err;
    }
    status = status * 10 + (resp[i] - '0');
  }
  if (status != 101) {
    snprintf(err, errn, "HTTP %d", status);
    return err;
  }
  bool upgrade = false, connection = false, accepted = false;
  size_t i = 0;
  while (i < len && resp[i] != '\n')
    i++;
  i++;
  while (i < len) {
    size_t eol = i;
    while (eol < len && resp[eol] != '\n')
      eol++;
    size_t line_end = (eol > i && resp[eol - 1] == '\r') ? eol - 1 : eol;
    const char *line = resp + i;
    const size_t ll = line_end - i;
    size_t colon = 0;
    while (colon < ll && line[colon] != ':')
      colon++;
    if (colon < ll) {
      size_t vs = colon + 1;
      while (vs < ll && (line[vs] == ' ' || line[vs] == '\t'))
        vs++;
      size_t ve = ll;
      while (ve > vs && (line[ve - 1] == ' ' || line[ve - 1] == '\t'))
        ve--;
      const char *val = line + vs;
      const size_t vl = ve - vs;
      if (colon == 7 && ieq_n(line, "upgrade", 7))
        upgrade = has_token(val, vl, "websocket");
      else if (colon == 10 && ieq_n(line, "connection", 10))
        connection = has_token(val, vl, "upgrade");
      else if (colon == 20 && ieq_n(line, "sec-websocket-accept", 20))
        accepted = vl == strlen(accept) && memcmp(val, accept, vl) == 0;
    }
    i = eol + 1;
  }
  if (!upgrade || !connection) {
    snprintf(err, errn, "not an upgrade");
    return err;
  }
  if (!accepted) {
    snprintf(err, errn, "bad accept");
    return err;
  }
  return nullptr;
}

// ------------------------------------------------------------ frames

enum Opcode : uint8_t { OP_CONT = 0x0, OP_TEXT = 0x1, OP_BINARY = 0x2, OP_CLOSE = 0x8, OP_PING = 0x9, OP_PONG = 0xA };

// Largest frame header a client writes: 2 + 8 (64-bit length) + 4 (mask).
static constexpr size_t MAX_HEADER = 14;

// A client frame's header -- always masked (RFC 6455 5.3). Returns its
// length (6, 8 or 14).
inline size_t encode_header(uint8_t *out, uint8_t opcode, bool fin, uint64_t len, const uint8_t mask[4]) {
  size_t n = 0;
  out[n++] = static_cast<uint8_t>((fin ? 0x80 : 0x00) | (opcode & 0x0F));
  if (len < 126) {
    out[n++] = static_cast<uint8_t>(0x80 | len);
  } else if (len <= 0xFFFF) {
    out[n++] = 0x80 | 126;
    out[n++] = static_cast<uint8_t>(len >> 8);
    out[n++] = static_cast<uint8_t>(len);
  } else {
    out[n++] = 0x80 | 127;
    for (int i = 7; i >= 0; i--)
      out[n++] = static_cast<uint8_t>(len >> (8 * i));
  }
  memcpy(out + n, mask, 4);
  return n + 4;
}

inline size_t header_size(uint64_t len) { return len < 126 ? 6 : (len <= 0xFFFF ? 8 : 14); }

// XOR with the mask; offset is the position of data[0] within the payload.
inline void apply_mask(uint8_t *data, size_t n, const uint8_t mask[4], size_t offset = 0) {
  for (size_t i = 0; i < n; i++)
    data[i] ^= mask[(offset + i) & 3];
}

struct FrameHeader {
  bool fin;
  uint8_t opcode;
  uint64_t len;
};

// A server frame's header, from the start of buf. Returns the header's
// length, 0 if more bytes are needed, or -1 for a protocol error: RSV bits
// (no extension was negotiated), a masked frame (servers must not mask), an
// unknown opcode, a control frame that is fragmented or over 125 bytes, or a
// 64-bit length with the top bit set.
inline int decode_header(const uint8_t *buf, size_t n, FrameHeader *h) {
  if (n < 2)
    return 0;
  const uint8_t b0 = buf[0], b1 = buf[1];
  if (b0 & 0x70)
    return -1;
  if (b1 & 0x80)
    return -1;
  h->fin = (b0 & 0x80) != 0;
  h->opcode = b0 & 0x0F;
  switch (h->opcode) {
    case OP_CONT:
    case OP_TEXT:
    case OP_BINARY:
    case OP_CLOSE:
    case OP_PING:
    case OP_PONG:
      break;
    default:
      return -1;
  }
  const uint8_t l7 = b1 & 0x7F;
  size_t hl = 2;
  uint64_t len = l7;
  if (l7 == 126) {
    if (n < 4)
      return 0;
    len = (static_cast<uint64_t>(buf[2]) << 8) | buf[3];
    hl = 4;
  } else if (l7 == 127) {
    if (n < 10)
      return 0;
    len = 0;
    for (int i = 0; i < 8; i++)
      len = (len << 8) | buf[2 + i];
    if (len >> 63)
      return -1;
    hl = 10;
  }
  if ((h->opcode & 0x08) && (!h->fin || len > 125))
    return -1;
  h->len = len;
  return static_cast<int>(hl);
}

// The status code in a close frame's payload; 1005 ("none given") if empty.
inline uint16_t close_code(const uint8_t *payload, size_t n) {
  if (n < 2)
    return 1005;
  return static_cast<uint16_t>((payload[0] << 8) | payload[1]);
}

}  // namespace tunnel
}  // namespace tank_cloud
}  // namespace esphome
