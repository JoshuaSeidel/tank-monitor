"""Talks to the Tank Monitor API directly -- no MQTT broker, no Home Assistant.

MQTT is not private facing, so the controllers speak HTTPS to the API
(tank-monitor-server, docs/device-protocol.md) and the API, if anything,
feeds Home Assistant -- not the controller sending the same data twice. This
component is the device half of that protocol:

  POST /v1/device/hello     at boot, after any reconnect and after a 401:
                            who this is and every entity it exports, with
                            the unique_id ESPHome's MQTT component would
                            have published, so the server's HA bridge keeps
                            every Home Assistant entity id unchanged.
  POST /v1/device/states    changes batched every ~2 s, plus everything
                            every states_interval_s (the server says how
                            often; 60 s by default). While someone has the
                            tank open in the app the reply says "live": true
                            and changes go out every 200 ms.
  GET  /v1/device/commands  long poll (held only ~250 ms while the tank is
                            watched, so a change never waits behind it);
                            each command runs on the MAIN loop through the entity's own call API and is acked
                            to /v1/device/commands/{id}/result.

  Remote firmware: a hello or states reply may carry "firmware": {id, size,
                            sha256}. The task GETs /v1/device/firmware/{id}
                            over the same connection straight into the next
                            OTA slot, checks the SHA-256, the image itself
                            (esp_ota_end) and that it was built for this node
                            (project_name), then sets the boot slot, posts
                            /v1/device/firmware/{id}/result "flashed" and the
                            main loop reboots. The new build is on trial
                            (NVS tank_cloud/ota): no accepted hello within 10
                            minutes and it switches back to the old slot by
                            itself; the old build then reports "rolled_back".
                            hello carries app_elf_sha256 so the server knows
                            which build is running. A build WITHOUT this
                            component cannot be rolled back this way (only by
                            the bootloader if it fails to start, or from the
                            web page's firmware slots).

NOTHING HERE MAY STALL THE MAIN LOOP. That loop runs the heaters, and the
task watchdog reboots the board after 5 s without it. 2026-09-30: a 4-minute
router outage did exactly that to the 75 gal through a blocking MQTT publish
(packages/base.yaml, idf_send_async). So:

  * Every socket operation -- DNS, connect, TLS, request, response -- runs
    in this component's own FreeRTOS task, on ESP-IDF's esp_http_client.
  * The main loop's share is a state callback that copies the new value into
    a fixed slot under a mutex it NEVER waits for (if the task holds it, the
    update is noted and re-read on the next loop), and a queue of already
    parsed commands it drains a few at a time.
  * Short timeouts (10 s), exponential backoff to 60 s while the API or the
    network is down, and no reboot_timeout equivalent anywhere: a tank whose
    API is unreachable keeps regulating exactly as before, and the status
    sensor says why the link is down.

One connection. TLS costs heap (mbedTLS: ~16 KB receive record buffer + 4 KB
send + session state, from internal RAM on these boards, which have no PSRAM
configured) and the all-in-ones already carry BLE -- the nano runs a BLE
server and client at once. So there is one kept-alive connection, and the
long poll shares it: the task only parks on a long poll when no state change
is waiting, and never past the next full state set. A change that arrives
during a poll goes out when the poll returns (at most command_wait later, about
250 ms while someone watches the tank);
while states are flowing, commands are picked up from the commands_pending
count every states reply carries, within one batch interval.

Unique ids, reproduced from esphome/components/mqtt/mqtt_component.cpp
(send_discovery_, identical in ESPHome 2026.11.3 and 2026.12.0):
  mac:    "<mac, lowercase, no separators>-<type>-<fnv1_hash(name) %08x>"
  legacy: "ESP<type><object_id>"
<type> is the MQTT component type -- which for a TEXT SENSOR is "sensor",
not "text_sensor" (MQTT_COMPONENT_TYPE(MQTTTextSensor, "sensor")). The
generator is a setting here, not read from mqtt:, because cutover phase 2
removes mqtt: (mqtt: !remove) and with it the board's
discovery_unique_id_generator; while mqtt: is present the two must agree or
the build fails.

Camera tunnel (`tunnel: true`, off by default): a "tunnel/open" command from
the long poll makes the board a dumb TCP pipe from the API to one camera port
on its LAN, so the cloud can relay live video from a house with nothing else
on it. The command's value is an object:
  {"tunnel": "<32hex>", "host": "192.168.1.50", "port": 554,
   "url": "wss://<this board's API host>/v1/device/tunnel/<tunnel>", "max_s": 900}
host must be a literal RFC 1918 IPv4 address (no names), port 1-65535, and
url wss:// on the same host and port as `url` above; max_s is capped at 1800.
The board connects TCP to the camera (5 s), opens the WebSocket with its
X-Device-Key over the same CA bundle, acks the command {"ok": true} once both
are up (or {"ok": false, "error": "busy" | "camera unreachable" | "bad host"
| "bad port" | "bad url" | "ws failed: <why>" | "low memory"}), and pipes
bytes both ways as binary frames until either side closes, 60 s pass with no
payload, max_s runs out, or the internal heap falls under the floor
(tank_cloud_tunnel.cpp says why 32 KB). At most 2 at once. Each tunnel is
its own FreeRTOS task at priority 0 -- below ESPHome's loop -- with fixed
buffers (PSRAM when the build has it) and timeouts on every socket call.
Off, none of it is compiled: no code, no RAM.
"""

