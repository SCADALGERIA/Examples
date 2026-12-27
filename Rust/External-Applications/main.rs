// SCADALGERIA Direct Firmware example — Raspberry Pi 5 / Rust
//
// This single file demonstrates the complete device-side lifecycle of the
// current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
// packet v2):
//
//   1. Load the firmware configuration file (schema v4); it already contains the API key.
//   2. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the
//      copied CA.
//   3. Authenticate with the CONNECT password (the API key from the file).
//   4. Subscribe to the exact commands topic at QoS 1.
//   5. Publish the digital input on change and as a heartbeat, within the
//      copied telemetry policy.
//   6. Receive a digital-output command, deduplicate and validate it, apply
//      it, and publish the command result.
//   7. Reconnect with exponential backoff and jitter.
//
// Hardware used by the snippet:
//
//   BCM17 -> active-low digital input -> SCADALGERIA tag "di.input1"
//   BCM27 -> digital output          <- SCADALGERIA tag "do.output1"
//
// This is a protocol + GPIO reference, not a complete Cargo project. The
// companion README lists the Cargo.toml dependencies and the build commands.


// ============================================================================
// STEP 1 OF 9 — IMPORTS AND TARGET NOTES
//
//   rumqttc     -> MQTT 3.1.1 (v4 packets) over TLS with rustls
//   rmp         -> MessagePack encode/decode functions (no value tree)
//   serde_json  -> read the copied configuration once at startup
//   rand        -> CSPRNG for the ClientId and reconnect jitter
//   rppal       -> Raspberry Pi GPIO
// ============================================================================

use rmp::{
    Marker,
    decode::{self as mp_decode},
    encode as mp_encode,
};
use rppal::gpio::{
    Gpio,
    InputPin,
    OutputPin,
};
use rumqttc::{
    Client,
    ConnectReturnCode,
    ConnectionError,
    Event,
    Incoming,
    MqttOptions,
    NetworkOptions,
    QoS,
    RecvTimeoutError,
    SubscribeReasonCode,
    TlsConfiguration,
    Transport,
};
use serde_json::Value as JsonValue;
use std::{
    collections::{HashMap, VecDeque},
    env,
    error::Error,
    fmt,
    fs,
    thread,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};

type AnyError = Box<dyn Error + Send + Sync>;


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

const CONFIG_SCHEMA: &str = "scadalgeria.direct-firmware.provisioning";
const CONFIG_SCHEMA_VERSION: u64 = 4;

const INPUT_TAG_ADDRESS: &str = "di.input1";
const OUTPUT_TAG_ADDRESS: &str = "do.output1";

/// Everything the device needs, resolved and validated once at startup.
/// Debug is implemented by hand below so the API key is never printed.
struct Configuration {
    host: String,
    port: u16,
    ca_pem: String,
    username: String,
    password: String, // the API key; never print or log it
    telemetry_topic: String,
    commands_topic: String,
    results_topic: String,
    batches_per_second: u64,
    burst_capacity: u64,
    heartbeat_seconds: u64,
}

fn require_text(mapping: &JsonValue, key: &str) -> Result<String, AnyError> {
    match mapping.get(key).and_then(JsonValue::as_str) {
        Some(value) if !value.is_empty() => Ok(value.to_string()),
        _ => Err(format!("Copied configuration field '{key}' is missing or empty; download the configuration again").into()),
    }
}

// SCADALGERIA API keys are 1 to 512 characters with no line breaks; the broker
// receives the value verbatim as the MQTT CONNECT password.
const PASSWORD_MAX_CHARACTERS: usize = 512;

fn require_password(mapping: &JsonValue) -> Result<String, AnyError> {
    match mapping.get("password").and_then(JsonValue::as_str) {
        Some(value)
            if (1..=PASSWORD_MAX_CHARACTERS).contains(&value.chars().count())
                && !value.contains(['\r', '\n', '\0']) =>
        {
            Ok(value.to_string())
        }
        _ => Err("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again".into()),
    }
}

/// Hand-written Debug (no derive) so {:?} never prints the API key.
impl std::fmt::Debug for Configuration {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter
            .debug_struct("Configuration")
            .field("host", &self.host)
            .field("port", &self.port)
            .field("username", &self.username)
            .field("password", &"***")
            .field("telemetry_topic", &self.telemetry_topic)
            .field("commands_topic", &self.commands_topic)
            .field("results_topic", &self.results_topic)
            .finish_non_exhaustive()
    }
}

