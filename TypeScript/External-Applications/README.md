# TypeScript · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Raspberry Pi OS 64-bit · Node.js 24 LTS or newer · TypeScript 7
📄 **Companion source:** [`main.ts`](main.ts)

📘 **Start here:** [SCADALGERIA Quick Start](https://scadalgeria.com) · shared contract in the [repository README](../../README.md)

Protocol rules and what SCADALGERIA does with each message: [Examples README](../../README.md#what-scadalgeria-does-with-each-message).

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

| | Step |
|---|---|
| <img src="../../docs/icons/connections.svg" width="20" alt="Connections"> | **Project → Connections → Add connection**: create a Direct Firmware connection. |
| <img src="../../docs/icons/tags.svg" width="20" alt="Tags"> | **Tags**: create `di.input1` (Boolean, Input) and `do.output1` (Boolean, Output) on that connection. |
| <img src="../../docs/icons/api-keys.svg" width="20" alt="API Keys"> | **Access → API Keys → Create API key**: pick the connection and the scopes **Send telemetry**, **Read commands** and **Acknowledge commands**. Keep the secret safe. |
| <img src="../../docs/icons/copy-firmware.svg" width="20" alt="Copy firmware configuration"> | **Connections → your connection → Copy firmware configuration → Download JSON**, and put `scadalgeria-firmware.json` where the snippet expects it. |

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

export SCADALGERIA_API_KEY='<full API-key secret>'          # never commit it
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
node main.ts                                     # Node.js runs erasable TypeScript directly
```

1. Save the downloaded file next to `main.ts` as `scadalgeria-firmware.json`.
2. Export the API-key secret and run the script.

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
- Writing `do.output1` in SCADALGERIA switches the output, logs `Command applied`, and the command shows as succeeded.
- A command the device refuses logs `Command rejected: <reason>` and shows as failed in SCADALGERIA with that reason.

## 🩺 Troubleshooting

| What you see | What to check |
|---|---|
| `CONNECT rejected` (return code 4 or 5) and the client stops | The API-key secret is complete and not revoked, the key is for this connection, and it has the three scopes. Restart after fixing it. |
| `Command subscription refused` | The API key needs the **Read commands** scope. |
| TLS or certificate errors, connection attempts that keep failing | The host clock is synchronized, `scadalgeria-firmware.json` is the unmodified download for this connection, and outbound TCP 8883 to `mqtt.scadalgeria.com` is allowed. |
| `Reconnecting in …` / `Retrying in …` | Normal after a network drop or while the server is busy: the client retries by itself, waiting up to 60 s. |
| `Command rejected: Command expired` | The command arrived after its expiry: check the device clock and the connection quality. |
| `Command rejected: Command requires operator confirmation` | Confirm the command in SCADALGERIA. |
| `Command rejected: Unsupported command address` | The command targets a tag other than `do.output1`. |
| `Telemetry sent` but the tag does not change | `di.input1` exists on this connection as Boolean **Input**, and only one client runs per connection. |
| The client stops at startup with a configuration error | The file is missing, in the wrong place or edited: download it again. |

## 🧩 Source walkthrough

1. **Imports** — mqtt (typed `IClientOptions`), @msgpack/msgpack, rpi-io; TLS, the CSPRNG and file access come from Node.js.
2. **Copied configuration + secret** — validate the v3 JSON once; the secret comes from `SCADALGERIA_API_KEY`.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry O(1) command-result cache (`Map` insertion order).
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, CA passed from memory, hostname verified, password = secret.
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
               clientId, username, password: secret,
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

- Keep the secret in the strongest store the host offers (systemd credentials, a root-only file); never in git, logs or the JSON.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- CONNACK 4/5 (bad secret, not authorized) and a refused command subscription stop the process with exit code 1 instead of retrying; fix the key, then restart.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
