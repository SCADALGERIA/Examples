"""
SCADALGERIA Direct Firmware example — ESP32 / MicroPython

This single file demonstrates the complete device-side lifecycle of the current
SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack packet v2):

    1. Load the firmware configuration file (schema v4); it already contains the API key.
    2. Wait for Wi-Fi and an NTP-synchronized UTC clock.
    3. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the
       copied CA and the broker hostname.
    4. Authenticate with the CONNECT password (the API key from the file).
    5. Subscribe to the exact commands topic at QoS 1.
    6. Publish the digital input on change and as a heartbeat, within the
       copied telemetry policy.
    7. Receive a digital-output command, deduplicate and validate it, apply
       it, and publish the command result.
    8. Reconnect with exponential backoff and jitter.

Hardware used by the snippet:

    GPIO4  -> active-low digital input -> SCADALGERIA tag "di.input1"
    GPIO18 -> digital output          <- SCADALGERIA tag "do.output1"

This is a protocol + GPIO reference, not a complete firmware. The
surrounding firmware owns Wi-Fi provisioning (boot.py), watchdog, OTA, secure
storage of the configuration file and production diagnostics.
"""


# ============================================================================
# STEP 1 OF 9 — IMPORTS AND TARGET NOTES
#
#   MicroPython 1.29.0 for ESP32 (generic ESP32 firmware). Everything used here
#   is frozen into that firmware image; nothing has to be installed with mip:
#
#   umqtt.simple -> MQTT 3.1.1 client (micropython-lib, frozen)
#   ssl          -> TLS through mbedTLS (micropython-lib wrapper, frozen)
#   ntptime      -> SNTP clock synchronization (micropython-lib, frozen)
#   machine.Pin  -> GPIO
#
# MessagePack is encoded/decoded by a small in-file codec (STEP 6) that only
# knows the fixed SCADALGERIA shapes: no third-party package, preallocated
# buffers, no per-message container growth.
# ============================================================================

import gc
import json
import os
import struct
import time
from binascii import hexlify

import network
import ntptime
import ssl
from machine import Pin
from umqtt.simple import MQTTClient, MQTTException


# ============================================================================
# STEP 2 OF 9 — FIRMWARE CONFIGURATION FILE (schema v4)
#
#   Connections → your connection → Copy firmware configuration → Download JSON
#   saves "scadalgeria-firmware.json". Upload it unchanged to the board
#   filesystem root (mpremote cp scadalgeria-firmware.json :).
#
#       mqtt.host / mqtt.port / mqtt.caCertificatePem
#       mqtt.username / mqtt.password (the API key)
#       mqtt.topics.telemetry / commands / commandResults
#       telemetryPolicy.sustainedBatchesPerSecond / burstCapacity /
#                       maxOrdinaryFramesPerBatch / heartbeatTimeoutSeconds
#       tags[] = { address, dataType, direction [, sourceAddress] }
#
# The file contains the API key, so keep it private: never commit, log or share it.
#
# The JSON holds the CA PEM (about 6 KB). It is parsed once at boot,
# only the needed fields are kept, and the document is released afterwards.
# ============================================================================

CONFIG_FILE = "/scadalgeria-firmware.json"
CONFIG_SCHEMA = "scadalgeria.direct-firmware.provisioning"
CONFIG_SCHEMA_VERSION = 4

INPUT_TAG_ADDRESS = "di.input1"
OUTPUT_TAG_ADDRESS = "do.output1"


def require_text(mapping, key):
    value = mapping.get(key)
    if not isinstance(value, str) or not value:
        raise RuntimeError("Copied configuration field '%s' is missing or empty; download the configuration again" % key)
    return value


# SCADALGERIA API keys are 1 to 512 characters with no line breaks.
PASSWORD_MAX_CHARACTERS = 512


def require_password(mapping):
    value = mapping.get("password")
    if (not isinstance(value, str) or not 1 <= len(value) <= PASSWORD_MAX_CHARACTERS
            or "\r" in value or "\n" in value or "\0" in value):
        raise RuntimeError("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again")
    return value


def require_positive_int(mapping, key):
    value = mapping.get(key)
    # MicroPython: isinstance(True, int) is False, so bools are rejected too.
    if not isinstance(value, int) or value is True or value is False or value <= 0:
        raise RuntimeError("Copied configuration field '%s' must be a positive integer" % key)
    return value


