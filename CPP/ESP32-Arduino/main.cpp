/*
 * SCADALGERIA Direct Firmware example — C++ / ESP32 / Arduino
 *
 * Target stack used by the companion README:
 *   Arduino-ESP32 3.3.12
 *   ArduinoMqttClient 0.1.8
 *   ArduinoJson 7.4.3
 *
 * This single file demonstrates the complete device-side lifecycle of the
 * current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
 * packet v2) on an ESP32:
 *
 *   1. Load the firmware configuration file (schema v4) from LittleFS; it
 *      already contains the API key.
 *   2. Wait for SNTP: TLS validation, sequence numbers and command expiry all
 *      need a UTC clock.
 *   3. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the
 *      copied CA and the broker hostname.
 *   4. Authenticate with the CONNECT password (the API key from the file).
 *   5. Subscribe to the exact commands topic at QoS 1.
 *   6. Publish the digital input on change and as a heartbeat, within the
 *      copied telemetry policy.
 *   7. Receive a digital-output command, deduplicate and validate it, apply it,
 *      and publish the command result.
 *   8. Reconnect with exponential backoff and jitter.
 *
 * Hardware used by the snippet:
 *
 *   GPIO4  -> active-low digital input -> SCADALGERIA tag "di.input1"
 *   GPIO18 -> digital output          <- SCADALGERIA tag "do.output1"
 *
 * This is a protocol + GPIO reference. The surrounding product firmware still
 * owns Wi-Fi provisioning, OTA, watchdogs, secure storage of the configuration
 * file, and production device-health behavior.
 */


// ============================================================================
// STEP 1 OF 9 — IMPORTS AND TARGET NOTES
//
//   Arduino-ESP32 core : WiFi, WiFiClientSecure (mbedTLS), LittleFS,
//                        SNTP (configTime), esp_timer, RNG
//   ArduinoMqttClient  : MQTT 3.1.1 client (username/password, QoS 1)
//   ArduinoJson        : reads the copied configuration once at startup
//
// MessagePack is written and read by the small, allocation-free codec in
// STEP 6: the packets have fixed shapes, so no MessagePack library is needed.
// ============================================================================

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ArduinoMqttClient.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include "esp_random.h"
#include "esp_timer.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>
#include <sys/time.h>

// Configuration errors are permanent: log once and park instead of
// rebooting in a loop. GPIO18 is already in its safe OFF state by then.
[[noreturn]] static void StopForever(const char *reason)
{
    Serial.printf("SCADALGERIA client stopped: %s\n", reason);
    for (;;) {
        delay(60000);
    }
}


// ============================================================================
// STEP 2 OF 9 — FIRMWARE CONFIGURATION FILE (schema v4)
//
//   Connections → your connection → Copy firmware configuration → Download JSON
//   saves "scadalgeria-firmware.json". Upload it to LittleFS as
//   /scadalgeria-firmware.json:
//
//       mqtt.host / mqtt.port / mqtt.caCertificatePem
//       mqtt.username / mqtt.password (the API key)
//       mqtt.topics.telemetry / commands / commandResults
//       telemetryPolicy.sustainedBatchesPerSecond / burstCapacity /
//                       maxOrdinaryFramesPerBatch / heartbeatTimeoutSeconds
//       tags[] = { address, dataType, direction [, sourceAddress] }
//
// The file contains the API key, so keep it private: never commit, log or
// share it.
//
// The file contains the broker CA as PEM (about 6 KB, three certificates): the
// JSON document is parsed once at startup (heap, then freed) and the CA is kept
// in one heap copy of its exact size, so it has no fixed limit here.
// ============================================================================

constexpr const char *ConfigFilePath = "/scadalgeria-firmware.json";
constexpr const char *ConfigSchema = "scadalgeria.direct-firmware.provisioning";
constexpr int ConfigSchemaVersion = 4;

constexpr std::string_view InputTagAddress = "di.input1";
constexpr std::string_view OutputTagAddress = "do.output1";

char mqttHost[256]{};
std::uint16_t mqttPort = 0;
const char *caCertificatePem = nullptr;  // heap copy; WiFiClientSecure keeps the pointer: never freed
char mqttUsername[384]{};
char telemetryTopic[256]{};
char commandsTopic[256]{};
char resultsTopic[256]{};
char mqttPassword[513]{};        // the API key (at most 512 chars): never logged
char clientId[23]{};             // "scada-" + 16 hex + NUL

std::uint32_t batchesPerSecond = 0;
std::uint32_t burstCapacity = 0;
std::uint64_t heartbeatIntervalMs = 0;

template <std::size_t Capacity>
static void CopyRequiredText(JsonObjectConst parent, const char *key, char (&destination)[Capacity])
{
    const char *value = parent[key] | static_cast<const char *>(nullptr);
    if (value == nullptr || *value == '\0') {
        Serial.printf("Configuration field '%s' is missing or empty; download the configuration again\n", key);
        StopForever("invalid configuration");
    }
    if (std::strlen(value) >= Capacity) {
        Serial.printf("Copied configuration field '%s' is longer than this example allows\n", key);
        StopForever("invalid configuration");
    }
    std::memcpy(destination, value, std::strlen(value) + 1);
}

// SCADALGERIA API keys are 1 to 512 ASCII characters with no line breaks; the
// broker receives the value verbatim as the MQTT CONNECT password.
constexpr std::size_t PasswordMaxCharacters = 512;