fn require_positive_int(mapping: &JsonValue, key: &str) -> Result<u64, AnyError> {
    match mapping.get(key).and_then(JsonValue::as_u64) {
        Some(value) if value > 0 => Ok(value),
        _ => Err(format!("Copied configuration field '{key}' must be a positive integer").into()),
    }
}

fn require_tag(tags: &[JsonValue], address: &str, direction: &str) -> Result<(), AnyError> {
    let mut matches = tags
        .iter()
        .filter(|tag| tag.get("address").and_then(JsonValue::as_str) == Some(address));
    let first = matches.next();
    let exactly_one = first.is_some() && matches.next().is_none();
    let shape_ok = first.is_some_and(|tag| {
        tag.get("dataType").and_then(JsonValue::as_str) == Some("Boolean")
            && tag.get("direction").and_then(JsonValue::as_str) == Some(direction)
    });
    if !exactly_one || !shape_ok {
        return Err(format!("Configuration must contain exactly one Boolean/{direction} tag '{address}'").into());
    }
    Ok(())
}

fn load_configuration() -> Result<Configuration, AnyError> {
    let path = env::var("SCADALGERIA_CONFIG_FILE")
        .unwrap_or_else(|_| "scadalgeria-firmware.json".to_string());
    let text = fs::read_to_string(&path)
        .map_err(|error| format!("Cannot read copied configuration '{path}': {error}"))?;
    let document: JsonValue = serde_json::from_str(&text)?;

    if document.get("schema").and_then(JsonValue::as_str) != Some(CONFIG_SCHEMA)
        || document.get("schemaVersion").and_then(JsonValue::as_u64) != Some(CONFIG_SCHEMA_VERSION)
    {
        return Err("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)".into());
    }

    let empty = JsonValue::Null;
    let broker = document.get("mqtt").unwrap_or(&empty);
    let topics = broker.get("topics").unwrap_or(&empty);
    let policy = document.get("telemetryPolicy").unwrap_or(&empty);
    let tags = document
        .get("tags")
        .and_then(JsonValue::as_array)
        .ok_or("Copied configuration field 'tags' must be an array")?;

    let port = require_positive_int(broker, "port")?;
    if port > 65535 || port == 1883 {
        return Err("The copied port is not an MQTTS port".into());
    }
    let ca_pem = require_text(broker, "caCertificatePem")?;
    if !ca_pem.contains("-----BEGIN CERTIFICATE-----") {
        return Err("Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again".into());
    }

    require_tag(tags, INPUT_TAG_ADDRESS, "Input")?;
    require_tag(tags, OUTPUT_TAG_ADDRESS, "Output")?;
    // maxOrdinaryFramesPerBatch is validated even though this example sends one frame.
    require_positive_int(policy, "maxOrdinaryFramesPerBatch")?;

    Ok(Configuration {
        host: require_text(broker, "host")?,
        port: port as u16,
        ca_pem,
        username: require_text(broker, "username")?,
        password: require_password(broker)?,
        telemetry_topic: require_text(topics, "telemetry")?,
        commands_topic: require_text(topics, "commands")?,
        results_topic: require_text(topics, "commandResults")?,
        batches_per_second: require_positive_int(policy, "sustainedBatchesPerSecond")?,
        burst_capacity: require_positive_int(policy, "burstCapacity")?,
        heartbeat_seconds: require_positive_int(policy, "heartbeatTimeoutSeconds")?,
    })
}

/// One cryptographically random ClientId per running process; reused on reconnect.
fn create_client_id() -> String {
    let bytes: [u8; 8] = rand::random();
    let mut client_id = String::with_capacity(22);
    client_id.push_str("scada-");
    for byte in bytes {
        client_id.push_str(&format!("{byte:02x}"));
    }
    client_id
}


// ============================================================================
// STEP 3 OF 9 — LOCAL DIGITAL I/O
//
//   BCM17 -> input with internal pull-up, switch to GND (active low)
//   BCM27 -> output, drive only a logic input or a current-limited LED
//
// Never connect an industrial load directly to Raspberry Pi GPIO.
// ============================================================================

const INPUT_GPIO: u8 = 17;
const OUTPUT_GPIO: u8 = 27;

fn initialize_digital_io() -> Result<(InputPin, OutputPin), AnyError> {
    let gpio = Gpio::new()?;
    let input = gpio.get(INPUT_GPIO)?.into_input_pullup();
    let output = gpio.get(OUTPUT_GPIO)?.into_output_low();
    Ok((input, output))
}

