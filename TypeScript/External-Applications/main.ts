/**
 * SCADALGERIA Direct Firmware example — Raspberry Pi 5 / TypeScript (Node.js)
 *
 * This single file demonstrates the complete device-side lifecycle of the
 * current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
 * packet v2):
 *
 *   1. Load the firmware configuration file (schema v4); it already contains the API key.
 *   2. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the
 *      copied CA.
 *   3. Authenticate with the CONNECT password (the API key from the file).
 *   4. Subscribe to the exact commands topic at QoS 1.
 *   5. Publish the digital input on change and as a heartbeat, within the
 *      copied telemetry policy.
 *   6. Receive a digital-output command, deduplicate and validate it, apply it,
 *      and publish the command result.
 *   7. Reconnect with exponential backoff and jitter.
 *
 * Hardware used by the snippet:
 *
 *   BCM17 -> active-low digital input -> SCADALGERIA tag "di.input1"
 *   BCM27 -> digital output          <- SCADALGERIA tag "do.output1"
 *
 * This is a protocol + GPIO reference, not a complete deployment. The
 * surrounding application owns service management, watchdogs, network
 * provisioning, OTA, secure storage of the configuration file, and production
 * diagnostics.
 */


// ============================================================================
// STEP 1 OF 9 — IMPORTS AND TARGET NOTES
//
//   mqtt              -> MQTT 3.1.1 over TLS (MQTT.js)
//   @msgpack/msgpack  -> SCADALGERIA MessagePack packets
//   rpi-io            -> Raspberry Pi 5 GPIO character-device access
//
// TLS, the CSPRNG and file access come from Node.js itself.
// The file is an ES module (package.json "type": "module") written with
// erasable TypeScript only, so Node.js runs it directly (node main.ts) and
// tsc --noEmit type-checks it.
// ============================================================================

import { randomBytes } from "node:crypto";
import { readFileSync } from "node:fs";

import type { ConnectionOptions } from "node:tls";

import mqtt, { type IClientOptions } from "mqtt";
import { Decoder, Encoder } from "@msgpack/msgpack";
// @ts-expect-error rpi-io ships no TypeScript declarations; it is typed below.
import { RIO as UntypedRIO } from "rpi-io";

// The four rpi-io calls this file uses (see the rpi-io API reference).
interface RioLine {
  read(): number;
  write(value: 0 | 1): void;
  close(): void;
}
type RioConstructor = new (
  line: number,
  mode: "input" | "output",
  options: { bias?: "disable" | "pull-up" | "pull-down"; value?: 0 | 1 },
) => RioLine;
const RIO = UntypedRIO as RioConstructor;


// ============================================================================
// STEP 2 OF 9 — FIRMWARE CONFIGURATION FILE (schema v4)
//
//   Connections → your connection → Copy firmware configuration → Download JSON
//   saves "scadalgeria-firmware.json":
//
//       mqtt.host / mqtt.port / mqtt.caCertificatePem
//       mqtt.username / mqtt.password (the API key)
//       mqtt.topics.telemetry / commands / commandResults
//       telemetryPolicy.sustainedBatchesPerSecond / burstCapacity /
//                       maxOrdinaryFramesPerBatch / heartbeatTimeoutSeconds
//       tags[] = { address, dataType, direction [, sourceAddress] }
//
// The file contains the API key, so keep it private: never commit, log or share it.
// ============================================================================

const CONFIG_FILE = process.env.SCADALGERIA_CONFIG_FILE || "scadalgeria-firmware.json";
const CONFIG_SCHEMA = "scadalgeria.direct-firmware.provisioning";
const CONFIG_SCHEMA_VERSION = 4;

const INPUT_TAG_ADDRESS = "di.input1";
const OUTPUT_TAG_ADDRESS = "do.output1";

type JsonObject = Record<string, unknown>;

interface FirmwareConfiguration {
  host: string;
  port: number;
  caPem: string;
  username: string;
  readonly password: string; // the API key; non-enumerable, so console.log never shows it
  telemetryTopic: string;
  commandsTopic: string;
  resultsTopic: string;
  batchesPerSecond: number;
  burstCapacity: number;
  maxFramesPerBatch: number;
  heartbeatSeconds: number;
}

