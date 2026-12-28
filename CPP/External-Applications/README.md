# C++ · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · C++20
📄 **Companion source:** [`main.cpp`](main.cpp)

Protocol rules and what SCADALGERIA does with each message: [Examples README](../../README.md#the-protocol-in-one-page).

> ℹ️ `External-Applications` examples are software clients that speak the SCADALGERIA Direct Firmware protocol exactly like embedded firmware: they connect over MQTTS, publish telemetry, receive commands and publish command results.

## 🚦 What the snippet demonstrates

```text
BCM17 switch ──► di.input1 ──► telemetry (on change + heartbeat) ──► SCADALGERIA
BCM27 output ◄── do.output1 ◄── command ◄────────────────────────── SCADALGERIA
                      │
                      └──► command result ──────────────────────────► SCADALGERIA
```

## ▶️ Build and run it

### Prepare SCADALGERIA

You need a workspace with an active subscription: a free Draft workspace cannot connect devices yet.

1. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/connections-dark.svg"><img src="../../docs/icons/connections-light.svg" width="20" height="20" align="absmiddle" alt="Connections"></picture> **Studio → Connections →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Add connection**: create the connection for this device, or use the one your workspace already has.
2. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/tag-dark.svg"><img src="../../docs/icons/tag-light.svg" width="20" height="20" align="absmiddle" alt="Tag"></picture> **Studio → Explorer →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **New tag**: create `di.input1` (Boolean, Input) and `do.output1` (Boolean, Output), both on this connection.
3. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/api-keys-dark.svg"><img src="../../docs/icons/api-keys-light.svg" width="20" height="20" align="absmiddle" alt="API keys"></picture> **Access → API keys →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Create API key**: choose the connection and turn on **Send telemetry**, **Read commands** and **Acknowledge commands**.
4. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/copy-firmware-dark.svg"><img src="../../docs/icons/copy-firmware-light.svg" width="20" height="20" align="absmiddle" alt="Copy firmware configuration"></picture> **Studio → Connections →** select the connection **→ Copy firmware configuration →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/download-dark.svg"><img src="../../docs/icons/download-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Download JSON**. The file `scadalgeria-firmware.json` already contains the API key.

> [!WARNING]
> `scadalgeria-firmware.json` contains the device's API key: anyone who has the file can connect as this device. Keep it private. Never commit it, share it or copy it to a public place. If it leaks, delete the API key in SCADALGERIA, create a new one and download the configuration again.

### Build and run

```bash
# libgpiod must be the v2 API (check: pkg-config --modversion libgpiod -> 2.x)
sudo apt install build-essential cmake libssl-dev libgpiod-dev nlohmann-json3-dev

# Eclipse Paho MQTT C and C++ with TLS (the tested releases; C++ 1.7.0 requires C 1.3.17+)
git clone --depth 1 -b v1.3.17 https://github.com/eclipse-paho/paho.mqtt.c
cmake -S paho.mqtt.c -B paho.mqtt.c/build -DPAHO_WITH_SSL=TRUE -DPAHO_ENABLE_TESTING=FALSE
cmake --build paho.mqtt.c/build -j4 && sudo cmake --install paho.mqtt.c/build

git clone --depth 1 -b v1.7.0 https://github.com/eclipse-paho/paho.mqtt.cpp
cmake -S paho.mqtt.cpp -B paho.mqtt.cpp/build -DPAHO_WITH_SSL=TRUE
cmake --build paho.mqtt.cpp/build -j4 && sudo cmake --install paho.mqtt.cpp/build && sudo ldconfig

g++ -std=c++20 -O2 -Wall -Wextra main.cpp -o scadalgeria-example \
    -lpaho-mqttpp3 -lpaho-mqtt3as -lgpiod -lcrypto

chmod 600 scadalgeria-firmware.json                          # readable only by the user that runs the client
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
./scadalgeria-example
```

1. Save the downloaded file next to the binary as `scadalgeria-firmware.json` and run `chmod 600 scadalgeria-firmware.json` so only the user that runs the client can read it.
2. Run the binary. `Ctrl+C` / `SIGTERM` stops it cleanly.

## ✅ Expected output

```text
MQTTS connected as <ClientId>; subscribing to commands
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
| TLS or certificate errors, connection attempts that keep failing | The host clock is synchronized, `scadalgeria-firmware.json` is the unmodified download for this connection, and outbound TCP 8883 to `mqtt.scadalgeria.com` is allowed. |
| `Reconnecting in …` / `Retrying in …` | Normal after a network drop or while the server is busy: the client retries by itself, waiting up to 60 s plus a short random delay. |
| `Command rejected: Command expired` | The command arrived after its expiry: check the device clock and the connection quality. |
| `Command rejected: Command requires operator confirmation` | Confirm the command in SCADALGERIA. |
| `Command rejected: Unsupported command address` | The command targets a tag other than `do.output1`. |
| `Telemetry sent` but the tag does not change | `di.input1` exists on this connection as Boolean **Input**, and only one client runs per connection. |
| The client stops at startup with a configuration error | The file is missing, in the wrong place, edited, or from an older version: download it again. |

## 🧩 Source walkthrough

1. **Imports** — Paho MQTT C++ (synchronous `mqtt::client`), nlohmann/json, libgpiod v2, OpenSSL for the CSPRNG.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. Only the session fields are kept; one random `scada-<16 hex>` ClientId per process.
3. **Local digital I/O** — `DigitalIo` reads BCM17 and writes BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`; `CommandResultCache`: 64-entry ring + 128-bucket hash index in `std::array`s, O(1) lookup, insert and eviction, no heap.
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, keep-alive 60 s, only the copied CA trusted, host name verified (`ssl_options_builder::verify()`, off by default in Paho C++), password = `mqtt.password` (the API key).
6. **Packet codec** — `PacketWriter` fills one reused 1 KiB `std::array`; `PacketReader` walks the payload in place with `std::string_view` fields and accepts and skips the Timestamp extension (fixext4 / fixext8 / ext8 length 12) and any other value it does not use.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, `TokenBucket` from the copied policy with a single "pending" flag.
8. **Commands** — decode → dedupe by Id → validate → actuate → cache → result.
9. **Lifecycle** — connect, SUBACK check, permanent CONNACK 4/5 stop, reconnect backoff 1 → 60 s with jitter, 20 Hz main loop.

### Trust anchor file

Paho MQTT C++ (through Paho C) only accepts the CA as a **file path** (`ssl_options::trust_store`). The snippet therefore writes the copied `caCertificatePem` at startup to a private temporary file (`$TMPDIR/scadalgeria-ca-XXXXXX`, created by `mkstemp` with mode `0600`, owned by the RAII `PrivateCaFile`) and deletes it at exit (normal exit, `SIGINT`, `SIGTERM`, or an exception). If the system cleans `/tmp` while the client runs, the file is written again before the next connect. A `SIGKILL` or power loss can leave that file behind; it holds only the public CA certificate, never the API key. Because a trust store is given, Paho does not load the system CA store, so only the copied CA is trusted.

### Allocation profile

The snippet's own hot path (sequence, token bucket, encode, decode, dedupe, input read) does no heap allocation: buffers and the result cache are fixed `std::array`s, and the two publish topics are built once as `mqtt::string_ref` so publishing does not copy them. Paho MQTT C++/C still allocate per message internally (the received `mqtt::message`, the outgoing message and its QoS 1 payload copy); that is library-internal and bounded by the single in-flight packet the snippet keeps.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| C++ compiler | C++20 (tested with **G++ 13.3**) | [GCC](https://gcc.gnu.org/) |
| Eclipse Paho MQTT C++ | **1.7.0** | [release](https://github.com/eclipse-paho/paho.mqtt.cpp/releases/tag/v1.7.0) · [API](https://eclipse.dev/paho/files/cppdoc/) |
| Eclipse Paho MQTT C (dependency) | **1.3.17** | [release](https://github.com/eclipse-paho/paho.mqtt.c/releases/tag/v1.3.17) |
| nlohmann/json | **3.12.0** | [release](https://github.com/nlohmann/json/releases/tag/v3.12.0) |
| libgpiod | **2.x** (tested with **2.3.2**) | [kernel.org](https://www.kernel.org/pub/software/libs/libgpiod/) · [docs](https://libgpiod.readthedocs.io/) |
| OpenSSL | **3.0+** required (tested with 3.0.13; current upstream 4.1.1) | [openssl-library.org](https://openssl-library.org/source/) |

Use Paho MQTT C++ **1.7.0** with Paho C **1.3.17** or newer: they fix `reconnect()`, token data races and a QoS 1 double free, and host-name verification must be switched on with `verify()`, which this snippet does. OpenSSL 3+ is required: Paho does not set a minimum TLS version itself, and OpenSSL 3 refuses TLS 1.0/1.1 at its default security level, so the connection is TLS 1.2+. The snippet refuses to start on an older OpenSSL. No MessagePack library is needed: a small writer/reader in the file handles the fixed packet shapes without heap allocation on the hot path.

## 🧩 Package APIs used

```cpp
nlohmann::json::parse(std::istream&, nullptr, /* allow_exceptions */ false) -> json   // is_discarded() on error
json.find(key), json.value(key, default), json.is_number_integer()

mqtt::client(serverURI /* "ssl://host:port" */, clientId, mqtt::create_options(MQTTVERSION_3_1_1))
mqtt::ssl_options_builder().trust_store(path).enable_server_cert_auth(true).verify(true)
    .ssl_version(MQTT_SSL_VERSION_TLS_1_2).finalize()   // no error_handler: 1.7.0 crashes on a TLS failure
mqtt::connect_options_builder().mqtt_version(MQTTVERSION_3_1_1).clean_session(true)
    .keep_alive_interval(60s).connect_timeout(15s).user_name(username).password(password).ssl(tls).finalize()
client.connect(options)                      // throws mqtt::exception; get_return_code() = CONNACK code
client.subscribe(topic, 1) -> subscribe_response; get_reason_codes()[0] == ReasonCode::GRANTED_QOS_1
                                             // a 0x80 SUBACK throws with get_return_code() == MQTT_BAD_SUBSCRIBE
client.publish(string_ref topic, const void *payload, size_t n, int qos, bool retained)  // waits for PUBACK
client.try_consume_message_for(&message, 50ms) -> bool   // empty message = connection lost
client.is_connected(), client.disconnect(), client.set_timeout(20s)   // longer than connect_timeout

int RAND_bytes(unsigned char *buf, int num);
unsigned long OpenSSL_version_num(void);

struct gpiod_chip *gpiod_chip_open(const char *path);
struct gpiod_line_request *gpiod_chip_request_lines(struct gpiod_chip *chip,
        struct gpiod_request_config *req_cfg, struct gpiod_line_config *line_cfg);
enum gpiod_line_value gpiod_line_request_get_value(struct gpiod_line_request *request, unsigned int offset);
int gpiod_line_request_set_value(struct gpiod_line_request *request, unsigned int offset, enum gpiod_line_value value);
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (`PULL_UP`, switch to GND); BCM **27** is the output. `di.input1=1` means the switch is asserted/closed. `SCADALGERIA_GPIO_CHIP` defaults to `/dev/gpiochip0`; verify the correct character device with `gpioinfo` and override it when the kernel exposes the GPIO controller elsewhere. Use correct isolation/driver hardware for field equipment: connect only a current-limited LED or an isolated logic input to the output.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
- The snippet exits with code 2 on configuration or GPIO setup errors and with code 1 after CONNACK 4/5 or a refused command subscription. Let the service manager restart it with a delay, not in a tight loop.
