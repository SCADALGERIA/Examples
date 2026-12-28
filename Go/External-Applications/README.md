# Go · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · Go 1.24+
📄 **Companion source:** [`main.go`](main.go)

Protocol rules and what SCADALGERIA does with each message: [Examples README](../../README.md#the-protocol-in-one-page).

> ℹ️ `External-Applications` examples are software clients that speak the SCADALGERIA Direct Firmware protocol exactly like embedded firmware: they connect over MQTTS, publish telemetry, receive commands and publish command results.

## 🚦 What the snippet demonstrates

```text
GPIO17 switch ──► di.input1 ──► telemetry (on change + heartbeat) ──► SCADALGERIA
GPIO27 output ◄── do.output1 ◄── command ◄────────────────────────── SCADALGERIA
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
mkdir scadalgeria-example && cd scadalgeria-example      # put main.go here
go mod init scadalgeria-example
go get github.com/eclipse/paho.mqtt.golang@v1.5.1 github.com/warthog618/go-gpiocdev@v0.10.0
go mod tidy
go build -o scadalgeria-example .                         # on a PC for the Pi: GOOS=linux GOARCH=arm64 go build -o scadalgeria-example .

chmod 600 scadalgeria-firmware.json                          # readable only by the user that runs the client
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
./scadalgeria-example
```

1. Save the downloaded file next to the binary as `scadalgeria-firmware.json`.
2. Make the file readable only by you (`chmod 600`) and run the program. Stop it with Ctrl+C; it disconnects cleanly and releases the GPIO lines.

Paho v1.5.1 requires Go 1.24 or newer. With an older `go` command the default `GOTOOLCHAIN=auto` downloads a suitable toolchain during `go get`.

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

1. **Imports** — paho.mqtt.golang and go-gpiocdev; TLS, JSON and the CSPRNG come from the standard library.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. `Configuration` implements `String()` and `GoString()`, so `%v`, `%+v` and `%#v` never print the key.
3. **Local digital I/O** — read GPIO17, write GPIO27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry O(1) command-result cache (map + fixed ring).
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, CA loaded from memory, hostname verified, password = `mqtt.password` (the API key).
6. **Packet codec** — fixed telemetry/result shapes appended into reused buffers; commands decoded in place, the Timestamp extension (type -1) is skipped.
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy.
8. **Commands** — dedupe → validate → actuate → cache → result.
9. **Lifecycle** — connect and reconnect with backoff and jitter, permanent CONNACK/SUBACK failures stop, main loop.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| Go | **1.24+** | [go.dev/dl](https://go.dev/dl/) |
| Eclipse Paho MQTT Go | **v1.5.1** | [pkg.go.dev](https://pkg.go.dev/github.com/eclipse/paho.mqtt.golang@v1.5.1) · [release](https://github.com/eclipse-paho/paho.mqtt.golang/releases/tag/v1.5.1) |
| go-gpiocdev | **v0.10.0** | [pkg.go.dev](https://pkg.go.dev/github.com/warthog618/go-gpiocdev@v0.10.0) · [GitHub](https://github.com/warthog618/go-gpiocdev) |

No MessagePack library is needed. The device sends only two fixed MessagePack shapes and receives one, so the file encodes them by appending into reused byte slices and decodes commands in place with a small reader. That keeps the hot path free of reflection and per-message allocations (one exact-size copy per publish, because Paho keeps the payload until PUBACK).

## 🧩 Package APIs used

```go
x509.NewCertPool().AppendCertsFromPEM([]byte(caPem)) bool          // CA from memory
&tls.Config{RootCAs: pool, ServerName: host, MinVersion: tls.VersionTLS12}
mqtt.NewClientOptions().AddBroker("ssl://host:port").SetTLSConfig(cfg)
(*mqtt.ClientOptions).SetClientID(id).SetUsername(user).SetPassword(password) // mqtt.password
(*mqtt.ClientOptions).SetProtocolVersion(4).SetCleanSession(true).SetKeepAlive(60 * time.Second)
(*mqtt.ClientOptions).SetAutoReconnect(false)                        // main.go owns reconnects
mqtt.Client.Connect() -> Token;  token.(*mqtt.ConnectToken).ReturnCode() byte   // 4/5 = stop
mqtt.Client.Subscribe(topic, 1, handler) -> Token;  token.(*mqtt.SubscribeToken).Result()[topic] == 1
mqtt.Client.Publish(topic, 1, false, payload []byte) -> Token
gpiocdev.RequestLine(chip, 17, gpiocdev.AsInput, gpiocdev.WithPullUp, gpiocdev.WithConsumer(...))
gpiocdev.RequestLine(chip, 27, gpiocdev.AsOutput(0), gpiocdev.WithConsumer(...))
(*gpiocdev.Line).Value() (int, error);  (*gpiocdev.Line).SetValue(int) error
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. GPIO **17** is an active-low switch input (`PULL_UP`, switch to GND); GPIO **27** is the output. `SCADALGERIA_GPIO_CHIP` defaults to `/dev/gpiochip0`; depending on the kernel the Pi 5 header can be `gpiochip0` or `gpiochip4`, so check with `gpioinfo`. Connect only a current-limited LED or an isolated logic input to the output.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
