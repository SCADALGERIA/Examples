<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/scadalgeria-wordmark-dark.svg">
    <img src="docs/scadalgeria-wordmark-light.svg" alt="SCADALGERIA" width="360">
  </picture>
</p>

# Direct Firmware examples

Single-file clients that connect a device or an application **directly** to SCADALGERIA. Each one sends telemetry, receives commands and returns command results over **MQTTS**, using one configuration file downloaded from SCADALGERIA.

Want to try a connection before writing code? Use the [Client Emulator](https://github.com/SCADALGERIA/Client-Emulator).

[SCADALGERIA](https://scadalgeria.com) is a cloud SCADA and Industrial IoT platform for real-time supervision and control. [Create your workspace](https://app.scadalgeria.com/auth/register) · [Open the app](https://app.scadalgeria.com) · [Documentation](https://docs.scadalgeria.com)

## Prepare SCADALGERIA

You need a workspace with an active subscription: a free Draft workspace cannot connect devices yet.

1. <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/connections-dark.svg"><img src="docs/icons/connections-light.svg" width="20" height="20" align="absmiddle" alt="Connections"></picture> **Studio → Connections →** <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/add-dark.svg"><img src="docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Add connection**: create the connection for this device, or use the one your workspace already has.
2. <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/tag-dark.svg"><img src="docs/icons/tag-light.svg" width="20" height="20" align="absmiddle" alt="Tag"></picture> **Studio → Explorer →** <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/add-dark.svg"><img src="docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **New tag**: create the tags the device publishes (**Input**) and receives (**Output**), each on this connection. The tag **Address** is the `address` the device uses on the wire.
3. <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/api-keys-dark.svg"><img src="docs/icons/api-keys-light.svg" width="20" height="20" align="absmiddle" alt="API keys"></picture> **Access → API keys →** <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/add-dark.svg"><img src="docs/icons/add-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Create API key**: choose the connection and turn on **Send telemetry**, **Read commands** and **Acknowledge commands**.
4. <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/copy-firmware-dark.svg"><img src="docs/icons/copy-firmware-light.svg" width="20" height="20" align="absmiddle" alt="Copy firmware configuration"></picture> **Studio → Connections →** select the connection **→ Copy firmware configuration →** <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/download-dark.svg"><img src="docs/icons/download-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Download JSON**. The file `scadalgeria-firmware.json` already contains the API key.

> [!WARNING]
> `scadalgeria-firmware.json` contains the device's API key: anyone who has the file can connect as this device. Keep it private. Never commit it, share it or copy it to a public place. If it leaks, delete the API key in SCADALGERIA, create a new one and download the configuration again.

## The configuration file

`scadalgeria-firmware.json` holds everything the device needs, including the API key:

```json
{
  "schema": "scadalgeria.direct-firmware.provisioning",
  "schemaVersion": 4,
  "device": { "connectionName": "pump-station-1", "projectName": "Water treatment", "apiKeyName": "Pump station 1" },
  "mqtt": {
    "host": "mqtt.scadalgeria.com",
    "port": 8883,
    "caCertificatePem": "-----BEGIN CERTIFICATE-----\n...",
    "username": "<copied>",
    "password": "<API key>",
    "topics": { "telemetry": "<copied>", "commands": "<copied>", "commandResults": "<copied>" }
  },
  "telemetryPolicy": {
    "sustainedBatchesPerSecond": 1,
    "burstCapacity": 3,
    "maxOrdinaryFramesPerBatch": 50,
    "heartbeatTimeoutSeconds": 60
  },
  "tags": [
    { "address": "di.input1", "dataType": "Boolean", "direction": "Input" },
    { "address": "do.output1", "dataType": "Boolean", "direction": "Output", "sourceAddress": "GPIO27" }
  ]
}
```

| Field | Meaning |
|---|---|
| `schemaVersion` | Always `4`. The examples refuse any other version: download the file again. |
| `device` | Names of the connection, project and API key, for display only. A name may be missing. |
| `mqtt.password` | The API key, 1 to 512 characters with no line breaks. It is the MQTT CONNECT password. The examples refuse any other value and never print it. |
| `sourceAddress` | Present only when the tag has a physical binding. |

- <picture><source media="(prefers-color-scheme: dark)" srcset="docs/icons/copy-dark.svg"><img src="docs/icons/copy-light.svg" width="20" height="20" align="absmiddle" alt=""></picture> **Copy** in the same dialog copies the same content, if you prefer to paste it into a file yourself.
- Use the file as downloaded. Do not edit it.
- Store it where only the client can read it (for example `chmod 600` on Linux). Never commit it to git or print it in logs.
- On ESP32 production units, enable flash encryption and keep the file on an encrypted partition (see the Production remarks of each ESP32 example).
- When you replace or delete the API key in SCADALGERIA, download the file again.

## The protocol in one page

| Item | Rule |
|---|---|
| Transport | MQTT **3.1.1**, `CleanSession=true`, keep-alive 60 s, over **TLS 1.2+** |
| Trust | Only `mqtt.caCertificatePem` from the file, with the hostname checked; never plaintext, never "insecure" |
| Login | username = `mqtt.username`, password = `mqtt.password` (the API key) |
| ClientId | Random per running instance, ≤ 128 bytes (e.g. `scada-<16 hex>`) |
| Subscribe | Only `topics.commands`, QoS 1, right after CONNACK |
| Publish | QoS 1, retain off |
| Packet | MessagePack `[ 2, Sequence, TransmitTimestampUnixMs, Body ]`, ≤ 1 MiB; Body is nested MessagePack, not bytes |
| Sequence | Keeps increasing for the life of the device: `seq = max(lastSeq + 1, unixMs)` needs no storage when the clock is synchronized |
| Telemetry body | `[ Frames, null, 1 ]`, frame = `[ Address, ValNum \| null, ValStr \| null, TsUnixMs, Quality ]` |
| Command body | `[ Id, TagAddress, Value, Timestamp, Expiry, LeasedUntil, TraceId, RequiresConfirmation, Confirmed, 2 ]` |
| Result body | `[ CommandId, Success, ErrorMessage \| null, Data \| null, 1 ]` |
| Rate | Respect `sustainedBatchesPerSecond` and `burstCapacity` (token bucket) |
| Liveness | Publish at least every `heartbeatTimeoutSeconds / 2`; an empty `Frames` array is a valid heartbeat |
| Reconnect | Exponential backoff with jitter (1 s … 60 s); CONNACK 4 or 5 will not fix itself, so stop |

| Data type | Field | Example |
|---|---|---|
| Float | `ValNum` | `42.5` |
| Integer | `ValNum` (whole number) | `7` |
| Boolean | `ValNum` 0 or 1 | `1` |
| String | `ValStr` | `"Batch B-7"` |
| DateTime | `ValStr`, ISO-8601 UTC | `"2026-12-21T10:00:00.000Z"` |
| Json | `ValStr`, JSON text of an object or array | `"{\"mode\":\"auto\"}"` |

Quality: `192` Good, `64` Uncertain, `0` Bad. `TsUnixMs = 0` lets SCADALGERIA stamp the time it receives the value.

## What SCADALGERIA does with each message

A PUBACK only means the broker **received** a packet. Whether it was **accepted** is below.

### Connecting

| Situation | The device receives | Do this |
|---|---|---|
| Valid, active API key for this connection | CONNACK 0, then SUBACK QoS 1 for the commands topic | You are online |
| The API key does not match the username in the file (the file was edited or damaged) | CONNACK 4 | Stop; download the configuration again |
| Key deleted, replaced, revoked or expired, bound to another connection, IP not allowed, connection disabled, or no active subscription | CONNACK 5 | Stop; fix the key, connection or subscription, then download the configuration again |
| ClientId empty or longer than 128 bytes, or CleanSession=false | CONNACK 2 | Stop; fix the client |
| Not MQTT 3.1.1 | CONNACK 1 | Stop; use MQTT 3.1.1 |
| Service busy, or a 60 s cooldown after a telemetry flood | CONNACK 3 | Retry with backoff |
| Subscribing to any other topic, or the key lacks **Read commands** | Connection closed, normally before the SUBACK 0x80 arrives | Fix the topic or key: retrying cannot help |
| Another client connects for the same connection | The older connection is closed | Run one client per connection |

### Telemetry

| What the device publishes | Result |
|---|---|
| Valid batch, within the policy | Accepted; the tags take the new values; connection shown as **Connected** |
| Valid batch above the policy rate | Acknowledged and discarded. After 15 discarded batches in a row: connection closed and a 60 s cooldown |
| Batch with an unknown or repeated address, wrong data type, a value outside the tag's engineering range, a String over 8,192 characters, a Json over 64 KiB, both or neither value, bad quality, or too many frames | Acknowledged; the whole batch is discarded |
| `TransmitTimestampUnixMs` more than 60 s from the platform clock | Acknowledged and discarded (keep the clock synchronized) |
| `Sequence` already used, or 64 or more below the highest one accepted | Acknowledged and discarded |
| Unreadable packet, wrong version, more than 1 MiB, wrong topic, or a key without **Send telemetry** | Connection closed, no PUBACK |
| Any packet while the service restarts | Connection closed, no PUBACK; send the newest values after reconnecting |
| Nothing accepted for `heartbeatTimeoutSeconds` | Connection shown as **Offline** until the next accepted packet |

### Commands

| What the device does | What SCADALGERIA shows |
|---|---|
| Replies `Success = true` | **Equipment reported success**, or **Command confirmed** when the control has a feedback tag; the tag takes the new value |
| Replies `Success = false` with a reason | **Command failed**; the reason is recorded |
| Sends no result before the command's `Expiry` | **Command outcome not confirmed** (delivered, no reply) |
| Is offline until `Expiry` | **Command outcome not confirmed** (never delivered) |
| Replies after `Expiry` | Ignored |

Until a result arrives, the same command is delivered again about every 30 s until it expires. Always answer a repeated `Id` with the **same** result, without acting twice. Command results are never rate limited, but the 60 s clock rule above applies to them too. The connection is closed with no PUBACK when a result reuses a `Sequence` with different bytes, when a second, different result is sent for the same `Id`, or when the key lacks **Acknowledge commands**. Take a new `Sequence` for every packet.

## Choose an example

| Language | Target | Example |
|---|---|---|
| C | ESP32 / ESP-IDF | [`C/ESP32-ESP-IDF`](C/ESP32-ESP-IDF/) |
| C | Raspberry Pi / Linux | [`C/External-Applications`](C/External-Applications/) |
| C++ | ESP32 / Arduino | [`CPP/ESP32-Arduino`](CPP/ESP32-Arduino/) |
| C++ | ESP32 / ESP-IDF | [`CPP/ESP32-ESP-IDF`](CPP/ESP32-ESP-IDF/) |
| C++ | Raspberry Pi / Linux | [`CPP/External-Applications`](CPP/External-Applications/) |
| C# | Raspberry Pi / Linux | [`CSharp/External-Applications`](CSharp/External-Applications/) |
| Go | Raspberry Pi / Linux | [`Go/External-Applications`](Go/External-Applications/) |
| Java | Raspberry Pi / Linux | [`Java/External-Applications`](Java/External-Applications/) |
| JavaScript | Raspberry Pi / Node.js | [`JavaScript/External-Applications`](JavaScript/External-Applications/) |
| MicroPython | ESP32 | [`MicroPython/ESP32`](MicroPython/ESP32/) |
| Python | Raspberry Pi / Linux | [`Python/External-Applications`](Python/External-Applications/) |
| Rust | Raspberry Pi / Linux | [`Rust/External-Applications`](Rust/External-Applications/) |
| TypeScript | Raspberry Pi / Node.js | [`TypeScript/External-Applications`](TypeScript/External-Applications/) |

Every example runs the same small loop: a switch on a digital input is published as `di.input1`, and commands to `do.output1` drive an LED output.

## One familiar layout

Every file follows the same nine steps, so you can compare languages side by side:

1. Imports
2. Configuration file
3. Local inputs and outputs
4. Sequence and command-result cache
5. TLS and MQTT session
6. MessagePack packet
7. Telemetry: on change, heartbeat and rate limit
8. Commands: deduplicate, validate, act and reply
9. Start-up and reconnect

The examples do constant work per message, use bounded memory and reuse buffers on the hot path.

## Hardware safety

The GPIO examples use a low-voltage switch and a current-limited LED. Never connect field voltage, relay coils, motors or other inductive loads directly to a microcontroller or Raspberry Pi pin; use properly rated isolation and drivers.

These are reference snippets, not finished products. Your application still owns network set-up, secure storage of the configuration file, supervision, watchdogs, updates and diagnostics.