/// Return 1 when the active-low switch is asserted, otherwise 0.
fn read_digital_input(input: &InputPin) -> u8 {
    if input.is_low() { 1 } else { 0 }
}

fn write_digital_output(output: &mut OutputPin, value: u8) {
    if value == 1 {
        output.set_high();
    } else {
        output.set_low();
    }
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
// The command-result cache answers QoS-1 redelivery without actuating twice.
// HashMap lookup + VecDeque insertion order give O(1) lookup, insert and
// oldest-first eviction; both are preallocated for 64 entries and never grow.
// It lives in RAM: fine for this idempotent set-state output. A non-idempotent
// actuator needs a durable command journal.
// ============================================================================

const MAX_CACHED_RESULTS: usize = 64;
const MAX_COMMAND_ID_BYTES: usize = 128;
const MAX_ERROR_MESSAGE_CHARS: usize = 256;

fn current_unix_milliseconds() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|elapsed| elapsed.as_millis() as u64)
        .unwrap_or(0)
}

fn current_unix_seconds() -> i64 {
    (current_unix_milliseconds() / 1000) as i64
}

struct SequenceCounter {
    last: u64,
}

impl SequenceCounter {
    fn next(&mut self) -> u64 {
        self.last = (self.last + 1).max(current_unix_milliseconds());
        self.last
    }
}

/// The semantic result of a command. It is re-encoded with a NEW sequence
/// every time it is published; old packet bytes are never reused.
struct CommandOutcome {
    success: bool,
    applied_value: u8,     // meaningful when success = true
    error_message: String, // meaningful when success = false
}

struct ResultCache {
    results: HashMap<String, CommandOutcome>,
    insertion_order: VecDeque<String>,
}

impl ResultCache {
    fn new() -> Self {
        Self {
            results: HashMap::with_capacity(MAX_CACHED_RESULTS + 1),
            insertion_order: VecDeque::with_capacity(MAX_CACHED_RESULTS + 1),
        }
    }

    fn get(&self, command_id: &str) -> Option<&CommandOutcome> {
        self.results.get(command_id)
    }

    fn remember(&mut self, command_id: &str, outcome: CommandOutcome) {
        if self.results.insert(command_id.to_string(), outcome).is_none() {
            self.insertion_order.push_back(command_id.to_string());
        }
        if self.insertion_order.len() > MAX_CACHED_RESULTS {
            if let Some(oldest) = self.insertion_order.pop_front() {
                self.results.remove(&oldest);
            }
        }
    }
}


// ============================================================================
// STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
//
//   MQTT 3.1.1 (rumqttc v4 client), CleanSession=true, keep-alive 60 s
//   TLS 1.2+ (rustls) trusting only the copied CA, loaded from memory;
//   rustls verifies the certificate against mqtt.host
//   username = mqtt.username, password = mqtt.password (the API key)
//
// There is no plaintext fallback and no "insecure" switch.
// ============================================================================

const MAX_PACKET_BYTES: usize = 1_048_576;

fn build_mqtt_options(config: &Configuration, client_id: &str) -> MqttOptions {
    let mut options = MqttOptions::new(client_id, config.host.as_str(), config.port);
    options.set_clean_session(true);
    options.set_keep_alive(Duration::from_secs(60));
    options.set_credentials(config.username.as_str(), config.password.as_str());
    options.set_max_packet_size(MAX_PACKET_BYTES, MAX_PACKET_BYTES);
    options.set_transport(Transport::tls_with_config(TlsConfiguration::Simple {
        ca: config.ca_pem.as_bytes().to_vec(),
        alpn: None,
        client_auth: None,
    }));
    options
}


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
// Encoding writes the fixed shapes straight into one reused Vec<u8> (no value
// tree, no growth after the first packets). Decoding reads the command in
// place: strings borrow from the received payload and the ten fields land in
// a fixed array, so a command costs no heap allocation to parse.
// ============================================================================

const PACKET_VERSION: u8 = 2;
const QUALITY_GOOD: u64 = 192;

type EncodeResult = Result<(), AnyError>;

