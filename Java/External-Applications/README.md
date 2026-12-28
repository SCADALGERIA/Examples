# Java · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · Java 25+ (tested with JDK 27.0.1)
📄 **Companion source:** [`Main.java`](Main.java)

Protocol rules and what SCADALGERIA does with each message: [Examples README](../../README.md#the-protocol-in-one-page).

> ℹ️ `External-Applications` examples are software clients that speak the SCADALGERIA Direct Firmware protocol exactly like embedded firmware: they connect over MQTTS, publish telemetry, receive commands and publish command results.

## 🚦 What the snippet demonstrates

```text
BCM17 switch ──► di.input1 ──► telemetry (on change + heartbeat) ──► SCADALGERIA
BCM27 output ◄── do.output1 ◄── command ◄────────────────────────── SCADALGERIA
                      │
                      └──► command result ──────────────────────────► SCADALGERIA
```

## ▶️ Run it

### Prepare SCADALGERIA

You need a workspace with an active subscription: a free Draft workspace cannot connect devices yet.

1. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/connections-dark.svg"><img src="../../docs/icons/connections-light.svg" width="20" height="20" align="absmiddle" alt="Connections"></picture> **Studio → Connections →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Add connection**: create the connection for this device, or use the one your workspace already has.
2. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/tag-dark.svg"><img src="../../docs/icons/tag-light.svg" width="20" height="20" align="absmiddle" alt="Tag"></picture> **Studio → Explorer →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **New tag**: create `di.input1` (Boolean, Input) and `do.output1` (Boolean, Output), both on this connection.
3. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/api-keys-dark.svg"><img src="../../docs/icons/api-keys-light.svg" width="20" height="20" align="absmiddle" alt="API keys"></picture> **Access → API keys →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Create API key**: choose the connection and turn on **Send telemetry**, **Read commands** and **Acknowledge commands**.
4. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/copy-firmware-dark.svg"><img src="../../docs/icons/copy-firmware-light.svg" width="20" height="20" align="absmiddle" alt="Copy firmware configuration"></picture> **Studio → Connections →** select the connection **→ Copy firmware configuration →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/download-dark.svg"><img src="../../docs/icons/download-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Download JSON**. The file `scadalgeria-firmware.json` already contains the API key.

> [!WARNING]
> `scadalgeria-firmware.json` contains the device's API key: anyone who has the file can connect as this device. Keep it private. Never commit it, share it or copy it to a public place. If it leaks, delete the API key in SCADALGERIA, create a new one and download the configuration again.

### Install and run

`Main.java` runs directly with the JDK source launcher; no build project is needed. Put the dependency jars in `lib/`:

```bash
mkdir -p lib && cd lib
M=https://repo1.maven.org/maven2
curl -LO $M/org/eclipse/paho/org.eclipse.paho.client.mqttv3/1.2.5/org.eclipse.paho.client.mqttv3-1.2.5.jar
curl -LO $M/org/msgpack/msgpack-core/0.9.12/msgpack-core-0.9.12.jar
curl -LO $M/com/fasterxml/jackson/core/jackson-databind/2.22.4/jackson-databind-2.22.4.jar
curl -LO $M/com/fasterxml/jackson/core/jackson-core/2.22.4/jackson-core-2.22.4.jar
curl -LO $M/com/fasterxml/jackson/core/jackson-annotations/2.22/jackson-annotations-2.22.jar
curl -LO $M/com/pi4j/pi4j-core/4.0.2/pi4j-core-4.0.2.jar
curl -LO $M/com/pi4j/pi4j-plugin-ffm/4.0.2/pi4j-plugin-ffm-4.0.2.jar
curl -LO $M/org/slf4j/slf4j-api/2.0.17/slf4j-api-2.0.17.jar
cd ..

chmod 600 scadalgeria-firmware.json                          # readable only by the user that runs the client
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
java --enable-native-access=ALL-UNNAMED --sun-misc-unsafe-memory-access=allow \
     -cp "lib/*" Main.java
```

1. Save the downloaded file next to `Main.java` as `scadalgeria-firmware.json`.
2. Make the file readable only by you (`chmod 600`) and run the command above. `Ctrl+C` / `SIGTERM` stops it cleanly.

`--enable-native-access=ALL-UNNAMED` lets the Pi4J FFM provider reach libc/gpiod without a warning. `--sun-misc-unsafe-memory-access=allow` silences the JDK warning that msgpack-core 0.9.12 (its latest release) triggers through `sun.misc.Unsafe`. In a Maven/Gradle build use the same coordinates and versions.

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
| `MQTT CONNECT failed (4)` or `(5)` and the client stops | The API key in the file was deleted, revoked or replaced, or belongs to another connection, the connection is disabled, or the workspace has no active subscription. Fix it in SCADALGERIA, download the configuration again and restart. |
| `Command subscription refused`, or the connection drops again and again right after connecting | The API key needs the **Send telemetry**, **Read commands** and **Acknowledge commands** scopes. |
| TLS or certificate errors, connection attempts that keep failing | The host clock is synchronized, `scadalgeria-firmware.json` is the unmodified download for this connection, and outbound TCP 8883 to `mqtt.scadalgeria.com` is allowed. |
| `Reconnecting in …` / `Retrying in …` | Normal after a network drop or while the server is busy: the client retries by itself, waiting up to 60 s plus a short random delay. |
| `Command rejected: Command expired` | The command arrived after its expiry: check the device clock and the connection quality. |
| `Command rejected: Command requires operator confirmation` | Confirm the command in SCADALGERIA. |
| `Command rejected: Unsupported command address` | The command targets a tag other than `do.output1`. |
| `Telemetry sent` but the tag does not change | `di.input1` exists on this connection as Boolean **Input**, and only one client runs per connection. |
| The client stops at startup with a configuration error | The file is missing, in the wrong place, edited, or from an older version: download it again. |

## 🧩 Source walkthrough

1. **Imports** — Paho MQTT v3, msgpack-core, Jackson, Pi4J; TLS, X.509 and the CSPRNG come from the JDK.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. The `Configuration` record overrides `toString()` so the key is never printed.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry `LinkedHashMap` command-result cache (O(1) lookup, insert, oldest-first eviction).
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, keep-alive 60 s, password = `mqtt.password` (the API key). The CA PEM is parsed in memory into a `KeyStore` holding only that CA (the JDK `cacerts` store is not used) and Paho's host-name verification is on.
6. **Packet codec** — one reused `MessageBufferPacker`; commands are read field by field with a `MessageUnpacker` (Timestamp extension and unknown fields are skipped).
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy with a single "pending" flag.
8. **Commands** — dedupe → validate → actuate → cache → result.
9. **Lifecycle** — the main loop connects, checks SUBACK = QoS 1, reconnects with 1–60 s backoff + jitter; CONNACK 4/5 or a refused subscription stop the client. Paho's callback thread never blocks (`MqttAsyncClient.publish` only queues).

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| Java | **25 LTS or newer** (tested with Eclipse Temurin **27.0.1**) | [Adoptium](https://adoptium.net/) |
| Eclipse Paho Java MQTT v3 | **1.2.5** | [Maven Central](https://central.sonatype.com/artifact/org.eclipse.paho/org.eclipse.paho.client.mqttv3/1.2.5) |
| msgpack-core | **0.9.12** | [Maven Central](https://central.sonatype.com/artifact/org.msgpack/msgpack-core/0.9.12) |
| Jackson Databind | **2.22.4** (+ jackson-core 2.22.4, jackson-annotations 2.22) | [Maven Central](https://central.sonatype.com/artifact/com.fasterxml.jackson.core/jackson-databind/2.22.4) |
| Pi4J | **4.0.2** (pi4j-core + pi4j-plugin-ffm) | [Pi4J](https://www.pi4j.com/) |
| SLF4J API | **2.0.17** (Pi4J logging facade) | [Maven Central](https://central.sonatype.com/artifact/org.slf4j/slf4j-api/2.0.17) |

Pi4J 4 requires Java 25 or newer. The pin builder uses Pi4J's `bcm(...)` (4.0.2 marks the older `address(...)` method for removal).

## 🧩 Package APIs used

```java
CertificateFactory.getInstance("X.509").generateCertificates(new ByteArrayInputStream(pemBytes))
KeyStore.setCertificateEntry(alias, ca); TrustManagerFactory.init(keyStore)
SSLContext.getInstance("TLS").init(null, trustManagers, new SecureRandom())
MqttConnectOptions.setMqttVersion(MqttConnectOptions.MQTT_VERSION_3_1_1)
MqttConnectOptions.setCleanSession(true); setKeepAliveInterval(60)
MqttConnectOptions.setUserName(username); setPassword(password.toCharArray())   // mqtt.password
MqttConnectOptions.setSocketFactory(sslContext.getSocketFactory())
MqttConnectOptions.setHttpsHostnameVerificationEnabled(true)
new MqttAsyncClient("ssl://host:port", clientId, new MemoryPersistence())
MqttAsyncClient.connect(options).waitForCompletion()         // MqttException reason 4 / 5 = permanent
MqttAsyncClient.subscribe(topic, 1).getGrantedQos()          // must be [1]
MqttAsyncClient.publish(topic, payload, 1, false)
MessagePack.newDefaultBufferPacker() -> MessageBufferPacker  // clear() / pack*() / toByteArray()
MessagePack.newDefaultUnpacker(byte[]) -> MessageUnpacker    // getNextFormat() / unpack*() / skipValue()
Pi4J.newAutoContext(); DigitalInput.newConfigBuilder(ctx).bcm(17).pull(PULL_UP)
DigitalOutput.newConfigBuilder(ctx).bcm(27).initial(LOW).shutdown(LOW)
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (`PULL_UP`, switch to GND); BCM **27** is the output. `di.input1=1` means the switch is asserted/closed. Connect only a current-limited LED or an isolated logic input to the output.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
