// The camera tunnel: a dumb byte pipe from the Tank Monitor API to one TCP
// port on the tank's LAN (an IP camera's RTSP or ONVIF port), so the cloud can
// relay live video from a house with no Home Assistant and no worker.
//
//   API --- "tunnel/open" command (long poll) ---> this board
//   this board --- TCP ---> camera  (literal RFC 1918 IPv4 only, 5 s connect)
//   this board --- WSS ---> API     (same host as tank_cloud's url, X-Device-Key)
//   bytes both ways as binary WebSocket frames until either side closes, 60 s
//   pass with no payload either way, max_s (<= 1800 s) runs out, or internal
//   heap falls under the floor.
//
// The board understands nothing of what it carries -- ONVIF, RTSP and the
// video are the cloud's business.
//
// THE TANK COMES FIRST. Each tunnel is its own FreeRTOS task at priority 0
// (below ESPHome's loopTask at 1 and the cloud task at 1) on core 0 (the loop
// runs on core 1); every socket call has a timeout; its buffers are fixed and
// small; and it refuses to start, or closes, when the internal heap is short.
// Nothing here runs on, or waits for, the main loop.
//
// Only compiled into a build with `tank_cloud: tunnel: true`.

#include "tank_cloud.h"

#ifdef USE_TANK_CLOUD_TUNNEL

#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/version.h"

#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include <esp_crt_bundle.h>
#endif
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_tls.h>
#include <fcntl.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstring>