import esphome.codegen as cg
from esphome.components import esp32, sensor, text_sensor
import esphome.config_validation as cv
from esphome.const import (
    CONF_ID,
    CONF_STATUS,
    CONF_URL,
    ENTITY_CATEGORY_DIAGNOSTIC,
    Framework,
    STATE_CLASS_MEASUREMENT,
    UNIT_BYTES,
)
import esphome.final_validate as fv

CODEOWNERS = ["@JoshuaSeidel"]
DEPENDENCIES = ["esp32", "network"]
AUTO_LOAD = ["json", "sensor", "text_sensor"]

tank_cloud_ns = cg.esphome_ns.namespace("tank_cloud")
TankCloud = tank_cloud_ns.class_("TankCloud", cg.Component)

CONF_DEVICE_KEY = "device_key"
CONF_UNIQUE_ID_GENERATOR = "unique_id_generator"
CONF_BATCH_INTERVAL = "batch_interval"
CONF_COMMAND_WAIT = "command_wait"
CONF_REQUEST_TIMEOUT = "request_timeout"
CONF_MAX_BACKOFF = "max_backoff"
CONF_TASK_STACK_SIZE = "task_stack_size"
CONF_FAILURES = "failures"
CONF_STACK_FREE = "stack_free"
CONF_TUNNEL = "tunnel"


def _url(value):
    value = cv.string_strict(value).strip().rstrip("/")
    if not (value.startswith("https://") or value.startswith("http://")):
        raise cv.Invalid("url must start with https:// (or http:// for a LAN server)")
    if "?" in value or "#" in value:
        raise cv.Invalid("url is the API's base, with no query or fragment")
    if len(value) > 120:
        raise cv.Invalid("url is too long (max 120 characters)")
    return value


def _key(value):
    value = cv.string_strict(value)
    if not value or len(value) > 200:
        raise cv.Invalid("device_key must be 1-200 characters")
    if any(c in value for c in "\r\n"):
        raise cv.Invalid("device_key must be a single line")
    # An unset substitution survives as the literal text "${...}", which
    # would build fine and then be refused by the server forever.
    if "${" in value:
        raise cv.Invalid(
            "device_key is an unexpanded substitution -- set tank_cloud_key in the "
            "wrapper's substitutions (see packages/tank_cloud.yaml)"
        )
    return value


def _tunnel_needs_https(config):
    # The tunnel's WebSocket must be wss:// to this same host, so a board on a
    # plain-http LAN server could never open one -- say so at build time.
    if config[CONF_TUNNEL] and not config[CONF_URL].startswith("https://"):
        raise cv.Invalid("tunnel: true needs an https:// url (the tunnel only opens wss:// to the same host)")
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(TankCloud),
            cv.Optional(CONF_URL, default="https://api.tankmon.app"): _url,
            cv.Required(CONF_DEVICE_KEY): _key,
            cv.Required(CONF_UNIQUE_ID_GENERATOR): cv.one_of("mac", "legacy", lower=True),
            cv.Optional(CONF_BATCH_INTERVAL, default="2s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(milliseconds=500), max=cv.TimePeriod(seconds=60)),
            ),
            cv.Optional(CONF_COMMAND_WAIT, default="25s"): cv.All(
                cv.positive_time_period_seconds,
                cv.Range(min=cv.TimePeriod(seconds=1), max=cv.TimePeriod(seconds=25)),
            ),
            cv.Optional(CONF_REQUEST_TIMEOUT, default="10s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(seconds=2), max=cv.TimePeriod(seconds=30)),
            ),
            cv.Optional(CONF_MAX_BACKOFF, default="60s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(seconds=5), max=cv.TimePeriod(minutes=10)),
            ),
            # Bytes (ESP-IDF counts FreeRTOS stacks in bytes). The TLS handshake
            # is the deepest thing this task does; "stack_free" below reports the
            # high-water mark so this can be trimmed against a real board.
            cv.Optional(CONF_TASK_STACK_SIZE, default=8192): cv.int_range(min=4096, max=16384),
            cv.Optional(CONF_STATUS): text_sensor.text_sensor_schema(
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
                icon="mdi:cloud-sync",
            ),
            cv.Optional(CONF_FAILURES): sensor.sensor_schema(
                accuracy_decimals=0,
                state_class=STATE_CLASS_MEASUREMENT,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
                icon="mdi:cloud-alert",
            ),
            cv.Optional(CONF_TUNNEL, default=False): cv.boolean,
            cv.Optional(CONF_STACK_FREE): sensor.sensor_schema(
                unit_of_measurement=UNIT_BYTES,
                accuracy_decimals=0,
                state_class=STATE_CLASS_MEASUREMENT,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
                icon="mdi:memory",
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    # esp_http_client and the FreeRTOS task model are ESP-IDF's. Every board
    # in this repo builds with esp-idf.
    cv.only_with_framework(Framework.ESP_IDF),
    _tunnel_needs_https,
    # Built against the 2026.11 entity and mbedTLS APIs (get_name_to,
    # request_http_client, require_certificate_bundle); older releases lack
    # them, and the unique_id reproduction was checked against 2026.11.3
    # and 2026.12.0 (see the module docstring).
    cv.require_esphome_version(2026, 11, 0),
)


