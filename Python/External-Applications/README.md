# Python · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · Python 3.12+
📄 **Companion source:** [`main.py`](main.py)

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
python -m pip install paho-mqtt==2.2.0 msgpack==1.2.4 gpiod==2.5.0
export SCADALGERIA_API_KEY='<full API-key secret>'          # never commit it
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
python main.py
```

1. Save the downloaded file next to `main.py` as `scadalgeria-firmware.json`.
2. Export the API-key secret and run the script.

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

1. **Imports** — paho-mqtt, msgpack, gpiod; TLS and the CSPRNG come from the standard library.
2. **Copied configuration + secret** — validate the v3 JSON once; the secret comes from `SCADALGERIA_API_KEY`.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry O(1) command-result cache.
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, CA loaded from memory, hostname verified, password = secret.
6. **Packet codec** — one reused `msgpack.Packer`; strict command-packet decoding.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy.
8. **Commands** — dedupe → validate → actuate → cache → result.
9. **Lifecycle** — connect with backoff, permanent CONNACK failures stop, main loop.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| Python | **3.12+** | [python.org](https://www.python.org/downloads/) |
| paho-mqtt | **2.2.0** | [PyPI](https://pypi.org/project/paho-mqtt/2.2.0/) · [docs](https://eclipse.dev/paho/files/paho.mqtt.python/html/) |
| msgpack | **1.2.4** | [PyPI](https://pypi.org/project/msgpack/1.2.4/) |
| gpiod (libgpiod v2 bindings) | **2.5.0** | [PyPI](https://pypi.org/project/gpiod/2.5.0/) |

## 🧩 Package APIs used

```python
ssl.create_default_context(ssl.Purpose.SERVER_AUTH, cadata=ca_pem)   # CA from memory, hostname check on
mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=..., protocol=mqtt.MQTTv311, clean_session=True)
Client.tls_set_context(ctx); Client.username_pw_set(username, password=secret)
Client.subscribe(topic, qos=1) -> (rc, mid);  on_subscribe(..., mid, reason_codes, ...)
Client.publish(topic, payload, qos=1, retain=False)
msgpack.Packer(use_bin_type=True, autoreset=True).pack(obj) -> bytes
msgpack.unpackb(payload, raw=False, timestamp=0) -> object
gpiod.request_lines(chip, consumer=..., config={17: LineSettings(...), 27: LineSettings(...)})
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (`PULL_UP`, switch to GND); BCM **27** is the output. `SCADALGERIA_GPIO_CHIP` defaults to `/dev/gpiochip0`; check with `gpioinfo`. Connect only a current-limited LED or an isolated logic input to the output.

## 🛡️ Production remarks

- Keep the secret in the strongest store the host offers (systemd credentials, a root-only file); never in git, logs or the JSON.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
