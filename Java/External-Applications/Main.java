/*
 * SCADALGERIA Direct Firmware example — Raspberry Pi 5 / Java
 *
 * This single source file demonstrates the complete device-side lifecycle of
 * the current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
 * packet v2):
 *
 *   1. Load the firmware configuration file (schema v4); it already contains the API key.
 *   2. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the
 *      copied CA (loaded from memory) and the broker host name.
 *   3. Authenticate with the CONNECT password (the API key from the file).
 *   4. Subscribe to the exact commands topic at QoS 1.
 *   5. Publish the digital input on change and as a heartbeat, within the
 *      copied telemetry policy.
 *   6. Receive a digital-output command, deduplicate and validate it, apply
 *      it, and publish the command result.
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
//   Eclipse Paho MQTT v3 -> MQTT 3.1.1 over TLS
//   msgpack-core         -> MessagePack packer / unpacker (no reflection-based mapping)
//   Jackson Databind     -> reads the copied JSON configuration once
//   Pi4J                 -> Raspberry Pi 5 GPIO
//
// TLS (JSSE), X.509 and the CSPRNG come from the JDK.
// ============================================================================

import com.pi4j.Pi4J;
import com.pi4j.context.Context;
import com.pi4j.io.gpio.digital.DigitalInput;
import com.pi4j.io.gpio.digital.DigitalOutput;
import com.pi4j.io.gpio.digital.DigitalState;
import com.pi4j.io.gpio.digital.PullResistance;

import org.eclipse.paho.client.mqttv3.IMqttDeliveryToken;
import org.eclipse.paho.client.mqttv3.IMqttToken;
import org.eclipse.paho.client.mqttv3.MqttAsyncClient;
import org.eclipse.paho.client.mqttv3.MqttCallback;
import org.eclipse.paho.client.mqttv3.MqttConnectOptions;
import org.eclipse.paho.client.mqttv3.MqttException;
import org.eclipse.paho.client.mqttv3.MqttMessage;
import org.eclipse.paho.client.mqttv3.persist.MemoryPersistence;

import org.msgpack.core.MessageBufferPacker;
import org.msgpack.core.MessageFormat;
import org.msgpack.core.MessagePack;
import org.msgpack.core.MessageUnpacker;
import org.msgpack.value.ValueType;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;

import javax.net.ssl.SSLContext;
import javax.net.ssl.TrustManagerFactory;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.KeyStore;
import java.security.SecureRandom;
import java.security.cert.CertificateFactory;
import java.util.HexFormat;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.ThreadLocalRandom;


public final class Main {

    // ========================================================================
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
    // ========================================================================

    private static final String CONFIG_SCHEMA = "scadalgeria.direct-firmware.provisioning";
    private static final int CONFIG_SCHEMA_VERSION = 4;

    private static final String INPUT_TAG_ADDRESS = "di.input1";
    private static final String OUTPUT_TAG_ADDRESS = "do.output1";

    private record Configuration(
        String host,
        int port,
        String caCertificatePem,
        String username,
        String password,
        String telemetryTopic,
        String commandsTopic,
        String resultsTopic,
        int batchesPerSecond,
        int burstCapacity,
        int heartbeatSeconds
    ) {
        // Records print every component by default; keep the API key out of logs.
        @Override
        public String toString() {
            return "Configuration[host=" + host + ", port=" + port + ", username=" + username
                + ", password=***, telemetryTopic=" + telemetryTopic + ", commandsTopic=" + commandsTopic
                + ", resultsTopic=" + resultsTopic + "]";
        }
    }

    // SCADALGERIA API keys are 1 to 512 characters with no line breaks; the broker
    // receives the value verbatim as the MQTT CONNECT password.
    private static final int PASSWORD_MAX_CHARACTERS = 512;

    private static String requirePassword(JsonNode broker) {
        JsonNode value = broker.path("password");
        String password = value.isTextual() ? value.asText() : "";
        if (password.isEmpty() || password.length() > PASSWORD_MAX_CHARACTERS
            || password.indexOf('\r') >= 0 || password.indexOf('\n') >= 0 || password.indexOf('\0') >= 0)
            throw new IllegalStateException("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
        return password;
    }

    private static String requireText(JsonNode parent, String key) {
        JsonNode value = parent.path(key);
        if (!value.isTextual() || value.asText().isEmpty())
            throw new IllegalStateException("Copied configuration field '" + key + "' is missing or empty; download the configuration again");
        return value.asText();
    }

    private static int requirePositiveInt(JsonNode parent, String key) {
        JsonNode value = parent.path(key);
        if (!value.isInt() || value.intValue() <= 0)
            throw new IllegalStateException("Copied configuration field '" + key + "' must be a positive integer");
        return value.intValue();
    }

    private static void requireTag(JsonNode tags, String address, String direction) {
        int matches = 0;
        JsonNode match = null;
        for (JsonNode tag : tags) {
            if (address.equals(tag.path("address").textValue())) {
                matches++;
                match = tag;
            }
        }
        if (matches != 1
            || !"Boolean".equals(match.path("dataType").textValue())
            || !direction.equals(match.path("direction").textValue()))
            throw new IllegalStateException("Configuration must contain exactly one Boolean/" + direction + " tag '" + address + "'");
    }

    private static Configuration loadConfiguration() throws IOException {
        String path = System.getenv().getOrDefault("SCADALGERIA_CONFIG_FILE", "scadalgeria-firmware.json");
        JsonNode root = new ObjectMapper().readTree(Files.readString(Path.of(path), StandardCharsets.UTF_8));

        if (!CONFIG_SCHEMA.equals(root.path("schema").textValue())
            || !root.path("schemaVersion").isInt()
            || root.path("schemaVersion").intValue() != CONFIG_SCHEMA_VERSION)
            throw new IllegalStateException("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");

        JsonNode broker = root.path("mqtt");
        JsonNode topics = broker.path("topics");
        JsonNode policy = root.path("telemetryPolicy");
        JsonNode tags = root.path("tags");
        if (!tags.isArray())
            throw new IllegalStateException("Copied configuration field 'tags' must be an array");

        int port = requirePositiveInt(broker, "port");
        if (port > 65535 || port == 1883)
            throw new IllegalStateException("The copied port is not an MQTTS port");
        String caPem = requireText(broker, "caCertificatePem");
        if (!caPem.contains("-----BEGIN CERTIFICATE-----"))
            throw new IllegalStateException("Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");

        requireTag(tags, INPUT_TAG_ADDRESS, "Input");
        requireTag(tags, OUTPUT_TAG_ADDRESS, "Output");
        requirePositiveInt(policy, "maxOrdinaryFramesPerBatch"); // this example sends 1 frame per batch

        return new Configuration(
            requireText(broker, "host"),
            port,
            caPem,
            requireText(broker, "username"),
            requirePassword(broker),
            requireText(topics, "telemetry"),
            requireText(topics, "commands"),
            requireText(topics, "commandResults"),
            requirePositiveInt(policy, "sustainedBatchesPerSecond"),
            requirePositiveInt(policy, "burstCapacity"),
            requirePositiveInt(policy, "heartbeatTimeoutSeconds")
        );
    }

    private static Configuration config;
    private static String clientId;


    // ========================================================================
    // STEP 3 OF 9 — LOCAL DIGITAL I/O
    //
    //   BCM17 -> input with internal pull-up, switch to GND (active low)
    //   BCM27 -> output, drive only a logic input or a current-limited LED
    //
    // Never connect an industrial load directly to a Raspberry Pi GPIO.
    // Use appropriate isolation/driver hardware outside this snippet.
    // ========================================================================

    private static Context pi4j;
    private static DigitalInput digitalInput;
    private static DigitalOutput digitalOutput;

    private static void initializeDigitalIo() {
        pi4j = Pi4J.newAutoContext();

        digitalInput = pi4j.create(
            DigitalInput.newConfigBuilder(pi4j)
                .id("scada-di-input1")
                .name(INPUT_TAG_ADDRESS)
                .bcm(17)
                .pull(PullResistance.PULL_UP)
                .build()
        );

        digitalOutput = pi4j.create(
            DigitalOutput.newConfigBuilder(pi4j)
                .id("scada-do-output1")
                .name(OUTPUT_TAG_ADDRESS)
                .bcm(27)
                .initial(DigitalState.LOW)
                .shutdown(DigitalState.LOW)
                .build()
        );
    }

    /** Returns 1 when the active-low switch is asserted, otherwise 0. */
    private static int readDigitalInput() {
        return digitalInput.state() == DigitalState.LOW ? 1 : 0;
    }

    private static void writeDigitalOutput(int value) {
        digitalOutput.state(value == 1 ? DigitalState.HIGH : DigitalState.LOW);
    }

    private static void shutdownDigitalIo() {
        if (pi4j != null) pi4j.shutdown();
    }


    // ========================================================================
    // STEP 4 OF 9 — SEQUENCE + COMMAND-RESULT CACHE (O(1), bounded)
    //
    // Sequence must keep increasing for the life of the device: the platform
    // discards a Sequence it has already seen. With a
    // UTC-synchronized clock this needs no disk writes:
    //
    //     seq = max(lastSeq + 1, currentUnixMs)
    //
    // The command-result cache answers QoS-1 redelivery without actuating twice.
    // An access-ordered=false LinkedHashMap gives O(1) lookup, insert and
    // oldest-first eviction. It lives in RAM: fine for this idempotent set-state
    // output. A non-idempotent actuator needs a durable command journal.
    // ========================================================================

    private static final int MAX_CACHED_RESULTS = 64;

    private record CommandResult(String commandId, boolean success, String errorMessage, String data) {}

    private static long lastSequence = 0; // guarded by PUBLISH_LOCK (STEP 6)

    private static final Map<String, CommandResult> CACHED_RESULTS =
        new LinkedHashMap<>(MAX_CACHED_RESULTS * 2, 0.75f, false) {
            @Override
            protected boolean removeEldestEntry(Map.Entry<String, CommandResult> eldest) {
                return size() > MAX_CACHED_RESULTS;
            }
        };

    private static long nextSequence() {
        lastSequence = Math.max(lastSequence + 1, System.currentTimeMillis());
        return lastSequence;
    }

    private static CommandResult findCachedResult(String commandId) {
        synchronized (CACHED_RESULTS) {
            return CACHED_RESULTS.get(commandId);
        }
    }

    private static void rememberResult(CommandResult result) {
        synchronized (CACHED_RESULTS) {
            CACHED_RESULTS.put(result.commandId(), result);
        }
    }


    // ========================================================================
    // STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
    //
    //   MQTT 3.1.1, CleanSession=true, keep-alive 60 s
    //   TLS 1.2+ trusting ONLY the copied CA (loaded from memory), host name verified
    //   username = mqtt.username, password = mqtt.password (the API key)
    //
    // The CA PEM is parsed in memory into a KeyStore that holds nothing else, so
    // the JDK "cacerts" store is not used. Paho enables HTTPS-style host name
    // verification on the TLS socket. Current JDKs disable TLS 1.0/1.1 by default
    // (jdk.tls.disabledAlgorithms), so only TLS 1.2 and 1.3 are negotiated.
    // There is no plaintext fallback and no "insecure" switch.
    // ========================================================================

    private static MqttAsyncClient mqttClient;
    private static MqttConnectOptions connectOptions;

    private static SSLContext createTlsContext(String caPem) throws Exception {
        KeyStore trustStore = KeyStore.getInstance(KeyStore.getDefaultType());
        trustStore.load(null, null);
        int count = 0; // the copied PEM can hold several CA certificates: trust all of them
        for (var certificate : CertificateFactory.getInstance("X.509")
            .generateCertificates(new ByteArrayInputStream(caPem.getBytes(StandardCharsets.US_ASCII))))
            trustStore.setCertificateEntry("scadalgeria-ca-" + ++count, certificate);
        if (count == 0) throw new IllegalStateException("The copied CA certificate cannot be parsed");

        TrustManagerFactory trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        trust.init(trustStore);

        SSLContext tls = SSLContext.getInstance("TLS");
        tls.init(null, trust.getTrustManagers(), new SecureRandom());
        return tls;
    }

    private static void createMqttSession() throws Exception {
        connectOptions = new MqttConnectOptions();
        connectOptions.setMqttVersion(MqttConnectOptions.MQTT_VERSION_3_1_1);
        connectOptions.setCleanSession(true);
        connectOptions.setKeepAliveInterval(60);
        connectOptions.setConnectionTimeout(15);
        connectOptions.setAutomaticReconnect(false); // STEP 9 owns reconnects (backoff + jitter)
        connectOptions.setUserName(config.username());
        connectOptions.setPassword(config.password().toCharArray());
        connectOptions.setSocketFactory(createTlsContext(config.caCertificatePem()).getSocketFactory());
        connectOptions.setHttpsHostnameVerificationEnabled(true);

        // MemoryPersistence: CleanSession=true needs no on-disk QoS store.
        mqttClient = new MqttAsyncClient("ssl://" + config.host() + ":" + config.port(), clientId, new MemoryPersistence());
    }


    // ========================================================================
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
    // Body is a nested native MessagePack value, never a byte string. ONE reused
    // MessageBufferPacker encodes every outgoing packet; PUBLISH_LOCK serializes
    // sequence + encode + publish so packets leave in sequence order. Paho keeps
    // the payload array until PUBACK (QoS 1 retransmission), so each publish gets
    // its own exact-size byte[] from toByteArray(). Commands are read field by
    // field with a MessageUnpacker; unknown fields are skipped.
    // ========================================================================

    private static final int PACKET_VERSION = 2;
    private static final int MAX_PACKET_BYTES = 1_048_576;
    private static final int QUALITY_GOOD = 192;
    private static final byte[] INPUT_TAG_UTF8 = INPUT_TAG_ADDRESS.getBytes(StandardCharsets.UTF_8);
    private static final String APPLIED_ZERO = "{\"appliedValue\":0}";
    private static final String APPLIED_ONE = "{\"appliedValue\":1}";

    private static final Object PUBLISH_LOCK = new Object();
    private static final MessageBufferPacker PACKER = MessagePack.newDefaultBufferPacker();

    private static void packPacketHeader() throws IOException {
        PACKER.clear();
        PACKER.packArrayHeader(4);
        PACKER.packInt(PACKET_VERSION);
        PACKER.packLong(nextSequence());
        PACKER.packLong(System.currentTimeMillis());
    }

    private static IMqttDeliveryToken publishTelemetry(int inputValue) throws IOException, MqttException {
        synchronized (PUBLISH_LOCK) {
            packPacketHeader();
            PACKER.packArrayHeader(3);                     // TagFrameBatch
            PACKER.packArrayHeader(1);                     //   Frames
            PACKER.packArrayHeader(5);                     //     TagFrame
            PACKER.packRawStringHeader(INPUT_TAG_UTF8.length);
            PACKER.writePayload(INPUT_TAG_UTF8);           //       Address (pre-encoded UTF-8)
            PACKER.packDouble(inputValue);                 //       ValNum: always float64 (0xcb)
            PACKER.packNil();                              //       ValStr
            PACKER.packInt(0);                             //       TsUnixMs = 0 -> platform stamps
            PACKER.packInt(QUALITY_GOOD);                  //       Quality
            PACKER.packNil();                              //   TraceId
            PACKER.packInt(1);                             //   SchemaVersion
            return mqttClient.publish(config.telemetryTopic(), PACKER.toByteArray(), 1, false);
        }
    }

    private static IMqttDeliveryToken publishResult(CommandResult result) throws IOException, MqttException {
        synchronized (PUBLISH_LOCK) {
            packPacketHeader();
            PACKER.packArrayHeader(5);                     // CommandResult
            PACKER.packString(result.commandId());
            PACKER.packBoolean(result.success());
            packNullableString(result.errorMessage());
            packNullableString(result.data());
            PACKER.packInt(1);                             // SchemaVersion
            return mqttClient.publish(config.resultsTopic(), PACKER.toByteArray(), 1, false);
        }
    }

    private static void packNullableString(String value) throws IOException {
        if (value == null) PACKER.packNil();
        else PACKER.packString(value);
    }

    /** Only the fields the example validates; filled by decodeCommand. */
    private static final class DecodedCommand {
        int fieldCount;
        String id;
        String tagAddress;
        int outputBit = -1;
        Long expiry;
        boolean requiresConfirmation;
        boolean confirmed;
        Long schemaVersion;
    }

    /** Reads any MessagePack integer; uint64 values above Long.MAX_VALUE saturate. */
    private static long readInteger(MessageUnpacker unpacker) throws IOException {
        if (unpacker.getNextFormat() == MessageFormat.UINT64) {
            var unsigned = unpacker.unpackBigInteger();
            return unsigned.bitLength() > 63 ? Long.MAX_VALUE : unsigned.longValue();
        }
        return unpacker.unpackLong();
    }

    /** Type of the next value, or null at the end or on the reserved 0xc1 byte. */
    private static ValueType nextType(MessageUnpacker unpacker) throws IOException {
        if (!unpacker.hasNext()) return null;
        MessageFormat format = unpacker.getNextFormat();
        return format == MessageFormat.NEVER_USED ? null : format.getValueType();
    }

    /** Command Value -> 0 / 1, or -1 when it is not true/false or numeric 0/1. */
    private static int readOutputBit(MessageUnpacker unpacker) throws IOException {
        ValueType type = nextType(unpacker);
        if (type == null) throw new IOException("Malformed command value");
        switch (type) {
            case BOOLEAN:
                return unpacker.unpackBoolean() ? 1 : 0;
            case INTEGER: {
                long integer = readInteger(unpacker);
                return integer == 0 || integer == 1 ? (int) integer : -1;
            }
            case FLOAT: {
                double number = unpacker.unpackDouble();
                return number == 0 ? 0 : number == 1 ? 1 : -1;
            }
            default:
                unpacker.skipValue(); // string, nil, ...: not a valid output value
                return -1;
        }
    }

    private static DecodedCommand decodeCommand(byte[] payload) throws IOException {
        if (payload.length == 0 || payload.length > MAX_PACKET_BYTES)
            throw new IOException("Command packet is empty or too large");

        try (MessageUnpacker unpacker = MessagePack.newDefaultUnpacker(payload)) {
            if (nextType(unpacker) != ValueType.ARRAY || unpacker.unpackArrayHeader() != 4
                || nextType(unpacker) != ValueType.INTEGER || readInteger(unpacker) != PACKET_VERSION
                || nextType(unpacker) != ValueType.INTEGER || readInteger(unpacker) <= 0
                || nextType(unpacker) != ValueType.INTEGER || readInteger(unpacker) <= 0
                || nextType(unpacker) != ValueType.ARRAY)
                throw new IOException("Unsupported command packet");

            DecodedCommand command = new DecodedCommand();
            command.fieldCount = unpacker.unpackArrayHeader();
            for (int field = 0; field < command.fieldCount; field++) {
                ValueType type = nextType(unpacker);
                if (field == 0 && type == ValueType.STRING) command.id = unpacker.unpackString();
                else if (field == 1 && type == ValueType.STRING) command.tagAddress = unpacker.unpackString();
                else if (field == 2) command.outputBit = readOutputBit(unpacker);
                else if (field == 4 && type == ValueType.INTEGER) command.expiry = readInteger(unpacker);
                else if (field == 7 && type == ValueType.BOOLEAN) command.requiresConfirmation = unpacker.unpackBoolean();
                else if (field == 8 && type == ValueType.BOOLEAN) command.confirmed = unpacker.unpackBoolean();
                else if (field == 9 && type == ValueType.INTEGER) command.schemaVersion = readInteger(unpacker);
                // Timestamp (ext -1), LeasedUntil, TraceId and unexpected types are skipped.
                else unpacker.skipValue();
            }

            if (unpacker.hasNext())
                throw new IOException("Unexpected bytes after the command packet");
            return command;
        }
    }


    // ========================================================================
    // STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
    //
    // di.input1 is sent when it changes and re-sent every heartbeatTimeoutSeconds/2
    // so the connection stays online. The token bucket enforces the copied
    // sustainedBatchesPerSecond / burstCapacity. When no token is available only
    // a "pending" flag is kept: the latest value wins, nothing queues.
    // TsUnixMs = 0 asks the platform to stamp the capture time.
    // Only the main loop (STEP 9) touches this state.
    // ========================================================================

    // A quarter token stays in reserve: network delay can bring two batches closer
    // together than they were sent, and the platform discards what exceeds the limit.
    private static double bucketCapacity;
    private static double bucketTokens;
    private static long bucketUpdatedNanos;

    private static boolean takeTelemetryToken() {
        long now = System.nanoTime();
        double elapsedSeconds = (now - bucketUpdatedNanos) / 1e9;
        bucketTokens = Math.min(bucketCapacity, bucketTokens + elapsedSeconds * config.batchesPerSecond());
        bucketUpdatedNanos = now;
        if (bucketTokens >= 1.0) {
            bucketTokens -= 1.0;
            return true;
        }
        return false;
    }

    private static void publishDigitalInput(int inputValue) throws IOException, MqttException {
        publishTelemetry(inputValue);
        System.out.println("Telemetry sent: " + INPUT_TAG_ADDRESS + "=" + inputValue);
    }


    // ========================================================================
    // STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
    //
    // Order: decode → dedupe by Id (cached result re-sent with a new sequence,
    // no actuation) → validate (field count, schema, address, expiry,
    // confirmation, value) → actuate → cache → publish result.
    // ========================================================================

    private static String validateCommand(DecodedCommand command) {
        if (command.fieldCount != 10)
            return "Command must contain exactly 10 fields";
        if (command.schemaVersion == null || command.schemaVersion != 2)
            return "Unsupported command schema version " + (command.schemaVersion == null ? "(missing)" : command.schemaVersion);
        if (!OUTPUT_TAG_ADDRESS.equals(command.tagAddress))
            return "Unsupported command address: " + (command.tagAddress == null ? "(not a string)" : command.tagAddress);
        if (command.expiry == null || command.expiry <= System.currentTimeMillis() / 1000)
            return "Command expired";
        if (command.requiresConfirmation && !command.confirmed)
            return "Command requires operator confirmation";
        if (command.outputBit != 0 && command.outputBit != 1)
            return OUTPUT_TAG_ADDRESS + " accepts only 0 or 1";
        return null;
    }

    private static CommandResult executeCommand(DecodedCommand command) {
        String error = validateCommand(command);
        if (error != null) {
            System.out.println("Command rejected: " + error);
            return new CommandResult(command.id, false, error.length() <= 256 ? error : error.substring(0, 256), null);
        }

        writeDigitalOutput(command.outputBit);
        System.out.println("Command applied: " + OUTPUT_TAG_ADDRESS + "=" + command.outputBit);
        return new CommandResult(command.id, true, null, command.outputBit == 1 ? APPLIED_ONE : APPLIED_ZERO);
    }

    private static void handleCommand(byte[] payload) throws IOException, MqttException {
        DecodedCommand command = decodeCommand(payload);
        if (command.id == null || command.id.isEmpty() || command.id.length() > 128)
            throw new IOException("Command without a valid Id");

        CommandResult cached = findCachedResult(command.id);
        if (cached != null) {
            System.out.println("Command redelivery " + command.id + ": re-sending cached result");
            publishResult(cached);
            return;
        }

        CommandResult result = executeCommand(command);
        rememberResult(result);
        publishResult(result);
    }


    // ========================================================================
    // STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
    //
    // The main loop owns the connection: connect → SUBACK check → telemetry.
    // CONNACK 4 (bad credentials) and 5 (not authorized), or a refused command
    // subscription, are permanent: stop instead of hammering the broker. Every
    // other failure reconnects with exponential backoff (1 s → 60 s) and jitter.
    // The session is ready after the commands SUBACK grants QoS 1.
    // Paho's callback thread never blocks: publish() only queues the packet.
    // ========================================================================

    private enum SessionOutcome { READY, RETRY, STOP }

    private static volatile boolean stopRequested = false;

    private static final MqttCallback CALLBACK = new MqttCallback() {
        @Override
        public void connectionLost(Throwable cause) {
            Throwable reason = cause.getCause() != null ? cause.getCause() : cause;
            System.out.println("MQTT disconnected: " + reason);
        }

        @Override
        public void messageArrived(String topic, MqttMessage message) {
            if (!config.commandsTopic().equals(topic)) return;
            try {
                handleCommand(message.getPayload());
            } catch (Exception error) { // never let a malformed packet stop the client
                System.err.println("Command packet dropped: " + error.getMessage());
            }
        }

        @Override
        public void deliveryComplete(IMqttDeliveryToken token) {
        }
    };

    private static SessionOutcome connectSession() {
        try {
            // The connection timeout covers TCP and TLS only; without a limit here a link that dies
            // before CONNACK stops the client for good.
            mqttClient.connect(connectOptions).waitForCompletion(30_000);
        } catch (MqttException error) {
            Throwable reason = error.getCause() != null ? error.getCause() : error;
            System.err.println("MQTT CONNECT failed (" + error.getReasonCode() + "): " + reason.getMessage());
            int code = error.getReasonCode();
            if (code == MqttException.REASON_CODE_FAILED_AUTHENTICATION || code == MqttException.REASON_CODE_NOT_AUTHORIZED) {
                System.err.println("Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection");
                return SessionOutcome.STOP;
            }
            if (code == MqttException.REASON_CODE_CLIENT_TIMEOUT) {
                try {
                    mqttClient.disconnectForcibly(0, 1_000); // otherwise every later connect is refused as "in progress"
                } catch (MqttException ignored) { // already closed
                }
            }
            return SessionOutcome.RETRY;
        }

        System.out.println("MQTTS connected as " + clientId + "; subscribing to commands");
        try {
            IMqttToken suback = mqttClient.subscribe(config.commandsTopic(), 1);
            suback.waitForCompletion();
            int[] granted = suback.getGrantedQos();
            if (granted == null || granted.length != 1 || granted[0] != 1) {
                System.err.println("Command subscription refused (does the API key have the 'Read commands' scope?)");
                return SessionOutcome.STOP;
            }
        } catch (MqttException error) {
            if (error.getReasonCode() == MqttException.REASON_CODE_SUBSCRIBE_FAILED) {
                System.err.println("Command subscription refused (does the API key have the 'Read commands' scope?)");
                return SessionOutcome.STOP;
            }
            System.err.println("Subscribe failed: " + error.getMessage());
            return SessionOutcome.RETRY;
        }

        System.out.println("Session ready: telemetry and commands enabled");
        return SessionOutcome.READY;
    }

    public static void main(String[] args) throws Exception {
        config = loadConfiguration();

        // One cryptographically random ClientId per running process; reused on reconnect.
        byte[] random = new byte[8];
        new SecureRandom().nextBytes(random);
        clientId = "scada-" + HexFormat.of().formatHex(random);

        initializeDigitalIo();
        createMqttSession();
        mqttClient.setCallback(CALLBACK);

        Thread mainThread = Thread.currentThread();
        Runtime.getRuntime().addShutdownHook(new Thread(() -> {
            if (stopRequested) return; // main already stopped by itself
            stopRequested = true;
            mainThread.interrupt();
            try { mainThread.join(5_000); } catch (InterruptedException ignored) { }
        }));

        bucketCapacity = Math.max(1.0, config.burstCapacity() - 0.25);
        bucketTokens = bucketCapacity;
        bucketUpdatedNanos = System.nanoTime();
        long heartbeatNanos = config.heartbeatSeconds() * 1_000_000_000L / 2;

        double backoffSeconds = 1.0;
        int lastSentValue = -1;
        long nextHeartbeat = System.nanoTime();
        boolean pending = false;
        boolean permanentFailure = false;
        boolean hadSession = false;

        try {
            while (!stopRequested) {
                if (!mqttClient.isConnected()) {
                    lastSentValue = -1; // re-send after every new session
                    // A lost session first waits like a failed attempt, so that many devices do not
                    // reconnect at the same moment.
                    SessionOutcome outcome = hadSession ? SessionOutcome.RETRY : connectSession();
                    hadSession = false;
                    if (outcome == SessionOutcome.STOP) {
                        permanentFailure = true;
                        break;
                    }
                    if (outcome == SessionOutcome.RETRY) {
                        try {
                            if (mqttClient.isConnected()) mqttClient.disconnect().waitForCompletion();
                        } catch (MqttException ignored) { // the connection dropped at the same moment
                        }
                        double delay = backoffSeconds + ThreadLocalRandom.current().nextDouble() * backoffSeconds / 2;
                        System.out.printf("Retrying in %.0f s%n", delay);
                        Thread.sleep((long) (delay * 1000));
                        backoffSeconds = Math.min(backoffSeconds * 2, 60);
                        continue;
                    }
                    backoffSeconds = 1.0;
                    hadSession = true;
                }

                int inputValue = readDigitalInput();
                long now = System.nanoTime();
                if (inputValue != lastSentValue || now - nextHeartbeat >= 0) pending = true;
                if (pending && takeTelemetryToken()) {
                    try {
                        publishDigitalInput(inputValue);
                        lastSentValue = inputValue;
                        pending = false;
                        nextHeartbeat = now + heartbeatNanos;
                    } catch (MqttException | IOException error) {
                        System.err.println("Telemetry publish failed: " + error.getMessage());
                    }
                }

                Thread.sleep(50); // 20 Hz input sampling; telemetry is still policy-limited
            }
        } catch (InterruptedException stopping) {
            // shutdown hook (Ctrl+C / SIGTERM)
        } finally {
            try {
                if (mqttClient.isConnected()) mqttClient.disconnect().waitForCompletion(2_000);
                mqttClient.close();
            } catch (MqttException ignored) {
            }
            shutdownDigitalIo();
        }

        if (permanentFailure) {
            stopRequested = true;
            System.exit(1); // tells a service manager that the client failed
        }
    }
}
