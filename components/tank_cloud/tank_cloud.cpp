#include "tank_cloud.h"

#include "esphome/components/network/util.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/version.h"

#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include <esp_crt_bundle.h>
#endif
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_timer.h>
// SHA-256 of a downloaded firmware image. ESP-IDF 5 (mbedTLS 3) has the legacy mbedtls_sha256_*
// API; ESP-IDF 6 ships mbedTLS 4, which removed it in favour of PSA Crypto (always enabled there).
#if __has_include(<mbedtls/sha256.h>)
#include <mbedtls/sha256.h>
#define TANK_CLOUD_SHA_LEGACY 1
#else
#include <psa/crypto.h>
#define TANK_CLOUD_SHA_LEGACY 0
#endif
#include <nvs.h>

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstring>

namespace esphome {
namespace tank_cloud {

static const char *const TAG = "tank_cloud";

namespace {
// Streaming SHA-256 over whichever crypto API this ESP-IDF has (see the includes).
class Sha256 {
 public:
#if TANK_CLOUD_SHA_LEGACY
  Sha256() {
    mbedtls_sha256_init(&this->ctx_);
    this->ok_ = mbedtls_sha256_starts(&this->ctx_, 0) == 0;
  }
  ~Sha256() { mbedtls_sha256_free(&this->ctx_); }
  void update(const uint8_t *data, size_t len) {
    if (this->ok_)
      this->ok_ = mbedtls_sha256_update(&this->ctx_, data, len) == 0;
  }
  bool finish(uint8_t out[32]) { return this->ok_ && mbedtls_sha256_finish(&this->ctx_, out) == 0; }
#else
  Sha256() { this->ok_ = psa_crypto_init() == PSA_SUCCESS && psa_hash_setup(&this->op_, PSA_ALG_SHA_256) == PSA_SUCCESS; }
  ~Sha256() { psa_hash_abort(&this->op_); }
  void update(const uint8_t *data, size_t len) {
    if (this->ok_)
      this->ok_ = psa_hash_update(&this->op_, data, len) == PSA_SUCCESS;
  }
  bool finish(uint8_t out[32]) {
    size_t n = 0;
    return this->ok_ && psa_hash_finish(&this->op_, out, 32, &n) == PSA_SUCCESS && n == 32;
  }
#endif
  Sha256(const Sha256 &) = delete;
  Sha256 &operator=(const Sha256 &) = delete;