static void CopyPassword(JsonObjectConst broker)
{
    const char *value = broker["password"] | static_cast<const char *>(nullptr);
    const std::size_t length = value != nullptr ? std::strlen(value) : 0;
    if (length == 0 || length > PasswordMaxCharacters || std::strpbrk(value, "\r\n") != nullptr) {
        Serial.println("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
        StopForever("invalid configuration");
    }
    static_assert(sizeof(mqttPassword) == PasswordMaxCharacters + 1, "mqttPassword holds 512 characters + NUL");
    std::memcpy(mqttPassword, value, length + 1);
}

static std::uint32_t RequirePositiveInt(JsonObjectConst parent, const char *key)
{
    JsonVariantConst value = parent[key];
    if (!value.is<long>() || value.as<long>() <= 0 || value.as<long>() > 2147483647L) {
        Serial.printf("Copied configuration field '%s' must be a positive integer\n", key);
        StopForever("invalid configuration");
    }
    return static_cast<std::uint32_t>(value.as<long>());
}

static void RequireTag(JsonArrayConst tags, std::string_view address, const char *direction)
{
    int matches = 0;
    bool shapeOk = false;
    for (JsonObjectConst tag : tags) {
        if (address == (tag["address"] | "")) {
            ++matches;
            shapeOk = std::strcmp(tag["dataType"] | "", "Boolean") == 0 &&
                      std::strcmp(tag["direction"] | "", direction) == 0;
        }
    }
    if (matches != 1 || !shapeOk) {
        Serial.printf("Configuration must contain exactly one Boolean/%s tag '%.*s'\n",
                      direction, static_cast<int>(address.size()), address.data());
        StopForever("invalid configuration");
    }
}

static void LoadConfiguration()
{
    if (!LittleFS.begin(false)) {
        StopForever("cannot mount LittleFS");
    }
    File file = LittleFS.open(ConfigFilePath, "r");
    if (!file) {
        StopForever("missing /scadalgeria-firmware.json; download it from SCADALGERIA");
    }

    // Startup only: the document (incl. the CA PEM) is freed on return.
    JsonDocument document;
    const DeserializationError error = deserializeJson(document, file);
    file.close();
    if (error) {
        Serial.printf("scadalgeria-firmware.json: %s\n", error.c_str());
        StopForever("invalid configuration");
    }

    JsonObjectConst root = document.as<JsonObjectConst>();
    if (std::strcmp(root["schema"] | "", ConfigSchema) != 0 || (root["schemaVersion"] | 0) != ConfigSchemaVersion) {
        StopForever("unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");
    }

    JsonObjectConst broker = root["mqtt"];
    JsonObjectConst topics = broker["topics"];
    JsonObjectConst policy = root["telemetryPolicy"];
    JsonArrayConst tags = root["tags"];
    if (tags.isNull()) {
        StopForever("copied configuration field 'tags' must be an array");
    }

    const std::uint32_t port = RequirePositiveInt(broker, "port");
    if (port > 65535 || port == 1883) {
        StopForever("the copied port is not an MQTTS port");
    }
    const char *caPem = broker["caCertificatePem"] | "";
    if (std::strstr(caPem, "-----BEGIN CERTIFICATE-----") == nullptr) {
        StopForever("copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");
    }
    caCertificatePem = strdup(caPem);
    if (caCertificatePem == nullptr) {
        StopForever("not enough memory for the CA certificates");
    }

    RequireTag(tags, InputTagAddress, "Input");
    RequireTag(tags, OutputTagAddress, "Output");

    mqttPort = static_cast<std::uint16_t>(port);
    CopyRequiredText(broker, "host", mqttHost);
    CopyRequiredText(broker, "username", mqttUsername);
    CopyPassword(broker);
    CopyRequiredText(topics, "telemetry", telemetryTopic);
    CopyRequiredText(topics, "commands", commandsTopic);
    CopyRequiredText(topics, "commandResults", resultsTopic);

    batchesPerSecond = RequirePositiveInt(policy, "sustainedBatchesPerSecond");
    burstCapacity = RequirePositiveInt(policy, "burstCapacity");
    (void)RequirePositiveInt(policy, "maxOrdinaryFramesPerBatch");  // one frame per batch here
    heartbeatIntervalMs = static_cast<std::uint64_t>(RequirePositiveInt(policy, "heartbeatTimeoutSeconds")) * 500U;
}

// One random ClientId per boot; reused for every reconnect of this boot.
// esp_fill_random() is cryptographically strong while Wi-Fi is running.
static void CreateClientId()
{
    static constexpr char Hex[] = "0123456789abcdef";
    std::uint8_t randomBytes[8];
    esp_fill_random(randomBytes, sizeof(randomBytes));
    std::memcpy(clientId, "scada-", 6);
    for (std::size_t i = 0; i < sizeof(randomBytes); ++i) {
        clientId[6 + i * 2] = Hex[randomBytes[i] >> 4];
        clientId[7 + i * 2] = Hex[randomBytes[i] & 0x0F];
    }
    clientId[22] = '\0';
}


// ============================================================================
// STEP 3 OF 9 — LOCAL DIGITAL I/O
//
// Example wiring:
//   GPIO4  -> dry contact / push-button to GND. INPUT_PULLUP makes it active-low.
//   GPIO18 -> LED or appropriately isolated logic-level input.
//
// Never drive industrial field voltage, relay coils, motors, or contactors
// directly from ESP32 GPIO.
// ============================================================================

constexpr int InputPin = 4;
constexpr int OutputPin = 18;

static void InitializeDigitalIo()
{
    pinMode(InputPin, INPUT_PULLUP);
    pinMode(OutputPin, OUTPUT);

    // Safe initial state for the example.
    digitalWrite(OutputPin, LOW);
}

static int ReadDigitalInput()
{
    return digitalRead(InputPin) == LOW ? 1 : 0;
}

static bool WriteDigitalOutput(int value)
{
    if (value != 0 && value != 1) {
        return false;
    }
    digitalWrite(OutputPin, value == 1 ? HIGH : LOW);
    return true;
}


// ============================================================================
// STEP 4 OF 9 — SEQUENCE + COMMAND-RESULT CACHE (O(1), bounded)
//
// Sequence must keep increasing for the life of the device: the platform
// discards a Sequence it has already seen. With the
// SNTP-synchronized clock this needs no flash writes:
//
//     seq = max(lastSeq + 1, currentUnixMs)
//
// The command-result cache answers QoS-1 redelivery without actuating twice:
// 64 fixed entries in a ring (oldest overwritten first) plus a 128-slot
// open-addressing index (linear probing, backward-shift delete), so lookup,
// insert and eviction are O(1) and nothing is allocated after boot.
// It lives in RAM: fine for this idempotent set-state output. A
// non-idempotent actuator needs a durable command journal.
//
// Everything runs in loop() (ArduinoMqttClient callbacks fire inside
// poll()), so no locking is needed.
// ============================================================================

static std::uint64_t CurrentUnixMs()
{
    timeval now{};
    gettimeofday(&now, nullptr);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000ULL + static_cast<std::uint64_t>(now.tv_usec) / 1000ULL;
}

static std::uint64_t MonotonicMs()
{
    return static_cast<std::uint64_t>(esp_timer_get_time() / 1000);  // no 49-day millis() wrap
}

static std::uint64_t lastSequence = 0;

static std::uint64_t NextSequence(std::uint64_t nowUnixMs)
{
    lastSequence = std::max(lastSequence + 1, nowUnixMs);
    return lastSequence;
}

constexpr std::size_t CommandIdMaxBytes = 128;
constexpr std::size_t ErrorMessageMaxBytes = 96;  // protocol limit is 256; ours are shorter

struct CachedResult {
    bool inUse = false;
    bool success = false;
    std::uint8_t appliedValue = 0;
    std::uint8_t idLength = 0;
    std::uint32_t hash = 0;
    char id[CommandIdMaxBytes]{};
    char error[ErrorMessageMaxBytes + 1]{};

    std::string_view Id() const { return { id, idLength }; }
};

class CommandResultCache {
public:
    static constexpr std::uint32_t Capacity = 64;
    static constexpr std::uint32_t IndexSlots = 128;  // power of two, 2 x capacity
    static constexpr std::uint32_t Mask = IndexSlots - 1;

    const CachedResult *Find(std::string_view id) const
    {
        const std::uint32_t hash = Hash(id);
        for (std::uint32_t slot = hash & Mask; index_[slot] != 0; slot = (slot + 1) & Mask) {
            const CachedResult &entry = entries_[index_[slot] - 1];
            if (entry.hash == hash && entry.Id() == id) {
                return &entry;
            }
        }
        return nullptr;
    }

    const CachedResult &Store(std::string_view id, bool success, int appliedValue, const char *error)
    {
        const std::uint32_t entryNumber = oldest_;
        oldest_ = (oldest_ + 1) % Capacity;

        CachedResult &entry = entries_[entryNumber];
        if (entry.inUse) {
            RemoveFromIndex(entryNumber);  // evict the oldest result
        }

        entry.inUse = true;
        entry.success = success;
        entry.appliedValue = static_cast<std::uint8_t>(appliedValue);
        entry.idLength = static_cast<std::uint8_t>(id.size());
        entry.hash = Hash(id);
        std::memcpy(entry.id, id.data(), id.size());
        std::snprintf(entry.error, sizeof(entry.error), "%s", error != nullptr ? error : "");

        std::uint32_t slot = entry.hash & Mask;
        while (index_[slot] != 0) {
            slot = (slot + 1) & Mask;
        }
        index_[slot] = static_cast<std::uint8_t>(entryNumber + 1);
        return entry;
    }

private:
    static std::uint32_t Hash(std::string_view id)
    {
        std::uint32_t hash = 2166136261U;  // FNV-1a, 32-bit
        for (const char c : id) {
            hash = (hash ^ static_cast<std::uint8_t>(c)) * 16777619U;
        }
        return hash;
    }

    void RemoveFromIndex(std::uint32_t entryNumber)
    {
        std::uint32_t hole = entries_[entryNumber].hash & Mask;
        while (index_[hole] != entryNumber + 1) {
            hole = (hole + 1) & Mask;
        }

        // Backward-shift delete keeps every probe chain intact without tombstones.
        for (std::uint32_t next = (hole + 1) & Mask; index_[next] != 0; next = (next + 1) & Mask) {
            const std::uint32_t home = entries_[index_[next] - 1].hash & Mask;
            if (((next - home) & Mask) >= ((next - hole) & Mask)) {
                index_[hole] = index_[next];
                hole = next;
            }
        }
        index_[hole] = 0;
    }

    std::array<CachedResult, Capacity> entries_{};
    std::array<std::uint8_t, IndexSlots> index_{};  // 0 = empty, else entry + 1
    std::uint32_t oldest_ = 0;                      // next ring entry to overwrite
};

static CommandResultCache resultCache;


// ============================================================================
// STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
//
//   MQTT 3.1.1 (ArduinoMqttClient always sends protocol level 4),
//   CleanSession=true, keep-alive 60 s
//   TLS trusting only the copied CA (setCACert, from memory); WiFiClientSecure
//   then requires a valid chain and checks the certificate against mqttHost
//   username = mqtt.username, password = mqtt.password (the API key)
//
// Arduino-ESP32 3.x uses mbedTLS 3.x, which has no TLS 1.0/1.1: the floor is
// TLS 1.2. There is no plaintext fallback and no setInsecure().
// ============================================================================

WiFiClientSecure networkClient;
MqttClient mqtt(networkClient);

static bool sessionReady = false;   // true after the commands SUBACK grants QoS 1

static void ConfigureTlsAndMqtt()
{
    networkClient.setCACert(caCertificatePem);

    mqtt.setId(clientId);
    mqtt.setUsernamePassword(mqttUsername, mqttPassword);
    mqtt.setCleanSession(true);
    mqtt.setKeepAliveInterval(60UL * 1000UL);
    mqtt.setConnectionTimeout(10UL * 1000UL);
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
// Body is a nested native MessagePack value, never a byte string. The writer
// fills caller-owned static buffers; the reader walks the received bytes in
// place. Neither allocates. ValNum is always float64 (0xcb).
// ============================================================================

constexpr std::uint64_t PacketVersion = 2;
constexpr std::size_t MaxPacketBytes = 1048576;
constexpr std::uint64_t QualityGood = 192;

class MessagePackWriter {
public:
    template <std::size_t N>
    explicit MessagePackWriter(std::array<std::uint8_t, N> &buffer) : data_(buffer.data()), capacity_(N) {}

    // Writes "[2, seq, tsMs," — the caller appends exactly one Body value.
    void BeginPacket()
    {
        const std::uint64_t now = CurrentUnixMs();
        Array(4);
        Uint(PacketVersion);
        Uint(NextSequence(now));
        Uint(now);
    }

    void Nil() { Tagged(0xc0, 0, 0); }
    void Bool(bool value) { Tagged(value ? 0xc3 : 0xc2, 0, 0); }

    void Array(std::uint32_t count)
    {
        if (count < 16) Tagged(static_cast<std::uint8_t>(0x90 | count), 0, 0);
        else            Tagged(0xdc, count, 2);  // our arrays are tiny
    }

    void Uint(std::uint64_t value)
    {
        if (value < 128)              Tagged(static_cast<std::uint8_t>(value), 0, 0);
        else if (value <= 0xff)       Tagged(0xcc, value, 1);
        else if (value <= 0xffff)     Tagged(0xcd, value, 2);
        else if (value <= 0xffffffff) Tagged(0xce, value, 4);
        else                          Tagged(0xcf, value, 8);
    }

    void Float64(double value)
    {
        std::uint64_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        Tagged(0xcb, bits, 8);
    }

    void Str(std::string_view text)
    {
        if (text.size() < 32)          Tagged(static_cast<std::uint8_t>(0xa0 | text.size()), 0, 0);
        else if (text.size() <= 0xff)  Tagged(0xd9, text.size(), 1);
        else                           Tagged(0xda, text.size(), 2);
        Put(text.data(), text.size());
    }

    // 0 when the buffer was too small.
    std::size_t Length() const { return overflow_ ? 0 : length_; }

private:
    void Put(const void *bytes, std::size_t count)
    {
        if (overflow_ || capacity_ - length_ < count) {
            overflow_ = true;
            return;
        }
        std::memcpy(data_ + length_, bytes, count);
        length_ += count;
    }

    void Tagged(std::uint8_t tag, std::uint64_t value, int valueBytes)
    {
        std::uint8_t bytes[9];
        bytes[0] = tag;
        for (int i = 0; i < valueBytes; ++i) {
            bytes[valueBytes - i] = static_cast<std::uint8_t>(value >> (8 * i));  // big-endian
        }
        Put(bytes, static_cast<std::size_t>(valueBytes) + 1);
    }

    std::uint8_t *data_;
    std::size_t capacity_;
    std::size_t length_ = 0;
    bool overflow_ = false;
};

struct MessagePackValue {
    enum class Kind { Nil, Bool, Int, Float, Str, Bin, Array, Map, Ext };

    Kind kind = Kind::Nil;
    bool boolean = false;
    bool aboveInt64 = false;   // Int: uint64 value larger than INT64_MAX
    std::int64_t integer = 0;  // Int
    double real = 0;           // Float
    std::string_view text;     // Str
    std::uint32_t length = 0;  // Bin length, Array / Map item count

    bool IsPositiveInt() const { return kind == Kind::Int && (aboveInt64 || integer > 0); }
};

class MessagePackReader {
public:
    MessagePackReader(const std::uint8_t *data, std::size_t length) : data_(data), length_(length) {}

    std::size_t Position() const { return position_; }

    // Reads one value. Strings, binaries and extensions are consumed whole;
    // for arrays and maps only the header is consumed (length = item count).
    bool ReadHeader(MessagePackValue &value)
    {
        using Kind = MessagePackValue::Kind;
        std::uint64_t tag = 0, raw = 0;
        if (!Take(1, tag)) {
            return false;
        }
        value = MessagePackValue{};
        value.kind = Kind::Int;

        if (tag <= 0x7f) { value.integer = static_cast<std::int64_t>(tag); return true; }
        if (tag >= 0xe0) { value.integer = static_cast<std::int64_t>(tag) - 256; return true; }
        if ((tag & 0xf0) == 0x90) { value.kind = Kind::Array; value.length = tag & 0x0f; return true; }
        if ((tag & 0xf0) == 0x80) { value.kind = Kind::Map; value.length = tag & 0x0f; return true; }
        if ((tag & 0xe0) == 0xa0) { return ReadString(tag & 0x1f, value); }

        switch (tag) {
            case 0xc0: value.kind = Kind::Nil; return true;
            case 0xc2: case 0xc3: value.kind = Kind::Bool; value.boolean = (tag == 0xc3); return true;
            case 0xcc: case 0xcd: case 0xce: case 0xcf:
                if (!Take(std::size_t{1} << (tag - 0xcc), raw)) return false;
                value.aboveInt64 = raw > static_cast<std::uint64_t>(INT64_MAX);
                value.integer = static_cast<std::int64_t>(raw & static_cast<std::uint64_t>(INT64_MAX));
                return true;
            case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
                const std::size_t bytes = std::size_t{1} << (tag - 0xd0);
                if (!Take(bytes, raw)) return false;
                if (bytes < 8 && (raw >> (bytes * 8 - 1)) != 0) {
                    raw |= ~0ULL << (bytes * 8);  // sign-extend
                }
                value.integer = static_cast<std::int64_t>(raw);
                return true;
            }
            case 0xca: {
                if (!Take(4, raw)) return false;
                const auto bits = static_cast<std::uint32_t>(raw);
                float single;
                std::memcpy(&single, &bits, sizeof(single));
                value.kind = Kind::Float;
                value.real = single;
                return true;
            }
            case 0xcb:
                if (!Take(8, raw)) return false;
                value.kind = Kind::Float;
                std::memcpy(&value.real, &raw, sizeof(value.real));
                return true;
            case 0xd9: case 0xda: case 0xdb:
                if (!Take(std::size_t{1} << (tag - 0xd9), raw)) return false;
                return ReadString(raw, value);
            case 0xc4: case 0xc5: case 0xc6:
                if (!Take(std::size_t{1} << (tag - 0xc4), raw)) return false;
                value.kind = Kind::Bin;
                value.length = static_cast<std::uint32_t>(raw);
                return Skip(raw);
            case 0xdc: case 0xdd:
                if (!Take(tag == 0xdc ? 2 : 4, raw)) return false;
                value.kind = Kind::Array;
                value.length = static_cast<std::uint32_t>(raw);
                return true;
            case 0xde: case 0xdf:
                if (!Take(tag == 0xde ? 2 : 4, raw)) return false;
                value.kind = Kind::Map;
                value.length = static_cast<std::uint32_t>(raw);
                return true;
            // Extensions, e.g. the Command Timestamp (type -1: fixext4, fixext8,
            // or ext8 with length 12). The payload is skipped; it is not used.
            case 0xd4: case 0xd5: case 0xd6: case 0xd7: case 0xd8:
                value.kind = Kind::Ext;
                return Skip(1 + (std::uint64_t{1} << (tag - 0xd4)));
            case 0xc7: case 0xc8: case 0xc9:
                if (!Take(std::size_t{1} << (tag - 0xc7), raw)) return false;
                value.kind = Kind::Ext;
                return Skip(1 + raw);
            default:
                return false;  // 0xc1 is never used
        }
    }

    // Reads one complete value (containers are skipped and reported by kind).
    bool ReadValue(MessagePackValue &value)
    {
        if (!ReadHeader(value)) {
            return false;
        }
        if (value.kind == MessagePackValue::Kind::Array) return SkipItems(value.length);
        if (value.kind == MessagePackValue::Kind::Map) return SkipItems(2ULL * value.length);
        return true;
    }

    // Skips items of a container whose header was just read. Iterative, no
    // recursion: every item costs at least one byte, so the count stays bounded.
    bool SkipItems(std::uint64_t pending)
    {
        while (pending > 0) {
            MessagePackValue value;
            if (pending > length_ - position_ || !ReadHeader(value)) {
                return false;
            }
            --pending;
            if (value.kind == MessagePackValue::Kind::Array) pending += value.length;
            if (value.kind == MessagePackValue::Kind::Map) pending += 2ULL * value.length;
        }
        return true;
    }

private:
    bool Take(std::size_t count, std::uint64_t &value)
    {
        if (length_ - position_ < count) {
            return false;
        }
        std::uint64_t result = 0;
        for (std::size_t i = 0; i < count; ++i) {
            result = (result << 8) | data_[position_++];
        }
        value = result;
        return true;
    }

    bool Skip(std::uint64_t count)
    {
        if (length_ - position_ < count) {
            return false;
        }
        position_ += static_cast<std::size_t>(count);
        return true;
    }

    bool ReadString(std::uint64_t length, MessagePackValue &value)
    {
        if (length_ - position_ < length) {
            return false;
        }
        value.kind = MessagePackValue::Kind::Str;
        value.text = std::string_view(reinterpret_cast<const char *>(data_) + position_, static_cast<std::size_t>(length));
        position_ += static_cast<std::size_t>(length);
        return true;
    }

    const std::uint8_t *data_;
    std::size_t length_;
    std::size_t position_ = 0;
};

// ---- SCADALGERIA shapes ------------------------------------------------------

static std::array<std::uint8_t, 96> telemetryBuffer{};
static std::array<std::uint8_t, 320> resultBuffer{};

static std::size_t EncodeTelemetry(int inputValue)
{
    MessagePackWriter writer(telemetryBuffer);
    writer.BeginPacket();
    writer.Array(3);                                   // TagFrameBatch
    writer.Array(1);                                   //   Frames
    writer.Array(5);                                   //     TagFrame
    writer.Str(InputTagAddress);
    writer.Float64(static_cast<double>(inputValue));   //     ValNum 0.0 / 1.0
    writer.Nil();                                      //     ValStr
    writer.Uint(0);                                    //     TsUnixMs 0 = platform stamps
    writer.Uint(QualityGood);                          //     Quality
    writer.Nil();                                      //   TraceId
    writer.Uint(1);                                    //   SchemaVersion
    return writer.Length();
}

static std::size_t EncodeCommandResult(const CachedResult &result)
{
    MessagePackWriter writer(resultBuffer);
    writer.BeginPacket();
    writer.Array(5);                                   // CommandResult
    writer.Str(result.Id());
    writer.Bool(result.success);
    if (result.success) {
        writer.Nil();                                  // ErrorMessage
        writer.Str(result.appliedValue ? R"({"appliedValue":1})" : R"({"appliedValue":0})");
    } else {
        writer.Str(result.error);
        writer.Nil();                                  // Data
    }
    writer.Uint(1);                                    // SchemaVersion
    return writer.Length();
}

struct Command {
    std::string_view id;
    std::uint32_t fieldCount = 0;
    MessagePackValue address, value, expiry, requiresConfirmation, confirmed, schema;
};

// Returns nullptr on success, otherwise why the packet must be dropped. A
// dropped packet has no usable Id, so no result can be correlated.
static const char *DecodeCommand(const std::uint8_t *payload, std::size_t length, Command &command)
{
    using Kind = MessagePackValue::Kind;
    if (length == 0 || length > MaxPacketBytes) {
        return "Command packet is empty or too large";
    }

    // 1) The whole payload must be exactly one well-formed MessagePack value.
    MessagePackReader check(payload, length);
    if (!check.SkipItems(1) || check.Position() != length) {
        return "Command packet is not valid MessagePack";
    }

    // 2) Packet = [2, Sequence > 0, Timestamp > 0, Body:array]
    MessagePackReader reader(payload, length);
    MessagePackValue packet, version, sequence, timestamp, body;
    if (!reader.ReadHeader(packet) || packet.kind != Kind::Array || packet.length != 4 ||
        !reader.ReadValue(version) || version.kind != Kind::Int || version.integer != static_cast<std::int64_t>(PacketVersion) ||
        !reader.ReadValue(sequence) || !sequence.IsPositiveInt() ||
        !reader.ReadValue(timestamp) || !timestamp.IsPositiveInt() ||
        !reader.ReadHeader(body) || body.kind != Kind::Array) {
        return "Unsupported command packet";
    }

    // 3) Body[0] = Id, a non-empty string of at most 128 bytes.
    MessagePackValue id;
    if (body.length == 0 || !reader.ReadValue(id) || id.kind != Kind::Str ||
        id.text.empty() || id.text.size() > CommandIdMaxBytes) {
        return "Command without a valid Id";
    }

    command = Command{};
    command.id = id.text;
    command.fieldCount = body.length;

    // 4) Remaining fields by position; anything beyond the tenth is ignored
    //    here because a 10-field check follows in STEP 8.
    MessagePackValue ignored;
    MessagePackValue *fields[10] = {
        nullptr, &command.address, &command.value, &ignored, &command.expiry,
        &ignored, &ignored, &command.requiresConfirmation, &command.confirmed, &command.schema,
    };
    for (std::uint32_t index = 1; index < body.length && index < 10; ++index) {
        if (!reader.ReadValue(*fields[index])) {
            return "Command packet is not valid MessagePack";
        }
    }
    return nullptr;
}


// Publishes one ready packet at QoS 1, retain=false. The size is known, so
// ArduinoMqttClient streams it without its own payload buffer, and
// endMessage() waits for the PUBACK.
static bool PublishPacket(const char *topic, const std::uint8_t *packet, std::size_t length)
{
    if (length == 0 || !mqtt.beginMessage(topic, static_cast<unsigned long>(length), false, 1)) {
        return false;
    }
    if (mqtt.write(packet, length) != length) {
        mqtt.stop();
        return false;
    }
    return mqtt.endMessage() == 1;
}


// ============================================================================
// STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
//
// di.input1 is sent when it changes and re-sent every heartbeatTimeoutSeconds/2
// so the connection stays online. The token bucket enforces the copied
// sustainedBatchesPerSecond / burstCapacity in integer milli-tokens. When no
// token is available only a "pending" flag is kept: the latest value wins,
// nothing queues. TsUnixMs = 0 asks the platform to stamp the capture time.
// ============================================================================

class TokenBucket {
public:
    // Called once: the platform keeps counting across reconnects.
    void Initialize(std::uint64_t nowMs)
    {
        milliTokens_ = CapacityMilli();
        updatedMs_ = nowMs;
    }

    bool TryTake(std::uint64_t nowMs)
    {
        // elapsed ms x tokens/s = milli-tokens
        const std::int64_t refill = static_cast<std::int64_t>(nowMs - updatedMs_) *
                                    static_cast<std::int64_t>(batchesPerSecond);
        updatedMs_ = nowMs;
        milliTokens_ = std::min(CapacityMilli(), milliTokens_ + refill);
        if (milliTokens_ >= 1000) {
            milliTokens_ -= 1000;
            return true;
        }
        return false;
    }

private:
    // A quarter token stays in reserve: network delay can bring two batches closer
    // together than they were sent, and the platform discards what exceeds the limit.
    static std::int64_t CapacityMilli()
    {
        return burstCapacity > 1 ? static_cast<std::int64_t>(burstCapacity) * 1000 - 250 : 1000;
    }

    std::int64_t milliTokens_ = 0;
    std::uint64_t updatedMs_ = 0;
};

static TokenBucket telemetryBucket;
static int lastSentValue = -1;
static bool telemetryPending = false;
static std::uint64_t nextHeartbeatMs = 0;

static bool PublishDigitalInput(int value)
{
    if (!PublishPacket(telemetryTopic, telemetryBuffer.data(), EncodeTelemetry(value))) {
        return false;
    }
    Serial.printf("Telemetry sent: di.input1=%d\n", value);
    return true;
}

static void ServiceTelemetry(std::uint64_t nowMs)
{
    const int value = ReadDigitalInput();
    if (value != lastSentValue || nowMs >= nextHeartbeatMs) {
        telemetryPending = true;
    }
    if (telemetryPending && telemetryBucket.TryTake(nowMs) && PublishDigitalInput(value)) {
        lastSentValue = value;
        telemetryPending = false;
        nextHeartbeatMs = nowMs + heartbeatIntervalMs;
    }
}


// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent with a new sequence,
// no actuation) → validate (field count, schema, address, expiry,
// confirmation, value) → actuate → cache → publish result.
//
// The MQTT callback only copies the payload into a small fixed inbox; the
// command is handled later from loop(), because ArduinoMqttClient can invoke
// the callback while endMessage() is waiting for a PUBACK.
// ============================================================================

constexpr std::size_t InboxSlots = 4;
constexpr std::size_t InboxSlotBytes = 1024;

struct InboundCommand {
    std::size_t length = 0;
    std::uint8_t payload[InboxSlotBytes]{};
};

static std::array<InboundCommand, InboxSlots> inbox{};
static std::size_t inboxHead = 0;
static std::size_t inboxCount = 0;

static void OnMqttMessage(int messageSize)
{
    // The only subscription is the commands topic, so every PUBLISH is a
    // command packet. The whole payload is always read: ArduinoMqttClient
    // sends the PUBACK when the last byte has been read.
    const std::size_t size = messageSize > 0 ? static_cast<std::size_t>(messageSize) : 0;
    if (size > InboxSlotBytes || inboxCount == InboxSlots) {
        std::uint8_t discard[64];
        while (mqtt.available() > 0 && mqtt.read(discard, sizeof(discard)) > 0) {
        }
        Serial.println(size > InboxSlotBytes ? "Command packet dropped: larger than the inbox slot"
                                             : "Command packet dropped: inbox full");
        return;
    }

    InboundCommand &slot = inbox[(inboxHead + inboxCount) % InboxSlots];
    slot.length = 0;
    while (slot.length < size) {
        const int read = mqtt.read(slot.payload + slot.length, size - slot.length);
        if (read <= 0) {
            return;  // connection lost mid-message; nothing is queued
        }
        slot.length += static_cast<std::size_t>(read);
    }
    ++inboxCount;
}

static void PublishCommandResult(const CachedResult &result)
{
    if (!PublishPacket(resultsTopic, resultBuffer.data(), EncodeCommandResult(result))) {
        Serial.println("Command result publish failed");
    }
}

static bool ParseOutputBit(const MessagePackValue &value, int &bit)
{
    using Kind = MessagePackValue::Kind;
    if (value.kind == Kind::Bool) {
        bit = value.boolean ? 1 : 0;
        return true;
    }
    if (value.kind == Kind::Int && !value.aboveInt64 && (value.integer == 0 || value.integer == 1)) {
        bit = static_cast<int>(value.integer);
        return true;
    }
    if (value.kind == Kind::Float && (value.real == 0.0 || value.real == 1.0)) {
        bit = value.real == 1.0 ? 1 : 0;
        return true;
    }
    return false;
}

// Returns nullptr when the command was applied, otherwise the error message.
static const char *ExecuteCommand(const Command &command, int &appliedValue,
                                  char *error, std::size_t errorCapacity)
{
    using Kind = MessagePackValue::Kind;
    if (command.fieldCount != 10) {
        return "Command must contain exactly 10 fields";
    }
    if (command.schema.kind != Kind::Int || command.schema.aboveInt64 || command.schema.integer != 2) {
        if (command.schema.kind == Kind::Int && !command.schema.aboveInt64) {
            std::snprintf(error, errorCapacity, "Unsupported command schema version %lld",
                          static_cast<long long>(command.schema.integer));
            return error;
        }
        return "Unsupported command schema version";
    }
    if (command.address.kind != Kind::Str || command.address.text != OutputTagAddress) {
        if (command.address.kind == Kind::Str) {
            std::snprintf(error, errorCapacity, "Unsupported command address: %.*s",
                          static_cast<int>(std::min<std::size_t>(command.address.text.size(), 64)),
                          command.address.text.data());
            return error;
        }
        return "Unsupported command address";
    }
    if (command.expiry.kind != Kind::Int ||
        (!command.expiry.aboveInt64 && command.expiry.integer <= static_cast<std::int64_t>(CurrentUnixMs() / 1000))) {
        return "Command expired";
    }
    const bool requiresConfirmation = command.requiresConfirmation.kind == Kind::Bool && command.requiresConfirmation.boolean;
    const bool confirmed = command.confirmed.kind == Kind::Bool && command.confirmed.boolean;
    if (requiresConfirmation && !confirmed) {
        return "Command requires operator confirmation";
    }
    if (!ParseOutputBit(command.value, appliedValue)) {
        return "do.output1 accepts only 0 or 1";
    }
    if (!WriteDigitalOutput(appliedValue)) {
        return "Local output write failed";
    }
    Serial.printf("Command applied: do.output1=%d\n", appliedValue);
    return nullptr;
}

static void HandleCommand(const std::uint8_t *payload, std::size_t length)
{
    Command command;
    const char *dropReason = DecodeCommand(payload, length, command);
    if (dropReason != nullptr) {
        Serial.printf("Command packet dropped: %s\n", dropReason);
        return;
    }

    if (const CachedResult *cached = resultCache.Find(command.id)) {
        Serial.printf("Command redelivery %.*s: re-sending cached result\n",
                      static_cast<int>(command.id.size()), command.id.data());
        PublishCommandResult(*cached);
        return;
    }

    char error[ErrorMessageMaxBytes + 1];
    int appliedValue = 0;
    const char *failure = ExecuteCommand(command, appliedValue, error, sizeof(error));
    if (failure != nullptr) {
        Serial.printf("Command rejected: %s\n", failure);
    }

    PublishCommandResult(resultCache.Store(command.id, failure == nullptr, appliedValue, failure));
}

static void DrainInbox()
{
    while (inboxCount > 0 && mqtt.connected()) {
        const InboundCommand &slot = inbox[inboxHead];
        inboxHead = (inboxHead + 1) % InboxSlots;
        --inboxCount;
        HandleCommand(slot.payload, slot.length);
    }
}


// ============================================================================
// STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
//
// CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop
// instead of hammering the broker. Other failures reconnect after 1 s, 2 s,
// 4 s ... 60 s plus up to 50 % random jitter. The session is ready after the
// commands SUBACK grants QoS 1.
// ============================================================================

constexpr std::uint32_t ReconnectMinMs = 1000;
constexpr std::uint32_t ReconnectMaxMs = 60000;

static std::uint32_t reconnectDelayMs = ReconnectMinMs;
static std::uint64_t nextConnectAttemptMs = 0;

static void ScheduleReconnect(std::uint64_t nowMs)
{
    const std::uint32_t jitter = esp_random() % (reconnectDelayMs / 2 + 1);
    nextConnectAttemptMs = nowMs + reconnectDelayMs + jitter;
    Serial.printf("Reconnecting in %u ms\n", static_cast<unsigned>(reconnectDelayMs + jitter));
    reconnectDelayMs = std::min(reconnectDelayMs * 2, ReconnectMaxMs);
}

static bool ConnectAndSubscribe()
{
    Serial.printf("Connecting to mqtts://%s:%u as %s\n", mqttHost, mqttPort, clientId);
    if (!mqtt.connect(mqttHost, mqttPort)) {
        const int code = mqtt.connectError();
        Serial.printf("MQTT connect failed, code=%d\n", code);
        if (code == MQTT_BAD_USER_NAME_OR_PASSWORD || code == MQTT_NOT_AUTHORIZED) {
            StopForever("CONNECT rejected; check the API key in the configuration file (download it again if it was replaced), its scopes and its connection");
        }
        char tlsError[96];
        if (networkClient.lastError(tlsError, sizeof(tlsError)) != 0) {
            Serial.printf("TLS: %s\n", tlsError);
        }
        return false;
    }

    // subscribe() waits for the SUBACK; subscribeQoS() is the granted QoS.
    if (!mqtt.subscribe(commandsTopic, 1) || mqtt.subscribeQoS() != 1) {
        if (mqtt.connected()) {
            StopForever("command subscription refused (does the API key have the 'Read commands' scope?)");
        }
        return false;  // connection dropped while waiting: retry with backoff
    }

    sessionReady = true;
    reconnectDelayMs = ReconnectMinMs;  // a healthy session resets the backoff
    lastSentValue = -1;                 // re-send after every new session
    Serial.println("Session ready: telemetry and commands enabled");
    return true;
}

static void WaitForWiFiAndUtcTime()
{
    // The surrounding application owns Wi-Fi provisioning (WiFi.begin(...)).
    while (WiFi.status() != WL_CONNECTED) {
        Serial.println("Waiting for Wi-Fi...");
        delay(1000);
    }

    configTime(0, 0, "pool.ntp.org");
    while (std::time(nullptr) < 1700000000) {
        Serial.println("Waiting for SNTP time synchronization...");
        delay(500);
    }
    Serial.println("UTC time synchronized");
}

void setup()
{
    Serial.begin(115200);

    InitializeDigitalIo();
    LoadConfiguration();
    CreateClientId();
    WaitForWiFiAndUtcTime();

    ConfigureTlsAndMqtt();
    mqtt.onMessage(OnMqttMessage);
    telemetryBucket.Initialize(MonotonicMs());
}

void loop()
{
    const std::uint64_t now = MonotonicMs();

    if (!mqtt.connected()) {
        if (sessionReady) {
            sessionReady = false;
            Serial.println("MQTT disconnected");
            ScheduleReconnect(now);
        } else if (now >= nextConnectAttemptMs && WiFi.status() == WL_CONNECTED && !ConnectAndSubscribe()) {
            ScheduleReconnect(MonotonicMs());  // the attempt itself can take longer than the delay
        }
        delay(10);
        return;
    }

    mqtt.poll();       // keep-alive + inbound packets (fills the inbox)
    DrainInbox();      // commands → results

    if (mqtt.connected()) {
        ServiceTelemetry(now);
    }

    delay(10);
}
