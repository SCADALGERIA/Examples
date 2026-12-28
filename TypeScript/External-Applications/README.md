# TypeScript · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Raspberry Pi OS 64-bit · Node.js 24 LTS or newer · TypeScript 7
📄 **Companion source:** [`main.ts`](main.ts)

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

```bash
mkdir scadalgeria-ts && cd scadalgeria-ts       # copy main.ts here
npm init -y
npm pkg set type=module                          # main.ts is an ES module
npm install mqtt@5.18.0 @msgpack/msgpack@3.1.3 rpi-io@3.1.4
npm install --save-dev typescript@7.1.2 @types/node@24

# optional: strict type check (no tsconfig.json needed)
npx tsc --noEmit --strict --target es2022 --module nodenext --moduleResolution nodenext \
  --types node --erasableSyntaxOnly --verbatimModuleSyntax \
  --noUncheckedIndexedAccess --exactOptionalPropertyTypes main.ts

chmod 600 scadalgeria-firmware.json                          # readable only by the user that runs the client
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
node main.ts                                     # Node.js runs erasable TypeScript directly
```

1. Save the downloaded file next to `main.ts` as `scadalgeria-firmware.json`.
2. Make it readable only by the user that runs the client (`chmod 600 scadalgeria-firmware.json`), then run the script.

`main.ts` uses only erasable TypeScript syntax, so Node.js 24+ strips the types and runs it without a build step or extra runner. `rpi-io` is a native addon built at install time for ARM Linux only; follow its [installation prerequisites](https://github.com/gdorbes/rpi-io) (libgpiod development files and a C/C++ toolchain).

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

1. **Imports** — mqtt (typed `IClientOptions`), @msgpack/msgpack, rpi-io; TLS, the CSPRNG and file access come from Node.js.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. It is a non-enumerable property, so `console.log(CONFIG)` and `JSON.stringify(CONFIG)` never show it.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry O(1) command-result cache (`Map` insertion order).
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, CA passed from memory, hostname verified, password = `mqtt.password`.
6. **Packet codec** — one reused `Encoder` and `Decoder`; strict command-packet decoding.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy.
8. **Commands** — dedupe → validate → actuate → cache → result.
9. **Lifecycle** — exponential reconnect backoff with jitter, permanent CONNACK / SUBACK failures stop, 20 Hz input sampling.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| Node.js | **24 LTS or newer** (`rpi-io` needs ≥ 23) | [nodejs.org](https://nodejs.org/en/download) |
| mqtt (MQTT.js) | **5.18.0** | [npm](https://www.npmjs.com/package/mqtt/v/5.18.0) · [MQTT.js](https://github.com/mqttjs/MQTT.js) |
| @msgpack/msgpack | **3.1.3** | [npm](https://www.npmjs.com/package/@msgpack/msgpack/v/3.1.3) |
| rpi-io | **3.1.4** | [npm](https://www.npmjs.com/package/rpi-io/v/3.1.4) · [API](https://github.com/gdorbes/rpi-io) |
| typescript (type check only) | **7.1.2** | [npm](https://www.npmjs.com/package/typescript/v/7.1.2) |
| @types/node (type check only) | **24.x** | [npm](https://www.npmjs.com/package/@types/node) |

The snippet was tested with exactly these versions. `rpi-io` ships no TypeScript declarations, so `main.ts` describes the four calls it uses (`RioLine`) and imports the package under `// @ts-expect-error`.

## 🧩 Package APIs used

```typescript
mqtt.connect({ protocol: "mqtts", host, port, protocolVersion: 4, clean: true, keepalive: 60,
               clientId, username, password: config.password,
               ca: caPem, rejectUnauthorized: true, servername: host, minVersion: "TLSv1.2",
               reconnectPeriod: 0, resubscribe: false }) -> MqttClient
MqttClient.subscribe(topic, { qos: 1 }, (error, granted, suback) => {})   // suback.granted[0] === 1
MqttClient.publish(topic, payload, { qos: 1, retain: false }, (error) => {})
MqttClient.reconnect(); MqttClient.end(force)
MqttClient.on("connect" | "error" | "close" | "message", ...)       // error.code 4 / 5 = refused CONNACK

new Encoder({ useBigInt64: true, forceIntegerToFloat: true }).encode(value) -> Uint8Array (fresh copy)
new Decoder({ useBigInt64: true }).decode(bytes) -> unknown          // Timestamp ext -1 -> Date

new RIO(17, "input", { bias: "pull-up" }); new RIO(27, "output", { value: 0 })
RIO.read() -> 0 | 1;  RIO.write(0 | 1);  RIO.close()
```

Encoding rule used by the snippet: a JavaScript `number` is written as float64 (only `ValNum`), a `bigint` as a MessagePack integer (version, sequence, timestamps, quality, schema versions). This keeps Boolean telemetry `0.0` / `1.0` as float64, as the platform requires.

MQTT.js's own reconnect timer uses a fixed period, so it is disabled (`reconnectPeriod: 0`) and the snippet reconnects itself with 1 s → 60 s exponential backoff plus jitter.

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (pull-up, switch to GND); BCM **27** is the output. Connect only a current-limited LED or an isolated logic input to the output. The same mapping is used by the JavaScript example.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- CONNACK 4/5 (bad API key, not authorized) and a refused command subscription stop the process with exit code 1 instead of retrying; fix the key, download the configuration again, then restart.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