 private:
#if TANK_CLOUD_SHA_LEGACY
  mbedtls_sha256_context ctx_;
#else
  psa_hash_operation_t op_ = PSA_HASH_OPERATION_INIT;
#endif
  bool ok_{false};
};
}  // namespace

using proto::Action;
using proto::Command;
using proto::StateValue;

// ============================================================ main loop side

void TankCloud::add_slot_(EntityBase *e, Comp comp) {
  if (e->is_internal())
    return;  // never exported, exactly as MQTT leaves them out
  if (this->slots_.size() >= MAX_ENTITIES) {
    ESP_LOGW(TAG, "More than %u entities; '%s' is not exported", (unsigned) MAX_ENTITIES,
             LOG_STR_ARG(e->get_log_name()));
    return;
  }
  Slot s{};
  s.owner = this;
  s.entity = e;
  s.comp = comp;
  s.text_idx = -1;
  if (comp == Comp::TEXT_SENSOR) {
    s.text_idx = static_cast<int16_t>(this->text_vals_.size());
    this->text_vals_.emplace_back();
  }
  this->slots_.push_back(s);
}

// One state callback per exported entity, registered with the entity's own
// add_on_state_callback(). Every platform here fires it after the new state
// is stored, on the main loop. The callback ignores its arguments (their
// types differ per platform and per ESPHome release) and re-reads the
// entity, so the slot always holds what the entity itself now says.
//
// Not ESPHome's ControllerRegistry: its contract changed in 2026.11 (a
// registered controller must implement on_*_update for every entity type in
// the build, light, climate and text included), and an external component
// cannot keep up with that list release by release. A Slot pointer is one
// word, so ESPHome stores each of these inline: 8 bytes an entity, no heap.
void TankCloud::subscribe_(Slot *s) {
  auto cb = [s](auto &&...) { s->owner->capture_(*s); };
  switch (s->comp) {
#ifdef USE_SENSOR
    case Comp::SENSOR:
      static_cast<sensor::Sensor *>(s->entity)->add_on_state_callback(cb);
      break;
#endif
#ifdef USE_BINARY_SENSOR
    case Comp::BINARY_SENSOR:
      static_cast<binary_sensor::BinarySensor *>(s->entity)->add_on_state_callback(cb);
      break;
#endif
#ifdef USE_SWITCH
    case Comp::SWITCH:
      static_cast<switch_::Switch *>(s->entity)->add_on_state_callback(cb);
      break;
#endif
#ifdef USE_NUMBER
    case Comp::NUMBER:
      static_cast<number::Number *>(s->entity)->add_on_state_callback(cb);
      break;
#endif
#ifdef USE_SELECT
    case Comp::SELECT:
      static_cast<select::Select *>(s->entity)->add_on_state_callback(cb);
      break;
#endif
#ifdef USE_TEXT_SENSOR
    case Comp::TEXT_SENSOR:
      static_cast<text_sensor::TextSensor *>(s->entity)->add_on_state_callback(cb);
      break;
#endif
    default:
      break;  // buttons have no state
  }
}

void TankCloud::setup() {
  this->state_mutex_ = xSemaphoreCreateMutex();
  this->status_mutex_ = xSemaphoreCreateMutex();
  this->cmd_queue_ = xQueueCreate(QUEUE_DEPTH, sizeof(Command));
  this->result_queue_ = xQueueCreate(QUEUE_DEPTH, sizeof(Result));
  if (this->state_mutex_ == nullptr || this->status_mutex_ == nullptr || this->cmd_queue_ == nullptr ||
      this->result_queue_ == nullptr) {
    ESP_LOGE(TAG, "Out of memory creating queues; cloud link disabled");
    this->mark_failed();
    return;
  }
  get_mac_address_into_buffer(this->mac12_);
#ifdef USE_TANK_CLOUD_TUNNEL
  this->tunnel_setup_();
#endif

#ifdef USE_SENSOR
  for (auto *obj : App.get_sensors())
    this->add_slot_(obj, Comp::SENSOR);
#endif
#ifdef USE_BINARY_SENSOR
  for (auto *obj : App.get_binary_sensors())
    this->add_slot_(obj, Comp::BINARY_SENSOR);
#endif
#ifdef USE_SWITCH
  for (auto *obj : App.get_switches())
    this->add_slot_(obj, Comp::SWITCH);
#endif
#ifdef USE_NUMBER
  for (auto *obj : App.get_numbers())
    this->add_slot_(obj, Comp::NUMBER);
#endif
#ifdef USE_SELECT
  for (auto *obj : App.get_selects())
    this->add_slot_(obj, Comp::SELECT);
#endif
#ifdef USE_BUTTON
  for (auto *obj : App.get_buttons())
    this->add_slot_(obj, Comp::BUTTON);
#endif
#ifdef USE_TEXT_SENSOR
  for (auto *obj : App.get_text_sensors())
    this->add_slot_(obj, Comp::TEXT_SENSOR);
#endif

  // Everything as it stands now, all dirty: the first states post after the
  // hello carries the full set.
  for (auto &s : this->slots_) {
    this->read_entity_(s);
    s.flags |= F_DIRTY;
  }
  this->any_dirty_ = true;

  // slots_ never grows past this point, so the Slot pointers stay valid.
  this->slots_.shrink_to_fit();
  for (auto &s : this->slots_)
    this->subscribe_(&s);

  // Pinned to core 0 on dual-core chips: ESPHome's loop runs on core 1, so a
  // TLS handshake (a few hundred ms of big-number maths) never competes with
  // it for CPU. Priority 1 keeps it under the Wi-Fi and BLE stacks.
  BaseType_t ok;
#if CONFIG_FREERTOS_UNICORE || !defined(CONFIG_FREERTOS_NUMBER_OF_CORES) || CONFIG_FREERTOS_NUMBER_OF_CORES < 2
  ok = xTaskCreate(TankCloud::task_entry_, "tank_cloud", this->task_stack_, this, 1, nullptr);
#else
  ok = xTaskCreatePinnedToCore(TankCloud::task_entry_, "tank_cloud", this->task_stack_, this, 1, nullptr, 0);
#endif
  if (ok != pdPASS) {
    ESP_LOGE(TAG, "Could not start the cloud task (%" PRIu32 " B stack); cloud link disabled", this->task_stack_);
    this->set_status_("disabled: no memory for task");
    return;
  }
  ESP_LOGI(TAG, "Exporting %u entities to %s", (unsigned) this->slots_.size(), this->base_url_);
}

void TankCloud::read_entity_(Slot &s) {
  s.flags &= F_DIRTY;
  switch (s.comp) {
#ifdef USE_SENSOR
    case Comp::SENSOR: {
      auto *obj = static_cast<sensor::Sensor *>(s.entity);
      if (obj->has_state())
        s.flags |= F_HAS;
      s.num = obj->state;
      break;
    }
#endif
#ifdef USE_BINARY_SENSOR
    case Comp::BINARY_SENSOR: {
      auto *obj = static_cast<binary_sensor::BinarySensor *>(s.entity);
      if (obj->has_state())
        s.flags |= F_HAS;
      if (obj->state)
        s.flags |= F_BOOL;
      break;
    }
#endif
#ifdef USE_SWITCH
    case Comp::SWITCH: {
      auto *obj = static_cast<switch_::Switch *>(s.entity);
      s.flags |= F_HAS;
      if (obj->state)
        s.flags |= F_BOOL;
      break;
    }
#endif
#ifdef USE_NUMBER
    case Comp::NUMBER: {
      auto *obj = static_cast<number::Number *>(s.entity);
      if (obj->has_state())
        s.flags |= F_HAS;
      s.num = obj->state;
      break;
    }
#endif
#ifdef USE_SELECT
    case Comp::SELECT: {
      auto *obj = static_cast<select::Select *>(s.entity);
      auto idx = obj->active_index();
      if (obj->has_state() && idx.has_value()) {
        s.flags |= F_HAS;
        s.num = static_cast<float>(*idx);
      }
      break;
    }
#endif
#ifdef USE_TEXT_SENSOR
    case Comp::TEXT_SENSOR: {
      auto *obj = static_cast<text_sensor::TextSensor *>(s.entity);
      if (obj->has_state())
        s.flags |= F_HAS;
      const std::string &v = obj->get_state();
      this->text_vals_[s.text_idx].assign(v.data(), proto::utf8_truncate(v.data(), v.size(), MAX_TEXT));
      break;
    }
#endif
    default:
      break;
  }
}

void TankCloud::capture_(Slot &s) {
  // Zero wait. The task holds this mutex only to copy values (no I/O), so a
  // collision is rare; when it happens the update is not lost, just re-read
  // on the next loop() through missed_.
  if (xSemaphoreTake(this->state_mutex_, 0) != pdTRUE) {
    this->missed_ = true;
    return;
  }
  this->read_entity_(s);
  s.flags |= F_DIRTY;
  xSemaphoreGive(this->state_mutex_);
  this->any_dirty_ = true;
}

void TankCloud::loop() {
  this->net_up_ = network::is_connected();

  if (this->reboot_pending_) {
    // A new build is in the next slot (or the old one is back). From the
    // main loop, through ESPHome's own shutdown path, like any OTA.
    this->reboot_pending_ = false;
    ESP_LOGW(TAG, "Restarting into the new firmware");
    App.safe_reboot();
    return;
  }

  if (this->missed_ && xSemaphoreTake(this->state_mutex_, 0) == pdTRUE) {
    this->missed_ = false;
    for (auto &s : this->slots_) {
      this->read_entity_(s);
      s.flags |= F_DIRTY;
    }
    xSemaphoreGive(this->state_mutex_);
    this->any_dirty_ = true;
  }

  // Commands the task fetched. A few per pass so a burst cannot stretch one
  // loop iteration; the rest wait 16 ms for the next.
  Command cmd;
  for (int n = 0; n < 4 && xQueueReceive(this->cmd_queue_, &cmd, 0) == pdTRUE; n++) {
    Result res{};
    this->execute_(cmd, res);
    if (xQueueSend(this->result_queue_, &res, 0) != pdTRUE)
      ESP_LOGW(TAG, "Result queue full; command %s will be offered again", res.id);
    this->outstanding_--;
  }

  this->publish_diagnostics_();
}

void TankCloud::execute_(const Command &cmd, Result &res) {
  snprintf(res.id, sizeof(res.id), "%s", cmd.id);
  res.ok = false;
  if (cmd.parse_error[0] != '\0') {
    snprintf(res.error, sizeof(res.error), "%s", cmd.parse_error);
    return;
  }
  Comp comp;
  const char *object_id;
  if (!proto::split_key(cmd.key, &comp, &object_id)) {
    snprintf(res.error, sizeof(res.error), "unknown key '%.60s'", cmd.key);
    return;
  }
  EntityBase *entity = nullptr;
  char oid_buf[OBJECT_ID_MAX_LEN];
  for (auto &s : this->slots_) {
    if (s.comp != comp)
      continue;
    StringRef oid = s.entity->get_object_id_to(oid_buf);
    if (oid.size() == strlen(object_id) && memcmp(oid.c_str(), object_id, oid.size()) == 0) {
      entity = s.entity;
      break;
    }
  }
  if (entity == nullptr) {
    snprintf(res.error, sizeof(res.error), "unknown key '%.60s'", cmd.key);
    return;
  }
  if (!proto::action_fits(comp, cmd.action)) {
    snprintf(res.error, sizeof(res.error), "action does not apply to a %s", proto::comp_name(comp));
    return;
  }

  // Through each entity's own call API -- what MQTT, the native API and the
  // web server all do -- so on_value triggers, restore_value and the
  // entities' own range checks run exactly as if Home Assistant had sent it.
  switch (comp) {
#ifdef USE_NUMBER
    case Comp::NUMBER: {
      auto *obj = static_cast<number::Number *>(entity);
      if (proto::check_number(cmd, obj->traits.get_min_value(), obj->traits.get_max_value(), res.error,
                              sizeof(res.error)) != nullptr)
        return;
      obj->make_call().set_value(cmd.vnum).perform();
      break;
    }
#endif
#ifdef USE_SELECT
    case Comp::SELECT: {
      auto *obj = static_cast<select::Select *>(entity);
      if (cmd.vkind != Command::V_STR) {
        snprintf(res.error, sizeof(res.error), "select_option needs a string");
        return;
      }
      if (!obj->has_option(cmd.vstr)) {
        snprintf(res.error, sizeof(res.error), "'%.60s' is not an option", cmd.vstr);
        return;
      }
      obj->make_call().set_option(cmd.vstr).perform();
      break;
    }
#endif
#ifdef USE_SWITCH
    case Comp::SWITCH: {
      auto *obj = static_cast<switch_::Switch *>(entity);
      if (cmd.action == Action::TURN_ON) {
        obj->turn_on();
      } else {
        obj->turn_off();
      }
      break;
    }
#endif
#ifdef USE_BUTTON
    case Comp::BUTTON:
      static_cast<button::Button *>(entity)->press();
      break;
#endif
    default:
      snprintf(res.error, sizeof(res.error), "action does not apply to a %s", proto::comp_name(comp));
      return;
  }
  res.ok = true;
  ESP_LOGI(TAG, "Command %s: %s done", cmd.id, cmd.key);
}

void TankCloud::publish_diagnostics_() {
#ifdef USE_TEXT_SENSOR
  if (this->status_sensor_ != nullptr && this->status_changed_ && xSemaphoreTake(this->status_mutex_, 0) == pdTRUE) {
    std::string copy(this->status_);
    this->status_changed_ = false;
    xSemaphoreGive(this->status_mutex_);
    this->status_sensor_->publish_state(copy);
  }
#endif
#ifdef USE_SENSOR
  uint32_t f = this->failures_;
  if (this->failures_sensor_ != nullptr && f != this->published_failures_) {
    this->published_failures_ = f;
    this->failures_sensor_->publish_state(static_cast<float>(f));
  }
  // The task's stack high-water mark only ever falls; publish it when it does.
  uint32_t sf = this->stack_free_;
  if (this->stack_free_sensor_ != nullptr && sf != 0 && sf != this->published_stack_free_) {
    this->published_stack_free_ = sf;
    this->stack_free_sensor_->publish_state(static_cast<float>(sf));
  }
#endif
}

void TankCloud::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Tank Cloud:\n"
                "  URL: %s\n"
                "  Unique ids: %s\n"
                "  Entities: %u\n"
                "  Batch: %" PRIu32 " ms, long poll: %" PRIu32 " s, timeout: %" PRIu32 " ms, max backoff: %" PRIu32
                " ms\n"
                "  Task stack: %" PRIu32 " B",
                this->base_url_, this->mac_unique_ids_ ? "mac" : "legacy", (unsigned) this->slots_.size(),
                this->batch_ms_, this->command_wait_s_, this->timeout_ms_, this->max_backoff_ms_, this->task_stack_);
#ifdef USE_TANK_CLOUD_TUNNEL
  ESP_LOGCONFIG(TAG, "  Camera tunnel: on (RFC 1918 IPv4 only, max %d at once, <= %" PRIu32 " s each)%s",
                tunnel::MAX_TUNNELS, tunnel::MAX_SECONDS, this->api_url_ok_ ? "" : " -- DISABLED: url is not https");
#endif
}