fn write_packet_header(buffer: &mut Vec<u8>, sequence: u64, timestamp_ms: u64) -> EncodeResult {
    buffer.clear();
    mp_encode::write_array_len(buffer, 4)?;
    mp_encode::write_pfix(buffer, PACKET_VERSION)?;
    mp_encode::write_uint(buffer, sequence)?;
    mp_encode::write_uint(buffer, timestamp_ms)?;
    Ok(())
}

fn encode_telemetry(buffer: &mut Vec<u8>, sequence: u64, input_value: u8) -> EncodeResult {
    write_packet_header(buffer, sequence, current_unix_milliseconds())?;
    mp_encode::write_array_len(buffer, 3)?;           // TagFrameBatch
    mp_encode::write_array_len(buffer, 1)?;           //   Frames (one frame)
    mp_encode::write_array_len(buffer, 5)?;           //     TagFrame
    mp_encode::write_str(buffer, INPUT_TAG_ADDRESS)?; //       Address
    mp_encode::write_f64(buffer, input_value as f64)?; //      ValNum (always float64)
    mp_encode::write_nil(buffer)?;                    //       ValStr
    mp_encode::write_pfix(buffer, 0)?;                //       TsUnixMs = 0 (platform stamps)
    mp_encode::write_uint(buffer, QUALITY_GOOD)?;     //       Quality
    mp_encode::write_nil(buffer)?;                    //   TraceId
    mp_encode::write_pfix(buffer, 1)?;                //   SchemaVersion
    Ok(())
}

fn encode_command_result(buffer: &mut Vec<u8>, sequence: u64, command_id: &str, outcome: &CommandOutcome) -> EncodeResult {
    write_packet_header(buffer, sequence, current_unix_milliseconds())?;
    mp_encode::write_array_len(buffer, 5)?;
    mp_encode::write_str(buffer, command_id)?;
    mp_encode::write_bool(buffer, outcome.success)?;
    if outcome.success {
        mp_encode::write_nil(buffer)?;
        mp_encode::write_str(buffer, if outcome.applied_value == 1 { "{\"appliedValue\":1}" } else { "{\"appliedValue\":0}" })?;
    } else {
        mp_encode::write_str(buffer, &outcome.error_message)?;
        mp_encode::write_nil(buffer)?;
    }
    mp_encode::write_pfix(buffer, 1)?;
    Ok(())
}

/// One decoded MessagePack scalar. Strings borrow from the payload.
#[derive(Clone, Copy, Debug, PartialEq)]
enum Scalar<'a> {
    Nil,
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(&'a str),
    Timestamp, // MessagePack timestamp extension (type -1): accepted and skipped
}

impl fmt::Display for Scalar<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Scalar::Nil => write!(f, "None"),
            Scalar::Bool(value) => write!(f, "{value}"),
            Scalar::Int(value) => write!(f, "{value}"),
            Scalar::Float(value) => write!(f, "{value}"),
            Scalar::Str(value) => write!(f, "{value}"),
            Scalar::Timestamp => write!(f, "timestamp"),
        }
    }
}

const MALFORMED: &str = "malformed MessagePack";

/// A cursor over the received payload. Every read advances "rest".
struct Reader<'a> {
    rest: &'a [u8],
}

impl<'a> Reader<'a> {
    fn array_len(&mut self) -> Result<u32, &'static str> {
        mp_decode::read_array_len(&mut self.rest).map_err(|_| "expected a MessagePack array")
    }

    fn scalar(&mut self) -> Result<Scalar<'a>, &'static str> {
        let first = *self.rest.first().ok_or(MALFORMED)?;
        match Marker::from_u8(first) {
            Marker::Null => {
                mp_decode::read_nil(&mut self.rest).map_err(|_| MALFORMED)?;
                Ok(Scalar::Nil)
            }
            Marker::True | Marker::False => {
                Ok(Scalar::Bool(mp_decode::read_bool(&mut self.rest).map_err(|_| MALFORMED)?))
            }
            Marker::FixPos(_) | Marker::FixNeg(_)
            | Marker::U8 | Marker::U16 | Marker::U32 | Marker::U64
            | Marker::I8 | Marker::I16 | Marker::I32 | Marker::I64 => {
                Ok(Scalar::Int(mp_decode::read_int(&mut self.rest).map_err(|_| "integer out of range")?))
            }
            Marker::F32 => Ok(Scalar::Float(mp_decode::read_f32(&mut self.rest).map_err(|_| MALFORMED)? as f64)),
            Marker::F64 => Ok(Scalar::Float(mp_decode::read_f64(&mut self.rest).map_err(|_| MALFORMED)?)),
            Marker::FixStr(_) | Marker::Str8 | Marker::Str16 | Marker::Str32 => {
                let (text, rest) = mp_decode::read_str_from_slice(self.rest).map_err(|_| "invalid UTF-8 string")?;
                self.rest = rest;
                Ok(Scalar::Str(text))
            }
            Marker::FixExt4 | Marker::FixExt8 | Marker::Ext8 => {
                let meta = mp_decode::read_ext_meta(&mut self.rest).map_err(|_| MALFORMED)?;
                let size = meta.size as usize;
                if meta.typeid != -1 || size > self.rest.len() {
                    return Err("unsupported MessagePack extension");
                }
                self.rest = &self.rest[size..];
                Ok(Scalar::Timestamp)
            }
            _ => Err("unsupported MessagePack value in command"),
        }
    }
}

