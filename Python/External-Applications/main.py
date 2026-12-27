"""
SCADALGERIA Direct Firmware example — Raspberry Pi 5 / Python

This single file demonstrates the complete device-side lifecycle of the current
SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack packet v2):

    1. Load the firmware configuration file (schema v4); it already contains the API key.
    2. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the copied CA.
    3. Authenticate with the CONNECT password (the API key from the file).
    4. Subscribe to the exact commands topic at QoS 1.
    5. Publish the digital input on change and as a heartbeat, within the copied
       telemetry policy.
    6. Receive a digital-output command, validate and deduplicate it, apply it,
       and publish the command result.
    7. Reconnect with exponential backoff and jitter.

Hardware used by the snippet:

    BCM17 -> active-low digital input -> SCADALGERIA tag "di.input1"
    BCM27 -> digital output          <- SCADALGERIA tag "do.output1"

This is a protocol + GPIO reference, not a complete deployment. The
surrounding application owns service management, watchdogs, network
provisioning, OTA, secure storage of the configuration file, and production diagnostics.
"""


# ============================================================================
# STEP 1 OF 9 — IMPORTS AND TARGET NOTES
#
#   paho-mqtt  -> MQTT 3.1.1 over TLS
#   msgpack    -> SCADALGERIA MessagePack packets (C-accelerated)
#   gpiod      -> Raspberry Pi 5 GPIO character-device access
#
# TLS, JSON, and the CSPRNG come from the Python standard library.
# ============================================================================

import json
import os
import random
import secrets
import signal
import ssl
import sys
import threading
import time
from collections import OrderedDict
from pathlib import Path

import gpiod
import msgpack
import paho.mqtt.client as mqtt
from gpiod.line import Bias, Direction, Value


# ============================================================================
# STEP 2 OF 9 — FIRMWARE CONFIGURATION FILE (schema v4)
#
#   Connections → your connection → Copy firmware configuration → Download JSON
#   saves "scadalgeria-firmware.json":
#
#       mqtt.host / mqtt.port / mqtt.caCertificatePem
#       mqtt.username / mqtt.password (the API key)
#       mqtt.topics.telemetry / commands / commandResults
#       telemetryPolicy.sustainedBatchesPerSecond / burstCapacity /
#                       maxOrdinaryFramesPerBatch / heartbeatTimeoutSeconds
#       tags[] = { address, dataType, direction [, sourceAddress] }
#
# The file contains the API key, so keep it private: never commit, log or share it.
# ============================================================================

CONFIG_FILE = Path(os.getenv("SCADALGERIA_CONFIG_FILE", "scadalgeria-firmware.json"))
CONFIG_SCHEMA = "scadalgeria.direct-firmware.provisioning"
CONFIG_SCHEMA_VERSION = 4

INPUT_TAG_ADDRESS = "di.input1"
OUTPUT_TAG_ADDRESS = "do.output1"


def require_text(mapping: dict, key: str) -> str:
    value = mapping.get(key)
    if not isinstance(value, str) or not value:
        raise RuntimeError(f"Copied configuration field '{key}' is missing or empty; download the configuration again")
    return value


# SCADALGERIA API keys are 1 to 512 characters with no line breaks; the broker
# receives the value verbatim as the MQTT CONNECT password.
PASSWORD_MAX_CHARACTERS = 512


class Secret:
    """Holds the API key. repr()/str() never show it, so printing CONFIG is safe."""

    __slots__ = ("_value",)

    def __init__(self, value: str) -> None:
        self._value = value

    def reveal(self) -> str:
        return self._value

    def __repr__(self) -> str:
        return "Secret(***)"

    __str__ = __repr__


def require_password(mapping: dict) -> Secret:
    value = mapping.get("password")
    if (not isinstance(value, str) or not 1 <= len(value) <= PASSWORD_MAX_CHARACTERS
            or any(character in value for character in "\r\n\0")):
        raise RuntimeError("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again")
    return Secret(value)


def require_positive_int(mapping: dict, key: str) -> int:
    value = mapping.get(key)
    if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
        raise RuntimeError(f"Copied configuration field '{key}' must be a positive integer")
    return value