// ================================================================ task side

void TankCloud::set_status_(const char *fmt, ...) {
  char buf[sizeof(this->status_)];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  // The task may wait here: the main loop holds this mutex for one string copy.
  xSemaphoreTake(this->status_mutex_, portMAX_DELAY);
  bool changed = strcmp(buf, this->status_) != 0;
  if (changed)
    memcpy(this->status_, buf, sizeof(buf));
  xSemaphoreGive(this->status_mutex_);
  if (changed) {
    this->status_changed_ = true;
    ESP_LOGI(TAG, "%s", buf);
  }
}

void TankCloud::log_heap_(const char *when) {
  ESP_LOGI(TAG, "%s: internal heap %u free, largest block %u; task stack %" PRIu32 " B unused", when,
           (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), this->stack_free_.load());
}

void TankCloud::task_entry_(void *arg) { static_cast<TankCloud *>(arg)->task_(); }

bool TankCloud::ensure_client_() {
  if (this->client_ != nullptr)
    return true;
  snprintf(this->url_, sizeof(this->url_), "%s/v1/device/hello", this->base_url_);
  esp_http_client_config_t cfg{};
  cfg.url = this->url_;
  cfg.timeout_ms = static_cast<int>(this->timeout_ms_);
  // Small: requests are streamed and responses read in pieces, so these
  // only have to hold the headers.
  cfg.buffer_size = 1024;
  cfg.buffer_size_tx = 1024;
  cfg.disable_auto_redirect = true;
  // TCP keep-alive probes, so a connection that died during a quiet spell
  // is noticed by the stack rather than by the next request timing out.
  cfg.keep_alive_enable = true;
  cfg.keep_alive_idle = 30;
  cfg.keep_alive_interval = 5;
  cfg.keep_alive_count = 3;
  cfg.user_agent = "tank_cloud ESPHome/" ESPHOME_VERSION;
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
  if (strncmp(this->base_url_, "https://", 8) == 0)
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
  this->client_ = esp_http_client_init(&cfg);
  if (this->client_ == nullptr)
    return false;
  esp_http_client_set_header(this->client_, "X-Device-Key", this->device_key_);
  esp_http_client_set_header(this->client_, "Content-Type", "application/json");
  esp_http_client_set_header(this->client_, "Accept", "application/json");
  return true;
}

void TankCloud::drop_connection_() {
  if (this->client_ != nullptr && this->conn_open_)
    esp_http_client_close(this->client_);
  this->conn_open_ = false;
}

void TankCloud::fail_(const char *what, int code) {
  uint32_t n = ++this->failures_;
  this->drop_connection_();
  this->live_ = false;
  this->need_hello_ = true;
  this->full_pending_ = true;
  uint32_t shift = std::min<uint32_t>(n - 1, 16);
  uint32_t backoff = std::min<uint32_t>(this->max_backoff_ms_, 1000u << shift);
  this->backoff_until_ms_ = millis() + backoff;

  char detail[64] = "";
  if (code < 0) {
    snprintf(detail, sizeof(detail), "%s", esp_err_to_name(-code));
  } else {
    // First few characters of the server's reply: usually the reason.
    size_t len = std::min<size_t>(this->resp_len_, 40);
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < sizeof(detail); i++) {
      char c = this->resp_buf_[i];
      detail[j++] = (c >= 32 && c < 127) ? c : ' ';
    }
    detail[j] = '\0';
  }
  this->set_status_("%s: %s%d %s (retry %" PRIu32 " s)", what, code < 0 ? "error " : "HTTP ", code < 0 ? -code : code,
                    detail, backoff / 1000);
}