def require_tag(tags, address, direction):
    matches = 0
    valid = False
    for tag in tags:
        if isinstance(tag, dict) and tag.get("address") == address:
            matches += 1
            valid = tag.get("dataType") == "Boolean" and tag.get("direction") == direction
    if matches != 1 or not valid:
        raise RuntimeError("Configuration must contain exactly one Boolean/%s tag '%s'" % (direction, address))


def load_configuration():
    with open(CONFIG_FILE, "r") as config_file:
        document = json.load(config_file)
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
    require_positive_int(policy, "maxOrdinaryFramesPerBatch")  # this example sends 1 frame

    # Only what the session needs survives; bytes are what umqtt writes.
    return {
        "host": require_text(broker, "host"),
        "port": port,
        "ca_pem": ca_pem.encode(),
        "username": require_text(broker, "username").encode(),
        "password": require_password(broker).encode(),  # the API key; never printed
        "telemetry_topic": require_text(topics, "telemetry").encode(),
        "commands_topic": require_text(topics, "commands").encode(),
        "results_topic": require_text(topics, "commandResults").encode(),
        "batches_per_second": require_positive_int(policy, "sustainedBatchesPerSecond"),
        "burst_capacity": require_positive_int(policy, "burstCapacity"),
        "heartbeat_seconds": require_positive_int(policy, "heartbeatTimeoutSeconds"),
    }


CONFIG = load_configuration()

# One random ClientId per boot (hardware RNG); reused for every reconnect.
CLIENT_ID = b"scada-" + hexlify(os.urandom(8))

MQTT_HOST = CONFIG["host"]
MQTT_PORT = CONFIG["port"]
TELEMETRY_TOPIC = CONFIG["telemetry_topic"]
COMMANDS_TOPIC = CONFIG["commands_topic"]
RESULTS_TOPIC = CONFIG["results_topic"]
# heartbeatTimeoutSeconds / 2, at most one day: ticks_add() only reaches about 6 days.
HEARTBEAT_INTERVAL_MS = min(CONFIG["heartbeat_seconds"] * 500, 24 * 3600 * 1000)
gc.collect()


# ============================================================================
# STEP 3 OF 9 — LOCAL DIGITAL I/O
#
#   GPIO4  -> input with internal pull-up, switch to GND (active low)
#   GPIO18 -> set-state digital output controlled by "do.output1"
#
# Use proper isolation/driver electronics for real field equipment.
# ============================================================================

INPUT_GPIO = 4
OUTPUT_GPIO = 18

digital_input = Pin(INPUT_GPIO, Pin.IN, Pin.PULL_UP)
digital_output = Pin(OUTPUT_GPIO, Pin.OUT, value=0)


def read_digital_input():
    """Return 1 when the active-low input is asserted, otherwise 0."""
    return 1 if digital_input.value() == 0 else 0


def write_digital_output(value):
    """Apply one already-validated 0/1 command to GPIO18."""
    digital_output.value(1 if value == 1 else 0)


# ============================================================================
# STEP 4 OF 9 — SEQUENCE + COMMAND-RESULT CACHE (O(1), bounded)
#
# Sequence must keep increasing for the life of the device: the platform
# discards a Sequence it has already seen. With the
# NTP-synchronized clock this needs no flash writes:
#
#     seq = max(lastSeq + 1, currentUnixMs)
#
# ESP32 MicroPython counts time from 2000-01-01 (time.gmtime(0)[0] == 2000);
# the offset below turns it into Unix milliseconds. Ports with a 1970 epoch
# get offset 0.
#
# The command-result cache answers QoS-1 redelivery without actuating twice:
# a fixed ring of 64 slots allocated at boot + a dict index (Id -> slot).
# Lookup, insert and oldest-first eviction are O(1); the ring never grows.
# It lives in RAM: fine for this idempotent set-state output. A
# non-idempotent actuator needs a durable command journal.
# ============================================================================

UNIX_EPOCH_OFFSET_MS = 946684800000 if time.gmtime(0)[0] == 2000 else 0
MAX_CACHED_RESULTS = 64
MAX_COMMAND_ID_BYTES = 128
MAX_ERROR_CHARS = 256

last_sequence = 0