const COMMAND_FIELDS: usize = 10;

/// The command body, read in place. Fields beyond the tenth are only counted.
struct CommandFields<'a> {
    count: u32,
    fields: [Scalar<'a>; COMMAND_FIELDS],
}

fn decode_command(payload: &[u8]) -> Result<CommandFields<'_>, &'static str> {
    if payload.is_empty() || payload.len() > MAX_PACKET_BYTES {
        return Err("Command packet is empty or too large");
    }
    let mut reader = Reader { rest: payload };

    let header_ok = reader.array_len()? == 4
        && reader.scalar()? == Scalar::Int(PACKET_VERSION as i64)
        && matches!(reader.scalar()?, Scalar::Int(sequence) if sequence > 0)
        && matches!(reader.scalar()?, Scalar::Int(timestamp) if timestamp > 0);
    if !header_ok {
        return Err("Unsupported command packet");
    }

    let count = reader.array_len()?;
    let mut fields = [Scalar::Nil; COMMAND_FIELDS];
    for index in 0..count as usize {
        let value = reader.scalar()?;
        if index < COMMAND_FIELDS {
            fields[index] = value;
        }
    }
    Ok(CommandFields { count, fields })
}


// ============================================================================
// STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
//
// di.input1 is sent when it changes and re-sent every heartbeatTimeoutSeconds/2
// so the connection stays online. The token bucket enforces the copied
// sustainedBatchesPerSecond / burstCapacity. When no token is available only
// a "pending" flag is kept: the latest value wins, nothing queues.
// TsUnixMs = 0 asks the platform to stamp the capture time.
// ============================================================================

struct TokenBucket {
    tokens: f64,
    capacity: f64,
    refill_per_second: f64,
    updated: Instant,
}

impl TokenBucket {
    // A quarter token stays in reserve: network delay can bring two batches closer
    // together than they were sent, and the platform discards what exceeds the limit.
    fn new(burst_capacity: u64, refill_per_second: u64) -> Self {
        let capacity = (burst_capacity as f64 - 0.25).max(1.0);
        Self {
            tokens: capacity,
            capacity,
            refill_per_second: refill_per_second as f64,
            updated: Instant::now(),
        }
    }

    fn try_take(&mut self) -> bool {
        let now = Instant::now();
        let elapsed = now.duration_since(self.updated).as_secs_f64();
        self.tokens = (self.tokens + elapsed * self.refill_per_second).min(self.capacity);
        self.updated = now;
        if self.tokens >= 1.0 {
            self.tokens -= 1.0;
            true
        } else {
            false
        }
    }
}

struct TelemetryState {
    bucket: TokenBucket,
    heartbeat_interval: Duration,
    last_sent_value: Option<u8>,
    next_heartbeat: Instant,
    pending: bool,
}


// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent, no actuation) →
// validate (field count, schema, address, expiry, confirmation, value) →
// actuate → cache → publish result.
// ============================================================================

fn parse_output_bit(value: Scalar<'_>) -> Result<u8, String> {
    match value {
        Scalar::Bool(flag) => Ok(flag as u8),
        Scalar::Int(number) if number == 0 || number == 1 => Ok(number as u8),
        Scalar::Float(number) if number == 0.0 || number == 1.0 => Ok(number as u8),
        _ => Err(format!("{OUTPUT_TAG_ADDRESS} accepts only 0 or 1")),
    }
}