int TankCloud::stream_body_(const char *prefix, ItemFn items, size_t count, const char *suffix, bool send) {
  int total = 0;
  auto put = [&](const char *data, size_t len) -> bool {
    if (send && len > 0 && esp_http_client_write(this->client_, data, static_cast<int>(len)) != static_cast<int>(len))
      return false;
    total += static_cast<int>(len);
    return true;
  };
  if (!put(prefix, strlen(prefix)))
    return -1;
  bool first = true;
  for (size_t i = 0; i < count; i++) {
    size_t len = items(this, i, this->item_buf_, ITEM_BUF);
    if (len == 0)
      continue;
    if (!first && !put(",", 1))
      return -1;
    first = false;
    if (!put(this->item_buf_, len))
      return -1;
  }
  if (!put(suffix, strlen(suffix)))
    return -1;
  return total;
}

int TankCloud::request_(esp_http_client_method_t method, const char *path, const char *prefix, ItemFn items,
                        size_t count, const char *suffix, uint32_t timeout_ms) {
  int body_len = 0;
  if (prefix != nullptr)
    body_len = this->stream_body_(prefix, items, count, suffix, false);

  // Twice at most: a kept-alive connection the server or a NAT has quietly
  // dropped fails on first use, and that is not an outage -- reconnect once
  // before calling it one.
  for (int attempt = 0; attempt < 2; attempt++) {
    const bool reused = this->conn_open_;
    uint32_t heap_before = 0;
    if (!reused)
      heap_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    snprintf(this->url_, sizeof(this->url_), "%s%s", this->base_url_, path);
    esp_http_client_set_url(this->client_, this->url_);
    esp_http_client_set_method(this->client_, method);
    esp_http_client_set_timeout_ms(this->client_, static_cast<int>(timeout_ms));

    esp_err_t err = esp_http_client_open(this->client_, prefix != nullptr ? body_len : 0);
    if (err == ESP_OK && prefix != nullptr && this->stream_body_(prefix, items, count, suffix, true) != body_len)
      err = ESP_ERR_HTTP_WRITE_DATA;
    if (err == ESP_OK && esp_http_client_fetch_headers(this->client_) < 0)
      err = ESP_ERR_HTTP_FETCH_HEADER;
    if (err != ESP_OK) {
      esp_http_client_close(this->client_);
      this->conn_open_ = false;
      if (reused)
        continue;
      this->resp_len_ = 0;
      return -static_cast<int>(err);
    }
    this->conn_open_ = true;
    const int status = esp_http_client_get_status_code(this->client_);

    int got = esp_http_client_read_response(this->client_, this->resp_buf_, RESP_BUF);
    this->resp_len_ = got > 0 ? static_cast<size_t>(got) : 0;
    this->resp_buf_[this->resp_len_] = '\0';
    this->resp_truncated_ = !esp_http_client_is_complete_data_received(this->client_);
    if (this->resp_truncated_) {
      // Too big to parse, but read it off the wire so the connection can be
      // used again; if even that fails the connection goes.
      if (esp_http_client_flush_response(this->client_, nullptr) != ESP_OK) {
        esp_http_client_close(this->client_);
        this->conn_open_ = false;
      }
    }
    if (this->conn_open_ && !esp_http_client_is_persistent_connection(this->client_)) {
      esp_http_client_close(this->client_);
      this->conn_open_ = false;
    }
    if (!reused) {
      // What one TLS session costs on this board, read at the moment it is
      // most expensive.
      ESP_LOGI(TAG, "Connected to %s: internal heap %" PRIu32 " -> %u free, largest block %u", this->base_url_,
               heap_before, (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
               (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    return status;
  }
  return -static_cast<int>(ESP_FAIL);
}

size_t TankCloud::key_of_(const Slot &s, char *buf, size_t n) const {
  char oid_buf[OBJECT_ID_MAX_LEN];
  StringRef oid = s.entity->get_object_id_to(oid_buf);
  int len = snprintf(buf, n, "%s/%s", proto::comp_name(s.comp), oid.c_str());
  return (len < 0 || static_cast<size_t>(len) >= n) ? 0 : static_cast<size_t>(len);
}

size_t TankCloud::hello_item_(TankCloud *self, size_t i, char *buf, size_t n) {
  const Slot &s = self->slots_[i];
  EntityBase *e = s.entity;
  proto::EntityMeta m;
  char key[OBJECT_ID_MAX_LEN + 16];
  char oid_buf[OBJECT_ID_MAX_LEN];
  char uid[MAC_ADDRESS_BUFFER_SIZE + OBJECT_ID_MAX_LEN + 24];
  char dc_buf[MAX_DEVICE_CLASS_LENGTH];
  char icon_buf[MAX_ICON_LENGTH];
  if (self->key_of_(s, key, sizeof(key)) == 0)
    return 0;
  StringRef oid = e->get_object_id_to(oid_buf);
  m.key = key;
  m.comp = s.comp;
  char name_buf[ENTITY_NAME_BUF_SIZE];
  const char *name = e->get_name_to(name_buf).c_str();
  m.name = name;
  m.object_id = oid.c_str();
  // The name hash is ESPHome's own fnv1_hash over the same string, fetched
  // the same way, that MQTT hashes: mqtt_component.cpp send_discovery_()
  // does fnv1_hash(get_entity()->get_name_to(name_buf).c_str()) in 2026.11
  // and 2026.12.
  if (proto::format_unique_id(uid, sizeof(uid), self->mac_unique_ids_, self->mac12_, s.comp, oid.c_str(),
                              fnv1_hash(name)) > 0)
    m.unique_id = uid;
  StringRef uom = e->get_unit_of_measurement_ref();
  m.unit = uom.c_str();
  m.device_class = e->get_device_class_to(dc_buf);
  m.icon = e->get_icon_to(icon_buf);
  switch (e->get_entity_category()) {
    case ENTITY_CATEGORY_CONFIG:
      m.entity_category = "config";
      break;
    case ENTITY_CATEGORY_DIAGNOSTIC:
      m.entity_category = "diagnostic";
      break;
    default:
      break;
  }
  const char *options[64];
  switch (s.comp) {
#ifdef USE_SENSOR
    case Comp::SENSOR: {
      auto *obj = static_cast<sensor::Sensor *>(e);
      if (obj->get_state_class() != sensor::STATE_CLASS_NONE)
        m.state_class = LOG_STR_ARG(sensor::state_class_to_string(obj->get_state_class()));
      m.has_accuracy = obj->has_accuracy_decimals();
      m.accuracy_decimals = obj->get_accuracy_decimals();
      break;
    }
#endif
#ifdef USE_NUMBER
    case Comp::NUMBER: {
      auto *obj = static_cast<number::Number *>(e);
      m.min = obj->traits.get_min_value();
      m.max = obj->traits.get_max_value();
      m.step = obj->traits.get_step();
      switch (obj->traits.get_mode()) {
        case number::NUMBER_MODE_BOX:
          m.mode = "box";
          break;
        case number::NUMBER_MODE_SLIDER:
          m.mode = "slider";
          break;
        default:
          m.mode = "auto";
          break;
      }
      break;
    }
#endif
#ifdef USE_SELECT
    case Comp::SELECT: {
      auto *obj = static_cast<select::Select *>(e);
      size_t count = std::min<size_t>(obj->size(), 64);
      for (size_t k = 0; k < count; k++)
        options[k] = obj->option_at(k);
      m.options = options;
      m.option_count = count;
      break;
    }
#endif
    default:
      break;
  }
  size_t len = proto::build_entity_item(buf, n, m);
  if (len == 0)
    ESP_LOGW(TAG, "'%s' does not fit the hello item buffer; left out", key);
  return len;
}

size_t TankCloud::state_item_(TankCloud *self, size_t i, char *buf, size_t n) {
  const Snap &snap = self->snap_[i];
  const Slot &s = self->slots_[snap.slot];
  char key[OBJECT_ID_MAX_LEN + 16];
  if (self->key_of_(s, key, sizeof(key)) == 0)
    return 0;
  const bool has = (snap.flags & F_HAS) != 0;
  StateValue v;
  char num_buf[VALUE_ACCURACY_MAX_LEN];
  switch (s.comp) {
#ifdef USE_SENSOR
    case Comp::SENSOR:
      v = proto::number_state(has, snap.num);
      if (v.kind == StateValue::NUM) {
        // Same text MQTT publishes for this sensor.
        v.len = value_accuracy_to_buf(num_buf, snap.num,
                                      static_cast<sensor::Sensor *>(s.entity)->get_accuracy_decimals());
        v.str = num_buf;
        v.kind = StateValue::TEXT_NUM;
      }
      break;
#endif
    case Comp::NUMBER:
      v = proto::number_state(has, snap.num);
      break;
    case Comp::BINARY_SENSOR:
    case Comp::SWITCH:
      if (has) {
        v.kind = StateValue::BOOL;
        v.b = (snap.flags & F_BOOL) != 0;
      }
      break;
#ifdef USE_SELECT
    case Comp::SELECT:
      if (has) {
        const char *opt = static_cast<select::Select *>(s.entity)->option_at(static_cast<size_t>(snap.num));
        if (opt != nullptr) {
          v.kind = StateValue::STR;
          v.str = opt;
          v.len = strlen(opt);
        }
      }
      break;
#endif
    case Comp::TEXT_SENSOR:
      if (has) {
        const std::string &t = self->text_snap_[s.text_idx];
        v.kind = StateValue::STR;
        v.str = t.data();
        v.len = t.size();
      }
      break;
    default:
      return 0;
  }
  return proto::build_state_item(buf, n, key, v);
}

bool TankCloud::hello_() {
  // The hello's header fields, built by ArduinoJson so they are escaped
  // properly, with an empty entities array that is then cut open: the
  // entities are streamed in between, one bounded item at a time, so the
  // whole ~40 KB document never exists in RAM.
  char prefix[512];
  {
    JsonDocument doc;
    doc["device_name"] = App.get_name().c_str();
    doc["friendly_name"] = App.get_friendly_name().c_str();
    char mac_pretty[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    doc["mac"] = get_mac_address_pretty_into_buffer(mac_pretty);
    char fw[80];
    char built[Application::BUILD_TIME_STR_SIZE];
    App.get_build_time_string(built);
    snprintf(fw, sizeof(fw), "config 0x%08" PRIx32 ", built %s", App.get_config_hash(), built);
    doc["firmware_version"] = fw;
    doc["esphome_version"] = ESPHOME_VERSION;
    // Identifies this exact build, so the server knows when an update it
    // sent is the one now running.
    char elf_sha[65];
    if (esp_app_get_elf_sha256(elf_sha, sizeof(elf_sha)) == 64)
      doc["app_elf_sha256"] = elf_sha;
    doc["entities"].to<JsonArray>();
    size_t len = serializeJson(doc, prefix, sizeof(prefix));
    if (len < 3 || len >= sizeof(prefix) - 1 || strcmp(prefix + len - 3, "[]}") != 0) {
      this->set_status_("hello: header does not fit");
      return false;
    }
    prefix[len - 2] = '\0';  // keep the '['
  }

  this->set_status_("connecting");
  int status = this->request_(HTTP_METHOD_POST, "/v1/device/hello", prefix, &TankCloud::hello_item_,
                              this->slots_.size(), "]}", this->timeout_ms_);
  if (status != 200 && status != 201) {
    this->fail_(status == 401 ? "hello: key rejected" : "hello", status);
    return false;
  }
  uint32_t interval = this->states_interval_s_;
  if (!proto::parse_hello_reply(this->resp_buf_, this->resp_len_, &interval, this->device_id_,
                                sizeof(this->device_id_))) {
    this->fail_("hello: bad reply", status);
    return false;
  }
  this->states_interval_s_ = interval;
  this->need_hello_ = false;
  this->full_pending_ = true;
  this->commands_pending_ = 1;  // anything queued while we were away
  this->failures_ = 0;
  this->stack_free_ = uxTaskGetStackHighWaterMark(nullptr);
  this->log_heap_("Hello accepted");
  this->set_status_("online");
  if (this->trial_) {
    // The new build reached the API: it stays.
    this->trial_ = false;
    ESP_LOGI(TAG, "New firmware reached the API; keeping it");
    this->queue_fw_result_(this->trial_id_, "installed", nullptr);
    this->fw_result_clears_record_ = true;
  }
  this->take_offer_();
  return true;
}

bool TankCloud::post_states_(bool full) {
  // Copy under the mutex, serialise without it: the main loop is never kept
  // waiting on a socket.
  xSemaphoreTake(this->state_mutex_, portMAX_DELAY);
  this->any_dirty_ = false;
  size_t k = 0;
  for (size_t i = 0; i < this->slots_.size(); i++) {
    Slot &s = this->slots_[i];
    if (s.comp == Comp::BUTTON)
      continue;  // stateless
    if (full || (s.flags & F_DIRTY)) {
      this->snap_[k].slot = static_cast<uint16_t>(i);
      this->snap_[k].flags = s.flags;
      this->snap_[k].num = s.num;
      if (s.text_idx >= 0)
        this->text_snap_[s.text_idx] = this->text_vals_[s.text_idx];
      k++;
    }
    s.flags &= static_cast<uint8_t>(~F_DIRTY);
  }
  xSemaphoreGive(this->state_mutex_);
  this->snap_count_ = k;

  const uint32_t now = millis();
  this->last_post_ms_ = now;
  if (full) {
    this->last_full_ms_ = now;
    this->full_pending_ = false;
  }
  if (k == 0)
    return true;

  char prefix[48];
  snprintf(prefix, sizeof(prefix), "{\"uptime_s\":%" PRIu32 ",\"states\":[",
           static_cast<uint32_t>(esp_timer_get_time() / 1000000));
  int status = this->request_(HTTP_METHOD_POST, "/v1/device/states", prefix, &TankCloud::state_item_, k, "]}",
                              this->timeout_ms_);
  if (status == 401) {
    // Hello again first; the server may have forgotten this device. Nothing
    // was accepted, so the next post after it carries everything.
    this->need_hello_ = true;
    this->full_pending_ = true;
    return false;
  }
  if (status != 200) {
    this->fail_("states", status);
    return false;
  }
  int pending = proto::parse_states_reply(this->resp_buf_, this->resp_len_, &this->live_);
  if (pending > 0)
    this->commands_pending_ = pending;
  this->take_offer_();
  this->stack_free_ = uxTaskGetStackHighWaterMark(nullptr);
  return true;
}

bool TankCloud::poll_commands_(uint32_t wait_s) {
  char path[48];
  // live=1: this build does not mind an empty answer after a quarter second,
  // which is how long the server holds a poll while the tank is watched.
  snprintf(path, sizeof(path), "/v1/device/commands?wait=%" PRIu32 "&live=1", wait_s);
  // The server holds a long poll open for up to wait_s; the timeout covers
  // that plus the ordinary request timeout.
  const uint32_t started = millis();
  int status = this->request_(HTTP_METHOD_GET, path, nullptr, nullptr, 0, nullptr, this->timeout_ms_ + wait_s * 1000);
  this->commands_pending_ = 0;
  // A long poll that comes back empty at once (a server or proxy that does
  // not hold it) must not turn into a request loop.
  const bool quick_empty = wait_s > 0 && (millis() - started) < 200 &&
                           (status == 204 || (status == 200 && this->resp_len_ <= 2));
  if (quick_empty)
    vTaskDelay(pdMS_TO_TICKS(1000));
  if (status == 204)
    return true;
  if (status == 401) {
    this->need_hello_ = true;
    return false;
  }
  if (status != 200) {
    this->fail_("commands", status);
    return false;
  }
  if (this->resp_truncated_) {
    this->fail_("commands: reply too large", status);
    return false;
  }
  Command *cmds = reinterpret_cast<Command *>(this->item_buf_);
  static_assert(sizeof(Command) * 4 <= ITEM_BUF, "item buffer too small for a command batch");
  int n = proto::parse_commands(this->resp_buf_, this->resp_len_, cmds, 4);
  if (n < 0) {
    this->fail_("commands: bad reply", status);
    return false;
  }
  // A full batch may mean more are waiting; ask again straight away.
  if (n == 4)
    this->commands_pending_ = 1;
  for (int i = 0; i < n; i++) {
    const Command &c = cmds[i];
    // Already run (our ack was lost)? Ack again from memory, do not repeat.
    bool seen = false;
    for (const Result &r : this->recent_) {
      if (r.id[0] != '\0' && strcmp(r.id, c.id) == 0) {
        this->pending_results_.push_back(r);
        seen = true;
        break;
      }
    }
    if (seen)
      continue;
#ifdef USE_TANK_CLOUD_TUNNEL
    // Run by the task itself, not the main loop: it only starts another task.
    // Its value is an object, which parse_commands leaves as V_OTHER (and its
    // action, "open", as unknown); the tunnel code reads it from the reply.
    if (strcmp(c.key, "tunnel/open") == 0) {
      this->open_tunnel_(c.id);
      continue;
    }
#endif
    if (c.parse_error[0] != '\0') {
      Result r{};
      snprintf(r.id, sizeof(r.id), "%s", c.id);
      snprintf(r.error, sizeof(r.error), "%s", c.parse_error);
      this->pending_results_.push_back(r);
      continue;
    }
    this->outstanding_++;
    if (xQueueSend(this->cmd_queue_, &c, 0) != pdTRUE) {
      // Cannot happen (we only poll with nothing outstanding and take at
      // most 4 of 8 slots), but if it does: refuse rather than drop.
      this->outstanding_--;
      Result r{};
      snprintf(r.id, sizeof(r.id), "%s", c.id);
      snprintf(r.error, sizeof(r.error), "device busy");
      this->pending_results_.push_back(r);
    }
  }
  return true;
}

bool TankCloud::post_results_() {
  while (!this->pending_results_.empty()) {
    const Result &r = this->pending_results_.front();
    char body[160];
    if (proto::build_result(body, sizeof(body), r.ok, r.error) == 0) {
      this->pending_results_.erase(this->pending_results_.begin());
      continue;
    }
    char path[96];
    snprintf(path, sizeof(path), "/v1/device/commands/%s/result", r.id);
    int status = this->request_(HTTP_METHOD_POST, path, body, nullptr, 0, "", this->timeout_ms_);
    if (status == 401) {
      this->need_hello_ = true;
      return false;
    }
    // 404/409/410: the server no longer wants this result (expired, or
    // already recorded). Nothing to retry.
    if ((status >= 200 && status < 300) || status == 404 || status == 409 || status == 410) {
      this->pending_results_.erase(this->pending_results_.begin());
      continue;
    }
    this->fail_("command result", status);
    return false;
  }
  return true;
}

void TankCloud::task_() {
  this->item_buf_ = static_cast<char *>(malloc(ITEM_BUF));                      // NOLINT
  this->resp_buf_ = static_cast<char *>(malloc(RESP_BUF + 1));                  // NOLINT
  this->snap_.resize(this->slots_.size());
  this->text_snap_.resize(this->text_vals_.size());
  this->pending_results_.reserve(2 * QUEUE_DEPTH);
  if (this->item_buf_ == nullptr || this->resp_buf_ == nullptr || !this->ensure_client_()) {
    this->set_status_("disabled: out of memory");
    vTaskDelete(nullptr);
    return;
  }
  this->stack_free_ = uxTaskGetStackHighWaterMark(nullptr);
  this->set_status_("waiting for network");
  this->ota_boot_check_();

  for (;;) {
    const uint32_t now = millis();
    // First, and whatever the network is doing: a new build that cannot
    // reach the API is rolled back even while Wi-Fi is down.
    this->trial_check_();
    if (this->reboot_pending_) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    if (!this->net_up_) {
      if (this->was_net_up_) {
        this->drop_connection_();
        this->need_hello_ = true;
        this->set_status_("waiting for network");
      }
      this->was_net_up_ = false;
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (!this->was_net_up_) {
      // Wi-Fi came (back): a fresh connection and a fresh hello.
      this->was_net_up_ = true;
      this->need_hello_ = true;
    }
    if (static_cast<int32_t>(this->backoff_until_ms_ - now) > 0) {
      vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(this->backoff_until_ms_ - now, 500)));
      continue;
    }

    // Results the main loop has produced.
    Result r;
    while (xQueueReceive(this->result_queue_, &r, 0) == pdTRUE) {
      this->recent_[this->recent_next_] = r;
      this->recent_next_ = (this->recent_next_ + 1) % RECENT;
      this->pending_results_.push_back(r);
    }

    if (this->need_hello_ && !this->hello_())
      continue;
    if (!this->pending_results_.empty() && !this->post_results_())
      continue;
    if (this->fw_result_pending_ && !this->post_firmware_result_())
      continue;
    if (this->offer_.present && !this->trial_ && this->outstanding_ == 0 &&
        static_cast<int32_t>(now - this->offer_retry_ms_) >= 0) {
      this->install_firmware_();
      continue;
    }
    if (this->outstanding_ > 0) {
      // The main loop runs commands within one iteration (~16 ms).
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }

    const bool full_due =
        this->full_pending_ || (now - this->last_full_ms_) >= this->states_interval_s_ * 1000;
    const uint32_t batch_ms = this->live_ ? LIVE_BATCH_MS : this->batch_ms_;
    const bool batch_due = this->any_dirty_ && (now - this->last_post_ms_) >= batch_ms;
    if (full_due || batch_due) {
      this->post_states_(full_due);
      continue;
    }
    if (this->commands_pending_ > 0) {
      this->poll_commands_(0);
      continue;
    }
#ifdef USE_TANK_CLOUD_TUNNEL
    // A tunnel's ok/failed is due within seconds; do not sit on a 25 s long
    // poll while it is (the loop comes round every 50 ms and posts it).
    const bool hold_poll = this->tunnel_result_due_();
#else
    constexpr bool hold_poll = false;
#endif
    if (!this->any_dirty_ && !hold_poll) {
      // Quiet: wait for commands on a long poll, but never past the next
      // full state set. A change that arrives meanwhile waits for the poll
      // to return -- see "One connection" in __init__.py.
      uint32_t to_full_ms = this->states_interval_s_ * 1000 - (now - this->last_full_ms_);
      uint32_t wait_s = std::min<uint32_t>(this->command_wait_s_, to_full_ms / 1000);
      if (wait_s >= 1) {
        this->poll_commands_(wait_s);
        continue;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}


// ======================================================= remote firmware
//
// The server offers a build ("firmware" in the hello and states replies);
// this task downloads it over the same connection straight into the next
// OTA slot, checks it end to end, and only then points the bootloader at
// it. The new build is on trial until it reaches the API: ten minutes
// without an accepted hello and it switches back to the previous slot by
// itself. Nothing here runs on the main loop but the final reboot.

bool TankCloud::ota_load_(OtaRecord *rec) {
  nvs_handle_t h;
  if (nvs_open("tank_cloud", NVS_READONLY, &h) != ESP_OK)
    return false;
  size_t len = sizeof(*rec);
  esp_err_t err = nvs_get_blob(h, "ota", rec, &len);
  nvs_close(h);
  return err == ESP_OK && len == sizeof(*rec) && rec->magic == OTA_MAGIC && rec->id[sizeof(rec->id) - 1] == '\0' &&
         rec->prev_label[sizeof(rec->prev_label) - 1] == '\0';
}

void TankCloud::ota_store_(const OtaRecord *rec) {
  nvs_handle_t h;
  if (nvs_open("tank_cloud", NVS_READWRITE, &h) != ESP_OK) {
    ESP_LOGE(TAG, "Could not open NVS to record the firmware update");
    return;
  }
  if (nvs_set_blob(h, "ota", rec, sizeof(*rec)) != ESP_OK || nvs_commit(h) != ESP_OK)
    ESP_LOGE(TAG, "Could not record the firmware update in NVS");
  nvs_close(h);
}

void TankCloud::ota_clear_() {
  nvs_handle_t h;
  if (nvs_open("tank_cloud", NVS_READWRITE, &h) != ESP_OK)
    return;
  nvs_erase_key(h, "ota");
  nvs_commit(h);
  nvs_close(h);
}

void TankCloud::queue_fw_result_(const char *id, const char *status, const char *error) {
  memset(&this->fw_result_, 0, sizeof(this->fw_result_));
  snprintf(this->fw_result_.id, sizeof(this->fw_result_.id), "%s", id);
  snprintf(this->fw_result_.status, sizeof(this->fw_result_.status), "%s", status);
  if (error != nullptr)
    snprintf(this->fw_result_.error, sizeof(this->fw_result_.error), "%s", error);
  this->fw_result_pending_ = true;
  this->fw_result_clears_record_ = false;
}

void TankCloud::ota_boot_check_() {
  OtaRecord rec;
  if (!this->ota_load_(&rec))
    return;
  const esp_partition_t *running = esp_ota_get_running_partition();
  const bool on_prev =
      running != nullptr && strncmp(running->label, rec.prev_label, sizeof(rec.prev_label)) == 0;
  if (rec.state == OTA_TRIAL && !on_prev) {
    this->trial_ = true;
    this->trial_started_ms_ = millis();
    snprintf(this->trial_id_, sizeof(this->trial_id_), "%s", rec.id);
    ESP_LOGW(TAG, "Running new firmware (update %s); it goes back to '%s' unless it reaches the API within %" PRIu32
                  " min",
             rec.id, rec.prev_label, TRIAL_MS / 60000);
    return;
  }
  if (rec.state == OTA_TRIAL) {
    // Set to boot the new slot, yet here we are on the old one: the new
    // build failed to start and the bootloader (or safe mode) went back.
    this->queue_fw_result_(rec.id, "rolled_back", "The new build did not start; the board went back to the old one");
  } else {
    this->queue_fw_result_(rec.id, "rolled_back",
                           "The new build did not reach the API within 10 minutes; switched back to the old one");
  }
  ESP_LOGW(TAG, "Firmware update %s was rolled back", rec.id);
  this->fw_result_clears_record_ = true;
  snprintf(this->failed_offer_, sizeof(this->failed_offer_), "%s", rec.id);
}

void TankCloud::trial_check_() {
  if (!this->trial_ || (millis() - this->trial_started_ms_) < TRIAL_MS)
    return;
  this->trial_ = false;
  OtaRecord rec;
  if (!this->ota_load_(&rec))
    return;
  const esp_partition_t *prev =
      esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, rec.prev_label);
  if (prev == nullptr) {
    ESP_LOGE(TAG, "New firmware never reached the API, but slot '%s' is gone; keeping it", rec.prev_label);
    this->ota_clear_();
    return;
  }
  esp_err_t err = esp_ota_set_boot_partition(prev);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "New firmware never reached the API; switching back to '%s' failed: %s", rec.prev_label,
             esp_err_to_name(err));
    this->ota_clear_();
    return;
  }
  rec.state = OTA_ROLLED_BACK;
  this->ota_store_(&rec);
  this->set_status_("new firmware never reached the API; rolling back");
  this->reboot_pending_ = true;
}

void TankCloud::take_offer_() {
  proto::FirmwareOffer o;
  if (!proto::parse_firmware_offer(this->resp_buf_, this->resp_len_, &o))
    return;
  // Refused once this boot (bad checksum, wrong board): the server records
  // that and stops offering it; never loop on it meanwhile.
  if (o.present && this->failed_offer_[0] != '\0' && strcmp(o.id, this->failed_offer_) == 0)
    o.present = false;
  // A build on trial is not settled yet; nothing new on top of it.
  if (o.present && this->trial_)
    o.present = false;
  if (o.present && (!this->offer_.present || strcmp(o.id, this->offer_.id) != 0))
    ESP_LOGI(TAG, "Firmware update %s offered (%" PRIu32 " bytes)", o.id, o.size);
  this->offer_ = o;
}

bool TankCloud::post_firmware_result_() {
  char body[200];
  if (proto::build_firmware_result(body, sizeof(body), this->fw_result_.status, this->fw_result_.error) == 0) {
    this->fw_result_pending_ = false;
    return true;
  }
  char path[96];
  snprintf(path, sizeof(path), "/v1/device/firmware/%s/result", this->fw_result_.id);
  int status = this->request_(HTTP_METHOD_POST, path, body, nullptr, 0, "", this->timeout_ms_);
  if (status == 401) {
    this->need_hello_ = true;
    return false;
  }
  // 404/409/410: the server has moved on (cancelled, superseded, already
  // recorded). Nothing to retry.
  if ((status >= 200 && status < 300) || status == 404 || status == 409 || status == 410) {
    ESP_LOGI(TAG, "Firmware update %s: reported '%s'", this->fw_result_.id, this->fw_result_.status);
    this->fw_result_pending_ = false;
    if (this->fw_result_clears_record_)
      this->ota_clear_();
    this->fw_result_clears_record_ = false;
    return true;
  }
  this->fail_("firmware result", status);
  return false;
}

bool TankCloud::install_firmware_() {
  const proto::FirmwareOffer offer = this->offer_;
  // The next reply offers it again if it is still wanted.
  this->offer_.present = false;

  auto refuse = [&](const char *fmt, ...) {
    char err[128];
    va_list args;
    va_start(args, fmt);
    vsnprintf(err, sizeof(err), fmt, args);
    va_end(args);
    ESP_LOGE(TAG, "Firmware update %s refused: %s", offer.id, err);
    this->set_status_("firmware update refused: %.60s", err);
    snprintf(this->failed_offer_, sizeof(this->failed_offer_), "%s", offer.id);
    this->queue_fw_result_(offer.id, "failed", err);
    return false;
  };
  auto interrupted = [&](const char *what) {
    // The transfer, not the build: try again in a minute. The server gives
    // up after three downloads.
    this->offer_retry_ms_ = millis() + 60000;
    this->set_status_("firmware download %s; retrying", what);
    return false;
  };

  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *target = esp_ota_get_next_update_partition(nullptr);
  if (running == nullptr || target == nullptr)
    return refuse("this board has no second app slot");
  if (offer.size > target->size)
    return refuse("the build is %" PRIu32 " bytes; the slot holds %" PRIu32, offer.size,
                  static_cast<uint32_t>(target->size));

  ESP_LOGI(TAG, "Downloading firmware update %s (%" PRIu32 " bytes) into '%s'", offer.id, offer.size, target->label);
  this->set_status_("downloading firmware");
  char path[96];
  snprintf(path, sizeof(path), "/v1/device/firmware/%s", offer.id);
  snprintf(this->url_, sizeof(this->url_), "%s%s", this->base_url_, path);
  esp_http_client_set_url(this->client_, this->url_);
  esp_http_client_set_method(this->client_, HTTP_METHOD_GET);
  esp_http_client_set_timeout_ms(this->client_, static_cast<int>(this->timeout_ms_));
  esp_err_t err = esp_http_client_open(this->client_, 0);
  if (err != ESP_OK) {
    esp_http_client_close(this->client_);
    this->conn_open_ = false;
    return interrupted("could not connect");
  }
  this->conn_open_ = true;
  const int64_t length = esp_http_client_fetch_headers(this->client_);
  const int status = esp_http_client_get_status_code(this->client_);
  if (status != 200) {
    int got = esp_http_client_read_response(this->client_, this->resp_buf_, RESP_BUF);
    this->resp_len_ = got > 0 ? static_cast<size_t>(got) : 0;
    this->resp_buf_[this->resp_len_] = '\0';
    this->drop_connection_();
    if (status == 401) {
      this->need_hello_ = true;
      return false;
    }
    if (status == 404 || status == 409 || status == 410) {
      ESP_LOGI(TAG, "Firmware update %s withdrawn by the server (HTTP %d)", offer.id, status);
      this->set_status_("online");
      return false;
    }
    this->fail_("firmware download", status);
    return false;
  }
  if (length != static_cast<int64_t>(offer.size)) {
    this->drop_connection_();
    return refuse("the server sent %" PRId64 " bytes; the offer said %" PRIu32, length, offer.size);
  }

  esp_ota_handle_t ota = 0;
  err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota);
  if (err != ESP_OK) {
    this->drop_connection_();
    return refuse("could not open the app slot: %s", esp_err_to_name(err));
  }
  Sha256 sha;
  uint32_t total = 0;
  uint32_t shown_pct = 0;
  err = ESP_OK;
  while (total < offer.size) {
    const int want = static_cast<int>(std::min<uint32_t>(RESP_BUF, offer.size - total));
    const int n = esp_http_client_read(this->client_, this->resp_buf_, want);
    if (n <= 0)
      break;
    sha.update(reinterpret_cast<const uint8_t *>(this->resp_buf_), static_cast<size_t>(n));
    err = esp_ota_write(ota, this->resp_buf_, n);
    if (err != ESP_OK)
      break;
    total += static_cast<uint32_t>(n);
    const uint32_t pct = static_cast<uint32_t>((static_cast<uint64_t>(total) * 100) / offer.size);
    if (pct / 10 != shown_pct / 10) {
      shown_pct = pct;
      this->set_status_("downloading firmware: %" PRIu32 "%%", pct);
    }
  }
  uint8_t digest[32];
  const bool hashed = sha.finish(digest);
  if (err != ESP_OK) {
    esp_ota_abort(ota);
    this->drop_connection_();
    return refuse("writing the app slot failed: %s", esp_err_to_name(err));
  }
  if (total != offer.size) {
    esp_ota_abort(ota);
    this->drop_connection_();
    ESP_LOGW(TAG, "Firmware download stopped at %" PRIu32 " of %" PRIu32 " bytes", total, offer.size);
    return interrupted("interrupted");
  }
  if (!esp_http_client_is_persistent_connection(this->client_))
    this->drop_connection_();

  if (!hashed) {
    esp_ota_abort(ota);
    return refuse("could not compute the image's sha256");
  }
  char hex[65];
  proto::hex_encode(digest, sizeof(digest), hex);
  if (strcmp(hex, offer.sha256) != 0) {
    esp_ota_abort(ota);
    return refuse("sha256 mismatch: got %.16s..., expected %.16s...", hex, offer.sha256);
  }
  // Verifies the image itself: headers, segments, its own appended hash.
  err = esp_ota_end(ota);
  if (err != ESP_OK)
    return refuse("not a valid app image: %s", esp_err_to_name(err));
  esp_app_desc_t desc;
  const esp_app_desc_t *mine = esp_app_get_description();
  if (esp_ota_get_partition_description(target, &desc) != ESP_OK)
    return refuse("the new image has no app description");
  if (strncmp(desc.project_name, mine->project_name, sizeof(desc.project_name)) != 0)
    return refuse("built for '%.31s', this board is '%.31s'", desc.project_name, mine->project_name);

  OtaRecord rec{};
  rec.magic = OTA_MAGIC;
  rec.state = OTA_TRIAL;
  snprintf(rec.id, sizeof(rec.id), "%s", offer.id);
  snprintf(rec.prev_label, sizeof(rec.prev_label), "%s", running->label);
  this->ota_store_(&rec);
  err = esp_ota_set_boot_partition(target);
  if (err != ESP_OK) {
    this->ota_clear_();
    return refuse("could not select the new slot: %s", esp_err_to_name(err));
  }

  ESP_LOGW(TAG, "Firmware update %s verified (sha256 %.16s..., '%.31s' %.31s); restarting into '%s'", offer.id, hex,
           desc.project_name, desc.version, target->label);
  this->set_status_("restarting into new firmware");
  // Best effort: if this report is lost, the new build's hello says the
  // same thing (the server matches its app_elf_sha256).
  this->queue_fw_result_(offer.id, "flashed", nullptr);
  this->post_firmware_result_();
  this->fw_result_pending_ = false;
  this->reboot_pending_ = true;
  return true;
}

}  // namespace tank_cloud
}  // namespace esphome
