# MicroPython · ESP32 Direct Firmware

🎯 **Target:** ESP32 (ESP32_GENERIC) · MicroPython 1.29.0
📄 **Companion source:** [`main.py`](main.py)

Protocol rules and what SCADALGERIA does with each message: [Examples README](../../README.md#the-protocol-in-one-page).

> ℹ️ This snippet speaks the current SCADALGERIA Direct Firmware protocol: MQTT 3.1.1 over TLS (MQTTS), the API key from the configuration file as the CONNECT password, and MessagePack packet v2. Everything it needs is already frozen into the official MicroPython ESP32 firmware; nothing is installed with `mip`.

## 🚦 What the snippet demonstrates

```text
GPIO4 switch  ──► di.input1  ──► telemetry (on change + heartbeat) ──► SCADALGERIA
GPIO18 output ◄── do.output1 ◄── command ◄────────────────────────── SCADALGERIA
                      │
                      └──► command result ──────────────────────────► SCADALGERIA
```

## ▶️ Flash, upload and run

### Prepare SCADALGERIA

You need a workspace with an active subscription: a free Draft workspace cannot connect devices yet.

1. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/connections-dark.svg"><img src="../../docs/icons/connections-light.svg" width="20" height="20" align="absmiddle" alt="Connections"></picture> **Studio → Connections →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Add connection**: create the connection for this device, or use the one your workspace already has.
2. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/tag-dark.svg"><img src="../../docs/icons/tag-light.svg" width="20" height="20" align="absmiddle" alt="Tag"></picture> **Studio → Explorer →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **New tag**: create `di.input1` (Boolean, Input) and `do.output1` (Boolean, Output), both on this connection.
3. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/api-keys-dark.svg"><img src="../../docs/icons/api-keys-light.svg" width="20" height="20" align="absmiddle" alt="API keys"></picture> **Access → API keys →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/add-dark.svg"><img src="../../docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Create API key**: choose the connection and turn on **Send telemetry**, **Read commands** and **Acknowledge commands**.
4. <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/copy-firmware-dark.svg"><img src="../../docs/icons/copy-firmware-light.svg" width="20" height="20" align="absmiddle" alt="Copy firmware configuration"></picture> **Studio → Connections →** select the connection **→ Copy firmware configuration →** <picture><source media="(prefers-color-scheme: dark)" srcset="../../docs/icons/download-dark.svg"><img src="../../docs/icons/download-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Download JSON**. The file `scadalgeria-firmware.json` already contains the API key.

> [!WARNING]
> `scadalgeria-firmware.json` contains the device's API key: anyone who has the file can connect as this device. Keep it private. Never commit it, share it or copy it to a public place. If it leaks, delete the API key in SCADALGERIA, create a new one and download the configuration again.

### Flash, upload and run

1. Save the downloaded file as `scadalgeria-firmware.json` next to `main.py`.
2. Flash MicroPython 1.29.0 (once per board) and upload the files:

```bash
python -m pip install esptool==5.7.0 mpremote==1.29.0

# Firmware: https://micropython.org/download/ESP32_GENERIC/ (ESP32_GENERIC-20260824-v1.29.0.bin)
esptool.py --port /dev/ttyUSB0 erase_flash
esptool.py --port /dev/ttyUSB0 --baud 460800 write_flash 0x1000 ESP32_GENERIC-20260824-v1.29.0.bin

# Wi-Fi is the surrounding firmware's job: put your own boot.py on the board, e.g.
#   import network
#   wlan = network.WLAN(network.STA_IF); wlan.active(True); wlan.connect("<ssid>", "<password>")
mpremote cp boot.py :

mpremote cp scadalgeria-firmware.json :      # -> /scadalgeria-firmware.json
mpremote cp main.py :                        # runs at every boot
mpremote reset                               # or: mpremote run main.py  (live log)
```

On Windows use the COM port (`--port COM5`); the installed program may be called `esptool` instead of `esptool.py` (see the MicroPython download page). `mpremote` finds the board automatically; pass `connect COM5` / `connect /dev/ttyUSB0` first if several are attached.

Uploading the file as shown is for bench tests; for production units see [Production remarks](#️-production-remarks).

The firmware waits for Wi-Fi and for an NTP time sync before it opens the TLS connection: certificate validation, sequence numbers and command expiry all need UTC time.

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
| TLS or certificate errors, connection attempts that keep failing | The device clock is synchronized, `scadalgeria-firmware.json` is the unmodified download for this connection, and outbound TCP 8883 to `mqtt.scadalgeria.com` is allowed. |
| `Reconnecting in …` / `Retrying in …` | Normal after a network drop or while the server is busy: the client retries by itself, waiting up to 60 s plus a short random delay. |
| `Command rejected: Command expired` | The command arrived after its expiry: check the device clock and the connection quality. |
| `Command rejected: Command requires operator confirmation` | Confirm the command in SCADALGERIA. |
| `Command rejected: Unsupported command address` | The command targets a tag other than `do.output1`. |
| `Telemetry sent` but the tag does not change | `di.input1` exists on this connection as Boolean **Input**, and only one client runs per connection. |
| The client stops at startup with a configuration error | The file is missing, in the wrong place, edited, or from an older version: download it again. |
| Stuck at `Waiting for Wi-Fi (connect it in boot.py)...` or repeated `NTP sync failed` | `boot.py` connects Wi-Fi, and an NTP server is reachable. |

## 🧩 Source walkthrough

1. **Imports** — `umqtt.simple`, `ssl`, `ntptime`, `machine`; all frozen into the firmware.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. Only host/port/CA/username/password/topics/policy are kept, as bytes.
3. **Local digital I/O** — read GPIO4, write GPIO18.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)` with no flash writes (ESP32's 2000 epoch converted to Unix ms); 64-slot ring + dict index for O(1) dedupe.
5. **TLS + MQTT session** — `ssl.SSLContext` with `CERT_REQUIRED`, CA PEM loaded from memory, hostname verified, MQTT 3.1.1, CleanSession, password = `mqtt.password`; waits for Wi-Fi + NTP, then synchronizes the clock every 6 hours.
6. **Packet codec** — in-file MessagePack: the telemetry packet is a fixed bytearray patched in place; results go into one preallocated buffer; the decoder accepts every MessagePack type and skips the Timestamp extension.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, integer token bucket from the copied policy, pending flag instead of a queue.
8. **Commands** — callback parks the payload in a 4-slot inbox; main loop: decode → dedupe → validate → actuate → cache → result.
9. **Lifecycle** — CONNACK 4/5 and SUBACK 0x80 stop; everything else reconnects with 1–60 s backoff + jitter; main loop.

### Why an in-file MessagePack codec?

The device only ever sends two fixed shapes and receives one. A ~200-line codec avoids a third-party package and lets the hot path run without building lists: the telemetry packet is a 48-byte `bytearray` whose Sequence, Timestamp and float64 value are overwritten with `struct.pack_into`. The only per-message allocations left are MicroPython's 64-bit integers (Sequence and Timestamp exceed the 31-bit small-int range). The decoder understands every MessagePack type, skips maps, bin and ext values (the command Timestamp, type -1, arrives as fixext4, fixext8 or ext8 with length 12) and rejects truncated or trailing data.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| MicroPython (ESP32_GENERIC) | **1.29.0** | [download](https://micropython.org/download/ESP32_GENERIC/) · [ssl docs](https://docs.micropython.org/en/v1.29.0/library/ssl.html) |
| umqtt.simple (frozen in 1.29.0) | **1.8.0** | [micropython-lib](https://github.com/micropython/micropython-lib/tree/master/micropython/umqtt.simple) |
| ssl wrapper (frozen in 1.29.0) | **0.2.1** | [micropython-lib](https://github.com/micropython/micropython-lib/tree/master/python-stdlib/ssl) |
| ntptime (frozen in 1.29.0) | **0.2.0** | [micropython-lib](https://github.com/micropython/micropython-lib/tree/master/micropython/net/ntptime) |
| mpremote (host tool) | **1.29.0** | [PyPI](https://pypi.org/project/mpremote/1.29.0/) |
| esptool (host tool) | **5.7.0** | [PyPI](https://pypi.org/project/esptool/5.7.0/) |

## 🧩 Package APIs used

```python
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.verify_mode = ssl.CERT_REQUIRED          # micropython-lib's wrapper defaults to CERT_NONE
ctx.load_verify_locations(cadata=ca_pem)     # PEM bytes accepted as-is (DER also works)
MQTTClient(client_id, host, port=..., user=..., password=..., keepalive=60, ssl=ctx)
MQTTClient.connect(clean_session=True, timeout=20)    # wraps with server_hostname=host; raises MQTTException(code)
MQTTClient.subscribe(topic, qos=1)                    # raises MQTTException(0x80) on refusal
MQTTClient.publish(topic, msg, retain=False, qos=1)   # blocks until PUBACK
MQTTClient.check_msg(); MQTTClient.ping(); MQTTClient.set_callback(cb)
ntptime.settime(); time.time_ns(); time.gmtime(0)     # epoch year 2000 on ESP32
struct.pack_into(">Q", buf, offset, value)
```

## 🔌 Digital I/O target

ESP32: GPIO **4** input with the internal pull-up, switch to GND, active-low (a closed switch is published as `di.input1=1`); GPIO **18** output. Drive only an LED with a resistor or a properly isolated / level-shifted interface from GPIO18.

## 🧠 Memory notes

- `scadalgeria-firmware.json` contains the CA certificate PEM (about 6 KB, three certificates). It is parsed once at boot; only the needed fields are kept, the PEM is handed to mbedTLS (which keeps its own parsed copy) and then released.
- Fixed buffers: the 48-byte telemetry packet, a ~1.2 KB result buffer, a 64-slot result cache and a 4-slot command inbox — nothing grows after boot except short-lived decode objects.
- The TLS session itself (mbedTLS record buffers and handshake) needs far more RAM than the CA; run this on a clean boot and keep large allocations out of the same firmware, or use a board with PSRAM.

## 🛡️ Production remarks

- **Store the file securely on production units.** The configuration file holds the API key in plain text, so anyone with physical access to an unprotected board can read it. Enable ESP32 flash encryption (and secure boot) and keep the file on an encrypted partition: NVS with NVS encryption, or an encrypted file system. On MicroPython this needs a firmware build with flash encryption enabled; the stock firmware stores files unencrypted. Never keep it in source control or on an unencrypted file system. Give each device its own API key.
- NTP is mandatory: TLS validation, sequence numbers and command expiry depend on UTC time. `ntptime` uses `pool.ntp.org` by default; set `ntptime.host` for a private server. The clock is synchronized at boot and every 6 hours. A failed request is tried again after 5 minutes and the session stays open; the loop pauses briefly while it waits for DNS and NTP.
- `umqtt.simple` blocks while it waits for a PUBACK, and its sockets have no read timeout after the connect. Run a `machine.WDT` in production so a stalled link resets the board.
- `umqtt.simple` never wraps its 16-bit packet id. The snippet resets it before it reaches the limit (`prepare_packet_id`); keep that call before every publish and subscribe you add.
- `umqtt.simple` only reports a SUBACK refusal (0x80); it does not expose the granted QoS.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
