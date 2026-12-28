# C · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · C17
📄 **Companion source:** [`main.c`](main.c)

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
sudo apt install build-essential cmake libssl-dev libcjson-dev libgpiod-dev

# Eclipse Paho MQTT C with TLS (the tested release)
git clone --depth 1 -b v1.3.17 https://github.com/eclipse-paho/paho.mqtt.c
cmake -S paho.mqtt.c -B paho.mqtt.c/build -DPAHO_WITH_SSL=TRUE -DPAHO_ENABLE_TESTING=FALSE
cmake --build paho.mqtt.c/build -j4 && sudo cmake --install paho.mqtt.c/build && sudo ldconfig

gcc -std=c17 -O2 -Wall -Wextra main.c -o scadalgeria-example \
    -lpaho-mqtt3cs -lcjson -lgpiod -lcrypto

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

1. **Imports** — Paho MQTT C (`MQTTClient`, SSL build), cJSON, libgpiod v2, OpenSSL for the CSPRNG.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. Only the session fields are copied out and the document is freed; one random `scada-<16 hex>` ClientId per process.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`; 64-entry ring + 128-bucket hash index: O(1) lookup, insert and eviction, no heap.
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, keep-alive 60 s, only the copied CA trusted, host name verified, password = `mqtt.password` (the API key).
6. **Packet codec** — a small MessagePack writer into one static 1 KiB buffer and an in-place reader that accepts and skips the Timestamp extension (fixext4 / fixext8 / ext8 length 12) and any other value it does not use.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy with a single "pending" flag.
8. **Commands** — decode → dedupe by Id → validate → actuate → cache → result.
9. **Lifecycle** — connect, SUBACK check, permanent CONNACK 4/5 stop, reconnect backoff 1 → 60 s with jitter, 20 Hz main loop.

### Trust anchor file

Paho MQTT C only accepts the CA as a **file path** (`MQTTClient_SSLOptions.trustStore`). The snippet therefore writes the copied `caCertificatePem` at startup to a private temporary file (`$TMPDIR/scadalgeria-ca-XXXXXX`, created by `mkstemp` with mode `0600`) and deletes it at exit (normal exit, `SIGINT`, `SIGTERM`, or a configuration error). If the system cleans `/tmp` while the client runs, the file is written again before the next connect. A `SIGKILL` or power loss can leave that file behind; it holds only the public CA certificate, never the API key. Because a trust store is given, Paho does not load the system CA store, so only the copied CA is trusted.

### Allocation profile

The snippet's own hot path (sequence, token bucket, encode, decode, dedupe, input read) does no heap allocation: buffers and the result cache are static, topics and the server URI are resolved once. Paho MQTT C itself still allocates per message (the received `MQTTClient_message`, and a payload copy for QoS 1 publishes); that is library-internal and bounded by the single in-flight packet the snippet keeps.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| C compiler | C17 (tested with **GCC 13.3**) | [GCC](https://gcc.gnu.org/) |
| Eclipse Paho MQTT C | **1.3.17** | [release](https://github.com/eclipse-paho/paho.mqtt.c/releases/tag/v1.3.17) · [API](https://eclipse-paho.github.io/paho.mqtt.c/MQTTClient/html/) |
| cJSON | **1.7.19** | [release](https://github.com/DaveGamble/cJSON/releases/tag/v1.7.19) |
| libgpiod | **2.x** (tested with **2.3.2**) | [kernel.org](https://www.kernel.org/pub/software/libs/libgpiod/) · [docs](https://libgpiod.readthedocs.io/) |
| OpenSSL | **3.0+** required (tested with 3.0.13; current upstream 4.1.1) | [openssl-library.org](https://openssl-library.org/source/) |

Use Paho MQTT C **1.3.17** or newer: it fixes a double free of a QoS 1 payload after a socket error. OpenSSL 3+ is required: Paho does not set a minimum TLS version itself, and OpenSSL 3 refuses TLS 1.0/1.1 at its default security level, so the connection is TLS 1.2+. The snippet refuses to start on an older OpenSSL. No MessagePack library is needed: a small writer/reader in the file handles the fixed packet shapes without heap allocation on the hot path.

## 🧩 Package APIs used

```c
cJSON *cJSON_Parse(const char *value);
cJSON *cJSON_GetObjectItemCaseSensitive(const cJSON *object, const char *name);
void   cJSON_Delete(cJSON *item);

int MQTTClient_create(MQTTClient *handle, const char *serverURI, const char *clientId,
                      int persistence_type, void *persistence_context);   /* "ssl://host:port", MQTTCLIENT_PERSISTENCE_NONE */
MQTTClient_SSLOptions  { trustStore, enableServerCertAuth = 1, verify = 1, sslVersion, ssl_error_cb }
MQTTClient_connectOptions { MQTTVersion = MQTTVERSION_3_1_1, cleansession = 1, keepAliveInterval = 60,
                            username, password, ssl }
int MQTTClient_connect(MQTTClient handle, MQTTClient_connectOptions *options);   /* > 0 = CONNACK return code */
int MQTTClient_subscribeMany(MQTTClient handle, int count, char *const *topic, int *qos); /* qos[] <- granted QoS */
int MQTTClient_publish(MQTTClient handle, const char *topicName, int payloadlen, const void *payload,
                       int qos, int retained, MQTTClient_deliveryToken *dt);
int MQTTClient_waitForCompletion(MQTTClient handle, MQTTClient_deliveryToken dt, unsigned long timeout);
int MQTTClient_receive(MQTTClient handle, char **topicName, int *topicLen,
                       MQTTClient_message **message, unsigned long timeout);

int RAND_bytes(unsigned char *buf, int num);
unsigned long OpenSSL_version_num(void);

struct gpiod_chip *gpiod_chip_open(const char *path);
struct gpiod_line_request *gpiod_chip_request_lines(struct gpiod_chip *chip,
        struct gpiod_request_config *req_cfg, struct gpiod_line_config *line_cfg);
enum gpiod_line_value gpiod_line_request_get_value(struct gpiod_line_request *request, unsigned int offset);
int gpiod_line_request_set_value(struct gpiod_line_request *request, unsigned int offset, enum gpiod_line_value value);
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (`PULL_UP`, switch to GND); BCM **27** is the output. `di.input1=1` means the switch is asserted/closed. `SCADALGERIA_GPIO_CHIP` defaults to `/dev/gpiochip0`; verify the correct character device with `gpioinfo` and override it when the kernel exposes the GPIO controller elsewhere. Never connect industrial loads directly to Raspberry Pi GPIO: connect only a current-limited LED or an isolated logic input to the output.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
- The snippet exits on a GPIO input read failure and on configuration errors (exit code 2), and after CONNACK 4/5 or a refused command subscription (exit code 1). Let the service manager restart it with a delay, not in a tight loop.
