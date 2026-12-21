<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/scadalgeria-wordmark-dark.svg">
    <img src="docs/scadalgeria-wordmark-light.svg" alt="SCADALGERIA" width="360">
  </picture>
</p>

# Direct Firmware examples

Single-file reference clients that connect a device or an application **directly** to SCADALGERIA. Each one sends telemetry, receives commands and returns command results over **MQTTS**.

Want to try a connection before writing code? Use the [Client Emulator](https://github.com/SCADALGERIA/Client-Emulator).

## 1. Prepare SCADALGERIA

| | Step |
|---|---|
| <img src="docs/icons/connections.svg" width="20" alt="Connections"> | **Project → Connections → Add connection**: create a Direct Firmware connection. |
| <img src="docs/icons/tags.svg" width="20" alt="Tags"> | **Tags**: create the tags the device publishes (Input) and receives (Output) on that connection. |
| <img src="docs/icons/api-keys.svg" width="20" alt="API Keys"> | **Access → API Keys → Create API key**: pick the connection and the scopes **Send telemetry**, **Read commands** and **Acknowledge commands**. Keep the secret safe. |
| <img src="docs/icons/copy-firmware.svg" width="20" alt="Copy firmware configuration"> | **Connections → your connection → Copy firmware configuration**, then <img src="docs/icons/download.svg" width="14" alt=""> **Download JSON** (or <img src="docs/icons/copy.svg" width="14" alt=""> **Copy**). |

## 2. The downloaded file

`scadalgeria-firmware.json` holds everything the device needs except the secret:

```json
{
  "schema": "scadalgeria.direct-firmware.provisioning",
  "schemaVersion": 3,
  "mqtt": {
    "host": "mqtt.scadalgeria.com",
    "port": 8883,
    "caCertificatePem": "-----BEGIN CERTIFICATE-----\n...",
    "username": "<copied>",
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

- `sourceAddress` appears only when the tag has a physical binding.
- **The API-key secret is never in this file.** Give it to the device separately (environment variable, secure storage, NVS…).
- The file contains no secret but does contain your topics and tag addresses, so keep real copies private.

## 3. The protocol in one page

| Item | Rule |
|---|---|
| Transport | MQTT **3.1.1**, `CleanSession=true`, keep-alive 60 s, over **TLS 1.2+** |
| Trust | Only the copied `caCertificatePem`, with the hostname checked; never plaintext, never "insecure" |
| Login | username = copied `mqtt.username`, **password = API-key secret** |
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
| Json | `ValStr`, valid JSON text | `"{\"mode\":\"auto\"}"` |

Quality: `192` Good, `64` Uncertain, `0` Bad. `TsUnixMs = 0` lets SCADALGERIA stamp the time it receives the value.

## What SCADALGERIA does with each message

A PUBACK only means the broker **received** a packet. Whether it was **accepted** is below. Every row is a final outcome; nothing else can happen.

### Connecting

| Situation | The device receives | Do this |
|---|---|---|
| Correct secret, active key, right connection | CONNACK 0, then SUBACK QoS 1 for the commands topic | You are online |
| Wrong secret | CONNACK 4 | Stop; fix the secret |
| Key unknown, revoked or expired, bound to another connection, IP not allowed, or connection disabled | CONNACK 5 | Stop; fix the key or connection |
| ClientId empty or longer than 128 bytes, or CleanSession=false | CONNACK 2 | Stop; fix the client |
| Not MQTT 3.1.1 | CONNACK 1 | Stop; use MQTT 3.1.1 |
| Service busy, or a 60 s cooldown after a telemetry flood | CONNACK 3 | Retry with backoff |
| Subscribing to any other topic, or the key lacks **Read commands** | SUBACK 0x80, connection closed | Stop; fix the topic or key |
| Another client connects for the same connection | The older connection is closed | Run one client per connection |

### Telemetry

| What the device publishes | Result |
|---|---|
| Valid batch, within the policy | Accepted; values stored; connection shown online |
| Valid batch above the policy rate | Acknowledged and discarded. After 15 discarded batches in a row: connection closed and a 60 s cooldown |
| Batch with an unknown address, wrong data type, both or neither value, bad quality, or too many frames | Acknowledged; the whole batch is discarded |
| `TransmitTimestampUnixMs` more than 60 s from the platform clock | Acknowledged and discarded (keep the clock synchronized) |
| `Sequence` not newer than one already accepted | Acknowledged and discarded |
| Unreadable packet, wrong version, more than 1 MiB, or wrong topic | Connection closed, no PUBACK |
| A `Sequence` reused with different bytes | Connection closed, no PUBACK |
| Nothing accepted for `heartbeatTimeoutSeconds` | Connection shown as **Heartbeat timed out** until the next accepted packet |

### Commands

| What the device does | What SCADALGERIA shows |
|---|---|
| Replies `Success = true` | Succeeded; the tag takes the new value |
| Replies `Success = false` with a reason | Failed; the reason is recorded |
| Sends no result before the command's `Expiry` | Unknown (delivered, no reply) |
| Is offline until `Expiry` | Expired (never delivered) |
| Replies after `Expiry` | Ignored |

Until a result arrives, the same command is delivered again about every 30 s until it expires. Always answer a repeated `Id` with the **same** result, without acting twice. Command results are never rate limited.

## 4. Choose an example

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

## 5. One familiar layout

Every file follows the same nine steps, so you can compare languages side by side:

1. Imports
2. Configuration file and secret
3. Local inputs and outputs
4. Sequence and command-result cache
5. TLS and MQTT session
6. MessagePack packet
7. Telemetry: on change, heartbeat and rate limit
8. Commands: deduplicate, validate, act and reply
9. Start-up and reconnect

The examples do constant work per message, use bounded memory and reuse buffers on the hot path.

## ⚠️ Hardware safety

The GPIO examples use a low-voltage switch and a current-limited LED. Never connect field voltage, relay coils, motors or other inductive loads directly to a microcontroller or Raspberry Pi pin; use properly rated isolation and drivers.

These are reference snippets, not finished products. Your application still owns network set-up, secret storage, supervision, watchdogs, updates and diagnostics.

<sub>Icons: [Lucide](https://lucide.dev) (ISC), as used in the SCADALGERIA interface.</sub>
