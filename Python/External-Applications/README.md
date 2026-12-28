# Python · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · Python 3.12+
📄 **Companion source:** [`main.py`](main.py)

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
python -m pip install paho-mqtt==2.2.0 msgpack==1.2.4 gpiod==2.5.0
chmod 600 scadalgeria-firmware.json                          # readable only by the user that runs the client
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
python main.py
```

1. Save the downloaded file next to `main.py` as `scadalgeria-firmware.json`.
2. Make it readable only by the user that runs the client (`chmod 600 scadalgeria-firmware.json`), then run the script.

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
| `Connect failed: …; retrying in …` / `MQTT disconnected: …` | Normal after a network drop or while the server is busy: the client retries by itself, waiting up to 60 s plus a short random delay. |
| `Command rejected: Command expired` | The command arrived after its expiry: check the device clock and the connection quality. |
| `Command rejected: Command requires operator confirmation` | Confirm the command in SCADALGERIA. |
| `Command rejected: Unsupported command address` | The command targets a tag other than `do.output1`. |
| `Telemetry sent` but the tag does not change | `di.input1` exists on this connection as Boolean **Input**, and only one client runs per connection. |
| The client stops at startup with a configuration error | The file is missing, in the wrong place, edited, or from an older version: download it again. |

## 🧩 Source walkthrough

1. **Imports** — paho-mqtt, msgpack, gpiod; TLS and the CSPRNG come from the standard library.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. The key is held in a `Secret` whose `repr()` is `Secret(***)`, so printing `CONFIG` never shows it.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry O(1) command-result cache.
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, CA loaded from memory, hostname verified, password = `mqtt.password`.
6. **Packet codec** — one reused `msgpack.Packer`; strict command-packet decoding.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy.
8. **Commands** — dedupe → validate → actuate → cache → result.
9. **Lifecycle** — connect and reconnect with backoff and jitter, permanent CONNACK failures stop, main loop. A new session drops the unacknowledged packets of the old one and sends the current value.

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
Client.tls_set_context(ctx); Client.username_pw_set(username, password=config_password)
Client.reconnect_delay_set(min_delay=..., max_delay=...)             # paho owns reconnects
Client.drop_out_messages()                                           # on_connect: nothing old is sent again
Client.subscribe(topic, qos=1) -> (rc, mid);  on_subscribe(..., mid, reason_codes, ...)
Client.publish(topic, payload, qos=1, retain=False)
msgpack.Packer(use_bin_type=True, autoreset=True).pack(obj) -> bytes
msgpack.unpackb(payload, raw=False, timestamp=0) -> object
gpiod.request_lines(chip, consumer=..., config={17: LineSettings(...), 27: LineSettings(...)})
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (`PULL_UP`, switch to GND); BCM **27** is the output. `SCADALGERIA_GPIO_CHIP` defaults to `/dev/gpiochip0`; check with `gpioinfo`. Connect only a current-limited LED or an isolated logic input to the output.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