def require_tag(tags: list, address: str, direction: str) -> None:
    matches = [tag for tag in tags if isinstance(tag, dict) and tag.get("address") == address]
    if len(matches) != 1 or matches[0].get("dataType") != "Boolean" or matches[0].get("direction") != direction:
        raise RuntimeError(f"Configuration must contain exactly one Boolean/{direction} tag '{address}'")


def load_configuration() -> dict:
    document = json.loads(CONFIG_FILE.read_text(encoding="utf-8"))
    if document.get("schema") != CONFIG_SCHEMA or document.get("schemaVersion") != CONFIG_SCHEMA_VERSION:
        raise RuntimeError("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)")

    broker = document.get("mqtt") or {}
    topics = broker.get("topics") or {}
    policy = document.get("telemetryPolicy") or {}
    tags = document.get("tags")
    if not isinstance(tags, list):
        raise RuntimeError("Copied configuration field 'tags' must be an array")

    port = require_positive_int(broker, "port")
    if port > 65535 or port == 1883:
        raise RuntimeError("The copied port is not an MQTTS port")
    ca_pem = require_text(broker, "caCertificatePem")
    if "-----BEGIN CERTIFICATE-----" not in ca_pem:
        raise RuntimeError("Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again")

    require_tag(tags, INPUT_TAG_ADDRESS, "Input")
    require_tag(tags, OUTPUT_TAG_ADDRESS, "Output")

    return {
        "host": require_text(broker, "host"),
        "port": port,
        "ca_pem": ca_pem,
        "username": require_text(broker, "username"),
        "password": require_password(broker),  # the API key; repr() shows Secret(***)
        "telemetry_topic": require_text(topics, "telemetry"),
        "commands_topic": require_text(topics, "commands"),
        "results_topic": require_text(topics, "commandResults"),
        "batches_per_second": require_positive_int(policy, "sustainedBatchesPerSecond"),
        "burst_capacity": require_positive_int(policy, "burstCapacity"),
        "heartbeat_seconds": require_positive_int(policy, "heartbeatTimeoutSeconds"),
    }


CONFIG = load_configuration()

# One cryptographically random ClientId per running process; reused on reconnect.
CLIENT_ID = "scada-" + secrets.token_hex(8)

TELEMETRY_TOPIC = CONFIG["telemetry_topic"]
COMMANDS_TOPIC = CONFIG["commands_topic"]
RESULTS_TOPIC = CONFIG["results_topic"]
HEARTBEAT_INTERVAL_SECONDS = CONFIG["heartbeat_seconds"] / 2


# ============================================================================
# STEP 3 OF 9 — LOCAL DIGITAL I/O
#
#   BCM17 -> input with internal pull-up, switch to GND (active low)
#   BCM27 -> output, drive only a logic input or a current-limited LED
#
# Verify the gpiochip with "gpioinfo" on the target image.
# ============================================================================

GPIO_CHIP = os.getenv("SCADALGERIA_GPIO_CHIP", "/dev/gpiochip0")
INPUT_GPIO = 17
OUTPUT_GPIO = 27

gpio_request = gpiod.request_lines(
    GPIO_CHIP,
    consumer="scadalgeria-example",
    config={
        INPUT_GPIO: gpiod.LineSettings(direction=Direction.INPUT, bias=Bias.PULL_UP),
        OUTPUT_GPIO: gpiod.LineSettings(direction=Direction.OUTPUT, output_value=Value.INACTIVE),
    },
)


def read_digital_input() -> int:
    """Return 1 when the active-low switch is asserted, otherwise 0."""
    return 1 if gpio_request.get_value(INPUT_GPIO) == Value.INACTIVE else 0


def write_digital_output(value: int) -> None:
    gpio_request.set_value(OUTPUT_GPIO, Value.ACTIVE if value == 1 else Value.INACTIVE)


# ============================================================================
# STEP 4 OF 9 — SEQUENCE + COMMAND-RESULT CACHE (O(1), bounded)
#
# Sequence must keep increasing for the life of the device: the platform
# discards a Sequence it has already seen. With a
# UTC-synchronized clock this needs no disk writes:
#
#     seq = max(lastSeq + 1, currentUnixMs)
#
# The command-result cache answers QoS-1 redelivery without actuating twice.
# OrderedDict gives O(1) lookup, insert and oldest-first eviction. It lives in
# RAM: fine for this idempotent set-state output. A non-idempotent actuator
# needs a durable command journal.
# ============================================================================

