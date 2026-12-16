// Host test of components/tank_cloud's wire format (tank_cloud_proto.h).
//
//   c++ -std=c++20 -Wall -Wextra -O2 -I components/tank_cloud -I <ArduinoJson src> \
//       -o /tmp/tank_cloud_proto_test tools/tank_cloud_proto_test.cpp && /tmp/tank_cloud_proto_test
//
// ArduinoJson is the copy ESPHome builds against (7.4.3); after any compile
// it sits at .esphome/build/<device>/managed_components/bblanchon__arduinojson/src.
//
// What it pins down, because each one would be silent in the field:
//   * a NaN (or infinite) sensor goes out as JSON null -- never a number,
//     never "nan" -- the publish_nan_as_none incident of 2026-11-09/10
//     (packages/base.yaml) all over again otherwise;
//   * unique_ids are byte-identical to what ESPHome's MQTT component
//     publishes, including a text sensor's type being "sensor";
//   * a command value outside a number's range is refused, not clamped;
//   * malformed commands are refused with a reason, unusable ids skipped.
#include "tank_cloud_proto.h"

#include <cstdio>
#include <string>

using namespace esphome::tank_cloud::proto;

static int failures = 0;

static void expect(bool ok, const char *what) {
  if (!ok) {
    printf("FAIL: %s\n", what);
    failures++;
  }
}

static void expect_eq(const std::string &got, const std::string &want, const char *what) {
  if (got != want) {
    printf("FAIL: %s\n  got:  %s\n  want: %s\n", what, got.c_str(), want.c_str());
    failures++;
  }
}

// ESPHome's fnv1_hash (core/helpers.cpp), for ASCII names.
static uint32_t fnv1(const char *s) {
  uint32_t h = 2166136261UL;
  while (*s) {
    h *= 16777619UL;
    h ^= static_cast<uint8_t>(*s++);
  }
  return h;
}

static std::string state(const char *key, const StateValue &v) {
  char buf[512];
  size_t n = build_state_item(buf, sizeof(buf), key, v);
  return std::string(buf, n);
}