/// Validate the command and, only when every check passes, drive the output.
fn execute_command(command: &CommandFields<'_>, output: &mut OutputPin) -> Result<u8, String> {
    if command.count as usize != COMMAND_FIELDS {
        return Err("Command must contain exactly 10 fields".to_string());
    }
    let [_id, address, value, _timestamp, expiry, _leased, _trace, requires_confirmation, confirmed, schema] =
        command.fields;

    if schema != Scalar::Int(2) {
        return Err(format!("Unsupported command schema version {schema}"));
    }
    if address != Scalar::Str(OUTPUT_TAG_ADDRESS) {
        return Err(format!("Unsupported command address: {address}"));
    }
    match expiry {
        Scalar::Int(expiry_seconds) if expiry_seconds > current_unix_seconds() => {}
        _ => return Err("Command expired".to_string()),
    }
    if requires_confirmation == Scalar::Bool(true) && confirmed != Scalar::Bool(true) {
        return Err("Command requires operator confirmation".to_string());
    }

    let output_value = parse_output_bit(value)?;
    write_digital_output(output, output_value);
    println!("Command applied: {OUTPUT_TAG_ADDRESS}={output_value}");
    Ok(output_value)
}

fn bounded_message(message: &str) -> String {
    message.chars().take(MAX_ERROR_MESSAGE_CHARS).collect()
}


// ============================================================================
// STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
//
// CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop
// instead of hammering the broker. Other failures reconnect with exponential
// backoff (1 s → 60 s) plus jitter. The session is ready after the commands
// SUBACK grants QoS 1.
//
// rumqttc drives the connection from Connection::recv*. While disconnected we
// block in recv() so a TLS handshake is never cut short; once connected we
// poll with a 50 ms timeout so the input is sampled at about 20 Hz.
// ============================================================================

struct Device {
    client: Client,
    config: Configuration,
    output: OutputPin,
    sequence: SequenceCounter,
    results: ResultCache,
    encode_buffer: Vec<u8>,
}

impl Device {
    /// Publish the bytes currently in encode_buffer at QoS 1, retain = false.
    /// rumqttc takes ownership of topic and payload, so it copies them once.
    /// try_publish never blocks this thread, which also drives the network.
    fn publish_buffer(&self, topic: &str) -> Result<(), AnyError> {
        self.client
            .try_publish(topic, QoS::AtLeastOnce, false, self.encode_buffer.as_slice())
            .map_err(|error| format!("MQTT publish failed locally: {error}").into())
    }

    fn publish_digital_input(&mut self, value: u8) -> Result<(), AnyError> {
        let sequence = self.sequence.next();
        encode_telemetry(&mut self.encode_buffer, sequence, value)?;
        self.publish_buffer(&self.config.telemetry_topic)?;
        println!("Telemetry sent: {INPUT_TAG_ADDRESS}={value}");
        Ok(())
    }

    fn publish_result(&mut self, command_id: &str) -> Result<(), AnyError> {
        let outcome = self.results.get(command_id).ok_or("result missing from cache")?;
        let sequence = self.sequence.next();
        encode_command_result(&mut self.encode_buffer, sequence, command_id, outcome)?;
        self.publish_buffer(&self.config.results_topic)
    }

    fn handle_command(&mut self, payload: &[u8]) -> Result<(), AnyError> {
        let command = decode_command(payload)?;
        let command_id = match command.fields[0] {
            Scalar::Str(id) if command.count > 0 && !id.is_empty() && id.len() <= MAX_COMMAND_ID_BYTES => id,
            _ => return Err("Command without a valid Id".into()),
        };

        if self.results.get(command_id).is_some() {
            println!("Command redelivery {command_id}: re-sending cached result");
            return self.publish_result(command_id);
        }

        let outcome = match execute_command(&command, &mut self.output) {
            Ok(applied_value) => CommandOutcome { success: true, applied_value, error_message: String::new() },
            Err(message) => {
                println!("Command rejected: {message}");
                CommandOutcome { success: false, applied_value: 0, error_message: bounded_message(&message) }
            }
        };

        self.results.remember(command_id, outcome);
        self.publish_result(command_id)
    }

    /// One telemetry decision: called about 20 times per second while ready.
    fn service_telemetry(&mut self, input: &InputPin, telemetry: &mut TelemetryState) -> Result<(), AnyError> {
        let value = read_digital_input(input);
        let now = Instant::now();
        if telemetry.last_sent_value != Some(value) || now >= telemetry.next_heartbeat {
            telemetry.pending = true;
        }
        if telemetry.pending && telemetry.bucket.try_take() {
            self.publish_digital_input(value)?;
            telemetry.last_sent_value = Some(value);
            telemetry.pending = false;
            telemetry.next_heartbeat = now + telemetry.heartbeat_interval;
        }
        Ok(())
    }
}