namespace esphome {
namespace tank_cloud {

static const char *const TAG = "tank_cloud.tunnel";

namespace {

// Camera -> server: one recv() becomes one binary frame (and one TLS record).
constexpr size_t UP_BUF = 4096;
// Server -> camera: TLS plaintext read buffer. RTSP requests and the odd ONVIF
// call are small; this only bounds how much is read per call.
constexpr size_t DOWN_BUF = 2048;
// The TLS handshake (certificate-bundle verify, ECDHE) is the deepest thing a
// tunnel task does -- the same depth the cloud task's 8 KB is sized for.
constexpr uint32_t TUNNEL_STACK = 8192;
// Network timeout for the TLS connect, the upgrade and any one write.
constexpr uint32_t WS_TIMEOUT_MS = 10000;
// How long a socket read may wait once select() has said "readable" -- only
// ever a partial TLS record.
constexpr uint32_t READ_SLICE_MS = 200;
// After we send a close frame, how long to wait for the server's.
constexpr uint32_t CLOSE_WAIT_MS = 1000;

// ---- internal heap ----
// RUNNING floor: a tunnel closes when free internal heap drops below 32 KB or
// the largest free internal block below 20 KB. What must survive is the
// board's own link: Wi-Fi RX buffers and lwIP pbufs come from internal RAM
// under load, and the cloud connection must still be able to take a full
// 16 KB TLS record (a firmware download, a large commands reply) -- with
// dynamic mbedTLS buffers that is one ~16.7 KB contiguous block, allocated
// when the record arrives. Under ~32 KB free, Wi-Fi and the cloud link start
// failing allocations; the tank keeps regulating either way, but it would
// lose the link that lets anyone see or fix it.
constexpr size_t RUN_FLOOR_FREE = 32 * 1024;
constexpr size_t RUN_FLOOR_BLOCK = 20 * 1024;
// START floor: what a new tunnel costs on top of the running floor -- its
// 8 KB stack, the 6 KB of buffers (internal RAM when the build has no PSRAM),
// and a TLS handshake that peaks at roughly 20-25 KB with dynamic buffers (the
// server's certificate record, the chain being verified, ECDHE). 72 KB leaves
// the running floor intact through the handshake's peak. Checked again once
// both sides are up: a handshake that cost more than expected is reported
// "low memory" rather than left running under the floor.
constexpr size_t START_FREE = 72 * 1024;
constexpr size_t START_BLOCK = 24 * 1024;

bool heap_ok(size_t free_floor, size_t block_floor) {
  return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= free_floor &&
         heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= block_floor;
}

// PSRAM when the build has it, internal RAM otherwise.
uint8_t *alloc_buf(size_t n) {
  void *p = nullptr;
#ifdef CONFIG_SPIRAM
  p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
  if (p == nullptr)
    p = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return static_cast<uint8_t *>(p);
}

void set_timeouts(int fd, uint32_t rcv_ms, uint32_t snd_ms) {
  struct timeval tv;
  tv.tv_sec = rcv_ms / 1000;
  tv.tv_usec = (rcv_ms % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  tv.tv_sec = snd_ms / 1000;
  tv.tv_usec = (snd_ms % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

// A TCP connection to the camera, or -1. Non-blocking connect bounded by
// tunnel::CAMERA_CONNECT_MS; afterwards blocking with 5 s send/receive
// timeouts (reads only ever follow a select() that said readable).
int connect_camera(const uint8_t ip[4], uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0)
    return -1;
  const int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  struct sockaddr_in sa {};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);
  memcpy(&sa.sin_addr.s_addr, ip, 4);  // a.b.c.d in memory order = network order
  int r = connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa));
  if (r != 0 && errno != EINPROGRESS) {
    close(fd);
    return -1;
  }
  if (r != 0) {
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv;
    tv.tv_sec = tunnel::CAMERA_CONNECT_MS / 1000;
    tv.tv_usec = (tunnel::CAMERA_CONNECT_MS % 1000) * 1000;
    if (::select(fd + 1, nullptr, &wfds, nullptr, &tv) <= 0) {
      close(fd);
      return -1;
    }
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
      close(fd);
      return -1;
    }
  }
  fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  set_timeouts(fd, 5000, 5000);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  return fd;
}

bool send_all(int fd, const uint8_t *data, size_t len) {
  while (len > 0) {
    const ssize_t n = send(fd, data, len, 0);
    if (n <= 0)
      return false;  // includes the 5 s SO_SNDTIMEO: a camera that stopped reading
    data += n;
    len -= static_cast<size_t>(n);
  }
  return true;
}

// All of it, or false. Bounded by WS_TIMEOUT_MS in total.
bool tls_write_all(esp_tls_t *tls, const uint8_t *data, size_t len) {
  const uint32_t started = millis();
  while (len > 0) {
    const ssize_t n = esp_tls_conn_write(tls, data, len);
    if (n > 0) {
      data += n;
      len -= static_cast<size_t>(n);
      continue;
    }
    if ((n == ESP_TLS_ERR_SSL_WANT_WRITE || n == ESP_TLS_ERR_SSL_WANT_READ) && millis() - started < WS_TIMEOUT_MS) {
      vTaskDelay(1);
      continue;
    }
    return false;
  }
  return true;
}

// A masked client frame with a payload of at most 125 bytes (control frames).
bool send_control(esp_tls_t *tls, uint8_t opcode, const uint8_t *payload, size_t len) {
  uint8_t frame[tunnel::MAX_HEADER + 125];
  len = std::min<size_t>(len, 125);
  uint8_t mask[4];
  esp_fill_random(mask, sizeof(mask));
  const size_t hl = tunnel::encode_header(frame, opcode, true, len, mask);
  if (len > 0)
    memcpy(frame + hl, payload, len);
  tunnel::apply_mask(frame + hl, len, mask);
  return tls_write_all(tls, frame, hl + len);
}

bool send_close(esp_tls_t *tls, uint16_t code) {
  if (code == 1005)  // "no code" is never sent on the wire
    return send_control(tls, tunnel::OP_CLOSE, nullptr, 0);
  const uint8_t payload[2] = {static_cast<uint8_t>(code >> 8), static_cast<uint8_t>(code)};
  return send_control(tls, tunnel::OP_CLOSE, payload, 2);
}

const char *tls_error_text(esp_tls_t *tls) {
  esp_tls_error_handle_t h = nullptr;
  int code = 0, flags = 0;
  if (esp_tls_get_error_handle(tls, &h) != ESP_OK || h == nullptr)
    return "tls";
  const esp_err_t err = esp_tls_get_and_clear_last_error(h, &code, &flags);
  switch (err) {
    case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME:
      return "dns";
    case ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST:
      return "connect";
    case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT:
      return "timeout";
    default:
      return "tls";
  }
}

}  // namespace

// ================================================== cloud task side