cache_ids = [None] * MAX_CACHED_RESULTS      # command Id (UTF-8 bytes) per slot
cache_errors = [None] * MAX_CACHED_RESULTS   # ErrorMessage bytes, None on success
cache_applied = bytearray(MAX_CACHED_RESULTS)  # applied 0/1 on success
cache_index = {}                             # Id bytes -> slot
cache_next_slot = 0


def current_unix_milliseconds():
    return time.time_ns() // 1000000 + UNIX_EPOCH_OFFSET_MS


def next_sequence():
    global last_sequence
    now_ms = current_unix_milliseconds()
    last_sequence = last_sequence + 1 if last_sequence >= now_ms else now_ms
    return last_sequence


def remember_result(command_id, error_message, applied_value):
    global cache_next_slot
    slot = cache_next_slot
    evicted = cache_ids[slot]
    if evicted is not None:
        del cache_index[evicted]
    cache_ids[slot] = command_id
    cache_errors[slot] = error_message
    cache_applied[slot] = applied_value
    cache_index[command_id] = slot
    cache_next_slot = (slot + 1) % MAX_CACHED_RESULTS
    return slot


# ============================================================================
# STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
#
#   MQTT 3.1.1, CleanSession=true, keep-alive 60 s (umqtt.simple)
#   TLS through mbedTLS 3.x (no TLS 1.0/1.1 in it -> TLS 1.2 minimum)
#   trust anchor = copied CA PEM, loaded from memory (no file is written);
#   mbedTLS on MicroPython accepts PEM directly in cadata
#   CERT_REQUIRED + server_hostname (umqtt passes the host) -> chain AND
#   hostname are verified. The micropython-lib ssl.SSLContext defaults to
#   CERT_NONE, so CERT_REQUIRED is set explicitly.
#   username = mqtt.username, password = mqtt.password (the API key)
#
# There is no plaintext fallback and no "insecure" switch.
# ============================================================================

KEEPALIVE_SECONDS = 60
PING_INTERVAL_MS = KEEPALIVE_SECONDS * 500
CONNECT_TIMEOUT_SECONDS = 20
NTP_VALID_AFTER_YEAR = 2025
CLOCK_SYNC_SECONDS = 6 * 3600  # the crystal drifts; the platform accepts at most 60 s of error
CLOCK_RETRY_SECONDS = 300      # after a failed NTP request

next_clock_sync = 0

tls_context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
tls_context.verify_mode = ssl.CERT_REQUIRED
tls_context.load_verify_locations(cadata=CONFIG["ca_pem"])
del CONFIG["ca_pem"]  # mbedTLS keeps its own parsed copy
gc.collect()

mqtt_client = MQTTClient(
    CLIENT_ID,
    MQTT_HOST,
    port=MQTT_PORT,
    user=CONFIG["username"],
    password=CONFIG["password"],
    keepalive=KEEPALIVE_SECONDS,
    ssl=tls_context,
)


def sync_clock():
    """Set the clock from NTP. A failure is only printed: a healthy session goes on."""
    global next_clock_sync
    interval = CLOCK_SYNC_SECONDS
    try:
        ntptime.settime()
    except Exception as error:
        print("NTP sync failed:", error)
        interval = CLOCK_RETRY_SECONDS
    next_clock_sync = time.time() + interval


def wait_for_network_and_clock():
    """TLS validation, sequence numbers and command expiry need UTC time."""
    wlan = network.WLAN(network.STA_IF)
    while not wlan.isconnected():
        print("Waiting for Wi-Fi (connect it in boot.py)...")
        time.sleep(1)
    while True:
        sync_clock()
        if time.gmtime()[0] >= NTP_VALID_AFTER_YEAR:
            return
        time.sleep(2)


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
# Body is a nested native MessagePack value, never a byte string.
#
# Encoding: the telemetry packet has a fixed layout, so it is one bytearray
# built at boot; each send patches Sequence, Timestamp and the float64 value
# in place (struct.pack_into) — no allocation besides the 64-bit integers.
# Results are written into one preallocated bytearray with a cursor.
#
# Decoding: a cursor over the received bytes understands every MessagePack
# type. Scalars become Python values; arrays become lists (only the packet and
# the command body are expected); maps, bin and ext values — such as the
# Timestamp extension (type -1: fixext4 / fixext8 / ext8 length 12) — are
# skipped and returned as the UNSUPPORTED marker.
# ============================================================================