def _final_validate(config):
    full = fv.full_config.get()
    mqtt_conf = full.get("mqtt")
    if mqtt_conf:
        mqtt_gen = str(mqtt_conf.get("discovery_unique_id_generator", "legacy")).lower()
        if mqtt_gen != config[CONF_UNIQUE_ID_GENERATOR]:
            raise cv.Invalid(
                f"tank_cloud unique_id_generator is '{config[CONF_UNIQUE_ID_GENERATOR]}' "
                f"but mqtt discovery_unique_id_generator is '{mqtt_gen}'. They must match, "
                "or the server's Home Assistant bridge registers every entity a second time."
            )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    cg.add(var.set_base_url(config[CONF_URL]))
    cg.add(var.set_device_key(config[CONF_DEVICE_KEY]))
    cg.add(var.set_mac_unique_ids(config[CONF_UNIQUE_ID_GENERATOR] == "mac"))
    cg.add(var.set_batch_interval(config[CONF_BATCH_INTERVAL]))
    cg.add(var.set_command_wait(config[CONF_COMMAND_WAIT]))
    cg.add(var.set_request_timeout(config[CONF_REQUEST_TIMEOUT]))
    cg.add(var.set_max_backoff(config[CONF_MAX_BACKOFF]))
    cg.add(var.set_task_stack(config[CONF_TASK_STACK_SIZE]))

    if CONF_STATUS in config:
        s = await text_sensor.new_text_sensor(config[CONF_STATUS])
        cg.add(var.set_status_sensor(s))
    if CONF_FAILURES in config:
        s = await sensor.new_sensor(config[CONF_FAILURES])
        cg.add(var.set_failures_sensor(s))
    if CONF_STACK_FREE in config:
        s = await sensor.new_sensor(config[CONF_STACK_FREE])
        cg.add(var.set_stack_free_sensor(s))
    if config[CONF_TUNNEL]:
        # Compiles tank_cloud_tunnel.cpp and the Tunnel slots; without it
        # neither exists in the build.
        cg.add_define("USE_TANK_CLOUD_TUNNEL")

    # ESPHome builds neither the IDF HTTP client nor the TLS stack unless a
    # component asks (2026.11+). request_http_client() pulls in both, since
    # esp_http_client links esp-tls even for plain http://.
    esp32.request_http_client()
    if config[CONF_URL].startswith("https://"):
        esp32.add_idf_sdkconfig_option("CONFIG_ESP_HTTP_CLIENT_ENABLE_HTTPS", True)
        # Mozilla's common-CA bundle (off by default since 2026.11): covers
        # Let's Encrypt and ZeroSSL, the two CAs SWAG issues from.
        esp32.require_certificate_bundle()
        # Let's Encrypt's ECDSA chain (E5-E9 intermediates) signs with
        # SHA-384, which ESPHome strips from mbedTLS unless asked.
        esp32.require_mbedtls_sha512()
        # Hold the TLS record buffers only while a record is in flight. Static
        # buffers pin ~20 KB (16 KB in + 4 KB out) for the life of the kept-alive
        # connection; on the 75 gal all-in-one (BLE central + peripheral, no
        # PSRAM) that took the largest free block from 31.7 KB to 9.7 KB on the
        # first flash (2026-12-16). Responses here are small, so each record's
        # buffer is small too. The CA bundle and the handshake's config data are
        # freed once the session is up.
        esp32.add_idf_sdkconfig_option("CONFIG_MBEDTLS_DYNAMIC_BUFFER", True)
        esp32.add_idf_sdkconfig_option("CONFIG_MBEDTLS_DYNAMIC_FREE_CONFIG_DATA", True)
        esp32.add_idf_sdkconfig_option("CONFIG_MBEDTLS_DYNAMIC_FREE_CA_CERT", True)
