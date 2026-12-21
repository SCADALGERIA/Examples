# C++ · ESP32 / ESP-IDF Direct Firmware

🎯 **Target:** ESP32 · ESP-IDF 6.1 · C++17
📄 **Companion source:** [`main.cpp`](main.cpp)

📘 **Start here:** [SCADALGERIA Quick Start](https://scadalgeria.com) · shared contract in the [repository README](../../README.md)

Protocol rules and what SCADALGERIA does with each message: [Examples README](../../README.md#what-scadalgeria-does-with-each-message).

> ℹ️ This is a single-file protocol + GPIO reference, not a complete ESP-IDF project. Wi-Fi/Ethernet bring-up, OTA, watchdogs and production secret provisioning belong to the surrounding firmware.

## 🚦 What the snippet demonstrates

```text
GPIO4 switch ──► di.input1 ──► telemetry (on change + heartbeat) ──► SCADALGERIA
GPIO18 output ◄── do.output1 ◄── command ◄───────────────────────── SCADALGERIA
                       │
                       └──► command result ─────────────────────────► SCADALGERIA
```

Transport: MQTT **3.1.1** over **TLS 1.2+** (MQTTS), trusting only the CA copied from SCADALGERIA, with hostname verification. Payloads: MessagePack **packet v2** `[2, Sequence, TransmitTimestampUnixMs, Body]`.

## ▶️ Build and flash it

### Prepare SCADALGERIA

| | Step |
|---|---|
| <img src="../../docs/icons/connections.svg" width="20" alt="Connections"> | **Project → Connections → Add connection**: create a Direct Firmware connection. |
| <img src="../../docs/icons/tags.svg" width="20" alt="Tags"> | **Tags**: create `di.input1` (Boolean, Input) and `do.output1` (Boolean, Output) on that connection. |
| <img src="../../docs/icons/api-keys.svg" width="20" alt="API Keys"> | **Access → API Keys → Create API key**: pick the connection and the scopes **Send telemetry**, **Read commands** and **Acknowledge commands**. Keep the secret safe. |
| <img src="../../docs/icons/copy-firmware.svg" width="20" alt="Copy firmware configuration"> | **Connections → your connection → Copy firmware configuration → Download JSON**, and put `scadalgeria-firmware.json` where the snippet expects it. |

### Build and flash

1. Save the downloaded file as `data/scadalgeria-firmware.json` in your project.
2. Create the project and add the two registry components (ESP-IDF 6 no longer ships ESP-MQTT and cJSON in `components/`):

```bash
idf.py create-project scadalgeria_device && cd scadalgeria_device
rm main/scadalgeria_device.c
cp /path/to/Examples/CPP/ESP32-ESP-IDF/main.cpp main/scadalgeria_device.cpp
idf.py add-dependency "espressif/mqtt^1.2.0"
idf.py add-dependency "espressif/cjson^1.7.19"
idf.py set-target esp32
```

3. Add a SPIFFS partition and flash the JSON into it. `partitions.csv` (select it with `idf.py menuconfig` → Partition Table → Custom):

```csv
# Name,   Type, SubType, Offset,  Size
nvs,      data, nvs,     0x9000,  0x6000
phy_init, data, phy,     0xf000,  0x1000
factory,  app,  factory, 0x10000, 0x180000
spiffs,   data, spiffs,  ,        0x40000
```

   and in `main/CMakeLists.txt` change `SRCS` to `scadalgeria_device.cpp`, then after `idf_component_register(...)` add:

```cmake
spiffs_create_partition_image(spiffs ../data FLASH_IN_PROJECT)
```

   The file is then readable at **`/spiffs/scadalgeria-firmware.json`**.

4. Provision the API-key secret into NVS (namespace `scada_secret`, string key `api_key`). The secret is the MQTT CONNECT password; never put it in the JSON, the source or git:

```bash
cat > nvs_secret.csv <<'EOF'
key,type,encoding,value
scada_secret,namespace,,
api_key,data,string,<full API-key secret>
EOF
python $IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py generate nvs_secret.csv nvs_secret.bin 0x6000
idf.py -p PORT flash
python $IDF_PATH/components/partition_table/parttool.py --port PORT write_partition --partition-name=nvs --input nvs_secret.bin
rm nvs_secret.csv nvs_secret.bin
```

   Writing the generated image replaces the whole NVS partition (stored Wi-Fi credentials included). Production devices should use encrypted NVS and their own provisioning flow.

5. Start Wi-Fi before the client runs. For a bench test, the ESP-IDF example helper is enough: add `set(EXTRA_COMPONENT_DIRS $ENV{IDF_PATH}/examples/common_components/protocol_examples_common)` to the top-level `CMakeLists.txt`, set the SSID in menuconfig, and call `esp_netif_init()`, `esp_event_loop_create_default()` and `example_connect()` at the start of `app_main()` (include `protocol_examples_common.h`).
6. `idf.py -p PORT flash monitor` and look for `Session ready: telemetry and commands enabled`.

The copied JSON looks like this (`sourceAddress` only appears when set). It carries the broker CA as PEM (~2 KB), so the snippet reads files up to 32 KB and keeps the CA in a 4 KB static buffer:

```json
{
  "schema": "scadalgeria.direct-firmware.provisioning",
  "schemaVersion": 3,
  "mqtt": {
    "host": "mqtt.scadalgeria.com",
    "port": 8883,
    "caCertificatePem": "-----BEGIN CERTIFICATE-----\n...\n-----END CERTIFICATE-----\n",
    "username": "<copied>",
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
MQTTS connected as <ClientId>; subscribing to commands
Session ready: telemetry and commands enabled
Telemetry sent: di.input1=0
Command applied: do.output1=1
Command rejected: Command expired
```

ESP-IDF adds its usual log prefix to each line.

- `Telemetry sent` appears when the input changes and at every heartbeat; `di.input1` follows the switch in SCADALGERIA.
- Writing `do.output1` in SCADALGERIA switches the output, logs `Command applied`, and the command shows as succeeded.
- A command the device refuses logs `Command rejected: <reason>` and shows as failed in SCADALGERIA with that reason.

## 🩺 Troubleshooting

| What you see | What to check |
|---|---|
| `CONNECT rejected` (return code 4 or 5) and the client stops | The API-key secret is complete and not revoked, the key is for this connection, and it has the three scopes. Restart after fixing it. |
| `Command subscription refused` | The API key needs the **Read commands** scope. |
| TLS or certificate errors, connection attempts that keep failing | The device clock is synchronized, `scadalgeria-firmware.json` is the unmodified download for this connection, and outbound TCP 8883 to `mqtt.scadalgeria.com` is allowed. |
| `Reconnecting in …` / `Retrying in …` | Normal after a network drop or while the server is busy: the client retries by itself, waiting up to 60 s. |
| `Command rejected: Command expired` | The command arrived after its expiry: check the device clock and the connection quality. |
| `Command rejected: Command requires operator confirmation` | Confirm the command in SCADALGERIA. |
| `Command rejected: Unsupported command address` | The command targets a tag other than `do.output1`. |
| `Telemetry sent` but the tag does not change | `di.input1` exists on this connection as Boolean **Input**, and only one client runs per connection. |
| The client stops at startup with a configuration error | The file is missing, in the wrong place or edited: download it again. |
| Stuck at `Waiting for SNTP time synchronization...` | Wi-Fi is connected and an NTP server is reachable. |

## 🧩 Source walkthrough

1. **Imports** — ESP-IDF components plus the registry ESP-MQTT and cJSON components; no MessagePack library.
2. **Copied configuration + secret** (`ScadaConfig` namespace) — parse and validate the v3 JSON once (schema, port ≠ 1883, CA present, the two tags); keep only host/port (as an `mqtts://` URI), CA, username, three topics and the policy numbers in static buffers; read the secret from NVS; create `scada-<16 hex>` as ClientId.
3. **Local digital I/O** (`DigitalIo`) — GPIO4 input with pull-up (active-low), GPIO18 output, OFF at boot.
4. **Sequence + result cache** (`SequenceGenerator`, `CommandResultCache`) — `seq = max(lastSeq + 1, unixMs)` under a spinlock, no flash writes; 64-entry command-result cache: fixed ring + 128-slot open-addressing index, O(1) lookup/insert/evict, no heap.
5. **TLS + MQTT session** — `broker.address.uri`, `broker.verification.certificate` (CA from memory, hostname checked), username + password = secret, MQTT 3.1.1, clean session, keep-alive 60 s, auto-reconnect disabled so STEP 9 controls backoff.
6. **Packet codec** (`MessagePackWriter`, `MessagePackReader`) — a small MessagePack writer/reader for the fixed shapes: static buffers, no allocation, ValNum always float64, the command Timestamp extension (fixext4/fixext8/ext8-12) and any scalar Value are accepted and skipped.
7. **Telemetry** (`TokenBucket`) — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, integer token bucket from the copied policy, a single "pending" flag instead of a queue.
8. **Commands** — decode → dedupe by Id (cached result re-sent with a new sequence, no actuation) → validate (10 fields, schema 2, address, expiry, confirmation, 0/1 value) → actuate → cache → result.
9. **Lifecycle** — SNTP wait, subscribe after CONNACK, session ready only when the SUBACK grants QoS 1; CONNACK 4/5 or a refused subscription stop the client; other failures reconnect after 1 → 60 s with up to 50 % jitter.

Commands are handled in the ESP-MQTT task; telemetry runs in the `scadalgeria` task. Only the sequence counter is shared, and it is guarded by a spinlock. Session flags are `std::atomic<bool>`.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| ESP-IDF | **v6.1** | [docs](https://docs.espressif.com/projects/esp-idf/en/v6.1/) · [release](https://github.com/espressif/esp-idf/releases/tag/v6.1) |
| ESP-MQTT (`espressif/mqtt`) | **1.2.0** | [registry](https://components.espressif.com/components/espressif/mqtt) · [source](https://github.com/espressif/esp-mqtt) |
| cJSON (`espressif/cjson`) | **1.7.19~2** | [registry](https://components.espressif.com/components/espressif/cjson) |
| mbedTLS, NVS, SPIFFS, SNTP, GPIO, RNG | bundled with ESP-IDF 6.1 | [API reference](https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32/api-reference/index.html) |

ESP-MQTT and cJSON come from the ESP-IDF component registry (ESP-IDF 6.x no longer ships them under `components/`). No MessagePack library is needed: the small writer/reader in STEP 6 encodes the fixed packet shapes into static buffers and decodes commands in place, and TLS is handled by ESP-MQTT/ESP-TLS.

## 🧩 Package APIs used

```cpp
cJSON_ParseWithLength(text, length) -> cJSON*;  cJSON_GetObjectItemCaseSensitive(object, name)
esp_vfs_spiffs_register(&(esp_vfs_spiffs_conf_t){ .base_path = "/spiffs", ... })
nvs_open("scada_secret", NVS_READONLY, &handle);  nvs_get_str(handle, "api_key", buffer, &length)
esp_netif_sntp_init(&ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org"));  esp_netif_sntp_sync_wait(ticks)

esp_mqtt_client_config_t config{};  // fields set one by one in CreateMqttClient():
{
    .broker.address.uri = "mqtts://host:port",
    .broker.verification.certificate = ca_pem,          // NUL-terminated PEM, kept alive by the app
    .broker.verification.skip_cert_common_name_check = false,
    .credentials.client_id / .username / .authentication.password,
    .session.protocol_ver = MQTT_PROTOCOL_V_3_1_1, .session.disable_clean_session = false, .session.keepalive = 60,
    .network.disable_auto_reconnect = true }
esp_mqtt_client_init(&config) / esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, handler, nullptr) / esp_mqtt_client_start(client)
esp_mqtt_client_subscribe_single(client, topic, 1) -> msg_id
MQTT_EVENT_SUBSCRIBED: event->data = SUBACK return codes (require data_len == 1 && data[0] == 0x01)
MQTT_EVENT_ERROR: error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED, error_handle->connect_return_code
MQTT_EVENT_DATA: topic/topic_len, data/data_len, current_data_offset/total_data_len (fragments)
esp_mqtt_client_publish(client, topic, data, len, 1, 0) -> msg_id (< 0 on failure)
esp_mqtt_client_reconnect(client)   // only while waiting to reconnect
esp_mqtt_client_stop(client)        // never from the event handler

gpio_config(&cfg); gpio_get_level(GPIO_NUM_4); gpio_set_level(GPIO_NUM_18, level)
esp_fill_random(buf, len); esp_random(); esp_timer_get_time()
```

## 🔌 Digital I/O target

ESP32: GPIO **4** input using the internal pull-up, switch to GND, active-low; GPIO **18** output, OFF at boot. A pressed/closed input is published as `di.input1=1`. Use GPIO18 only for an LED with resistor or a properly isolated/level-shifted interface. Never connect field voltage, relay coils, contactors or motors directly to ESP32 GPIO.

## 🛡️ Production remarks

- Configuration errors stop the client and park the task (no reboot loop); GPIO18 stays OFF. Malformed command packets are logged and dropped.
- Keep the secret in encrypted NVS (flash encryption + NVS encryption); never log it or put it in the JSON, topics or source control.
- Keep SNTP running: TLS validation, sequence numbers (`max(lastSeq + 1, unixMs)`) and command expiry depend on UTC. The client does not connect before the first sync.
- The command-result cache is in RAM (64 × ~240 B). That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Command packets larger than the 4 KB reassembly buffer are dropped; telemetry and result buffers are 96 B and 320 B.
- ESP-MQTT itself allocates its network buffers and keeps QoS-1 messages in its outbox until the PUBACK; the snippet's own code does not allocate after startup.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