PACKET_VERSION = 2
MAX_PACKET_BYTES = 1048576
MAX_NESTING = 8
QUALITY_GOOD = 192

UNSUPPORTED = object()  # skipped map / bin / ext value


def _fixstr(text):
    data = text.encode()
    return bytes((0xA0 | len(data),)) + data


# [2, seq, ts, [[["di.input1", value, nil, 0, 192]], nil, 1]]
TELEMETRY_SEQUENCE_OFFSET = 3       # after 0x94 0x02 0xcf
TELEMETRY_TIMESTAMP_OFFSET = 12     # after ... 0xcf
_telemetry_head = b"\x94\x02\xcf" + bytes(8) + b"\xcf" + bytes(8) + b"\x93\x91\x95" + _fixstr(INPUT_TAG_ADDRESS) + b"\xcb"
TELEMETRY_VALUE_OFFSET = len(_telemetry_head)
TELEMETRY_PACKET = bytearray(_telemetry_head + bytes(8) + b"\xc0\x00\xcc" + bytes((QUALITY_GOOD,)) + b"\xc0\x01")
del _telemetry_head

APPLIED_DATA = (b'{"appliedValue":0}', b'{"appliedValue":1}')
RESULT_BUFFER = bytearray(32 + 3 + MAX_COMMAND_ID_BYTES + 3 + 4 * MAX_ERROR_CHARS + 32)
RESULT_VIEW = memoryview(RESULT_BUFFER)


def encode_telemetry(value):
    """Patch the fixed telemetry packet in place; value is 0 or 1."""
    struct.pack_into(">Q", TELEMETRY_PACKET, TELEMETRY_SEQUENCE_OFFSET, next_sequence())
    struct.pack_into(">Q", TELEMETRY_PACKET, TELEMETRY_TIMESTAMP_OFFSET, current_unix_milliseconds())
    # float64 big-endian: 1.0 = 3F F0 00.., 0.0 = 00 00 00..
    TELEMETRY_PACKET[TELEMETRY_VALUE_OFFSET] = 0x3F if value else 0
    TELEMETRY_PACKET[TELEMETRY_VALUE_OFFSET + 1] = 0xF0 if value else 0
    return TELEMETRY_PACKET


def _put_str(position, data):
    length = len(data)
    if length < 32:
        RESULT_BUFFER[position] = 0xA0 | length
        position += 1
    elif length < 256:
        RESULT_BUFFER[position] = 0xD9
        RESULT_BUFFER[position + 1] = length
        position += 2
    else:
        RESULT_BUFFER[position] = 0xDA
        struct.pack_into(">H", RESULT_BUFFER, position + 1, length)
        position += 3
    RESULT_BUFFER[position:position + length] = data
    return position + length


def encode_result(slot):
    """Encode the cached result of one cache slot with a NEW sequence; returns a view."""
    RESULT_BUFFER[0:3] = b"\x94\x02\xcf"                  # [2, uint64 Sequence,
    struct.pack_into(">Q", RESULT_BUFFER, 3, next_sequence())
    RESULT_BUFFER[11] = 0xCF                               #  uint64 Timestamp,
    struct.pack_into(">Q", RESULT_BUFFER, 12, current_unix_milliseconds())
    RESULT_BUFFER[20] = 0x95                               #  [5-field result]]
    position = _put_str(21, cache_ids[slot])
    error_message = cache_errors[slot]
    if error_message is None:
        RESULT_BUFFER[position] = 0xC3                     # Success = true
        RESULT_BUFFER[position + 1] = 0xC0                 # ErrorMessage = nil
        position = _put_str(position + 2, APPLIED_DATA[cache_applied[slot]])
    else:
        RESULT_BUFFER[position] = 0xC2                     # Success = false
        position = _put_str(position + 1, error_message)
        RESULT_BUFFER[position] = 0xC0                     # Data = nil
        position += 1
    RESULT_BUFFER[position] = 0x01                         # SchemaVersion = 1
    return RESULT_VIEW[:position + 1]


_cursor = 0


def _take(data, count):
    global _cursor
    start = _cursor
    end = start + count
    if end > len(data):
        raise ValueError("truncated MessagePack")
    _cursor = end
    return start


def _unpack(data, fmt, count):
    return struct.unpack_from(fmt, data, _take(data, count))[0]