void TankCloud::tunnel_setup_() {
  this->api_url_ok_ = tunnel::parse_url(this->base_url_, &this->api_url_) && this->api_url_.secure;
  for (auto &t : this->tunnels_)
    t.owner = this;
}

bool TankCloud::tunnel_result_due_() const {
  // In this order: a tunnel queues its result, then stops counting itself as
  // awaiting; read the other way round, a result could slip between the two.
  return this->tunnels_awaiting_.load() > 0 || uxQueueMessagesWaiting(this->result_queue_) > 0;
}

void TankCloud::tunnel_refuse_(const char *id, const char *error) {
  Result r{};
  snprintf(r.id, sizeof(r.id), "%s", id);
  r.ok = false;
  snprintf(r.error, sizeof(r.error), "%s", error);
  ESP_LOGW(TAG, "Tunnel command %s refused: %s", id, error);
  this->recent_[this->recent_next_] = r;
  this->recent_next_ = (this->recent_next_ + 1) % RECENT;
  this->pending_results_.push_back(r);
}

void TankCloud::open_tunnel_(const char *id) {
  // Already opening under this id (the server re-sent it): its result follows.
  for (auto &t : this->tunnels_) {
    if (t.busy.load() && strcmp(t.req.id, id) == 0)
      return;
  }
  tunnel::Request req;
  const char *err = tunnel::parse_request(this->resp_buf_, this->resp_len_, id, this->api_url_, &req);
  if (err == nullptr && !this->api_url_ok_)
    err = "bad url";
  if (err != nullptr) {
    this->tunnel_refuse_(id, err);
    return;
  }
  Tunnel *slot = nullptr;
  for (auto &t : this->tunnels_) {
    if (!t.busy.load()) {
      slot = &t;
      break;
    }
  }
  if (slot == nullptr) {
    this->tunnel_refuse_(id, "busy");
    return;
  }
  if (!heap_ok(START_FREE, START_BLOCK)) {
    ESP_LOGW(TAG, "Tunnel refused: internal heap %u free, largest block %u (needs %u / %u)",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned) START_FREE,
             (unsigned) START_BLOCK);
    this->tunnel_refuse_(id, "low memory");
    return;
  }
  slot->req = req;
  slot->busy = true;
  this->tunnels_awaiting_++;
  // Priority 0: under ESPHome's loopTask (1) and the cloud task (1), so a
  // tunnel only ever gets the CPU they leave. Core 0 on dual-core chips,
  // away from the loop on core 1.
  BaseType_t ok;
#if CONFIG_FREERTOS_UNICORE || !defined(CONFIG_FREERTOS_NUMBER_OF_CORES) || CONFIG_FREERTOS_NUMBER_OF_CORES < 2
  ok = xTaskCreate(TankCloud::tunnel_entry_, "tank_tunnel", TUNNEL_STACK, slot, 0, nullptr);
#else
  ok = xTaskCreatePinnedToCore(TankCloud::tunnel_entry_, "tank_tunnel", TUNNEL_STACK, slot, 0, nullptr, 0);
#endif
  if (ok != pdPASS) {
    this->tunnels_awaiting_--;
    slot->busy = false;
    this->tunnel_refuse_(id, "low memory");
    return;
  }
  ESP_LOGI(TAG, "Tunnel %s: opening to %u.%u.%u.%u:%u for up to %" PRIu32 " s", req.tunnel, req.ip[0], req.ip[1],
           req.ip[2], req.ip[3], req.port, req.max_s);
}

// ====================================================== tunnel task

void TankCloud::tunnel_entry_(void *arg) {
  auto *t = static_cast<Tunnel *>(arg);
  t->owner->tunnel_run_(t);
  t->busy = false;
  vTaskDelete(nullptr);
}

void TankCloud::tunnel_result_(Tunnel *t, bool ok, const char *error) {
  Result r{};
  snprintf(r.id, sizeof(r.id), "%s", t->req.id);
  r.ok = ok;
  if (!ok)
    snprintf(r.error, sizeof(r.error), "%s", error);
  // The cloud task drains this queue every pass and does not park on a long
  // poll while a tunnel is awaiting its result, so this goes out promptly.
  if (xQueueSend(this->result_queue_, &r, pdMS_TO_TICKS(2000)) != pdTRUE)
    ESP_LOGW(TAG, "Tunnel %s: result queue full; result lost", t->req.tunnel);
  this->tunnels_awaiting_--;
}

