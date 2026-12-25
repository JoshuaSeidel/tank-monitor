#pragma once

#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/entity_base.h"
#include "esphome/core/entity_includes.h"

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

#include "tank_cloud_proto.h"
#ifdef USE_TANK_CLOUD_TUNNEL
#include "tank_cloud_tunnel_proto.h"
#endif

#include <esp_http_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <string>
#include <vector>

namespace esphome {
namespace tank_cloud {

// See __init__.py for the why. In one paragraph: every network call runs in
// this component's own FreeRTOS task; the main loop -- the loop that runs
// the heaters -- only ever (a) copies a changed value into a slot under a
// mutex it never waits for, and (b) runs commands the task has already
// fetched and parsed, through the same entity calls MQTT would make.
class TankCloud : public Component {
 public:
  void set_base_url(const char *url) { this->base_url_ = url; }
  void set_device_key(const char *key) { this->device_key_ = key; }
  void set_mac_unique_ids(bool mac) { this->mac_unique_ids_ = mac; }
  void set_batch_interval(uint32_t ms) { this->batch_ms_ = ms; }
  void set_command_wait(uint32_t s) { this->command_wait_s_ = s; }
  void set_request_timeout(uint32_t ms) { this->timeout_ms_ = ms; }
  void set_max_backoff(uint32_t ms) { this->max_backoff_ms_ = ms; }
  void set_task_stack(uint32_t bytes) { this->task_stack_ = bytes; }
#ifdef USE_TEXT_SENSOR
  void set_status_sensor(text_sensor::TextSensor *s) { this->status_sensor_ = s; }
#endif
#ifdef USE_SENSOR
  void set_failures_sensor(sensor::Sensor *s) { this->failures_sensor_ = s; }
  void set_stack_free_sensor(sensor::Sensor *s) { this->stack_free_sensor_ = s; }
#endif

  void setup() override;
  void loop() override;
  void dump_config() override;
  // After every entity has been constructed and set up, so the slot table
  // sees them all and their restored states.
  float get_setup_priority() const override { return setup_priority::LATE; }

 protected:
  using Comp = proto::Comp;

  // One per exported entity, fixed at setup. The value half is written on
  // the main loop and read by the task, both under state_mutex_.
  struct Slot {
    // The state callback captures only a Slot pointer, so it fits ESPHome's
    // inline callback storage (one pointer, no heap); the owner rides here.
    TankCloud *owner;
    EntityBase *entity;
    float num;         // sensor / number value, select active index
    int16_t text_idx;  // text sensors: index into text_vals_, else -1
    Comp comp;
    uint8_t flags;
  };
  static constexpr uint8_t F_DIRTY = 1;
  static constexpr uint8_t F_HAS = 2;
  static constexpr uint8_t F_BOOL = 4;
  // The server's limit on a hello and on a states batch.
  static constexpr size_t MAX_ENTITIES = 256;
  static constexpr size_t MAX_TEXT = 255;
  // Commands in flight between the task and the main loop.
  static constexpr int QUEUE_DEPTH = 8;
  static constexpr size_t ITEM_BUF = 1536;
  static constexpr size_t RESP_BUF = 4096;

  struct Result {
    char id[48];
    bool ok;
    char error[96];
  };

  // ---- main loop side ----
  void add_slot_(EntityBase *e, Comp comp);
  void subscribe_(Slot *s);
  // Copies the entity's current state into its slot and marks it dirty.
  // Never waits for the mutex: if the task holds it, the update is
  // remembered in missed_ and every slot is re-read on the next loop().
  void capture_(Slot &s);
  void read_entity_(Slot &s);
  void execute_(const proto::Command &cmd, Result &res);
  void publish_diagnostics_();

