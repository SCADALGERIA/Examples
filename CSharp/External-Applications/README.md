# C# · Raspberry Pi 5 Direct Firmware

🎯 **Target:** Raspberry Pi 5 · Linux · .NET 10 LTS
📄 **Companion source:** [`Program.cs`](Program.cs)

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

`Program.cs` is a single top-level-statements file. Drop it into a plain console project:

```bash
dotnet new console -n ScadalgeriaDevice --framework net10.0
cd ScadalgeriaDevice
dotnet add package MQTTnet --version 5.2.0.1603
dotnet add package MessagePack --version 3.1.12
dotnet add package System.Device.Gpio --version 4.2.0
cp ../Program.cs Program.cs                                  # replace the template file

chmod 600 scadalgeria-firmware.json                          # readable only by the user that runs the client
export SCADALGERIA_CONFIG_FILE=scadalgeria-firmware.json     # optional, this is the default
dotnet run
```

1. Save the downloaded file in the project folder as `scadalgeria-firmware.json`.
2. Make the file readable only by you (`chmod 600`) and run the project. `Ctrl+C` / `SIGTERM` stops it cleanly.

The default console template enables implicit usings and nullable reference types; the file relies on both. The same project also builds unchanged with the .NET 11 SDK.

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

1. **Imports** — MQTTnet, MessagePack, System.Device.Gpio; TLS, X.509, JSON and the CSPRNG come from .NET.
2. **Configuration file** — validate the v4 JSON once; the API key is `mqtt.password`, which must be 1 to 512 characters with no line breaks. The `ScadalgeriaConfiguration` record overrides `ToString()` so the key is never printed.
3. **Local digital I/O** — read BCM17, write BCM27.
4. **Sequence + result cache** — `seq = max(lastSeq + 1, unixMs)`, 64-entry command-result cache (Dictionary + fixed ring, O(1) lookup and eviction).
5. **TLS + MQTT session** — MQTT 3.1.1, CleanSession, keep-alive 60 s, password = `mqtt.password` (the API key). The CA is loaded from memory; the server chain is built against **only** that CA (`X509ChainTrustMode.CustomRootTrust`) and a host-name mismatch is refused.
6. **Packet codec** — `MessagePackWriter` into one reused `ArrayBufferWriter<byte>`, two reused `MqttApplicationMessage` objects; commands are read with a `MessagePackReader` directly over the received payload (Timestamp extension and unknown fields are skipped).
7. **Telemetry** — on change, heartbeat every `heartbeatTimeoutSeconds / 2`, token bucket from the copied policy with a single "pending" flag.
8. **Commands** — dedupe → validate → actuate → cache → result.
9. **Lifecycle** — the main loop connects, checks SUBACK = QoS 1, reconnects with 1–60 s backoff + jitter; CONNACK 4/5 or a refused subscription stop the client.

## 📦 Runtime and package versions

| Component | Version | Documentation |
|---|---:|---|
| .NET | **10.0 LTS** (runtime 10.0.16 / SDK 10.0.405) | [.NET 10 downloads](https://dotnet.microsoft.com/download/dotnet/10.0) |
| MQTTnet | **5.2.0.1603** | [NuGet](https://www.nuget.org/packages/MQTTnet/5.2.0.1603) · [project](https://github.com/dotnet/MQTTnet) |
| MessagePack | **3.1.12** | [NuGet](https://www.nuget.org/packages/MessagePack/3.1.12) · [project](https://github.com/MessagePack-CSharp/MessagePack-CSharp) |
| System.Device.Gpio | **4.2.0** | [NuGet](https://www.nuget.org/packages/System.Device.Gpio/4.2.0) · [docs](https://learn.microsoft.com/dotnet/api/system.device.gpio) |

## 🧩 Package APIs used

```csharp
new X509Certificate2Collection().ImportFromPem(caPem)                // CA from memory
new X509Chain { ChainPolicy = { TrustMode = CustomRootTrust, CustomTrustStore = { ca... } } }.Build(cert)
new MqttClientOptionsBuilder()
    .WithTcpServer(host, port)
    .WithTlsOptions(o => o.UseTls().WithTargetHost(host)
        .WithSslProtocols(SslProtocols.Tls12 | SslProtocols.Tls13)
        .WithCertificateValidationHandler(args => ...))             // SslPolicyErrors + own chain
    .WithProtocolVersion(MqttProtocolVersion.V311)
    .WithClientId(clientId).WithCredentials(username, password)            // mqtt.username, mqtt.password
    .WithCleanSession(true).WithKeepAlivePeriod(TimeSpan.FromSeconds(60))
    .Build()
IMqttClient.ConnectAsync(options, ct) -> MqttClientConnectResult.ResultCode
IMqttClient.SubscribeAsync(options, ct) -> Items[0].ResultCode == GrantedQoS1
IMqttClient.PublishAsync(MqttApplicationMessage { Payload = ReadOnlySequence<byte> }, ct)
new MessagePackWriter(IBufferWriter<byte>).WriteArrayHeader / Write / WriteString(utf8) / WriteNil / Flush
new MessagePackReader(ReadOnlySequence<byte>).ReadArrayHeader / NextMessagePackType / ReadString / Skip
GpioController.OpenPin(17, PinMode.InputPullUp); GpioController.OpenPin(27, PinMode.Output)
GpioController.Read(pin) -> PinValue; GpioController.Write(pin, PinValue.High | PinValue.Low)
```

## 🔌 Digital I/O target

Raspberry Pi 5 / Raspberry Pi OS 64-bit. BCM **17** is an active-low switch input (`InputPullUp`, switch to GND); BCM **27** is the output. `di.input1=1` means the switch is asserted/closed. Connect only a current-limited LED or an isolated logic input to the output.

## 🛡️ Production remarks

- The configuration file contains the API key: keep it readable only by the account that runs the client, and never put it in git, logs or images.
- Keep the clock synchronized (NTP): TLS validation, sequence numbers and command expiry depend on it.
- The command-result cache is in RAM. That is safe for this idempotent set-state output; a non-idempotent actuator needs a durable command journal.
- Run one client per connection: when a second client connects with the same API key, it takes over and the first one is disconnected.
- A successful PUBACK proves MQTT delivery only. Check the tag value in SCADALGERIA to confirm the platform accepted the data.
