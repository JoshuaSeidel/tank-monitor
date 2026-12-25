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
//   * malformed commands are refused with a reason, unusable ids skipped;
//   * the camera tunnel (tank_cloud_tunnel_proto.h) reaches only a literal
//     RFC 1918 IPv4 address and only the board's own API host over wss://,
//     its client frames are masked and every length encoding round-trips,
//     and the WebSocket handshake matches RFC 6455's own example.
#include "tank_cloud_proto.h"
#include "tank_cloud_tunnel_proto.h"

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
    bool live = true;
    expect(parse_states_reply("{\"commands_pending\":3}", 22, &live) == 3 && !live, "commands_pending, older server");
    const char *watched = "{\"commands_pending\":0,\"firmware\":null,\"live\":true}";
    expect(parse_states_reply(watched, strlen(watched), &live) == 0 && live, "states reply: watched");
    expect(parse_states_reply("garbage", 7, &live) == -1 && !live, "bad states reply");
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


  // ---------------------------------------------------- camera tunnel
  {
    namespace tn = esphome::tank_cloud::tunnel;
    uint8_t ip[4];
    // Literal private IPv4 only.
    auto priv = [&](const char *s) { return tn::parse_ipv4(s, ip) && tn::is_rfc1918(ip); };
    expect(priv("192.168.1.50"), "192.168/16 accepted");
    expect(priv("10.0.0.1"), "10/8 accepted");
    expect(priv("10.255.255.255"), "10/8 top accepted");
    expect(priv("172.16.0.1"), "172.16/12 bottom accepted");
    expect(priv("172.31.255.254"), "172.16/12 top accepted");
    expect(!priv("172.15.0.1"), "172.15 refused");
    expect(!priv("172.32.0.1"), "172.32 refused");
    expect(!priv("192.169.1.1"), "192.169 refused");
    expect(!priv("8.8.8.8"), "public refused");
    expect(!priv("127.0.0.1"), "loopback refused");
    expect(!priv("169.254.1.1"), "link-local refused");
    expect(!priv("100.64.0.1"), "CGNAT refused");
    expect(!priv("0.0.0.0"), "any refused");
    expect(!priv("camera.local"), "name refused");
    expect(!priv("10.0.0.1.evil.example"), "name with private prefix refused");
    expect(!priv("010.0.0.1"), "leading zero (octal) refused");
    expect(!priv("192.168.1.050"), "leading zero in last octet refused");
    expect(!priv("192.168.1"), "three octets refused");
    expect(!priv("192.168.1.1.1"), "five octets refused");
    expect(!priv("192.168.1.256"), "octet over 255 refused");
    expect(!priv("192.168.1.1 "), "trailing space refused");
    expect(!priv(" 192.168.1.1"), "leading space refused");
    expect(!priv("192.168.1.1/24"), "CIDR refused");
    expect(!priv("192.168.1.1:554"), "port suffix refused");
    expect(!priv(""), "empty refused");
    expect(!priv("0x0a.0.0.1"), "hex refused");
    expect(!priv("1000.0.0.1"), "four-digit octet refused");
    expect(tn::parse_ipv4("192.168.1.50", ip) && ip[0] == 192 && ip[1] == 168 && ip[2] == 1 && ip[3] == 50,
           "octets in order");

    // URLs.
    tn::Url u;
    expect(tn::parse_url("https://api.tm.s1m0n.app", &u) && u.secure && !u.websocket && u.port == 443 &&
               std::string(u.host) == "api.tm.s1m0n.app" && std::string(u.path) == "/",
           "api url");
    expect(tn::parse_url("wss://API.tm.s1m0n.app:8443/v1/device/tunnel/abc?x=1", &u) && u.secure && u.websocket &&
               u.port == 8443 && std::string(u.host) == "api.tm.s1m0n.app" &&
               std::string(u.path) == "/v1/device/tunnel/abc?x=1",
           "wss url with port, host lowercased, query kept");
    expect(!tn::parse_url("wss://user@api.tm.s1m0n.app/x", &u), "userinfo refused");
    expect(!tn::parse_url("wss://[::1]/x", &u), "IPv6 literal refused");
    expect(!tn::parse_url("wss://api.tm.s1m0n.app/x y", &u), "space in path refused");
    expect(!tn::parse_url("wss://api.tm.s1m0n.app/x\r\nX-Evil: 1", &u), "CRLF in path refused");
    expect(!tn::parse_url("wss://api.tm.s1m0n.app/x#frag", &u), "fragment refused");
    expect(!tn::parse_url("wss://api.tm.s1m0n.app:0/x", &u), "port 0 refused");
    expect(!tn::parse_url("wss://api.tm.s1m0n.app:65536/x", &u), "port 65536 refused");
    expect(!tn::parse_url("wss://api.tm.s1m0n.app:/x", &u), "empty port refused");
    expect(!tn::parse_url("ftp://api.tm.s1m0n.app/x", &u), "other scheme refused");
    expect(!tn::parse_url("wss:///x", &u), "empty host refused");

    tn::Url api;
    expect(tn::parse_url("https://api.tm.s1m0n.app", &api), "api parses");
    const std::string tid = "0123456789abcdef0123456789abcdef";
    const std::string cid = "fedcba9876543210fedcba9876543210";
    auto cmd = [&](const std::string &value) {
      return R"([{"id":")" + cid + R"(","key":"tunnel/open","action":"open","value":)" + value + "}]";
    };
    auto value = [&](const std::string &host, const std::string &port, const std::string &url,
                     const std::string &max_s) {
      std::string v = R"({"tunnel":")" + tid + R"(","host":)" + host + R"(,"port":)" + port + R"(,"url":)" + url;
      if (!max_s.empty())
        v += R"(,"max_s":)" + max_s;
      return v + "}";
    };
    const std::string good_url = "\"wss://api.tm.s1m0n.app/v1/device/tunnel/" + tid + "\"";
    auto check = [&](const std::string &json, tn::Request *req) -> std::string {
      const char *e = tn::parse_request(json.data(), json.size(), cid.c_str(), api, req);
      return e == nullptr ? "" : e;
    };
    tn::Request req;
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", good_url, "900")), &req), "", "good tunnel accepted");
    expect(req.ip[0] == 192 && req.ip[3] == 50 && req.port == 554 && req.max_s == 900 &&
               std::string(req.id) == cid && std::string(req.tunnel) == tid &&
               std::string(req.ws.path) == "/v1/device/tunnel/" + tid && req.ws.port == 443,
           "good tunnel fields");
    // The exact command from the contract.
    {
      const std::string contract =
          R"([{"id":")" + cid +
          R"(","key":"tunnel/open","action":"open","value":{"tunnel":")" + tid +
          R"(","host":"192.168.1.50","port":554,"url":"wss://api.tm.s1m0n.app/v1/device/tunnel/)" + tid +
          R"(","max_s":900}}])";
      expect_eq(check(contract, &req), "", "contract example accepted");
    }
    expect_eq(check(cmd(value("\"192.168.1.50\"", "8000", good_url, "99999")), &req), "", "long max_s accepted");
    expect(req.max_s == 1800, "max_s clamped to 1800");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "8000", good_url, "")), &req), "", "missing max_s accepted");
    expect(req.max_s == 1800, "missing max_s is the cap");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", good_url, "0")), &req), "bad request", "max_s 0 refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", good_url, "\"900\"")), &req), "bad request",
              "string max_s refused");
    expect_eq(check(cmd(value("\"8.8.8.8\"", "554", good_url, "900")), &req), "bad host", "public host refused");
    expect_eq(check(cmd(value("\"camera.lan\"", "554", good_url, "900")), &req), "bad host", "name refused");
    expect_eq(check(cmd(value("\"127.0.0.1\"", "554", good_url, "900")), &req), "bad host", "loopback refused");
    expect_eq(check(cmd(value("3232235826", "554", good_url, "900")), &req), "bad host", "integer host refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "0", good_url, "900")), &req), "bad port", "port 0 refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "65536", good_url, "900")), &req), "bad port",
              "port 65536 refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554.5", good_url, "900")), &req), "bad port",
              "fractional port refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "\"554\"", good_url, "900")), &req), "bad port",
              "string port refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "true", good_url, "900")), &req), "bad port", "bool port refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "65535", good_url, "900")), &req), "", "port 65535 accepted");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "1", good_url, "900")), &req), "", "port 1 accepted");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "\"wss://evil.example/v1/device/tunnel/x\"", "900")), &req),
              "bad url", "other host refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "\"wss://api.tm.s1m0n.app.evil.example/x\"", "900")), &req),
              "bad url", "host suffix refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "\"wss://evil.example@api.tm.s1m0n.app/x\"", "900")), &req),
              "bad url", "userinfo trick refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "\"ws://api.tm.s1m0n.app/v1/device/tunnel/x\"", "900")),
                    &req),
              "bad url", "plain ws refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "\"https://api.tm.s1m0n.app/v1/device/tunnel/x\"", "900")),
                    &req),
              "bad url", "https (not wss) refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "\"wss://api.tm.s1m0n.app:8443/x\"", "900")), &req),
              "bad url", "other port refused");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "\"wss://API.TM.S1M0N.APP:443/x\"", "900")), &req), "",
              "same host in caps with explicit 443 accepted");
    expect_eq(check(cmd(value("\"192.168.1.50\"", "554", "42", "900")), &req), "bad url", "non-string url refused");
    {
      tn::Url http_api;
      tn::parse_url("http://192.168.1.10:8080", &http_api);
      const std::string j = cmd(value("\"192.168.1.50\"", "554", "\"wss://192.168.1.10:8080/x\"", "900"));
      expect(tn::parse_request(j.data(), j.size(), cid.c_str(), http_api, &req) != nullptr,
             "http API: no tunnel at all");
    }
    expect_eq(check(cmd("\"192.168.1.50:554\""), &req), "bad request", "scalar value refused");
    expect_eq(check(cmd("null"), &req), "bad request", "null value refused");
    expect_eq(check(cmd(R"({"tunnel":"../x","host":"192.168.1.50","port":554,"url":)" + good_url + "}"), &req),
              "bad request", "unsafe tunnel id refused");
    {
      const std::string other = R"([{"id":"aaaa","key":"tunnel/open","action":"open","value":{}}])";
      expect_eq(check(other, &req), "bad request", "id not in reply");
      const std::string close = R"([{"id":")" + cid + R"(","key":"tunnel/open","action":"close","value":{}}])";
      expect_eq(check(close, &req), "unknown action", "only open");
    }

    // The tunnel command must not upset the ordinary command parser: it is
    // still read (id usable for the ack), and the scalar commands around it
    // parse exactly as before.
    {
      const std::string mixed =
          R"([{"id":"c1","key":"number/target_temperature","action":"set_value","value":76.5},)"
          R"({"id":")" + cid + R"(","key":"tunnel/open","action":"open","value":{"tunnel":")" + tid +
          R"(","host":"192.168.1.50","port":554,"url":)" + good_url + R"(,"max_s":900}},)"
          R"({"id":"c3","key":"switch/heater","action":"turn_on","value":null}])";
      Command cs[4];
      const int n = parse_commands(mixed.data(), mixed.size(), cs, 4);
      expect(n == 3, "mixed batch: three commands");
      expect(cs[0].vkind == Command::V_NUM && cs[0].vnum == 76.5f && cs[0].parse_error[0] == '\0',
             "mixed batch: number before the tunnel intact");
      expect(std::string(cs[1].id) == cid && std::string(cs[1].key) == "tunnel/open" &&
                 cs[1].vkind == Command::V_OTHER,
             "mixed batch: tunnel command read, value left as V_OTHER");
      expect(cs[2].action == Action::TURN_ON && cs[2].vkind == Command::V_NULL && cs[2].parse_error[0] == '\0',
             "mixed batch: switch after the tunnel intact");
      expect_eq(check(mixed, &req), "", "mixed batch: tunnel value found by id");
    }

    // SHA-1 / base64 / the RFC 6455 handshake example (section 1.3).
    {
      uint8_t d[20];
      char hex[41];
      tn::sha1(reinterpret_cast<const uint8_t *>("abc"), 3, d);
      hex_encode(d, 20, hex);
      expect_eq(hex, "a9993e364706816aba3e25717850c26c9cd0d89d", "sha1 abc");
      tn::sha1(reinterpret_cast<const uint8_t *>(""), 0, d);
      hex_encode(d, 20, hex);
      expect_eq(hex, "da39a3ee5e6b4b0d3255bfef95601890afd80709", "sha1 empty");
      const char *two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
      tn::sha1(reinterpret_cast<const uint8_t *>(two_blocks), strlen(two_blocks), d);
      hex_encode(d, 20, hex);
      expect_eq(hex, "84983e441c3bd26ebaae4aa1f95129e5e54670f1", "sha1 two blocks");
      char b64[16];
      tn::base64(reinterpret_cast<const uint8_t *>("foob"), 4, b64);
      expect_eq(b64, "Zm9vYg==", "base64 padding 2");
      tn::base64(reinterpret_cast<const uint8_t *>("fooba"), 5, b64);
      expect_eq(b64, "Zm9vYmE=", "base64 padding 1");
      tn::base64(reinterpret_cast<const uint8_t *>("foobar"), 6, b64);
      expect_eq(b64, "Zm9vYmFy", "base64 no padding");
      char accept[29];
      tn::ws_accept("dGhlIHNhbXBsZSBub25jZQ==", accept);
      expect_eq(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "RFC 6455 accept example");
      const uint8_t nonce[16] = {'t', 'h', 'e', ' ', 's', 'a', 'm', 'p', 'l', 'e', ' ', 'n', 'o', 'n', 'c', 'e'};
      char key[25];
      tn::ws_key(nonce, key);
      expect_eq(key, "dGhlIHNhbXBsZSBub25jZQ==", "RFC 6455 key example");
    }

    // The upgrade request.
    {
      tn::Url ws;
      tn::parse_url("wss://api.tm.s1m0n.app/v1/device/tunnel/abc", &ws);
      char buf[512];
      size_t n = tn::build_upgrade(buf, sizeof(buf), ws, "dGhlIHNhbXBsZSBub25jZQ==", "secret-key", "ua/1");
      expect_eq(std::string(buf, n),
                "GET /v1/device/tunnel/abc HTTP/1.1\r\nHost: api.tm.s1m0n.app\r\nUpgrade: websocket\r\n"
                "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                "Sec-WebSocket-Version: 13\r\nX-Device-Key: secret-key\r\nUser-Agent: ua/1\r\n\r\n",
                "upgrade request");
      tn::parse_url("wss://api.tm.s1m0n.app:8443/x", &ws);
      n = tn::build_upgrade(buf, sizeof(buf), ws, "k", "d", "u");
      expect(std::string(buf, n).find("Host: api.tm.s1m0n.app:8443\r\n") != std::string::npos,
             "non-default port in Host");
      expect(tn::build_upgrade(buf, 40, ws, "k", "d", "u") == 0, "upgrade too long for buffer");
    }

    // The server's reply.
    {
      const char *accept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
      char err[48];
      auto reply = [&](const std::string &r) -> std::string {
        const size_t end = tn::header_end(r.data(), r.size());
        if (end == 0)
          return "incomplete";
        const char *e = tn::check_upgrade(r.data(), end, accept, err, sizeof(err));
        return e == nullptr ? "" : e;
      };
      const std::string ok =
          "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
          "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
      expect_eq(reply(ok), "", "101 accepted");
      expect_eq(reply("HTTP/1.1 101 Switching Protocols\r\nupgrade: WebSocket\r\nconnection: keep-alive, Upgrade\r\n"
                      "sec-websocket-accept:   s3pPLMBiTxaQ9kYGzzhZRbK+xOo=  \r\n\r\n"),
                "", "header case, token lists and spaces");
      expect_eq(reply("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n"), "HTTP 403", "403 reported");
      expect_eq(reply("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n\r\n"),
                "bad accept", "wrong accept refused");
      expect_eq(reply("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n"),
                "not an upgrade", "missing Upgrade refused");
      expect_eq(reply("SSH-2.0-OpenSSH\r\n\r\n"), "bad reply", "not HTTP");
      expect_eq(reply("HTTP/1.1 101 Switching"), "incomplete", "headers not complete");
      const std::string with_frame = ok + std::string("\x82\x03" "abc", 5);
      expect(tn::header_end(with_frame.data(), with_frame.size()) == ok.size(), "header end before first frame");
    }

    // Frames: client headers are masked; every length form round-trips
    // through a decoder that sees the server's (unmasked) form.
    {
      const uint8_t mask[4] = {0x37, 0xfa, 0x21, 0x3d};
      uint8_t h[tn::MAX_HEADER];
      // RFC 6455 5.7: a single-frame masked text message "Hello".
      uint8_t hello[5] = {'H', 'e', 'l', 'l', 'o'};
      size_t hl = tn::encode_header(h, tn::OP_TEXT, true, 5, mask);
      tn::apply_mask(hello, 5, mask);
      const uint8_t want[] = {0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58};
      expect(hl == 6 && memcmp(h, want, 6) == 0 && memcmp(hello, want + 6, 5) == 0, "RFC 6455 masked Hello");
      tn::apply_mask(hello, 3, mask);
      tn::apply_mask(hello + 3, 2, mask, 3);
      expect(memcmp(hello, "Hello", 5) == 0, "mask at an offset undoes in pieces");

      for (uint64_t len : {0ull, 1ull, 125ull, 126ull, 4096ull, 65535ull, 65536ull, 5000000000ull}) {
        hl = tn::encode_header(h, tn::OP_BINARY, true, len, mask);
        expect(hl == tn::header_size(len), "header_size matches encode_header");
        expect((h[1] & 0x80) != 0, "client frame has the mask bit");
        expect(memcmp(h + hl - 4, mask, 4) == 0, "mask key last in the header");
        // As the server would send it: same header without the mask.
        uint8_t srv[tn::MAX_HEADER];
        memcpy(srv, h, hl - 4);
        srv[1] &= 0x7F;
        tn::FrameHeader fh{};
        const int got = tn::decode_header(srv, hl - 4, &fh);
        expect(got == static_cast<int>(hl - 4) && fh.len == len && fh.fin && fh.opcode == tn::OP_BINARY,
               "length round-trips");
        for (size_t k = 0; k + 1 < hl - 4; k++)
          expect(tn::decode_header(srv, k, &fh) == 0, "partial header needs more");
      }
      tn::FrameHeader fh{};
      const uint8_t masked[] = {0x82, 0x81, 1, 2, 3, 4, 0};
      expect(tn::decode_header(masked, sizeof(masked), &fh) == -1, "masked server frame refused");
      const uint8_t rsv[] = {0xC2, 0x01, 0};
      expect(tn::decode_header(rsv, sizeof(rsv), &fh) == -1, "RSV1 refused");
      const uint8_t badop[] = {0x83, 0x00};
      expect(tn::decode_header(badop, sizeof(badop), &fh) == -1, "reserved opcode refused");
      const uint8_t fragping[] = {0x09, 0x00};
      expect(tn::decode_header(fragping, sizeof(fragping), &fh) == -1, "fragmented ping refused");
      const uint8_t bigping[] = {0x89, 0x7E, 0x00, 0x7E};
      expect(tn::decode_header(bigping, sizeof(bigping), &fh) == -1, "ping over 125 refused");
      const uint8_t huge[] = {0x82, 0x7F, 0x80, 0, 0, 0, 0, 0, 0, 0};
      expect(tn::decode_header(huge, sizeof(huge), &fh) == -1, "64-bit length with top bit refused");
      const uint8_t ping[] = {0x89, 0x02, 'h', 'i'};
      expect(tn::decode_header(ping, sizeof(ping), &fh) == 2 && fh.opcode == tn::OP_PING && fh.len == 2,
             "ping decoded");
      const uint8_t cont[] = {0x00, 0x03};
      expect(tn::decode_header(cont, sizeof(cont), &fh) == 2 && !fh.fin && fh.opcode == tn::OP_CONT,
             "continuation decoded");
      const uint8_t close1000[] = {0x03, 0xE8};
      expect(tn::close_code(close1000, 2) == 1000, "close code");
      expect(tn::close_code(close1000, 0) == 1005, "no close code");
    }
  }

  if (failures == 0)
    printf("all tank_cloud protocol tests passed\n");
  return failures == 0 ? 0 : 1;
}