  // ---- task side ----
  static void task_entry_(void *arg);
  void task_();
  bool ensure_client_();
  void drop_connection_();
  // HTTP status (>0), or a negative esp_err_t on a transport failure. The
  // body, if any, is streamed: items(i, buf, n) builds item i into buf and
  // returns its length (0 = leave it out). Called twice per item -- once to
  // measure the Content-Length, once to send -- and must give the same
  // answer both times.
  using ItemFn = size_t (*)(TankCloud *self, size_t i, char *buf, size_t n);
  int request_(esp_http_client_method_t method, const char *path, const char *prefix, ItemFn items, size_t count,
               const char *suffix, uint32_t timeout_ms);
  int stream_body_(const char *prefix, ItemFn items, size_t count, const char *suffix, bool send);
  bool hello_();
  bool post_states_(bool full);
  bool poll_commands_(uint32_t wait_s);
  bool post_results_();
  void fail_(const char *what, int code);
  void set_status_(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
  void log_heap_(const char *when);
  static size_t hello_item_(TankCloud *self, size_t i, char *buf, size_t n);

  // ---- remote firmware (docs/device-protocol.md, "Firmware") ----
  // What a flash left behind in NVS, read once when the task starts.
  struct OtaRecord {
    uint32_t magic;
    uint8_t state;  // OTA_TRIAL or OTA_ROLLED_BACK
    char id[48];
    char prev_label[17];
  };
  static constexpr uint32_t OTA_MAGIC = 0x544B4F31;  // "TKO1"
  static constexpr uint8_t OTA_TRIAL = 1;
  static constexpr uint8_t OTA_ROLLED_BACK = 2;
  // How long a new build has to reach the API before it is rolled back.
  static constexpr uint32_t TRIAL_MS = 10 * 60 * 1000;
  void ota_boot_check_();
  bool ota_load_(OtaRecord *rec);
  void ota_store_(const OtaRecord *rec);
  void ota_clear_();
  void take_offer_();
  bool install_firmware_();
  bool post_firmware_result_();
  void trial_check_();
  void queue_fw_result_(const char *id, const char *status, const char *error);
  static size_t state_item_(TankCloud *self, size_t i, char *buf, size_t n);
  size_t key_of_(const Slot &s, char *buf, size_t n) const;

  // config
  const char *base_url_{""};
  const char *device_key_{""};
  bool mac_unique_ids_{true};
  uint32_t batch_ms_{2000};
  uint32_t command_wait_s_{25};
  uint32_t timeout_ms_{10000};
  uint32_t max_backoff_ms_{60000};
  uint32_t task_stack_{8192};
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *status_sensor_{nullptr};
#endif
#ifdef USE_SENSOR
  sensor::Sensor *failures_sensor_{nullptr};
  sensor::Sensor *stack_free_sensor_{nullptr};
#endif

  // Set by the task once a new build is in place; loop() reboots.
  std::atomic<bool> reboot_pending_{false};

  // shared, under state_mutex_
  SemaphoreHandle_t state_mutex_{nullptr};
  std::vector<Slot> slots_;
  std::vector<std::string> text_vals_;
  std::atomic<bool> missed_{false};
  std::atomic<bool> net_up_{false};
  std::atomic<bool> any_dirty_{false};

  // task <-> loop
  QueueHandle_t cmd_queue_{nullptr};
  QueueHandle_t result_queue_{nullptr};
  std::atomic<int> outstanding_{0};

  // shared, under status_mutex_: what the diagnostics show
  SemaphoreHandle_t status_mutex_{nullptr};
  char status_[96]{"starting"};
  std::atomic<bool> status_changed_{true};
  std::atomic<uint32_t> failures_{0};
  std::atomic<uint32_t> stack_free_{0};
  uint32_t published_failures_{UINT32_MAX};
  uint32_t published_stack_free_{0};

  // task only: remote firmware
  proto::FirmwareOffer offer_{};
  char failed_offer_[48]{};      // an offer this boot already refused; not retried
  uint32_t offer_retry_ms_{0};   // after a dropped download, wait before the next try
  bool trial_{false};            // running a new build that has not reached the API yet
  uint32_t trial_started_ms_{0};
  char trial_id_[48]{};
  struct FwResult {
    char id[48];
    char status[16];
    char error[128];
  };
  bool fw_result_pending_{false};
  bool fw_result_clears_record_{false};
  FwResult fw_result_{};

  // task only
  esp_http_client_handle_t client_{nullptr};
  bool conn_open_{false};
  bool need_hello_{true};
  bool was_net_up_{false};
  uint32_t states_interval_s_{60};
  uint32_t last_post_ms_{0};
  uint32_t last_full_ms_{0};
  bool full_pending_{true};
  int commands_pending_{0};
  // Someone is watching this tank in the app, as of the last states reply.
  // Changes then go out every LIVE_BATCH_MS instead of batch_ms_, and the
  // server keeps each long poll short, so nothing waits behind one.
  static constexpr uint32_t LIVE_BATCH_MS = 200;
  bool live_{false};
  uint32_t backoff_until_ms_{0};
  char mac12_[13]{};
  char device_id_[48]{};
  char url_[192]{};
  char *item_buf_{nullptr};
  char *resp_buf_{nullptr};
  size_t resp_len_{0};
  bool resp_truncated_{false};
  // States as sent: a copy taken under the mutex, then serialised without it.
  struct Snap {
    uint16_t slot;
    uint8_t flags;
    float num;
  };
  std::vector<Snap> snap_;
  std::vector<std::string> text_snap_;
  size_t snap_count_{0};
  // Results not yet accepted by the server, and the last few ids executed,
  // so a command the server re-delivers (because our ack was lost) is acked
  // again from memory rather than run twice -- "Restart" pressed twice is
  // two reboots.
  std::vector<Result> pending_results_;
  static constexpr size_t RECENT = 8;
  Result recent_[RECENT]{};
  size_t recent_next_{0};

#ifdef USE_TANK_CLOUD_TUNNEL
  // ---- camera tunnel (tank_cloud_tunnel.cpp; `tunnel: true` only) ----
  // A slot is claimed by the cloud task (busy = true, req filled) and freed
  // by its tunnel task as the task's last act; req is not touched while busy.
  struct Tunnel {
    TankCloud *owner{nullptr};
    std::atomic<bool> busy{false};
    tunnel::Request req{};
  };
  Tunnel tunnels_[tunnel::MAX_TUNNELS];
  tunnel::Url api_url_{};
  bool api_url_ok_{false};
  // Tunnels started but not yet reporting ok/failed. The cloud task does not
  // park on a long poll while any are, so their result goes out at once.
  std::atomic<int> tunnels_awaiting_{0};
  void tunnel_setup_();
  bool tunnel_result_due_() const;
  void open_tunnel_(const char *id);
  void tunnel_refuse_(const char *id, const char *error);
  static void tunnel_entry_(void *arg);
  void tunnel_run_(Tunnel *t);
  void tunnel_result_(Tunnel *t, bool ok, const char *error);
#endif
};

}  // namespace tank_cloud
}  // namespace esphome