MAX_CACHED_RESULTS = 64

sequence_lock = threading.Lock()
last_sequence = 0
cached_results: "OrderedDict[str, list]" = OrderedDict()


def current_unix_milliseconds() -> int:
    return time.time_ns() // 1_000_000


def next_sequence() -> int:
    global last_sequence
    with sequence_lock:
        last_sequence = max(last_sequence + 1, current_unix_milliseconds())
        return last_sequence


def remember_result(command_id: str, result: list) -> None:
    cached_results[command_id] = result
    if len(cached_results) > MAX_CACHED_RESULTS:
        cached_results.popitem(last=False)


# ============================================================================
# STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
#
#   MQTT 3.1.1, CleanSession=true, keep-alive 60 s
#   TLS 1.2+ trusting only the copied CA (loaded from memory), hostname verified
#   username = mqtt.username, password = mqtt.password (the API key)
#
# There is no plaintext fallback and no "insecure" switch.
# ============================================================================

tls_context = ssl.create_default_context(ssl.Purpose.SERVER_AUTH, cadata=CONFIG["ca_pem"])
tls_context.minimum_version = ssl.TLSVersion.TLSv1_2

mqtt_client = mqtt.Client(
    callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
    client_id=CLIENT_ID,
    protocol=mqtt.MQTTv311,
    clean_session=True,
)
mqtt_client.tls_set_context(tls_context)
mqtt_client.username_pw_set(CONFIG["username"], password=CONFIG["password"].reveal())
# paho doubles this delay after each failure but adds no jitter. The random part keeps
# many devices from reconnecting at the same moment.
mqtt_client.reconnect_delay_set(min_delay=random.uniform(1, 1.5), max_delay=random.uniform(60, 90))

session_ready = threading.Event()
stop_requested = threading.Event()
command_subscription_mid = None


# ============================================================================
# STEP 6 OF 9 — MESSAGEPACK PACKET v2 CODEC
#
#   Packet        = [ 2, Sequence:uint64, TransmitTimestampUnixMs:uint64, Body ]
#   TagFrameBatch = [ Frames, TraceId|nil, 1 ]
#   TagFrame      = [ Address, ValNum|nil, ValStr|nil, TsUnixMs, Quality ]
#   Command       = [ Id, TagAddress, Value, Timestamp(ext -1), Expiry,
#                     LeasedUntil|nil, TraceId|nil, RequiresConfirmation,
#                     Confirmed, 2 ]
#   CommandResult = [ CommandId, Success, ErrorMessage|nil, Data|nil, 1 ]
#
# Body is a nested native MessagePack value, never a byte string. One reused
# Packer avoids per-message packer construction.
# ============================================================================

PACKET_VERSION = 2
MAX_PACKET_BYTES = 1_048_576
QUALITY_GOOD = 192

packer = msgpack.Packer(use_bin_type=True, use_single_float=False, autoreset=True)
packer_lock = threading.Lock()


def encode_packet(body: list) -> bytes:
    with packer_lock:
        return packer.pack([PACKET_VERSION, next_sequence(), current_unix_milliseconds(), body])


def decode_command(payload: bytes) -> list:
    if not payload or len(payload) > MAX_PACKET_BYTES:
        raise ValueError("Command packet is empty or too large")
    # timestamp=0 keeps the Timestamp extension as msgpack.Timestamp; it is unused.
    packet = msgpack.unpackb(payload, raw=False, timestamp=0, strict_map_key=True)
    if (
        not isinstance(packet, list)
        or len(packet) != 4
        or packet[0] != PACKET_VERSION
        or not isinstance(packet[1], int) or packet[1] <= 0
        or not isinstance(packet[2], int) or packet[2] <= 0
        or not isinstance(packet[3], list)
    ):
        raise ValueError("Unsupported command packet")
    return packet[3]


