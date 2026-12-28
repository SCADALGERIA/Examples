# C++ · ESP32 / Arduino Direct Firmware

🎯 **Target:** ESP32 · Arduino-ESP32 3.3.12 · C++17
📄 **Companion source:** [`main.cpp`](main.cpp)

Protocol rules and what SCADALGERIA does with each message: [Examples README](../../README.md#the-protocol-in-one-page).

> ℹ️ This is a single-file protocol + GPIO reference. Wi-Fi provisioning, OTA, watchdogs and secure storage of the configuration file belong to the surrounding sketch/firmware.

## 🚦 What the snippet demonstrates

```text
GPIO4 switch ──► di.input1 ──► telemetry (on change + heartbeat) ──► SCADALGERIA
GPIO18 output ◄── do.output1 ◄── command ◄───────────────────────── SCADALGERIA
                       │
                       └──► command result ─────────────────────────► SCADALGERIA
```

Transport: MQTT **3.1.1** over **TLS 1.2+** (MQTTS) with `WiFiClientSecure`, trusting only the CA copied from SCADALGERIA, with hostname verification. Payloads: MessagePack **packet v2** `[2, Sequence, TransmitTimestampUnixMs, Body]`.

## ▶️ Build and flash it

### Prepare SCADALGERIA

You need a workspace with an active subscription: a free Draft workspace cannot connect devices yet.

1. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/connections-dark.svg"><img src="../../docs/icons/connections-light.svg" width="20" height="20" align="absmiddle" alt="Connections"></picture> **Studio → Connections →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Add connection**: create the connection for this device, or use the one your workspace already has.
2. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/tag-dark.svg"><img src="../../docs/icons/tag-light.svg" width="20" height="20" align="absmiddle" alt="Tag"></picture> **Studio → Explorer →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **New tag**: create `di.input1` (Boolean, Input) and `do.output1` (Boolean, Output), both on this connection.
3. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/api-keys-dark.svg"><img src="../../docs/icons/api-keys-light.svg" width="20" height="20" align="absmiddle" alt="API keys"></picture> **Access → API keys →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Create API key**: choose the connection and turn on **Send telemetry**, **Read commands** and **Acknowledge commands**.
4. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/copy-firmware-dark.svg"><img src="../../docs/icons/copy-firmware-light.svg" width="20" height="20" align="absmiddle" alt="Copy firmware configuration"></picture> **Studio → Connections →** select the connection **→ Copy firmware configuration →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/download-dark.svg"><img src="../../docs/icons/download-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Download JSON**. The file `scadalgeria-firmware.json` already contains the API key.

> [!WARNING]
> `scadalgeria-firmware.json` contains the device's API key: anyone who has the file can connect as this device. Keep it private. Never commit it, share it or copy it to a public place. If it leaks, delete the API key in SCADALGERIA, create a new one and download the configuration again.

### Build and flash

1. Save the downloaded file as `data/scadalgeria-firmware.json` inside the sketch folder.
2. Install, with the exact versions below: board package **esp32 by Espressif 3.3.12**, libraries **ArduinoMqttClient 0.1.8** and **ArduinoJson 7.4.3**:

```bash
arduino-cli core install esp32:esp32@3.3.12 --additional-urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli lib install "ArduinoMqttClient@0.1.8" "ArduinoJson@7.4.3"
```

3. Create a sketch folder and put the source next to an (almost) empty `.ino` — the Arduino builder compiles every `.cpp` in the folder, and `setup()`/`loop()` live in `main.cpp`:

```text
ScadalgeriaDevice/
├── ScadalgeriaDevice.ino      // may contain only a comment
├── main.cpp                   // this example
└── data/
    └── scadalgeria-firmware.json
```

4. Upload `data/` to the **LittleFS** partition (Arduino IDE 2: the community LittleFS upload plugin; PlatformIO: `pio run -t uploadfs` with `board_build.filesystem = littlefs`). Use a partition scheme that has a file-system partition (the default ESP32 scheme does). The file is then readable at **`/scadalgeria-firmware.json`**. Plain LittleFS is for bench tests; for production units see [Production remarks](#️-production-remarks).
5. Bring Wi-Fi up before the client starts. For a bench test add `WiFi.begin("<ssid>", "<password>");` as the first line of `setup()` (the snippet waits for `WL_CONNECTED`, then for SNTP).
6. Upload `main.cpp`, open the serial monitor at 115200 baud and look for `Session ready: telemetry and commands enabled`.

The copied JSON looks like this (`sourceAddress` only appears when set). It carries the broker CA as PEM (about 6 KB, three certificates): ArduinoJson parses the document once at startup on the heap (freed right after), and the CA is kept in one heap copy of its exact size that `WiFiClientSecure` keeps pointing to:

```json
{
  "schema": "scadalgeria.direct-firmware.provisioning",
  "schemaVersion": 4,
  "mqtt": {
    "host": "mqtt.scadalgeria.com",
    "port": 8883,
    "caCertificatePem": "-----BEGIN CERTIFICATE-----\n...\n-----END CERTIFICATE-----\n",
    "username": "<copied>",
    "password": "<API key>",
    "topics": {
      "telemetry": "<copied>",
      "commands": "<copied>",
      "commandResults": "<copied>"
    }
  },
  "telemetryPolicy": {
    "sustainedBatchesPerSecond": 1,
    "burstCapacity": 3,
    "maxOrdinaryFramesPerBatch": 50,
    "heartbeatTimeoutSeconds": 60
  },
  "tags": [
    { "address": "di.input1", "dataType": "Boolean", "direction": "Input" },
    { "address": "do.output1", "dataType": "Boolean", "direction": "Output" }
  ]
}
```

## ✅ Expected output

```text
Connecting to mqtts://mqtt.scadalgeria.com:8883 as <ClientId>
Session ready: telemetry and commands enabled
Telemetry sent: di.input1=0
Command applied: do.output1=1
Command rejected: Command expired
```

- `Telemetry sent` appears when the input changes and at every heartbeat; `di.input1` follows the switch in SCADALGERIA.
- Writing `do.output1` in SCADALGERIA switches the output and logs `Command applied`; SCADALGERIA shows **Equipment reported success**.
- A command the device refuses logs `Command rejected: <reason>`; SCADALGERIA shows **Command failed**.

## 🩺 Troubleshooting

| What you see | What to check |
|---|---|
| `CONNECT rejected` (return code 4 or 5) and the client stops | The API key in the file was deleted, revoked or replaced, or belongs to another connection, the connection is disabled, or the workspace has no active subscription. Fix it in SCADALGERIA, download the configuration again and restart. |
| `Command subscription refused`, or the connection drops again and again right after connecting | The API key needs the **Send telemetry**, **Read commands** and **Acknowledge commands** scopes. |
| TLS or certificate errors, connection attempts that keep failing | The device clock is synchronized, `scadalgeria-firmware.json` is the unmodified download for this connection, and outbound TCP 8883 to `mqtt.scadalgeria.com` is allowed. |
| `Reconnecting in …` / `Retrying in …` | Normal after a network drop or while the server is busy: the client retries by itself, waiting up to 60 s plus a short random delay. |
| `Command rejected: Command expired` | The command arrived after its expiry: check the device clock and the connection quality. |
| `Command rejected: Command requires operator confirmation` | Confirm the command in SCADALGERIA. |
| `Command rejected: Unsupported command address` | The command targets a tag other than `do.output1`. |
| `Telemetry sent` but the tag does not change | `di.input1` exists on this connection as Boolean **Input**, and only one client runs per connection. |
| The client stops at startup with a configuration error | The file is missing, in the wrong place, edited, or from an older version: download it again. |
| Stuck at `Waiting for Wi-Fi...` or `Waiting for SNTP time synchronization...` | Wi-Fi is connected (see step 5) and an NTP server is reachable. |

## 🧩 Source walkthrough

1. **Imports** — Arduino-ESP32 core (WiFi, WiFiClientSecure, LittleFS), ArduinoMqttClient, ArduinoJson; no MessagePack library.
2. **Configuration file** — validate the v4 JSON once (schema, port ≠ 1883, CA present, the two tags); the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. Only host, port, CA, username, API key, three topics and the policy numbers are kept, in static buffers (the CA: one heap copy of its exact size); create `scada-<16 hex>` as ClientId.
3. **Local digital I/O** — GPIO4 `INPUT_PULLUP` (active-low), GPIO18 output, LOW at boot.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, no flash writes; 64-entry command-result cache: fixed ring + 128-slot open-addressing index, O(1) lookup/insert/evict, no heap.
5. **TLS + MQTT session** — `setCACert` (CA from memory; WiFiClientSecure then requires a valid chain and checks the host name), username + password (`mqtt.password`, the API key), MQTT 3.1.1, clean session, keep-alive 60 s.
6. **Packet codec** — a small MessagePack writer/reader for the fixed shapes: static buffers, no allocation, ValNum always float64, the command Timestamp extension (fixext4/fixext8/ext8-12) and any scalar Value are accepted and skipped. Packets are published with a known size, so ArduinoMqttClient streams them without its own payload buffer.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, integer token bucket from the copied policy, a single "pending" flag instead of a queue.
8. **Commands** — the MQTT callback only copies the payload into a fixed 4 × 1 KB inbox (it can fire while `endMessage()` waits for a PUBACK); `loop()` then runs decode → dedupe by Id (cached result re-sent with a new sequence, no actuation) → validate (10 fields, schema 2, address, expiry, confirmation, 0/1 value) → actuate → cache → result.
9. **Lifecycle** — Wi-Fi + SNTP wait, connect, subscribe, session ready only when the SUBACK grants QoS 1; CONNACK 4/5 or a refused subscription stop the client; other failures reconnect after 1 → 60 s with up to 50 % jitter.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| Arduino-ESP32 core | **3.3.12** | [release](https://github.com/espressif/arduino-esp32/releases/tag/3.3.12) · [docs](https://docs.espressif.com/projects/arduino-esp32/en/latest/) |
| ArduinoMqttClient | **0.1.8** | [release](https://github.com/arduino-libraries/ArduinoMqttClient/releases/tag/0.1.8) · [source](https://github.com/arduino-libraries/ArduinoMqttClient) |
| ArduinoJson | **7.4.3** | [release](https://github.com/bblanchon/ArduinoJson/releases/tag/v7.4.3) · [docs](https://arduinojson.org/) |
| WiFiClientSecure (mbedTLS), LittleFS, SNTP | bundled with Arduino-ESP32 3.3.12 | [Arduino-ESP32 docs](https://docs.espressif.com/projects/arduino-esp32/en/latest/) |

No MessagePack library is needed: the small writer/reader in STEP 6 encodes the fixed packet shapes into static buffers and decodes commands in place. TLS is handled by `WiFiClientSecure`.

ArduinoMqttClient 0.1.8 was checked for what this protocol needs: `setUsernamePassword()` sends the password in CONNECT, `beginMessage(topic, size, retain, qos)` + `write(buf, len)` publish binary payloads at QoS 1 and `endMessage()` waits for the PUBACK, `subscribe(topic, 1)` waits for the SUBACK and `subscribeQoS()` returns the granted code (`0x80` = refused), `connectError()` returns the CONNACK code (4 / 5), and it always sends protocol level 4 (MQTT 3.1.1).

## 🧩 Package APIs used

```cpp
LittleFS.begin(false); LittleFS.open("/scadalgeria-firmware.json", "r") -> File
deserializeJson(JsonDocument&, File&) -> DeserializationError;  JsonObjectConst / JsonArrayConst
configTime(0, 0, "pool.ntp.org"); time(nullptr)

WiFiClientSecure::setCACert(const char *pem)            // pointer is kept: never freed
WiFiClientSecure::lastError(char *buf, size_t size)
MqttClient(Client &transport)
MqttClient::setId(const char *) / setUsernamePassword(const char *, const char *) / setCleanSession(true)
MqttClient::setKeepAliveInterval(60000) / setConnectionTimeout(10000)
MqttClient::connect(const char *host, uint16_t port) -> int;  connectError() -> CONNACK code or -2
MqttClient::subscribe(const char *topic, uint8_t qos) -> int;  subscribeQoS() -> granted QoS / 0x80
MqttClient::beginMessage(const char *topic, unsigned long size, bool retain, uint8_t qos)
MqttClient::write(const uint8_t *buf, size_t size);  endMessage() -> 1 after PUBACK
MqttClient::onMessage(void (*)(int size));  available();  read(uint8_t *buf, size_t size);  poll()

pinMode / digitalRead / digitalWrite; esp_fill_random; esp_random; esp_timer_get_time
```

## 🔌 Digital I/O target

ESP32: GPIO **4** input using the internal pull-up, switch to GND, active-low; GPIO **18** output, LOW at boot. A pressed/closed input is published as `di.input1=1`. Use GPIO18 only for an LED with resistor or a properly isolated/level-shifted interface. Never drive field voltage, relay coils, contactors or motors directly from ESP32 GPIO.

## 🛡️ Production remarks

- Configuration errors stop the client and park `setup()` (no reboot loop); GPIO18 stays LOW. Malformed command packets are logged and dropped.
- **Store the file securely on production units.** The configuration file holds the API key in plain text, so anyone with physical access to an unprotected board can read it. Enable ESP32 flash encryption (and secure boot) and keep the file on an encrypted partition: NVS with NVS encryption, or an encrypted file system. Never keep it in source control (add `data/scadalgeria-firmware.json` to `.gitignore`) or on plain LittleFS/SPIFFS. Give each device its own API key.
- Keep SNTP running: TLS validation, sequence numbers (`max(lastSeq + 1, unixMs)`) and command expiry depend on UTC. The client does not connect before the first sync.
- The command-result cache is in RAM (64 × ~240 B). That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- The inbox holds 4 commands of up to 1 KB. A command that does not fit is read (so it is acknowledged) and dropped with a log line; size the inbox for your command rate.
- `endMessage()` blocks until the PUBACK (up to the 10 s connection timeout); keep other work out of `loop()` or move it to its own task.
- ArduinoMqttClient keeps the received topic in an Arduino `String` and the core's TLS stack allocates its own buffers; the snippet's own code does not allocate after startup.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