function objectOrEmpty(value: unknown): JsonObject {
  return value !== null && typeof value === "object" && !Array.isArray(value) ? (value as JsonObject) : {};
}

function requireText(object: JsonObject, key: string): string {
  const value = object[key];
  if (typeof value !== "string" || value.length === 0) {
    throw new Error(`Copied configuration field '${key}' is missing or empty; download the configuration again`);
  }
  return value;
}

// SCADALGERIA API keys are 1 to 512 characters with no line breaks; the broker
// receives the value verbatim as the MQTT CONNECT password.
const PASSWORD_MAX_CHARACTERS = 512;

function requirePassword(object: JsonObject): string {
  const value = object.password;
  if (typeof value !== "string" || value.length === 0 || value.length > PASSWORD_MAX_CHARACTERS || /[\r\n\0]/.test(value)) {
    throw new Error("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
  }
  return value;
}

function requirePositiveInteger(object: JsonObject, key: string): number {
  const value = object[key];
  if (typeof value !== "number" || !Number.isSafeInteger(value) || value <= 0) {
    throw new Error(`Copied configuration field '${key}' must be a positive integer`);
  }
  return value;
}

function requireTag(tags: readonly unknown[], address: string, direction: "Input" | "Output"): void {
  const matches = tags.map(objectOrEmpty).filter((tag) => tag.address === address);
  const tag = matches[0];
  if (matches.length !== 1 || tag?.dataType !== "Boolean" || tag.direction !== direction) {
    throw new Error(`Configuration must contain exactly one Boolean/${direction} tag '${address}'`);
  }
}

function loadConfiguration(): FirmwareConfiguration {
  const document = objectOrEmpty(JSON.parse(readFileSync(CONFIG_FILE, "utf8")) as unknown);
  if (document.schema !== CONFIG_SCHEMA || document.schemaVersion !== CONFIG_SCHEMA_VERSION) {
    throw new Error("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");
  }

  const broker = objectOrEmpty(document.mqtt);
  const topics = objectOrEmpty(broker.topics);
  const policy = objectOrEmpty(document.telemetryPolicy);
  const tags = document.tags;
  if (!Array.isArray(tags)) {
    throw new Error("Copied configuration field 'tags' must be an array");
  }

  const port = requirePositiveInteger(broker, "port");
  if (port > 65535 || port === 1883) {
    throw new Error("The copied port is not an MQTTS port");
  }
  const caPem = requireText(broker, "caCertificatePem");
  if (!caPem.includes("-----BEGIN CERTIFICATE-----")) {
    throw new Error("Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");
  }

  requireTag(tags, INPUT_TAG_ADDRESS, "Input");
  requireTag(tags, OUTPUT_TAG_ADDRESS, "Output");

  const configuration = {
    host: requireText(broker, "host"),
    port,
    caPem,
    username: requireText(broker, "username"),
    telemetryTopic: requireText(topics, "telemetry"),
    commandsTopic: requireText(topics, "commands"),
    resultsTopic: requireText(topics, "commandResults"),
    batchesPerSecond: requirePositiveInteger(policy, "sustainedBatchesPerSecond"),
    burstCapacity: requirePositiveInteger(policy, "burstCapacity"),
    maxFramesPerBatch: requirePositiveInteger(policy, "maxOrdinaryFramesPerBatch"),
    heartbeatSeconds: requirePositiveInteger(policy, "heartbeatTimeoutSeconds"),
  };
  // The API key is non-enumerable: console.log(CONFIG) and JSON.stringify(CONFIG) never show it.
  Object.defineProperty(configuration, "password", { value: requirePassword(broker), enumerable: false });
  return Object.freeze(configuration) as FirmwareConfiguration;
}

const CONFIG = loadConfiguration();

// One cryptographically random ClientId per running process; reused on reconnect.
const CLIENT_ID = "scada-" + randomBytes(8).toString("hex");

// Topics are resolved once and used verbatim; never rebuild them by hand.
const TELEMETRY_TOPIC = CONFIG.telemetryTopic;
const COMMANDS_TOPIC = CONFIG.commandsTopic;
const RESULTS_TOPIC = CONFIG.resultsTopic;
const HEARTBEAT_INTERVAL_MS = (CONFIG.heartbeatSeconds * 1000) / 2;


// ============================================================================
// STEP 3 OF 9 — LOCAL DIGITAL I/O
//
//   BCM17 -> input with internal pull-up, switch to GND (active low)
//   BCM27 -> output, drive only a logic input or a current-limited LED
//
// Verify the Raspberry Pi 5 GPIO chip and permissions on the target image.
// Never drive industrial loads directly from the Pi GPIO.
// ============================================================================

const INPUT_GPIO = 17;
const OUTPUT_GPIO = 27;

const digitalInput = new RIO(INPUT_GPIO, "input", { bias: "pull-up" });
const digitalOutput = new RIO(OUTPUT_GPIO, "output", { value: 0 });

function readDigitalInput(): 0 | 1 {
  // Active-low switch: 0 V means asserted.
  return digitalInput.read() === 0 ? 1 : 0;
}

function writeDigitalOutput(value: 0 | 1): void {
  digitalOutput.write(value);
}


// ============================================================================
// STEP 4 OF 9 — SEQUENCE + COMMAND-RESULT CACHE (O(1), bounded)
//
// Sequence must keep increasing for the life of the device: the platform
// discards a Sequence it has already seen. With a
// UTC-synchronized clock this needs no disk writes:
//
//     seq = max(lastSeq + 1, currentUnixMs)
//
// Unix milliseconds stay far below Number.MAX_SAFE_INTEGER, so a plain number
// is exact here.
//
// The command-result cache answers QoS-1 redelivery without actuating twice.
// A Map keeps insertion order: O(1) lookup, insert and oldest-first eviction.
// It lives in RAM: fine for this idempotent set-state output. A non-idempotent
// actuator needs a durable command journal.
// ============================================================================

const MAX_CACHED_RESULTS = 64;

// CommandResult = [ CommandId, Success, ErrorMessage|nil, Data|nil, 1 ]
type CommandResult = [
  commandId: string,
  success: boolean,
  errorMessage: string | null,
  data: string | null,
  schemaVersion: bigint,
];

let lastSequence = 0;
const cachedResults = new Map<string, CommandResult>();

function nextSequence(): number {
  lastSequence = Math.max(lastSequence + 1, Date.now());
  return lastSequence;
}

function rememberResult(commandId: string, result: CommandResult): void {
  cachedResults.set(commandId, result);
  if (cachedResults.size > MAX_CACHED_RESULTS) {
    const oldestId = cachedResults.keys().next().value;
    if (oldestId !== undefined) cachedResults.delete(oldestId);
  }
}


// ============================================================================
// STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
//
//   MQTT 3.1.1 (protocolVersion 4), CleanSession=true, keep-alive 60 s
//   TLS 1.2+ trusting only the copied CA (passed from memory), hostname verified
//   username = mqtt.username, password = mqtt.password (the API key)
//
// There is no plaintext fallback and no "insecure" switch. MQTT.js's own
// reconnect timer is fixed-period, so it is disabled (reconnectPeriod: 0) and
// STEP 9 schedules reconnects with exponential backoff and jitter instead.
// ============================================================================

// MQTT.js passes these options to tls.connect(); minVersion is a Node.js TLS option.
const MQTT_OPTIONS: IClientOptions & Pick<ConnectionOptions, "minVersion"> = {
  protocol: "mqtts",
  host: CONFIG.host,
  port: CONFIG.port,
  protocolVersion: 4,
  clean: true,
  keepalive: 60,
  clientId: CLIENT_ID,
  username: CONFIG.username,
  password: CONFIG.password,

  ca: CONFIG.caPem,
  rejectUnauthorized: true,
  servername: CONFIG.host,
  minVersion: "TLSv1.2",

  reconnectPeriod: 0,   // backoff is implemented in STEP 9
  resubscribe: false,   // the commands subscription is made (and checked) on every CONNACK
  connectTimeout: 30_000,
};


// ============================================================================
// STEP 6 OF 9 — MESSAGEPACK PACKET v2 CODEC
//
//   Packet        = [ 2, Sequence:uint64, TransmitTimestampUnixMs:uint64, Body ]
//   TagFrameBatch = [ Frames, TraceId|nil, 1 ]
//   TagFrame      = [ Address, ValNum|nil, ValStr|nil, TsUnixMs, Quality ]
//   Command       = [ Id, TagAddress, Value, Timestamp(ext -1), Expiry,
//                     LeasedUntil|nil, TraceId|nil, RequiresConfirmation,
//                     Confirmed, 2 ]
//   CommandResult = [ CommandId, Success, ErrorMessage|nil, Data|nil, 1 ]
//
// Body is a nested native MessagePack value, never a byte string.
//
// One reused Encoder with a single, explicit type rule:
//   JavaScript number -> float64 (0xcb)   used only for ValNum
//   JavaScript bigint -> integer          every other integer field
// so ValNum 0/1 is always float64 as the platform requires.
// Encoder.encode() returns a fresh copy of its internal buffer; MQTT.js keeps
// QoS-1 payloads for retransmission, so that copy is exactly what it needs and
// is wrapped as a Buffer without copying again.
// One reused Decoder reads commands; the Timestamp extension (type -1) is
// decoded to a Date by the library and is not used.
// ============================================================================

const PACKET_VERSION = 2;
const MAX_PACKET_BYTES = 1_048_576;
const QUALITY_GOOD = 192n;

// TagFrame = [ Address, ValNum, ValStr, TsUnixMs, Quality ]; TagFrameBatch = [ Frames, TraceId, 1 ]
type TagFrame = [address: string, valNum: number, valStr: null, tsUnixMs: bigint, quality: bigint];
type TagFrameBatch = [frames: TagFrame[], traceId: null, schemaVersion: bigint];
type PacketBody = TagFrameBatch | CommandResult;
type Packet = [version: bigint, sequence: bigint, timestampMs: bigint, body: PacketBody | null];

const encoder = new Encoder({ useBigInt64: true, forceIntegerToFloat: true });
const decoder = new Decoder({ useBigInt64: true });

// Reused outer packet: only Sequence, Timestamp and Body change per message.
const outgoingPacket: Packet = [BigInt(PACKET_VERSION), 0n, 0n, null];

function encodePacket(body: PacketBody): Buffer {
  outgoingPacket[1] = BigInt(nextSequence());
  outgoingPacket[2] = BigInt(Date.now());
  outgoingPacket[3] = body;
  const bytes = encoder.encode(outgoingPacket);
  outgoingPacket[3] = null;
  return Buffer.from(bytes.buffer, bytes.byteOffset, bytes.byteLength);
}

// number or bigint integer -> number; anything else -> null
function integerValue(value: unknown): number | null {
  if (typeof value === "number") return Number.isInteger(value) ? value : null;
  if (typeof value === "bigint") return Number(value);
  return null;
}

function decodeCommand(payload: Buffer): unknown[] {
  if (payload.length === 0 || payload.length > MAX_PACKET_BYTES) {
    throw new Error("Command packet is empty or too large");
  }
  const packet: unknown = decoder.decode(payload);
  if (
    !Array.isArray(packet)
    || packet.length !== 4
    || integerValue(packet[0]) !== PACKET_VERSION
    || !((integerValue(packet[1]) ?? 0) > 0)
    || !((integerValue(packet[2]) ?? 0) > 0)
    || !Array.isArray(packet[3])
  ) {
    throw new Error("Unsupported command packet");
  }
  return packet[3] as unknown[];
}

function publishPacket(topic: string, body: PacketBody): void {
  mqttClient.publish(topic, encodePacket(body), { qos: 1, retain: false }, (error) => {
    if (error) console.error(`MQTT publish failed: ${error.message}`);
  });
}


// ============================================================================
// STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
//
// di.input1 is sent when it changes and re-sent every heartbeatTimeoutSeconds/2
// so the connection stays online. The token bucket enforces the copied
// sustainedBatchesPerSecond / burstCapacity. When no token is available only
// a "pending" flag is kept: the latest value wins, nothing queues.
// TsUnixMs = 0 asks the platform to stamp the capture time.
// The frame and batch arrays are allocated once and updated in place.
// ============================================================================

// A quarter token stays in reserve: network delay can bring two batches closer
// together than they were sent, and the platform discards what exceeds the limit.
const BUCKET_CAPACITY = Math.max(1, CONFIG.burstCapacity - 0.25);

let bucketTokens = BUCKET_CAPACITY;
let bucketUpdatedMs = performance.now();

function takeTelemetryToken(): boolean {
  const nowMs = performance.now();
  bucketTokens = Math.min(
    BUCKET_CAPACITY,
    bucketTokens + ((nowMs - bucketUpdatedMs) / 1000) * CONFIG.batchesPerSecond,
  );
  bucketUpdatedMs = nowMs;
  if (bucketTokens >= 1) {
    bucketTokens -= 1;
    return true;
  }
  return false;
}

const inputFrame: TagFrame = [INPUT_TAG_ADDRESS, 0, null, 0n, QUALITY_GOOD];
const telemetryBatch: TagFrameBatch = [[inputFrame], null, 1n];

function publishDigitalInput(value: 0 | 1): void {
  inputFrame[1] = value; // number -> float64 0.0 / 1.0
  publishPacket(TELEMETRY_TOPIC, telemetryBatch);
  console.log(`Telemetry sent: ${INPUT_TAG_ADDRESS}=${value}`);
}


// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent, no actuation) →
// validate (fields, schema, address, expiry, confirmation, value) → actuate →
// cache → publish result.
// ============================================================================

const APPLIED_DATA = ['{"appliedValue":0}', '{"appliedValue":1}'] as const;

function parseOutputBit(value: unknown): 0 | 1 {
  if (value === true || value === 1 || value === 1n) return 1;
  if (value === false || value === 0 || value === 0n) return 0;
  throw new Error(`${OUTPUT_TAG_ADDRESS} accepts only 0 or 1`);
}

function executeCommand(commandId: string, command: readonly unknown[]): CommandResult {
  if (command.length !== 10) {
    throw new Error("Command must contain exactly 10 fields");
  }
  const [, address, value, , expiry, , , requiresConfirmation, confirmed, schema] = command;
  if (integerValue(schema) !== 2) {
    throw new Error(`Unsupported command schema version ${schema}`);
  }
  if (address !== OUTPUT_TAG_ADDRESS) {
    throw new Error(`Unsupported command address: ${address}`);
  }
  const expirySeconds = integerValue(expiry);
  if (expirySeconds === null || expirySeconds <= Math.floor(Date.now() / 1000)) {
    throw new Error("Command expired");
  }
  if (requiresConfirmation === true && confirmed !== true) {
    throw new Error("Command requires operator confirmation");
  }

  const outputValue = parseOutputBit(value);
  writeDigitalOutput(outputValue);
  console.log(`Command applied: ${OUTPUT_TAG_ADDRESS}=${outputValue}`);
  return [commandId, true, null, APPLIED_DATA[outputValue], 1n];
}

function handleCommand(payload: Buffer): void {
  const command = decodeCommand(payload);
  const commandId = command[0];
  if (typeof commandId !== "string" || commandId.length === 0 || commandId.length > 128) {
    throw new Error("Command without a valid Id");
  }

  const cached = cachedResults.get(commandId);
  if (cached !== undefined) {
    console.log(`Command redelivery ${commandId}: re-sending cached result`);
    publishPacket(RESULTS_TOPIC, cached);
    return;
  }

  let result: CommandResult;
  try {
    result = executeCommand(commandId, command);
  } catch (error) {
    const message = error instanceof Error ? error.message : String(error);
    result = [commandId, false, message.slice(0, 256), null, 1n];
    console.log(`Command rejected: ${message}`);
  }

  rememberResult(commandId, result);
  publishPacket(RESULTS_TOPIC, result);
}


// ============================================================================
// STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
//
// CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop
// instead of hammering the broker. A refused command subscription (0x80, the
// key lacks the 'Read commands' scope) also stops. Every other failure, including
// CONNACK 3 (server unavailable / rate limited), reconnects after
// 1 s → 2 s → … → 60 s plus jitter. The session is ready after the commands
// SUBACK grants QoS 1; the backoff resets only then.
// ============================================================================

const PERMANENT_CONNACK: ReadonlySet<number> = new Set([4, 5]);
const MIN_BACKOFF_MS = 1_000;
const MAX_BACKOFF_MS = 60_000;

let sessionReady = false;
let stopped = false;
let backoffMs = MIN_BACKOFF_MS;
let reconnectTimer: ReturnType<typeof setTimeout> | undefined;

const mqttClient = mqtt.connect(MQTT_OPTIONS);

function stopDevice(reason: string): void {
  if (stopped) return;
  stopped = true;
  sessionReady = false;
  console.error(`Stopping: ${reason}`);
  clearInterval(sampleTimer);
  clearTimeout(reconnectTimer);
  mqttClient.end(true);
  digitalInput.close();
  digitalOutput.close();
  process.exitCode = 1;
}

function scheduleReconnect(): void {
  if (stopped || reconnectTimer !== undefined) return;
  const delayMs = backoffMs + Math.random() * (backoffMs / 2);
  backoffMs = Math.min(backoffMs * 2, MAX_BACKOFF_MS);
  console.log(`Reconnecting in ${(delayMs / 1000).toFixed(1)} s`);
  reconnectTimer = setTimeout(() => {
    reconnectTimer = undefined;
    if (!stopped) mqttClient.reconnect();
  }, delayMs);
}

mqttClient.on("connect", () => {
  console.log(`MQTTS connected as ${CLIENT_ID}; subscribing to commands`);
  mqttClient.subscribe(COMMANDS_TOPIC, { qos: 1 }, (error: Error | null, _granted?: unknown, suback?: { granted: readonly unknown[] }) => {
    if (!suback) return; // connection dropped before the SUBACK; "close" reconnects
    // SUBACK return codes: 1 = granted QoS 1, 0x80 = refused (MQTT.js also sets error).
    if (error || suback.granted.length !== 1 || suback.granted[0] !== 1) {
      stopDevice("Command subscription refused (does the API key have the 'Read commands' scope?)");
      return;
    }
    sessionReady = true;
    backoffMs = MIN_BACKOFF_MS;
    console.log("Session ready: telemetry and commands enabled");
  });
});

mqttClient.on("error", (error: Error & { code?: unknown }) => {
  // MQTT.js reports a refused CONNACK as an error whose code is the 3.1.1 return code.
  if (typeof error.code === "number" && PERMANENT_CONNACK.has(error.code)) {
    console.error(`MQTT CONNECT rejected: ${error.message}`);
    stopDevice("Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection");
    return;
  }
  console.error(`MQTT error: ${error.message}`);
});

mqttClient.on("close", () => {
  if (sessionReady) console.log("MQTT disconnected");
  sessionReady = false;
  scheduleReconnect();
});

mqttClient.on("message", (topic, payload) => {
  if (topic !== COMMANDS_TOPIC) return;
  try {
    handleCommand(payload);
  } catch (error) {
    // Never let a malformed packet stop the client; never log the payload.
    console.error(`Command packet dropped: ${error instanceof Error ? error.message : error}`);
  }
});

// 20 Hz input sampling; telemetry is still limited by the token bucket.
let lastSentValue: number = -1;
let nextHeartbeatMs = 0;
let pending = false;

const sampleTimer = setInterval(() => {
  if (!sessionReady) {
    lastSentValue = -1; // re-send after every new session
    return;
  }
  const value = readDigitalInput();
  const nowMs = performance.now();
  if (value !== lastSentValue || nowMs >= nextHeartbeatMs) pending = true;
  if (pending && takeTelemetryToken()) {
    publishDigitalInput(value);
    lastSentValue = value;
    pending = false;
    nextHeartbeatMs = nowMs + HEARTBEAT_INTERVAL_MS;
  }
}, 50);

function shutdown(): void {
  if (stopped) process.exit();
  stopped = true;
  clearInterval(sampleTimer);
  clearTimeout(reconnectTimer);
  const exit = (): void => {
    digitalInput.close();
    digitalOutput.close();
    process.exit(0);
  };
  mqttClient.end(false, exit);
  setTimeout(exit, 2_000); // never wait forever for a publish that is not acknowledged
}

process.on("SIGINT", shutdown);
process.on("SIGTERM", shutdown);