def publish_packet(topic: str, body: list) -> None:
    info = mqtt_client.publish(topic, encode_packet(body), qos=1, retain=False)
    if info.rc != mqtt.MQTT_ERR_SUCCESS:
        raise RuntimeError(f"MQTT publish failed locally: {mqtt.error_string(info.rc)}")


# ============================================================================
# STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
#
# di.input1 is sent when it changes and re-sent every heartbeatTimeoutSeconds/2
# so the connection stays online. The token bucket enforces the copied
# sustainedBatchesPerSecond / burstCapacity. When no token is available only
# a "pending" flag is kept: the latest value wins, nothing queues.
# TsUnixMs = 0 asks the platform to stamp the capture time.
# ============================================================================

# A quarter token stays in reserve: network delay can bring two batches closer
# together than they were sent, and the platform discards what exceeds the limit.
BUCKET_CAPACITY = max(1.0, CONFIG["burst_capacity"] - 0.25)

bucket_tokens = BUCKET_CAPACITY
bucket_updated = time.monotonic()


def take_telemetry_token() -> bool:
    global bucket_tokens, bucket_updated
    now = time.monotonic()
    bucket_tokens = min(
        BUCKET_CAPACITY,
        bucket_tokens + (now - bucket_updated) * CONFIG["batches_per_second"],
    )
    bucket_updated = now
    if bucket_tokens >= 1.0:
        bucket_tokens -= 1.0
        return True
    return False


def publish_digital_input(value: int) -> None:
    frame = [INPUT_TAG_ADDRESS, float(value), None, 0, QUALITY_GOOD]
    publish_packet(TELEMETRY_TOPIC, [[frame], None, 1])
    print(f"Telemetry sent: {INPUT_TAG_ADDRESS}={value}")


# ============================================================================
# STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
#
# Order: decode → dedupe by Id (cached result re-sent, no actuation) →
# validate (schema, address, expiry, confirmation, value) → actuate →
# cache → publish result.
# ============================================================================


def parse_output_bit(value) -> int:
    if value is True or value is False:
        return int(value)
    if isinstance(value, (int, float)) and value in (0, 1):
        return int(value)
    raise ValueError(f"{OUTPUT_TAG_ADDRESS} accepts only 0 or 1")


def execute_command(command: list) -> list:
    command_id = command[0]
    if len(command) != 10:
        raise ValueError("Command must contain exactly 10 fields")
    _, address, value, _timestamp, expiry, _leased, _trace, requires_confirmation, confirmed, schema = command
    if schema != 2:
        raise ValueError(f"Unsupported command schema version {schema}")
    if address != OUTPUT_TAG_ADDRESS:
        raise ValueError(f"Unsupported command address: {address}")
    if not isinstance(expiry, int) or expiry <= int(time.time()):
        raise ValueError("Command expired")
    if requires_confirmation is True and confirmed is not True:
        raise ValueError("Command requires operator confirmation")

    output_value = parse_output_bit(value)
    write_digital_output(output_value)
    print(f"Command applied: {OUTPUT_TAG_ADDRESS}={output_value}")
    return [command_id, True, None, '{"appliedValue":%d}' % output_value, 1]


def handle_command(payload: bytes) -> None:
    command = decode_command(payload)
    if not command or not isinstance(command[0], str) or not command[0] or len(command[0]) > 128:
        raise ValueError("Command without a valid Id")
    command_id = command[0]

    cached = cached_results.get(command_id)
    if cached is not None:
        print(f"Command redelivery {command_id}: re-sending cached result")
        publish_packet(RESULTS_TOPIC, cached)
        return

    try:
        result = execute_command(command)
    except Exception as error:
        result = [command_id, False, str(error)[:256], None, 1]
        print(f"Command rejected: {error}")

    remember_result(command_id, result)
    publish_packet(RESULTS_TOPIC, result)


# ============================================================================
# STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
#
# CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop
# instead of hammering the broker. Other failures reconnect with backoff.
# The session is ready after the commands SUBACK grants QoS 1.
# ============================================================================

PERMANENT_CONNACK = {134, 135}  # paho reports 3.1.1 codes 4/5 as MQTT 5 values 134/135