fn backoff_with_jitter(delay: Duration) -> Duration {
    delay + delay.mul_f64(rand::random::<f64>() / 2.0)
}

fn main() -> Result<(), AnyError> {
    let config = load_configuration()?;
    let client_id = create_client_id();
    let (input, output) = initialize_digital_io()?;

    let options = build_mqtt_options(&config, &client_id);
    let (client, mut connection) = Client::new(options, 16);
    let mut network = NetworkOptions::new();
    network.set_connection_timeout(15); // TCP + TLS + CONNACK; the default of 5 s is short for a slow link
    connection.eventloop.set_network_options(network);

    let mut telemetry = TelemetryState {
        bucket: TokenBucket::new(config.burst_capacity, config.batches_per_second),
        heartbeat_interval: Duration::from_secs_f64(config.heartbeat_seconds as f64 / 2.0),
        last_sent_value: None,
        next_heartbeat: Instant::now(),
        pending: false,
    };
    let mut device = Device {
        client,
        config,
        output,
        sequence: SequenceCounter { last: 0 },
        results: ResultCache::new(),
        encode_buffer: Vec::with_capacity(512),
    };

    let mut connected = false;
    let mut awaiting_suback = false;
    let mut session_ready = false;
    let mut reconnect_delay = Duration::from_secs(1);

    loop {
        let event = if connected {
            match connection.recv_timeout(Duration::from_millis(50)) {
                Ok(event) => Some(event),
                Err(RecvTimeoutError::Timeout) => None,
                Err(RecvTimeoutError::Disconnected) => return Err("rumqttc request channel closed".into()),
            }
        } else {
            Some(connection.recv().map_err(|_| "rumqttc request channel closed")?)
        };

        match event {
            Some(Ok(Event::Incoming(Incoming::ConnAck(_)))) => {
                connected = true;
                awaiting_suback = true;
                println!("MQTTS connected as {client_id}; subscribing to commands");
                device.client.subscribe(device.config.commands_topic.as_str(), QoS::AtLeastOnce)?;
            }

            Some(Ok(Event::Incoming(Incoming::SubAck(suback)))) if awaiting_suback => {
                awaiting_suback = false;
                let granted_qos1 = suback.return_codes.len() == 1
                    && suback.return_codes[0] == SubscribeReasonCode::Success(QoS::AtLeastOnce);
                if !granted_qos1 {
                    return Err("Command subscription refused (does the API key have the 'Read commands' scope?)".into());
                }
                session_ready = true;
                reconnect_delay = Duration::from_secs(1);
                telemetry.last_sent_value = None; // re-send after every new session
                println!("Session ready: telemetry and commands enabled");
            }

            Some(Ok(Event::Incoming(Incoming::Publish(publish)))) => {
                if session_ready && publish.topic == device.config.commands_topic {
                    // Never let a malformed packet stop the loop.
                    if let Err(error) = device.handle_command(&publish.payload) {
                        println!("Command packet dropped: {error}");
                    }
                }
            }

            Some(Ok(_)) | None => {}

            Some(Err(ConnectionError::ConnectionRefused(code))) => {
                println!("MQTT CONNECT rejected: {code:?}");
                if matches!(code, ConnectReturnCode::BadUserNamePassword | ConnectReturnCode::NotAuthorized) {
                    return Err("Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection".into());
                }
                connected = false;
                session_ready = false;
                let wait = backoff_with_jitter(reconnect_delay);
                println!("Retrying in {:.1} s", wait.as_secs_f64());
                thread::sleep(wait);
                reconnect_delay = (reconnect_delay * 2).min(Duration::from_secs(60));
            }

            Some(Err(error)) => {
                connected = false;
                session_ready = false;
                awaiting_suback = false;
                let wait = backoff_with_jitter(reconnect_delay);
                println!("MQTT disconnected: {error}; retrying in {:.1} s", wait.as_secs_f64());
                thread::sleep(wait);
                reconnect_delay = (reconnect_delay * 2).min(Duration::from_secs(60));
            }
        }

        if session_ready {
            if let Err(error) = device.service_telemetry(&input, &mut telemetry) {
                println!("Telemetry not sent: {error}");
            }
        }
    }
}