void TankCloud::tunnel_run_(Tunnel *t) {
  const tunnel::Request &req = t->req;
  uint8_t *up = alloc_buf(tunnel::MAX_HEADER + UP_BUF);
  uint8_t *down = alloc_buf(DOWN_BUF);
  int cam = -1;
  esp_tls_t *tls = nullptr;
  bool result_sent = false;
  char err[96] = "";
  const char *why = nullptr;   // why a connected tunnel ended, for the log
  uint16_t send_code = 1000;   // the close code we send, if we close first
  bool peer_closed = false;    // the server sent a close frame (we echo it)
  uint16_t peer_code = 1005;
  uint64_t to_server = 0, to_camera = 0;
  const uint32_t started = millis();

  do {
    if (up == nullptr || down == nullptr) {
      snprintf(err, sizeof(err), "low memory");
      break;
    }

    // 1. The camera.
    cam = connect_camera(req.ip, req.port);
    if (cam < 0) {
      snprintf(err, sizeof(err), "camera unreachable");
      break;
    }

    // 2. The server, over TLS with the same CA bundle as the cloud link.
    tls = esp_tls_init();
    if (tls == nullptr) {
      snprintf(err, sizeof(err), "low memory");
      break;
    }
    esp_tls_cfg_t cfg{};
    cfg.timeout_ms = static_cast<int>(WS_TIMEOUT_MS);
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    if (esp_tls_conn_new_sync(req.ws.host, static_cast<int>(strlen(req.ws.host)), req.ws.port, &cfg, tls) != 1) {
      snprintf(err, sizeof(err), "ws failed: %s", tls_error_text(tls));
      break;
    }
    int ws_fd = -1;
    if (esp_tls_get_conn_sockfd(tls, &ws_fd) != ESP_OK || ws_fd < 0) {
      snprintf(err, sizeof(err), "ws failed: socket");
      break;
    }

    // 3. The WebSocket upgrade. The request is built in the down buffer,
    // which then takes the reply.
    uint8_t nonce[16];
    esp_fill_random(nonce, sizeof(nonce));
    char key[25], accept[29];
    tunnel::ws_key(nonce, key);
    tunnel::ws_accept(key, accept);
    const size_t req_len = tunnel::build_upgrade(reinterpret_cast<char *>(down), DOWN_BUF, req.ws, key,
                                                 this->device_key_, "tank_cloud ESPHome/" ESPHOME_VERSION);
    if (req_len == 0) {
      snprintf(err, sizeof(err), "ws failed: request too long");
      break;
    }
    if (!tls_write_all(tls, down, req_len)) {
      snprintf(err, sizeof(err), "ws failed: write");
      break;
    }
    size_t got = 0, hdr_end = 0;
    while (hdr_end == 0) {
      if (got >= DOWN_BUF - 1 || millis() - started > tunnel::CAMERA_CONNECT_MS + 2 * WS_TIMEOUT_MS) {
        snprintf(err, sizeof(err), "ws failed: %s", got >= DOWN_BUF - 1 ? "reply too long" : "timeout");
        break;
      }
      const ssize_t n = esp_tls_conn_read(tls, down + got, DOWN_BUF - 1 - got);
      if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE)
        continue;
      if (n <= 0) {
        snprintf(err, sizeof(err), "ws failed: %s", n == 0 ? "closed" : "read");
        break;
      }
      got += static_cast<size_t>(n);
      hdr_end = tunnel::header_end(reinterpret_cast<const char *>(down), got);
    }
    if (hdr_end == 0)
      break;
    char why_buf[48];
    if (tunnel::check_upgrade(reinterpret_cast<const char *>(down), hdr_end, accept, why_buf, sizeof(why_buf)) !=
        nullptr) {
      snprintf(err, sizeof(err), "ws failed: %s", why_buf);
      break;
    }
    // Anything after the headers is already the first frame(s).
    size_t rx_len = got - hdr_end;
    memmove(down, down + hdr_end, rx_len);

    // 4. Both sides up -- unless the handshake took the heap under the floor.
    if (!heap_ok(RUN_FLOOR_FREE, RUN_FLOOR_BLOCK)) {
      snprintf(err, sizeof(err), "low memory");
      send_code = 1011;
      break;
    }
    this->tunnel_result_(t, true, nullptr);
    result_sent = true;
    ESP_LOGI(TAG, "Tunnel %s: up (internal heap %u free, largest block %u)", req.tunnel,
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    // 5. Pump. Reads never wait long: the socket is only read after select()
    // says so, and then at most READ_SLICE_MS for the rest of a TLS record.
    set_timeouts(ws_fd, READ_SLICE_MS, WS_TIMEOUT_MS);
    uint32_t last_data = millis();
    uint32_t last_heap_check = 0;
    bool in_frame = false;
    bool fragmented = false;  // inside a binary message sent in pieces
    tunnel::FrameHeader fh{};
    uint64_t left = 0;
    uint8_t ctrl[125];
    size_t ctrl_len = 0;
    while (why == nullptr) {
      const uint32_t now = millis();
      if (now - started >= req.max_s * 1000u) {
        why = "max time reached";
        send_code = 1001;
        break;
      }
      if (now - last_data >= tunnel::IDLE_MS) {
        why = "idle";
        send_code = 1001;
        break;
      }
      // Four times a second: finding the largest free block walks the heap,
      // and under video this loop turns hundreds of times a second.
      if (now - last_heap_check >= 250) {
        last_heap_check = now;
        if (!heap_ok(RUN_FLOOR_FREE, RUN_FLOOR_BLOCK)) {
          why = "low memory";
          send_code = 1011;
          break;
        }
      }

      // Plaintext mbedTLS already holds counts as readable; what is left in
      // `down` never does -- it is at most a partial frame header, which only
      // more bytes from the socket can complete (waiting on it would spin).
      const bool buffered = esp_tls_get_bytes_avail(tls) > 0;
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(cam, &rfds);
      FD_SET(ws_fd, &rfds);
      struct timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = buffered ? 0 : 200 * 1000;
      const int sel = ::select(std::max(cam, ws_fd) + 1, &rfds, nullptr, nullptr, &tv);
      if (sel < 0 && errno != EINTR) {
        why = "select failed";
        send_code = 1011;
        break;
      }

      // Camera -> server: one recv, one binary frame, written in one go.
      if (sel > 0 && FD_ISSET(cam, &rfds)) {
        uint8_t *payload = up + tunnel::MAX_HEADER;
        const ssize_t n = recv(cam, payload, UP_BUF, 0);
        if (n == 0) {
          why = "camera closed";
          break;
        }
        if (n < 0) {
          if (errno != EAGAIN && errno != EWOULDBLOCK) {
            why = "camera error";
            send_code = 1011;
            break;
          }
        } else {
          uint8_t mask[4];
          const uint32_t m = esp_random();
          memcpy(mask, &m, 4);
          const size_t hl = tunnel::header_size(static_cast<uint64_t>(n));
          uint8_t *frame = payload - hl;
          tunnel::encode_header(frame, tunnel::OP_BINARY, true, static_cast<uint64_t>(n), mask);
          tunnel::apply_mask(payload, static_cast<size_t>(n), mask);
          if (!tls_write_all(tls, frame, hl + static_cast<size_t>(n))) {
            why = "server write failed";
            send_code = 0;  // the connection is gone; nothing more to send
            break;
          }
          to_server += static_cast<uint64_t>(n);
          last_data = millis();
        }
      }

      // Server -> camera.
      if (buffered || (sel > 0 && FD_ISSET(ws_fd, &rfds))) {
        if (rx_len < DOWN_BUF) {
          const ssize_t n = esp_tls_conn_read(tls, down + rx_len, DOWN_BUF - rx_len);
          if (n == 0) {
            why = "server closed";
            send_code = 0;
            break;
          }
          if (n < 0 && n != ESP_TLS_ERR_SSL_WANT_READ && n != ESP_TLS_ERR_SSL_WANT_WRITE) {
            why = "server read failed";
            send_code = 0;
            break;
          }
          if (n > 0)
            rx_len += static_cast<size_t>(n);
        }
        // Frames out of [0, rx_len); payload streams to the camera as it comes.
        size_t pos = 0;
        while (why == nullptr) {
          if (!in_frame) {
            const int hl = tunnel::decode_header(down + pos, rx_len - pos, &fh);
            if (hl == 0)
              break;
            if (hl < 0) {
              why = "protocol error";
              send_code = 1002;
              break;
            }
            pos += static_cast<size_t>(hl);
            if (fh.opcode == tunnel::OP_TEXT) {
              why = "text frame";
              send_code = 1003;
              break;
            }
            if (fh.opcode == tunnel::OP_BINARY) {
              if (fragmented) {
                why = "protocol error";
                send_code = 1002;
                break;
              }
              fragmented = !fh.fin;
            } else if (fh.opcode == tunnel::OP_CONT) {
              if (!fragmented) {
                why = "protocol error";
                send_code = 1002;
                break;
              }
              fragmented = !fh.fin;
            }
            in_frame = true;
            left = fh.len;
            ctrl_len = 0;
          }
          const size_t take = static_cast<size_t>(std::min<uint64_t>(left, rx_len - pos));
          if (take > 0) {
            if (fh.opcode & 0x08) {
              memcpy(ctrl + ctrl_len, down + pos, take);  // <= 125 by decode_header
              ctrl_len += take;
            } else {
              if (!send_all(cam, down + pos, take)) {
                why = "camera write failed";
                send_code = 1011;
                break;
              }
              to_camera += take;
              last_data = millis();
            }
            pos += take;
            left -= take;
          }
          if (left > 0)
            break;  // the rest of this payload has not arrived yet
          in_frame = false;
          if (fh.opcode == tunnel::OP_PING) {
            if (!send_control(tls, tunnel::OP_PONG, ctrl, ctrl_len)) {
              why = "server write failed";
              send_code = 0;
            }
          } else if (fh.opcode == tunnel::OP_CLOSE) {
            peer_closed = true;
            peer_code = tunnel::close_code(ctrl, ctrl_len);
            why = "server closed";
          }
        }
        // Only ever a partial header (<= 13 bytes) is left over.
        rx_len -= pos;
        if (rx_len > 0 && pos > 0)
          memmove(down, down + pos, rx_len);
      }
    }
  } while (false);

  // ---- every exit comes through here ----
  if (!result_sent)
    this->tunnel_result_(t, false, err[0] != '\0' ? err : "ws failed: closed");
  if (cam >= 0)
    close(cam);
  if (tls != nullptr) {
    if (result_sent || send_code == 1011) {
      // Close handshake: echo the server's close, or send ours and give the
      // server a moment to answer (its reply is read and dropped).
      bool sent = false;
      if (peer_closed) {
        sent = send_close(tls, peer_code == 1005 ? 1000 : peer_code);
      } else if (send_code != 0) {
        sent = send_close(tls, send_code);
        int fd = -1;
        if (sent && down != nullptr && esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
          set_timeouts(fd, READ_SLICE_MS, READ_SLICE_MS);
          const uint32_t t0 = millis();
          while (millis() - t0 < CLOSE_WAIT_MS) {
            const ssize_t n = esp_tls_conn_read(tls, down, DOWN_BUF);
            if (n == 0 || (n < 0 && n != ESP_TLS_ERR_SSL_WANT_READ && n != ESP_TLS_ERR_SSL_WANT_WRITE))
              break;
          }
        }
      }
      (void) sent;
    }
    esp_tls_conn_destroy(tls);
  }
  heap_caps_free(up);
  heap_caps_free(down);
  if (result_sent) {
    ESP_LOGI(TAG, "Tunnel %s: closed (%s) after %" PRIu32 " s; %" PRIu32 " KB to server, %" PRIu32
                  " KB to camera; stack %u B unused",
             req.tunnel, why != nullptr ? why : "error", (millis() - started) / 1000,
             static_cast<uint32_t>(to_server / 1024), static_cast<uint32_t>(to_camera / 1024),
             (unsigned) uxTaskGetStackHighWaterMark(nullptr));
  } else {
    ESP_LOGW(TAG, "Tunnel %s: failed: %s", req.tunnel, err);
  }
}

}  // namespace tank_cloud
}  // namespace esphome

#endif  // USE_TANK_CLOUD_TUNNEL