def _read_str(data, count):
    start = _take(data, count)
    return str(data[start:start + count], "utf-8")


def _read_array(data, count, depth):
    items = []
    for _ in range(count):
        items.append(_read_value(data, depth + 1))
    return items


def _skip_values(data, count, depth):
    for _ in range(count):
        _read_value(data, depth + 1)
    return UNSUPPORTED


def _read_value(data, depth):
    if depth > MAX_NESTING:
        raise ValueError("MessagePack nesting too deep")
    head = data[_take(data, 1)]
    if head <= 0x7F:
        return head
    if head >= 0xE0:
        return head - 0x100
    if 0xA0 <= head <= 0xBF:
        return _read_str(data, head & 0x1F)
    if 0x90 <= head <= 0x9F:
        return _read_array(data, head & 0x0F, depth)
    if 0x80 <= head <= 0x8F:
        return _skip_values(data, 2 * (head & 0x0F), depth)
    if head == 0xC0:
        return None
    if head == 0xC2:
        return False
    if head == 0xC3:
        return True
    if head == 0xCC:
        return _unpack(data, ">B", 1)
    if head == 0xCD:
        return _unpack(data, ">H", 2)
    if head == 0xCE:
        return _unpack(data, ">I", 4)
    if head == 0xCF:
        return _unpack(data, ">Q", 8)
    if head == 0xD0:
        return _unpack(data, ">b", 1)
    if head == 0xD1:
        return _unpack(data, ">h", 2)
    if head == 0xD2:
        return _unpack(data, ">i", 4)
    if head == 0xD3:
        return _unpack(data, ">q", 8)
    if head == 0xCA:
        return _unpack(data, ">f", 4)
    if head == 0xCB:
        return _unpack(data, ">d", 8)
    if head == 0xD9:
        return _read_str(data, _unpack(data, ">B", 1))
    if head == 0xDA:
        return _read_str(data, _unpack(data, ">H", 2))
    if head == 0xDB:
        return _read_str(data, _unpack(data, ">I", 4))
    if head == 0xDC:
        return _read_array(data, _unpack(data, ">H", 2), depth)
    if head == 0xDD:
        return _read_array(data, _unpack(data, ">I", 4), depth)
    if head == 0xDE:
        return _skip_values(data, 2 * _unpack(data, ">H", 2), depth)
    if head == 0xDF:
        return _skip_values(data, 2 * _unpack(data, ">I", 4), depth)
    if 0xD4 <= head <= 0xD8:                  # fixext 1/2/4/8/16: type + data
        _take(data, 1 + (1 << (head - 0xD4)))
        return UNSUPPORTED
    if head in (0xC4, 0xC7):                  # bin8 / ext8
        size = _unpack(data, ">B", 1)
    elif head in (0xC5, 0xC8):                # bin16 / ext16
        size = _unpack(data, ">H", 2)
    elif head in (0xC6, 0xC9):                # bin32 / ext32
        size = _unpack(data, ">I", 4)
    else:
        raise ValueError("invalid MessagePack byte 0xc1")
    _take(data, size + (1 if head >= 0xC7 else 0))  # ext also has a type byte
    return UNSUPPORTED


def is_integer(value):
    return isinstance(value, int) and value is not True and value is not False


def decode_command(payload):
    global _cursor
    if not payload or len(payload) > MAX_PACKET_BYTES:
        raise ValueError("Command packet is empty or too large")
    _cursor = 0
    packet = _read_value(payload, 0)
    if _cursor != len(payload):
        raise ValueError("trailing bytes after the packet")
    if (
        not isinstance(packet, list)
        or len(packet) != 4
        or not is_integer(packet[0]) or packet[0] != PACKET_VERSION
        or not is_integer(packet[1]) or packet[1] <= 0
        or not is_integer(packet[2]) or packet[2] <= 0
        or not isinstance(packet[3], list)
    ):
        raise ValueError("Unsupported command packet")
    return packet[3]


# ============================================================================
# STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
#
# di.input1 is sent when it changes and re-sent every heartbeatTimeoutSeconds/2
# so the connection stays online. The token bucket enforces the copied
# sustainedBatchesPerSecond / burstCapacity using integer milli-tokens (no
# float allocation). When no token is available only a "pending" flag is
# kept: the latest value wins, nothing queues.
# TsUnixMs = 0 asks the platform to stamp the capture time.
# ============================================================================