exit_code = 0
unready_delay = 1.0  # grows while the broker accepts CONNECT but closes the link before SUBACK


def stop_permanently() -> None:
    global exit_code
    exit_code = 1  # tells a service manager that the client failed
    stop_requested.set()


def on_connect(client, _userdata, _flags, reason_code, _properties) -> None:
    global command_subscription_mid
    if reason_code.is_failure:
        print(f"MQTT CONNECT rejected: {reason_code}")
        if int(reason_code.value) in PERMANENT_CONNACK:
            print("Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection")
            stop_permanently()
            client.disconnect()
        return
    print(f"MQTTS connected as {CLIENT_ID}; subscribing to commands")
    # Without this, paho sends every unacknowledged packet of the old session at once, far
    # over the telemetry policy. The main loop sends the current value again, and the
    # platform delivers an unanswered command again (answered from the cache).
    client.drop_out_messages()
    _, command_subscription_mid = client.subscribe(COMMANDS_TOPIC, qos=1)


def on_subscribe(_client, _userdata, mid, reason_codes, _properties) -> None:
    global unready_delay
    if mid != command_subscription_mid:
        return
    if len(reason_codes) != 1 or reason_codes[0].is_failure or int(reason_codes[0].value) != 1:
        print("Command subscription refused (does the API key have the 'Read commands' scope?)")
        stop_permanently()
        return
    unready_delay = 1.0
    session_ready.set()
    print("Session ready: telemetry and commands enabled")


def on_disconnect(_client, _userdata, _flags, reason_code, _properties) -> None:
    global command_subscription_mid, unready_delay
    subscription_failed = command_subscription_mid is not None and not session_ready.is_set()
    command_subscription_mid = None
    session_ready.clear()
    print(f"MQTT disconnected: {reason_code}")
    # paho starts its backoff again at every accepted CONNECT, so this case needs its own delay.
    if subscription_failed and not stop_requested.is_set():
        stop_requested.wait(unready_delay + random.uniform(0, unready_delay / 2))
        unready_delay = min(unready_delay * 2, 60.0)


def on_message(_client, _userdata, message) -> None:
    if message.topic != COMMANDS_TOPIC:
        return
    try:
        handle_command(message.payload)
    except Exception as error:  # never let a malformed packet stop the network thread
        print(f"Command packet dropped: {error}")


mqtt_client.on_connect = on_connect
mqtt_client.on_subscribe = on_subscribe
mqtt_client.on_disconnect = on_disconnect
mqtt_client.on_message = on_message


def connect_with_backoff() -> None:
    delay = 1.0
    while not stop_requested.is_set():
        try:
            mqtt_client.connect(CONFIG["host"], CONFIG["port"], keepalive=60)
            return
        except (OSError, ssl.SSLError) as error:
            print(f"Connect failed: {error}; retrying in {delay:.0f} s")
            stop_requested.wait(delay + random.uniform(0, delay / 2))
            delay = min(delay * 2, 60.0)


for stop_signal in (signal.SIGINT, signal.SIGTERM):
    signal.signal(stop_signal, lambda *_: stop_requested.set())

connect_with_backoff()
mqtt_client.loop_start()  # paho now owns reconnects (1 s .. 60 s backoff + jitter)

try:
    last_sent_value = None
    next_heartbeat = 0.0
    pending = False
    while not stop_requested.is_set():
        if not session_ready.wait(timeout=0.5):  # shorter than the reconnect delay, so no new session is missed
            last_sent_value = None  # re-send after every new session
            continue

        value = read_digital_input()
        now = time.monotonic()
        if value != last_sent_value or now >= next_heartbeat:
            pending = True
        if pending and take_telemetry_token():
            try:
                publish_digital_input(value)
                last_sent_value, pending = value, False
                next_heartbeat = now + HEARTBEAT_INTERVAL_SECONDS
            except RuntimeError as error:  # the connection just dropped: the value stays pending
                print(f"Telemetry publish failed: {error}")

        time.sleep(0.05)  # 20 Hz input sampling; telemetry is still policy-limited
finally:
    mqtt_client.disconnect()
    mqtt_client.loop_stop()
    gpio_request.release()

sys.exit(exit_code)
