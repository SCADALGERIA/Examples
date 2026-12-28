# Rust · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · Rust stable (built with 1.100.1)
📄 **Companion source:** [`main.rs`](main.rs)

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

The repository keeps one source file per example, so create the Cargo project around it:

```bash
sudo apt install build-essential          # C compiler for the rustls crypto backend (aws-lc-rs)
cargo new scadalgeria-example && cd scadalgeria-example
cp /path/to/Examples/Rust/External-Applications/main.rs src/main.rs
cargo add rumqttc@0.25.1 rmp@0.8.15 serde_json@1.0.157 rand@0.10.5 rppal@0.22.1
cargo build --release

chmod 600 scadalgeria-firmware.json                          # readable only by the user that runs the client
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
./target/release/scadalgeria-example
```

Equivalent `Cargo.toml` dependencies:

```toml
[dependencies]
rumqttc = "0.25.1"      # default feature "use-rustls" = TLS via rustls
rmp = "0.8.15"
serde_json = "1.0.157"
rand = "0.10.5"
rppal = "0.22.1"
```

1. Save the downloaded file in the working directory as `scadalgeria-firmware.json`.
2. Make the file readable only by you (`chmod 600`) and run the binary. Access to `/dev/gpiomem` requires the user to be in the `gpio` group (default on Raspberry Pi OS).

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

1. **Imports** — rumqttc (MQTT 3.1.1 over rustls), rmp, serde_json, rand, rppal.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks; one random `scada-<16 hex>` ClientId per process. `Configuration` has a hand-written `Debug` that hides the key.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry O(1) command-result cache (`HashMap` + `VecDeque`, preallocated).
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, CA loaded from memory, hostname verified, password = `mqtt.password` (the API key), 1 MiB packet limit.
6. **Packet codec** — the fixed telemetry/result shapes are written straight into one reused `Vec<u8>` with `rmp::encode`; commands are decoded in place (borrowed strings, fixed 10-field array, timestamp extension skipped).
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy, a single pending flag.
8. **Commands** — dedupe → validate → actuate → cache → result.
9. **Lifecycle** — one loop drives rumqttc; CONNACK 4/5 and a refused SUBACK stop, other failures back off 1 s → 60 s with jitter.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| Rust | **stable** (built with 1.100.1) | [rust-lang.org](https://www.rust-lang.org/tools/install) |
| rumqttc | **0.25.1** | [crates.io](https://crates.io/crates/rumqttc/0.25.1) · [docs.rs](https://docs.rs/rumqttc/0.25.1/rumqttc/) |
| rmp | **0.8.15** | [crates.io](https://crates.io/crates/rmp/0.8.15) · [docs.rs](https://docs.rs/rmp/0.8.15/rmp/) |
| serde_json | **1.0.157** | [crates.io](https://crates.io/crates/serde_json/1.0.157) · [docs.rs](https://docs.rs/serde_json/1.0.157/serde_json/) |
| rand | **0.10.5** | [crates.io](https://crates.io/crates/rand/0.10.5) · [docs.rs](https://docs.rs/rand/0.10.5/rand/) |
| rppal | **0.22.1** | [crates.io](https://crates.io/crates/rppal/0.22.1) · [docs.rs](https://docs.rs/rppal/0.22.1/rppal/) |

- `rmp` low-level functions encode and decode the fixed packet shapes, so no value tree is built per message.
- rumqttc's default `use-rustls` feature pulls rustls 0.23 with the aws-lc-rs provider; it needs a C compiler at build time (on the Pi install `build-essential`, and add `cmake` if the aws-lc-sys build asks for it).

## 🧩 Package APIs used

```rust
MqttOptions::new(client_id, host, port)
MqttOptions::set_clean_session(true); set_keep_alive(60 s); set_credentials(username, password)   // mqtt.password
MqttOptions::set_max_packet_size(1_048_576, 1_048_576)
MqttOptions::set_transport(Transport::tls_with_config(TlsConfiguration::Simple { ca: pem_bytes, alpn: None, client_auth: None }))
Client::new(options, 16) -> (Client, Connection)
Client::subscribe(topic, QoS::AtLeastOnce);  Incoming::SubAck(..).return_codes == [SubscribeReasonCode::Success(QoS::AtLeastOnce)]
Client::try_publish(topic, QoS::AtLeastOnce, false, payload)
Connection::recv() / Connection::recv_timeout(Duration)
ConnectionError::ConnectionRefused(ConnectReturnCode::BadUserNamePassword | NotAuthorized)

rmp::encode::{write_array_len, write_pfix, write_uint, write_f64, write_str, write_nil, write_bool}(&mut Vec<u8>, ..)
rmp::decode::{read_array_len, read_nil, read_bool, read_int, read_f32, read_f64, read_ext_meta}(&mut &[u8])
rmp::decode::read_str_from_slice(&[u8]) -> (&str, &[u8])

Gpio::new()?.get(17)?.into_input_pullup();  Gpio::new()?.get(27)?.into_output_low()
InputPin::is_low();  OutputPin::set_high() / set_low()
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (`PULL_UP`, switch to GND); BCM **27** is the output. `di.input1=1` means the switch is asserted/closed. Connect only a current-limited LED or an isolated logic input to the output; never an industrial load directly.

## ⚡ Performance notes

- Configuration, topics and the TLS trust anchor are resolved once at startup.
- Every per-message step is O(1): sequence, token bucket, cache lookup/insert/evict, input read.
- The encoder reuses one buffer; the decoder allocates nothing. rumqttc owns each outgoing publish, so it makes one copy of the topic and payload per publish.
- Memory is bounded: 64 cached results, error messages ≤ 256 characters, command Id ≤ 128 bytes, no telemetry queue (latest value wins), rumqttc request channel of 16.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