# A quarter token stays in reserve: network delay can bring two batches closer
# together than they were sent, and the platform discards what exceeds the limit.
BUCKET_CAPACITY_MILLI = max(1000, CONFIG["burst_capacity"] * 1000 - 250)
BUCKET_REFILL_MILLI_PER_MS = CONFIG["batches_per_second"]  # tokens/s == milli-tokens/ms

bucket_milli_tokens = BUCKET_CAPACITY_MILLI
bucket_updated_ms = time.ticks_ms()


def take_telemetry_token():
    global bucket_milli_tokens, bucket_updated_ms
    now = time.ticks_ms()
    elapsed = max(0, time.ticks_diff(now, bucket_updated_ms))  # negative after about 6 days without a call
    bucket_updated_ms = now
    bucket_milli_tokens = min(BUCKET_CAPACITY_MILLI, bucket_milli_tokens + elapsed * BUCKET_REFILL_MILLI_PER_MS)
    if bucket_milli_tokens >= 1000:
        bucket_milli_tokens -= 1000
        return True
    return False


def prepare_packet_id():
    # umqtt.simple counts its 16-bit packet id without wrapping. After 65535 it waits for an
    # acknowledgement that never matches, and no later session works until a reboot.
    if mqtt_client.pid >= 65535:
        mqtt_client.pid = 0


def publish_digital_input(value):
    prepare_packet_id()
    mqtt_client.publish(TELEMETRY_TOPIC, encode_telemetry(value), retain=False, qos=1)
    print("Telemetry sent: %s=%d" % (INPUT_TAG_ADDRESS, value))


# ============================================================================
# STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
#
# Order: decode → dedupe by Id (cached result re-sent with a new sequence, no
# actuation) → validate (field count, schema, address, expiry, confirmation,
# value) → actuate → cache → publish result.
#
# umqtt.simple calls the message callback while it waits for a PUBACK, so
# publishing from inside the callback would steal that PUBACK. The callback
# therefore only parks the payload in a fixed 4-slot inbox; the main loop
# handles it. A full inbox drops the command (it then expires on the platform).
# ============================================================================

INBOX_SLOTS = 4
inbox = [None] * INBOX_SLOTS
inbox_head = 0
inbox_count = 0


def parse_output_bit(value):
    if value is True or value is False:
        return 1 if value else 0
    if isinstance(value, (int, float)) and value in (0, 1):
        return int(value)
    raise ValueError("%s accepts only 0 or 1" % OUTPUT_TAG_ADDRESS)


def execute_command(command):
    """Validate and apply; returns the applied 0/1 or raises ValueError."""
    if len(command) != 10:
        raise ValueError("Command must contain exactly 10 fields")
    address = command[1]
    expiry = command[4]
    requires_confirmation = command[7]
    schema = command[9]
    if schema != 2:
        raise ValueError("Unsupported command schema version %s" % schema)
    if address != OUTPUT_TAG_ADDRESS:
        raise ValueError("Unsupported command address: %s" % address)
    if not is_integer(expiry) or expiry <= current_unix_milliseconds() // 1000:
        raise ValueError("Command expired")
    if requires_confirmation is True and command[8] is not True:
        raise ValueError("Command requires operator confirmation")

    output_value = parse_output_bit(command[2])
    write_digital_output(output_value)
    print("Command applied: %s=%d" % (OUTPUT_TAG_ADDRESS, output_value))
    return output_value


def handle_command(payload):
    try:
        command = decode_command(payload)
        command_id = command[0] if command else None
        if not isinstance(command_id, str) or not command_id:
            raise ValueError("Command without a valid Id")
        command_id = command_id.encode()
        if len(command_id) > MAX_COMMAND_ID_BYTES:
            raise ValueError("Command without a valid Id")
    except Exception as error:  # malformed: no Id to answer to
        print("Command packet dropped:", error)
        return

    slot = cache_index.get(command_id)
    if slot is not None:
        print("Command redelivery: re-sending cached result")
    else:
        try:
            slot = remember_result(command_id, None, execute_command(command))
        except Exception as error:
            message = str(error)[:MAX_ERROR_CHARS] or "Command rejected"
            print("Command rejected:", message)
            slot = remember_result(command_id, message.encode(), 0)

    # OSError from publish propagates: the main loop reconnects.
    prepare_packet_id()
    mqtt_client.publish(RESULTS_TOPIC, encode_result(slot), retain=False, qos=1)


