#pragma once

// The wire format of the device protocol (tank-monitor-server
// docs/device-protocol.md), kept apart from everything that touches ESPHome,
// FreeRTOS or the network so tools/tank_cloud_proto_test.cpp can build it on
// a laptop and check the parts that must never be wrong -- a NaN reaching the
// server as anything but null, a unique_id that differs by one character from
// the one Home Assistant already has, a command value out of range being
// accepted -- without flashing a board that runs heaters.
//
// Every builder writes into a caller-owned buffer and returns the length it
// wrote, or 0 if the item did not fit. Nothing here allocates beyond the
// ArduinoJson document, which is freed before the function returns.

#include <ArduinoJson.h>

#include <cinttypes>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace esphome {
namespace tank_cloud {
namespace proto {

enum class Comp : uint8_t { SENSOR, BINARY_SENSOR, SWITCH, NUMBER, SELECT, BUTTON, TEXT_SENSOR };

inline const char *comp_name(Comp c) {
  switch (c) {
    case Comp::SENSOR:
      return "sensor";
    case Comp::BINARY_SENSOR:
      return "binary_sensor";
    case Comp::SWITCH:
      return "switch";
    case Comp::NUMBER:
      return "number";
    case Comp::SELECT:
      return "select";
    case Comp::BUTTON:
      return "button";
    case Comp::TEXT_SENSOR:
      return "text_sensor";
  }
  return "";
}

// "sensor/water_ph" -> Comp::SENSOR and a pointer to "water_ph".
inline bool split_key(const char *key, Comp *comp, const char **object_id) {
  static const Comp ALL[] = {Comp::SENSOR, Comp::BINARY_SENSOR, Comp::SWITCH,     Comp::NUMBER,
                             Comp::SELECT, Comp::BUTTON,        Comp::TEXT_SENSOR};
  for (Comp c : ALL) {
    const char *name = comp_name(c);
    size_t n = strlen(name);
    if (strncmp(key, name, n) == 0 && key[n] == '/' && key[n + 1] != '\0') {
      *comp = c;
      *object_id = key + n + 1;
      return true;
    }
  }
  return false;
}

// The component type ESPHome's MQTT component writes into the unique_id.
// NOT always the entity's own platform: MQTTTextSensor declares itself
// "sensor" (esphome/components/mqtt/mqtt_text_sensor.cpp,
// MQTT_COMPONENT_TYPE(MQTTTextSensor, "sensor")), so a text sensor's
// unique_id says "sensor" too. Getting this wrong would re-create every text
// sensor in Home Assistant with a _2 suffix.
inline const char *mqtt_comp_type(Comp c) { return c == Comp::TEXT_SENSOR ? "sensor" : comp_name(c); }

// esphome/components/mqtt/mqtt_component.cpp, send_discovery_() --
// identical in ESPHome 2026.11.3 and 2026.12.0 -- reproduced field for field:
//   mac generator:    "<mac, 12 lowercase hex, no separators>-<type>-<%08x fnv1_hash(entity name)>"
//   legacy generator: "ESP<type><object_id>"
// name_hash is esphome::fnv1_hash(entity->get_name_to(buf)) -- computed on the
// device by ESPHome's own function, so it cannot drift from what MQTT sent.
inline size_t format_unique_id(char *buf, size_t n, bool mac_generator, const char *mac12, Comp c,
                               const char *object_id, uint32_t name_hash) {
  int len;
  if (mac_generator) {
    len = snprintf(buf, n, "%s-%s-%08" PRIx32, mac12, mqtt_comp_type(c), name_hash);
  } else {
    len = snprintf(buf, n, "ESP%s%s", mqtt_comp_type(c), object_id);
  }
  return (len < 0 || (size_t) len >= n) ? 0 : (size_t) len;
}

// Longest prefix of s[0..len) that is at most max bytes and does not end
// inside a UTF-8 sequence. The server caps string states at 255 characters;
// 255 bytes can never exceed that.
inline size_t utf8_truncate(const char *s, size_t len, size_t max) {
  if (len <= max)
    return len;
  size_t cut = max;
  // Back off continuation bytes (10xxxxxx) so the cut lands on a boundary.
  while (cut > 0 && (static_cast<uint8_t>(s[cut]) & 0xC0) == 0x80)
    cut--;
  return cut;
}

// ---------------------------------------------------------------- states

// One state as it goes on the wire. NUL is JSON null: no reading.
struct StateValue {
  enum Kind : uint8_t { NUL, NUM, TEXT_NUM, BOOL, STR } kind{NUL};
  float num{0.0f};
  bool b{false};
  const char *str{nullptr};  // STR: the text; TEXT_NUM: an already-formatted number
  size_t len{0};
};

// A sensor's reading. A sensor in this repo publishes NAN on purpose to say
// "no reading" (see the publish_nan_as_none comment in packages/base.yaml for
// the 23.6 h of frozen pH that came from treating it otherwise), and an
// infinity is no more a reading than NaN is. Both go out as null -- never as
// a number, and never as the text "nan", which the server would refuse.
inline StateValue number_state(bool has_state, float v) {
  StateValue s;
  if (has_state && std::isfinite(v)) {
    s.kind = StateValue::NUM;
    s.num = v;
  }
  return s;
}

// {"key":"<key>","value":<value>}
inline size_t build_state_item(char *buf, size_t n, const char *key, const StateValue &v) {
  JsonDocument doc;
  doc["key"] = key;
  JsonVariant value = doc["value"].to<JsonVariant>();
  switch (v.kind) {
    case StateValue::NUL:
      value.set(nullptr);
      break;
    case StateValue::NUM:
      if (std::isfinite(v.num)) {
        value.set(v.num);
      } else {
        value.set(nullptr);
      }
      break;
    case StateValue::TEXT_NUM:
      // Formatted by ESPHome's value_accuracy_to_buf, exactly as MQTT sends
      // it, so 7.30 stays 7.30 rather than 7.300000191. Only ever built from
      // a finite float, so it is always a valid JSON number.
      value.set(serialized(v.str, v.len));
      break;
    case StateValue::BOOL:
      value.set(v.b);
      break;
    case StateValue::STR:
      value.set(JsonString(v.str, v.len));
      break;
  }
  if (doc.overflowed() || measureJson(doc) >= n)
    return 0;
  return serializeJson(doc, buf, n);
}

// ----------------------------------------------------------------- hello

// One entity's description. nullptr / NaN / has_accuracy=false leave the
// field out of the JSON, which the server reads as null.
struct EntityMeta {
  const char *key{nullptr};
  Comp comp{Comp::SENSOR};
  const char *name{nullptr};
  const char *object_id{nullptr};
  const char *unique_id{nullptr};
  const char *unit{nullptr};
  const char *device_class{nullptr};
  const char *state_class{nullptr};
  const char *entity_category{nullptr};
  const char *icon{nullptr};
  const char *const *options{nullptr};
  size_t option_count{0};
  float min{NAN};
  float max{NAN};
  float step{NAN};
  const char *mode{nullptr};
  bool has_accuracy{false};
  int8_t accuracy_decimals{0};
};

inline void set_if(JsonDocument &doc, const char *field, const char *value) {
  if (value != nullptr && value[0] != '\0')
    doc[field] = value;
}

inline void set_if_finite(JsonDocument &doc, const char *field, float value) {
  if (std::isfinite(value))
    doc[field] = value;
}

inline size_t build_entity_item(char *buf, size_t n, const EntityMeta &m) {
  JsonDocument doc;
  doc["key"] = m.key;
  doc["component"] = comp_name(m.comp);
  doc["name"] = m.name != nullptr ? m.name : "";
  doc["object_id"] = m.object_id;
  set_if(doc, "unique_id", m.unique_id);
  set_if(doc, "unit", m.unit);
  set_if(doc, "device_class", m.device_class);
  set_if(doc, "state_class", m.state_class);
  set_if(doc, "entity_category", m.entity_category);
  set_if(doc, "icon", m.icon);
  if (m.options != nullptr) {
    JsonArray opts = doc["options"].to<JsonArray>();
    for (size_t i = 0; i < m.option_count; i++)
      opts.add(m.options[i]);
  }
  set_if_finite(doc, "min", m.min);
  set_if_finite(doc, "max", m.max);
  set_if_finite(doc, "step", m.step);
  set_if(doc, "mode", m.mode);
  if (m.has_accuracy)
    doc["accuracy_decimals"] = m.accuracy_decimals;
  if (doc.overflowed() || measureJson(doc) >= n)
    return 0;
  return serializeJson(doc, buf, n);
}

// --------------------------------------------------------------- replies

// {"device_id":"...","states_interval_s":60,"server_time":...}
inline bool parse_hello_reply(const char *json, size_t len, uint32_t *states_interval_s, char *device_id,
                              size_t device_id_n) {
  JsonDocument doc;
  if (deserializeJson(doc, json, len) != DeserializationError::Ok)
    return false;
  const JsonObject root = doc.as<JsonObject>();
  if (root.isNull())
    return false;
  const JsonVariant interval = root["states_interval_s"];
  if (interval.is<uint32_t>()) {
    uint32_t s = interval.as<uint32_t>();
    // A typo on the server must not make the device go quiet for a day or
    // hammer the API every second.
    if (s < 10)
      s = 10;
    if (s > 3600)
      s = 3600;
    *states_interval_s = s;
  }
  const char *id = root["device_id"] | "";
  snprintf(device_id, device_id_n, "%s", id);
  return true;
}

// {"commands_pending":N,"live":true}. -1 if it cannot be read. live: someone
// has this tank open in the app (absent from older servers: false).
inline int parse_states_reply(const char *json, size_t len, bool *live) {
  *live = false;
  JsonDocument doc;
  if (deserializeJson(doc, json, len) != DeserializationError::Ok)
    return -1;
  *live = doc["live"] | false;
  const JsonVariant pending = doc["commands_pending"];
  if (!pending.is<int>())
    return -1;
  return pending.as<int>();
}

// -------------------------------------------------------------- commands

enum class Action : uint8_t { NONE, SET_VALUE, SELECT_OPTION, TURN_ON, TURN_OFF, PRESS };

inline Action parse_action(const char *s) {
  if (s == nullptr)
    return Action::NONE;
  if (strcmp(s, "set_value") == 0)
    return Action::SET_VALUE;
  if (strcmp(s, "select_option") == 0)
    return Action::SELECT_OPTION;
  if (strcmp(s, "turn_on") == 0)
    return Action::TURN_ON;
  if (strcmp(s, "turn_off") == 0)
    return Action::TURN_OFF;
  if (strcmp(s, "press") == 0)
    return Action::PRESS;
  return Action::NONE;
}

// Plain data: these cross a FreeRTOS queue by copy.
struct Command {
  char id[48];
  char key[96];
  Action action;
  enum ValueKind : uint8_t { V_NULL, V_NUM, V_BOOL, V_STR, V_OTHER } vkind;
  bool vbool;
  float vnum;
  char vstr[96];
  // Set while parsing when the command is malformed (too-long key, unknown
  // action, ...): it is acked ok:false with this text and never executed.
  char parse_error[64];
};

// RFC 3986 unreserved characters only.
inline bool url_safe(const char *s) {
  for (; *s != '\0'; s++) {
    const char c = *s;
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || c == '.' || c == '~';
    if (!ok)
      return false;
  }
  return true;
}

// The commands array. Fills up to max entries; returns how many, or -1 if
// the body is not a JSON array. A command whose id is unusable cannot be
// acked, so it is skipped (the server will offer it again or expire it).
inline int parse_commands(const char *json, size_t len, Command *out, int max) {
  JsonDocument doc;
  if (deserializeJson(doc, json, len) != DeserializationError::Ok)
    return -1;
  const JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull())
    return -1;
  int count = 0;
  for (JsonVariant item : arr) {
    if (count >= max)
      break;
    // Bound to a local first: iterating ArduinoJson handles directly makes
    // GCC warn (see the repo's notes on ranged-for over JSON handles).
    const JsonObject obj = item.as<JsonObject>();
    if (obj.isNull())
      continue;
    Command &c = out[count];
    memset(&c, 0, sizeof(c));
    const JsonVariant id = obj["id"];
    if (id.is<const char *>()) {
      const char *s = id.as<const char *>();
      if (strlen(s) == 0 || strlen(s) >= sizeof(c.id))
        continue;
      snprintf(c.id, sizeof(c.id), "%s", s);
    } else if (id.is<long long>()) {
      snprintf(c.id, sizeof(c.id), "%lld", id.as<long long>());
    } else {
      continue;
    }
    // The id goes into the ack's URL path unescaped, so only URL-safe ids
    // are usable; anything else could not be acked and is skipped.
    if (!url_safe(c.id))
      continue;
    const char *key = obj["key"] | "";
    if (strlen(key) >= sizeof(c.key)) {
      snprintf(c.parse_error, sizeof(c.parse_error), "key too long");
    } else {
      snprintf(c.key, sizeof(c.key), "%s", key);
    }
    const char *action = obj["action"] | "";
    c.action = parse_action(action);
    if (c.action == Action::NONE && c.parse_error[0] == '\0')
      snprintf(c.parse_error, sizeof(c.parse_error), "unknown action '%.40s'", action);
    const JsonVariant v = obj["value"];
    if (v.isNull()) {
      c.vkind = Command::V_NULL;
    } else if (v.is<bool>()) {
      c.vkind = Command::V_BOOL;
      c.vbool = v.as<bool>();
    } else if (v.is<double>()) {
      // Integers land here too. Read as double so a huge integer is not
      // wrapped into range by an int conversion before the range check.
      const double d = v.as<double>();
      c.vkind = Command::V_NUM;
      c.vnum = std::isfinite(d) && std::fabs(d) < 3.0e38 ? static_cast<float>(d) : NAN;
    } else if (v.is<const char *>()) {
      const char *s = v.as<const char *>();
      if (strlen(s) >= sizeof(c.vstr)) {
        c.vkind = Command::V_OTHER;
      } else {
        c.vkind = Command::V_STR;
        snprintf(c.vstr, sizeof(c.vstr), "%s", s);
      }
    } else {
      c.vkind = Command::V_OTHER;
    }
    count++;
  }
  return count;
}

// Which actions each platform takes. Anything else is refused, not guessed
// at: a "turn_on" sent to a number is a bug somewhere upstream, and the safe
// response on a heater controller is to say so and do nothing.
inline bool action_fits(Comp c, Action a) {
  switch (a) {
    case Action::SET_VALUE:
      return c == Comp::NUMBER;
    case Action::SELECT_OPTION:
      return c == Comp::SELECT;
    case Action::TURN_ON:
    case Action::TURN_OFF:
      return c == Comp::SWITCH;
    case Action::PRESS:
      return c == Comp::BUTTON;
    case Action::NONE:
      return false;
  }
  return false;
}

// nullptr if v may be applied to a number with these traits; otherwise why
// not, written into err. NaN bounds mean "unbounded" (ESPHome's default).
// Out of range is REFUSED, never clamped: a setpoint the sender did not ask
// for is worse than one that did not change.
inline const char *check_number(const Command &c, float min, float max, char *err, size_t n) {
  if (c.vkind != Command::V_NUM) {
    snprintf(err, n, "set_value needs a number");
    return err;
  }
  if (!std::isfinite(c.vnum)) {
    snprintf(err, n, "value is not a finite number");
    return err;
  }
  if ((std::isfinite(min) && c.vnum < min) || (std::isfinite(max) && c.vnum > max)) {
    snprintf(err, n, "value %g out of range [%g, %g]", static_cast<double>(c.vnum), static_cast<double>(min),
             static_cast<double>(max));
    return err;
  }
  return nullptr;
}

// {"ok":true} / {"ok":false,"error":"..."}
inline size_t build_result(char *buf, size_t n, bool ok, const char *error) {
  JsonDocument doc;
  doc["ok"] = ok;
  if (!ok && error != nullptr && error[0] != '\0')
    doc["error"] = error;
  if (doc.overflowed() || measureJson(doc) >= n)
    return 0;
  return serializeJson(doc, buf, n);
}

// ---------------------------------------------------------- firmware

// The server's offer of a new build, from the hello or states reply:
// "firmware": {"id": "...", "size": N, "sha256": "<64 hex>"} or null.
struct FirmwareOffer {
  bool present;
  char id[48];
  uint32_t size;
  char sha256[65];
};

// The largest app image any board here can hold (the 8 MB parts' 3.93 MB
// slot); anything bigger is a server bug, not a build.
static constexpr uint32_t MAX_FIRMWARE_SIZE = 8u * 1024u * 1024u;

inline bool is_hex64(const char *s) {
  size_t i = 0;
  for (; s[i] != '\0'; i++) {
    const char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  }
  return i == 64;
}

// Reads "firmware" from a hello or states reply. An absent, null or
// malformed offer leaves out->present false; returns false only when the
// reply itself is not JSON.
inline bool parse_firmware_offer(const char *json, size_t len, FirmwareOffer *out) {
  memset(out, 0, sizeof(*out));
  JsonDocument doc;
  if (deserializeJson(doc, json, len) != DeserializationError::Ok)
    return false;
  const JsonObject fw = doc["firmware"].as<JsonObject>();
  if (fw.isNull())
    return true;
  const char *id = fw["id"] | "";
  const char *sha = fw["sha256"] | "";
  const JsonVariant size = fw["size"];
  if (id[0] == '\0' || strlen(id) >= sizeof(out->id) || !url_safe(id))
    return true;
  if (!is_hex64(sha))
    return true;
  if (!size.is<uint32_t>())
    return true;
  const uint32_t sz = size.as<uint32_t>();
  if (sz == 0 || sz > MAX_FIRMWARE_SIZE)
    return true;
  snprintf(out->id, sizeof(out->id), "%s", id);
  snprintf(out->sha256, sizeof(out->sha256), "%s", sha);
  out->size = sz;
  out->present = true;
  return true;
}

// {"status":"flashed"} / {"status":"failed","error":"..."}
inline size_t build_firmware_result(char *buf, size_t n, const char *status, const char *error) {
  JsonDocument doc;
  doc["status"] = status;
  if (error != nullptr && error[0] != '\0')
    doc["error"] = error;
  if (doc.overflowed() || measureJson(doc) >= n)
    return 0;
  return serializeJson(doc, buf, n);
}

inline void hex_encode(const uint8_t *in, size_t n, char *out) {
  static const char *const digits = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[2 * i] = digits[in[i] >> 4];
    out[2 * i + 1] = digits[in[i] & 0xF];
  }
  out[2 * n] = '\0';
}

}  // namespace proto
}  // namespace tank_cloud
}  // namespace esphome