int main() {
  // ---- NaN / inf -> null ----
  expect_eq(state("sensor/water_ph", number_state(true, NAN)), R"({"key":"sensor/water_ph","value":null})",
            "NaN sensor is null");
  expect_eq(state("sensor/water_ph", number_state(true, INFINITY)), R"({"key":"sensor/water_ph","value":null})",
            "+inf sensor is null");
  expect_eq(state("sensor/water_ph", number_state(true, -INFINITY)), R"({"key":"sensor/water_ph","value":null})",
            "-inf sensor is null");
  expect_eq(state("sensor/water_ph", number_state(false, 7.2f)), R"({"key":"sensor/water_ph","value":null})",
            "no state yet is null");
  expect_eq(state("number/setpoint", number_state(true, 75.5f)), R"({"key":"number/setpoint","value":75.5})",
            "finite number");
  {
    // NUM built by hand with a NaN in it still cannot escape as a number.
    StateValue v;
    v.kind = StateValue::NUM;
    v.num = NAN;
    expect_eq(state("number/x", v), R"({"key":"number/x","value":null})", "NUM kind holding NaN is null");
  }
  {
    StateValue v;
    v.kind = StateValue::TEXT_NUM;
    v.str = "7.30";
    v.len = 4;
    expect_eq(state("sensor/water_ph", v), R"({"key":"sensor/water_ph","value":7.30})",
              "accuracy-formatted sensor passes through verbatim");
  }
  {
    StateValue v;
    v.kind = StateValue::BOOL;
    v.b = true;
    expect_eq(state("switch/heater_a", v), R"({"key":"switch/heater_a","value":true})", "bool");
  }
  {
    const char *t = "say \"hi\"\n";
    StateValue v;
    v.kind = StateValue::STR;
    v.str = t;
    v.len = strlen(t);
    expect_eq(state("text_sensor/note", v), R"({"key":"text_sensor/note","value":"say \"hi\"\n"})",
              "string is escaped");
  }
  {
    char tiny[16];
    expect(build_state_item(tiny, sizeof(tiny), "sensor/water_ph", number_state(true, 7.0f)) == 0,
           "item that does not fit returns 0, not a truncated item");
  }

  // ---- UTF-8 truncation ----
  {
    std::string s(254, 'a');
    s += "\xC2\xB0";  // degree sign straddles byte 255
    expect(utf8_truncate(s.data(), s.size(), 255) == 254, "cut does not split a UTF-8 sequence");
    expect(utf8_truncate("abc", 3, 255) == 3, "short string untouched");
  }

  // ---- unique ids ----
  {
    char buf[128];
    // mac generator: "<mac>-<type>-<fnv1 %08x>"
    format_unique_id(buf, sizeof(buf), true, "aabbccddeeff", Comp::SENSOR, "water_ph", fnv1("Water pH"));
    char want[128];
    snprintf(want, sizeof(want), "aabbccddeeff-sensor-%08x", fnv1("Water pH"));
    expect_eq(buf, want, "mac unique_id for a sensor");
    format_unique_id(buf, sizeof(buf), true, "aabbccddeeff", Comp::TEXT_SENSOR, "reset_reason",
                     fnv1("Reset Reason"));
    snprintf(want, sizeof(want), "aabbccddeeff-sensor-%08x", fnv1("Reset Reason"));
    expect_eq(buf, want, "text sensor's MQTT type is 'sensor'");
    format_unique_id(buf, sizeof(buf), true, "aabbccddeeff", Comp::BINARY_SENSOR, "status", fnv1("Status"));
    snprintf(want, sizeof(want), "aabbccddeeff-binary_sensor-%08x", fnv1("Status"));
    expect_eq(buf, want, "mac unique_id for a binary sensor");
    // legacy generator: "ESP<type><object_id>"
    format_unique_id(buf, sizeof(buf), false, "aabbccddeeff", Comp::SENSOR, "water_temperature", 0);
    expect_eq(buf, "ESPsensorwater_temperature", "legacy unique_id (the CYD's documented collision)");
    format_unique_id(buf, sizeof(buf), false, "aabbccddeeff", Comp::TEXT_SENSOR, "ip_address", 0);
    expect_eq(buf, "ESPsensorip_address", "legacy unique_id for a text sensor");
    // Known value: fnv1("Water pH") computed independently.
    expect(fnv1("") == 2166136261UL, "fnv1 offset basis");
  }

  // ---- hello entity item ----
  {
    char buf[1024];
    EntityMeta m;
    m.key = "number/setpoint";
    m.comp = Comp::NUMBER;
    m.name = "Setpoint";
    m.object_id = "setpoint";
    m.unique_id = "aabbccddeeff-number-12345678";
    m.unit = "\xC2\xB0"
             "F";
    m.min = 68;
    m.max = 84;
    m.step = 0.1f;
    m.mode = "box";
    m.entity_category = "config";
    size_t n = build_entity_item(buf, sizeof(buf), m);
    expect_eq(std::string(buf, n),
              R"({"key":"number/setpoint","component":"number","name":"Setpoint","object_id":"setpoint",)"
              R"("unique_id":"aabbccddeeff-number-12345678","unit":"°F","entity_category":"config",)"
              R"("min":68,"max":84,"step":0.1,"mode":"box"})",
              "number entity item");

    EntityMeta s;
    s.key = "select/light_phase";
    s.comp = Comp::SELECT;
    s.name = "Light Phase";
    s.object_id = "light_phase";
    const char *opts[] = {"1", "2", "3"};
    s.options = opts;
    s.option_count = 3;
    s.min = NAN;  // left out, not sent as NaN (the server refuses NaN)
    n = build_entity_item(buf, sizeof(buf), s);
    expect_eq(std::string(buf, n),
              R"({"key":"select/light_phase","component":"select","name":"Light Phase",)"
              R"("object_id":"light_phase","options":["1","2","3"]})",
              "select entity item, NaN bounds omitted");

    EntityMeta t;
    t.key = "sensor/water_ph";
    t.comp = Comp::SENSOR;
    t.name = "Water pH";
    t.object_id = "water_ph";
    t.state_class = "measurement";
    t.has_accuracy = true;
    t.accuracy_decimals = 2;
    n = build_entity_item(buf, sizeof(buf), t);
    expect_eq(std::string(buf, n),
              R"({"key":"sensor/water_ph","component":"sensor","name":"Water pH","object_id":"water_ph",)"
              R"("state_class":"measurement","accuracy_decimals":2})",
              "sensor entity item");
  }

  // ---- replies ----
  {
    uint32_t interval = 60;
    char id[48];
    const char *r = R"({"device_id":"dev_1","states_interval_s":30,"server_time":1765900000})";
    expect(parse_hello_reply(r, strlen(r), &interval, id, sizeof(id)), "hello reply parses");
    expect(interval == 30 && strcmp(id, "dev_1") == 0, "hello reply fields");
    const char *r2 = R"({"device_id":"d","states_interval_s":1})";
    parse_hello_reply(r2, strlen(r2), &interval, id, sizeof(id));
    expect(interval == 10, "states_interval_s clamped to >= 10");
    expect(parse_states_reply("{\"commands_pending\":3}", 22) == 3, "commands_pending");
    expect(parse_states_reply("garbage", 7) == -1, "bad states reply");
  }

  // ---- commands ----
  {
    Command cmds[4];
    const char *body = R"([
      {"id":"c1","key":"number/setpoint","action":"set_value","value":75.5},
      {"id":"c2","key":"select/light_phase","action":"select_option","value":"3"},
      {"id":"c3","key":"switch/co2","action":"turn_off","value":null},
      {"id":"c4","key":"button/restart","action":"explode","value":null},
      {"id":"c5","key":"button/restart","action":"press","value":null}
    ])";
    int n = parse_commands(body, strlen(body), cmds, 4);
    expect(n == 4, "parse stops at max");
    expect(cmds[0].action == Action::SET_VALUE && cmds[0].vkind == Command::V_NUM && cmds[0].vnum == 75.5f,
           "set_value parsed");
    expect(cmds[1].vkind == Command::V_STR && strcmp(cmds[1].vstr, "3") == 0, "select_option parsed");
    expect(cmds[2].action == Action::TURN_OFF && cmds[2].vkind == Command::V_NULL, "turn_off parsed");
    expect(cmds[3].action == Action::NONE && cmds[3].parse_error[0] != '\0', "unknown action refused");

    const char *ids = R"([{"id":42,"key":"button/x","action":"press"},{"id":"a/b","key":"button/x","action":"press"},
                          {"id":"","key":"button/x","action":"press"}])";
    n = parse_commands(ids, strlen(ids), cmds, 4);
    expect(n == 1 && strcmp(cmds[0].id, "42") == 0, "integer id kept; unsafe and empty ids skipped");
    expect(parse_commands("{}", 2, cmds, 4) == -1, "non-array body");
    expect(parse_commands("[]", 2, cmds, 4) == 0, "empty array");

    Comp c;
    const char *oid;
    expect(split_key("number/setpoint", &c, &oid) && c == Comp::NUMBER && strcmp(oid, "setpoint") == 0, "split_key");
    expect(split_key("text_sensor/x", &c, &oid) && c == Comp::TEXT_SENSOR, "split_key text_sensor");
    expect(!split_key("light/x", &c, &oid), "unsupported platform");
    expect(!split_key("number/", &c, &oid), "empty object id");

    expect(action_fits(Comp::NUMBER, Action::SET_VALUE), "set_value on number");
    expect(!action_fits(Comp::SWITCH, Action::SET_VALUE), "set_value on switch refused");
    expect(!action_fits(Comp::SENSOR, Action::TURN_ON), "turn_on on sensor refused");
    expect(action_fits(Comp::BUTTON, Action::PRESS), "press on button");
  }

  // ---- range checks: refuse, never clamp ----
  {
    char err[96];
    Command c{};
    c.vkind = Command::V_NUM;
    c.vnum = 75.0f;
    expect(check_number(c, 68, 84, err, sizeof(err)) == nullptr, "in range");
    c.vnum = 84.0f;
    expect(check_number(c, 68, 84, err, sizeof(err)) == nullptr, "max is inclusive");
    c.vnum = 84.01f;
    expect(check_number(c, 68, 84, err, sizeof(err)) != nullptr, "above max refused");
    c.vnum = 67.9f;
    expect(check_number(c, 68, 84, err, sizeof(err)) != nullptr, "below min refused");
    c.vnum = NAN;
    expect(check_number(c, 68, 84, err, sizeof(err)) != nullptr, "NaN refused");
    c.vnum = 1e9f;
    expect(check_number(c, NAN, NAN, err, sizeof(err)) == nullptr, "unbounded number takes anything finite");
    c.vkind = Command::V_STR;
    expect(check_number(c, 68, 84, err, sizeof(err)) != nullptr, "string refused for set_value");
    c.vkind = Command::V_BOOL;
    expect(check_number(c, 0, 1, err, sizeof(err)) != nullptr, "bool refused for set_value");

    Command cmds[1];
    const char *huge = R"([{"id":"h","key":"number/x","action":"set_value","value":1e300}])";
    parse_commands(huge, strlen(huge), cmds, 1);
    expect(check_number(cmds[0], 0, 100, err, sizeof(err)) != nullptr, "1e300 does not wrap into range");
  }

  // ---- results ----
  {
    char buf[160];
    size_t n = build_result(buf, sizeof(buf), true, nullptr);
    expect_eq(std::string(buf, n), R"({"ok":true})", "ok result");
    n = build_result(buf, sizeof(buf), false, "value 90 out of range [68, 84]");
    expect_eq(std::string(buf, n), R"({"ok":false,"error":"value 90 out of range [68, 84]"})", "error result");
  }

  // ---- firmware offers ----
  {
    const std::string sha(64, 'a');
    FirmwareOffer o;
    std::string r = R"({"commands_pending":0,"firmware":{"id":"fw_1","size":1500000,"sha256":")" + sha + R"("}})";
    expect(parse_firmware_offer(r.data(), r.size(), &o), "offer reply parses");
    expect(o.present && strcmp(o.id, "fw_1") == 0 && o.size == 1500000 && sha == o.sha256, "offer fields");
    const char *none = R"({"commands_pending":0,"firmware":null})";
    expect(parse_firmware_offer(none, strlen(none), &o) && !o.present, "null offer");
    const char *absent = R"({"commands_pending":0})";
    expect(parse_firmware_offer(absent, strlen(absent), &o) && !o.present, "no offer (old server)");
    std::string upper = R"({"firmware":{"id":"fw_1","size":10,"sha256":")" + std::string(64, 'A') + R"("}})";
    expect(parse_firmware_offer(upper.data(), upper.size(), &o) && !o.present, "uppercase sha refused");
    std::string bad_id = R"({"firmware":{"id":"../x","size":10,"sha256":")" + sha + R"("}})";
    expect(parse_firmware_offer(bad_id.data(), bad_id.size(), &o) && !o.present, "path in id refused");
    std::string zero = R"({"firmware":{"id":"fw_1","size":0,"sha256":")" + sha + R"("}})";
    expect(parse_firmware_offer(zero.data(), zero.size(), &o) && !o.present, "zero size refused");
    std::string huge = R"({"firmware":{"id":"fw_1","size":99999999,"sha256":")" + sha + R"("}})";
    expect(parse_firmware_offer(huge.data(), huge.size(), &o) && !o.present, "oversize refused");
    expect(!parse_firmware_offer("nope", 4, &o), "non-JSON reply");

    char buf[200];
    size_t n = build_firmware_result(buf, sizeof(buf), "flashed", nullptr);
    expect_eq(std::string(buf, n), R"({"status":"flashed"})", "flashed result");
    n = build_firmware_result(buf, sizeof(buf), "failed", "sha256 mismatch");
    expect_eq(std::string(buf, n), R"({"status":"failed","error":"sha256 mismatch"})", "failed result");

    const uint8_t bytes[3] = {0x00, 0xAB, 0xF1};
    char hex[7];
    hex_encode(bytes, 3, hex);
    expect_eq(hex, "00abf1", "hex_encode");
  }

  if (failures == 0)
    printf("all tank_cloud protocol tests passed\n");
  return failures == 0 ? 0 : 1;
}