def on_mqtt_message(topic, payload):
    global inbox_count
    if topic != COMMANDS_TOPIC:
        return
    if inbox_count == INBOX_SLOTS:
        print("Command inbox full; command dropped")
        return
    inbox[(inbox_head + inbox_count) % INBOX_SLOTS] = payload
    inbox_count += 1


def process_inbox():
    global inbox_head, inbox_count
    while inbox_count:
        payload = inbox[inbox_head]
        inbox[inbox_head] = None
        inbox_head = (inbox_head + 1) % INBOX_SLOTS
        inbox_count -= 1
        handle_command(payload)


mqtt_client.set_callback(on_mqtt_message)


# ============================================================================
# STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
#
# umqtt.simple raises MQTTException(code) for a refused CONNACK and
# MQTTException(0x80) for a refused SUBACK. CONNACK 4 (bad credentials), 5
# (not authorized) and SUBACK 0x80 (no 'Read commands' scope) are permanent: stop
# instead of hammering the broker. Everything else (CONNACK 3, socket and TLS
# errors) reconnects with exponential backoff 1 s .. 60 s plus jitter.
# The session is ready after the commands SUBACK.
# ============================================================================

PERMANENT_CONNACK = (4, 5)
MAX_BACKOFF_SECONDS = 60


class PermanentFailure(Exception):
    pass


def open_session():
    try:
        mqtt_client.connect(clean_session=True, timeout=CONNECT_TIMEOUT_SECONDS)
    except MQTTException as error:
        code = error.args[0] if error.args else -1
        if code in PERMANENT_CONNACK:
            raise PermanentFailure("MQTT CONNECT rejected (%d): check the API key in the configuration file (download it again if it was replaced), its scopes and its connection" % code)
        raise OSError("MQTT CONNECT rejected (%s)" % code)
    print("MQTTS connected as", CLIENT_ID.decode(), "; subscribing to commands")
    prepare_packet_id()
    try:
        mqtt_client.subscribe(COMMANDS_TOPIC, qos=1)
    except MQTTException:
        raise PermanentFailure("Command subscription refused (does the API key have the 'Read commands' scope?)")
    print("Session ready: telemetry and commands enabled")


def serve_session():
    last_sent_value = -1  # re-send after every new session
    pending = False
    next_heartbeat_ms = time.ticks_ms()
    last_packet_ms = time.ticks_ms()
    while True:
        mqtt_client.check_msg()  # returns at once when nothing is waiting
        process_inbox()
        if time.time() >= next_clock_sync:
            sync_clock()

        value = read_digital_input()
        now = time.ticks_ms()
        if value != last_sent_value or time.ticks_diff(now, next_heartbeat_ms) >= 0:
            pending = True
        if pending and take_telemetry_token():
            publish_digital_input(value)
            last_sent_value = value
            pending = False
            next_heartbeat_ms = time.ticks_add(now, HEARTBEAT_INTERVAL_MS)
            last_packet_ms = now
        elif time.ticks_diff(now, last_packet_ms) >= PING_INTERVAL_MS:
            mqtt_client.ping()  # keep-alive when the heartbeat is slower
            last_packet_ms = now

        time.sleep_ms(20)  # 50 Hz input sampling; telemetry stays policy-limited


def close_socket():
    try:
        if mqtt_client.sock:
            mqtt_client.sock.close()
    except Exception:
        pass
    mqtt_client.sock = None


def main():
    wait_for_network_and_clock()
    backoff_seconds = 1
    while True:
        try:
            open_session()
            backoff_seconds = 1
            serve_session()
        except PermanentFailure as error:
            print(error)
            close_socket()
            return
        except Exception as error:  # OSError, TLS errors, umqtt asserts
            print("MQTT session lost:", error)
        close_socket()
        jitter_ms = (os.urandom(1)[0] * backoff_seconds * 500) >> 8  # 0 .. backoff/2
        print("Reconnecting in", backoff_seconds, "s")
        time.sleep_ms(backoff_seconds * 1000 + jitter_ms)
        backoff_seconds = min(backoff_seconds * 2, MAX_BACKOFF_SECONDS)


main()
