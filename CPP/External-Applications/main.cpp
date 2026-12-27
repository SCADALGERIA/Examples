/*
 * SCADALGERIA Direct Firmware example — Raspberry Pi 5 / C++
 *
 * This single file demonstrates the complete device-side lifecycle of the
 * current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
 * packet v2):
 *
 *     1. Load the firmware configuration file (schema v4); it already contains
 *        the API key.
 *     2. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the
 *        copied CA and the copied host name.
 *     3. Authenticate with the CONNECT password (the API key from the file).
 *     4. Subscribe to the exact commands topic at QoS 1.
 *     5. Publish the digital input on change and as a heartbeat, within the
 *        copied telemetry policy.
 *     6. Receive a digital-output command, deduplicate and validate it, apply
 *        it, and publish the command result.
 *     7. Reconnect with exponential backoff and jitter.
 *
 * Hardware used by the snippet:
 *
 *     BCM17 -> active-low digital input -> SCADALGERIA tag "di.input1"
 *     BCM27 -> digital output          <- SCADALGERIA tag "do.output1"
 *
 * This is a protocol + GPIO reference, not a complete deployment. The
 * surrounding application owns service management, watchdogs, network
 * provisioning, OTA, secure storage of the configuration file, and production
 * diagnostics.
 */


// ============================================================================
// STEP 1 OF 9 — IMPORTS AND TARGET NOTES
//
//   Paho MQTT C++ (synchronous mqtt::client) -> MQTT 3.1.1 + TLS
//   nlohmann/json                            -> copied JSON (startup only)
//   libgpiod v2                              -> Pi 5 GPIO
//   OpenSSL                                  -> CSPRNG (TLS via Paho)
//
// MessagePack is written and read by a small codec in STEP 6: the packets
// have fixed shapes, so the hot path needs no heap allocation of our own.
//
// Build (Raspberry Pi OS 64-bit, libraries installed):
//   g++ -std=c++20 -O2 -Wall -Wextra main.cpp -o scadalgeria-example
//       -lpaho-mqttpp3 -lpaho-mqtt3as -lgpiod -lcrypto        (one line)
// ============================================================================

#include <mqtt/client.h>

#include <gpiod.h>
#include <nlohmann/json.hpp>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;


// ============================================================================
// STEP 2 OF 9 — FIRMWARE CONFIGURATION FILE (schema v4)
//
//   Connections → your connection → Copy firmware configuration →
//   Download JSON saves "scadalgeria-firmware.json":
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
// The JSON is parsed and validated once; only the fields needed for the
// session are kept.
// ============================================================================

constexpr std::string_view ConfigSchema = "scadalgeria.direct-firmware.provisioning";
constexpr int ConfigSchemaVersion = 4;

constexpr std::string_view InputTagAddress = "di.input1";
constexpr std::string_view OutputTagAddress = "do.output1";

struct Configuration
{
    std::string host;
    int port = 0;
    std::string caPem;
    std::string username;
    std::string password;                            // the API key: never logged
    std::string telemetryTopic;
    std::string commandsTopic;
    std::string resultsTopic;
    double batchesPerSecond = 0;
    double burstCapacity = 0;
    std::chrono::milliseconds heartbeatInterval{};   // heartbeatTimeoutSeconds / 2
};

using Json = nlohmann::json;

static const Json &requireObject(const Json &parent, const char *key)
{
    static const Json Empty = Json::object();          // missing -> "field missing" below
    const auto found = parent.find(key);
    return found != parent.end() && found->is_object() ? *found : Empty;
}

static std::string requireText(const Json &object, const char *key)
{
    const auto found = object.find(key);
    if (found == object.end() || !found->is_string() || found->get_ref<const std::string &>().empty())
        throw std::runtime_error(std::string("Configuration field '") + key
                                 + "' is missing or empty; download the configuration again");
    return found->get<std::string>();
}

// SCADALGERIA API keys are 1 to 512 ASCII characters with no line breaks; the
// broker receives the value verbatim as the MQTT CONNECT password.
constexpr std::size_t PasswordMaxCharacters = 512;

static std::string requirePassword(const Json &broker)
{
    const auto found = broker.find("password");
    if (found == broker.end() || !found->is_string())
        throw std::runtime_error("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
    const auto &password = found->get_ref<const std::string &>();
    if (password.empty() || password.size() > PasswordMaxCharacters || password.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos)
        throw std::runtime_error("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
    return password;
}

static int requirePositiveInt(const Json &object, const char *key)
{
    const auto found = object.find(key);
    if (found == object.end() || !found->is_number_integer() || found->get<long long>() <= 0
        || found->get<long long>() > INT32_MAX)
        throw std::runtime_error(std::string("Copied configuration field '") + key + "' must be a positive integer");
    return found->get<int>();
}

static void requireTag(const Json &tags, std::string_view address, std::string_view direction)
{
    const Json *match = nullptr;
    int matches = 0;
    for (const auto &tag : tags)
    {
        if (tag.is_object() && tag.value("address", "") == address)
        {
            match = &tag;
            ++matches;
        }
    }
    if (matches != 1 || match->value("dataType", "") != "Boolean" || match->value("direction", "") != direction)
        throw std::runtime_error("Configuration must contain exactly one Boolean/" + std::string(direction)
                                 + " tag '" + std::string(address) + "'");
}

static Configuration loadConfiguration()
{
    const char *path = std::getenv("SCADALGERIA_CONFIG_FILE");
    if (path == nullptr || *path == '\0') path = "scadalgeria-firmware.json";

    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error(std::string("Unable to read ") + path);
    const Json document = Json::parse(input, nullptr, /* allow_exceptions */ false);
    if (!document.is_object()) throw std::runtime_error("The copied configuration is not a JSON object");

    if (document.value("schema", "") != ConfigSchema || document.value("schemaVersion", 0) != ConfigSchemaVersion)
        throw std::runtime_error("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");

    const Json &broker = requireObject(document, "mqtt");
    const Json &topics = requireObject(broker, "topics");
    const Json &policy = requireObject(document, "telemetryPolicy");
    const auto tags = document.find("tags");
    if (tags == document.end() || !tags->is_array())
        throw std::runtime_error("Copied configuration field 'tags' must be an array");

    Configuration configuration;
    configuration.port = requirePositiveInt(broker, "port");
    if (configuration.port > 65535 || configuration.port == 1883)
        throw std::runtime_error("The copied port is not an MQTTS port");
    configuration.caPem = requireText(broker, "caCertificatePem");
    if (configuration.caPem.find("-----BEGIN CERTIFICATE-----") == std::string::npos)
        throw std::runtime_error("Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");

    requireTag(*tags, InputTagAddress, "Input");
    requireTag(*tags, OutputTagAddress, "Output");

    configuration.host = requireText(broker, "host");
    configuration.username = requireText(broker, "username");
    configuration.password = requirePassword(broker);
    configuration.telemetryTopic = requireText(topics, "telemetry");
    configuration.commandsTopic = requireText(topics, "commands");
    configuration.resultsTopic = requireText(topics, "commandResults");
    configuration.batchesPerSecond = requirePositiveInt(policy, "sustainedBatchesPerSecond");
    configuration.burstCapacity = requirePositiveInt(policy, "burstCapacity");
    (void)requirePositiveInt(policy, "maxOrdinaryFramesPerBatch");   // >= 1: one frame per batch
    configuration.heartbeatInterval = std::chrono::milliseconds(requirePositiveInt(policy, "heartbeatTimeoutSeconds") * 500LL);
    return configuration;   // the parsed document is released here
}

// One cryptographically random ClientId per running process; reused on reconnect.
static std::string createClientId()
{
    std::array<unsigned char, 8> random{};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1)
        throw std::runtime_error("RAND_bytes failed while creating the MQTT ClientId");
    static constexpr char Hex[] = "0123456789abcdef";
    std::string value = "scada-";
    for (auto byte : random)
    {
        value.push_back(Hex[byte >> 4]);
        value.push_back(Hex[byte & 0x0F]);
    }
    return value;
}


// ============================================================================
// STEP 3 OF 9 — LOCAL DIGITAL I/O
//
// BCM17 is an active-low input with pull-up (switch to GND).
// BCM27 is the set-state output controlled by "do.output1".
//
// Use correct isolation/driver hardware for field equipment: drive only a
// current-limited LED or an isolated logic input. Verify the gpiochip with
// "gpioinfo" on the target image.
// ============================================================================

constexpr unsigned InputGpio = 17;
constexpr unsigned OutputGpio = 27;

class DigitalIo
{
public:
    explicit DigitalIo(const char *gpioChip)
    {
        const unsigned inputOffset = InputGpio;
        const unsigned outputOffset = OutputGpio;

        auto *inputSettings = gpiod_line_settings_new();
        auto *outputSettings = gpiod_line_settings_new();
        auto *lineConfig = gpiod_line_config_new();
        auto *requestConfig = gpiod_request_config_new();

        if (
            inputSettings == nullptr
            || outputSettings == nullptr
            || lineConfig == nullptr
            || requestConfig == nullptr
        )
        {
            throw std::runtime_error(
                "Unable to allocate libgpiod configuration"
            );
        }

        gpiod_line_settings_set_direction(
            inputSettings,
            GPIOD_LINE_DIRECTION_INPUT
        );

        gpiod_line_settings_set_bias(
            inputSettings,
            GPIOD_LINE_BIAS_PULL_UP
        );

        gpiod_line_settings_set_direction(
            outputSettings,
            GPIOD_LINE_DIRECTION_OUTPUT
        );

        gpiod_line_settings_set_output_value(
            outputSettings,
            GPIOD_LINE_VALUE_INACTIVE
        );

        if (
            gpiod_line_config_add_line_settings(
                lineConfig,
                &inputOffset,
                1,
                inputSettings
            ) < 0
            || gpiod_line_config_add_line_settings(
                lineConfig,
                &outputOffset,
                1,
                outputSettings
            ) < 0
        )
        {
            throw std::runtime_error(
                "Unable to configure GPIO lines"
            );
        }

        gpiod_request_config_set_consumer(
            requestConfig,
            "scadalgeria-example"
        );

        chip_ = gpiod_chip_open(
            gpioChip
        );

        if (chip_ != nullptr)
        {
            request_ = gpiod_chip_request_lines(
                chip_,
                requestConfig,
                lineConfig
            );
        }

        gpiod_request_config_free(requestConfig);
        gpiod_line_config_free(lineConfig);
        gpiod_line_settings_free(inputSettings);
        gpiod_line_settings_free(outputSettings);

        if (request_ == nullptr)
        {
            if (chip_ != nullptr) gpiod_chip_close(chip_);
            throw std::runtime_error(
                std::string("Unable to request GPIO lines on ") + gpioChip
            );
        }
    }

    DigitalIo(const DigitalIo &) = delete;
    DigitalIo &operator=(const DigitalIo &) = delete;

    ~DigitalIo()
    {
        gpiod_line_request_release(request_);
        gpiod_chip_close(chip_);
    }

    // Return 1 when the active-low switch is asserted, otherwise 0.
    int readInput() const
    {
        auto value = gpiod_line_request_get_value(
            request_,
            InputGpio
        );

        if (value == GPIOD_LINE_VALUE_ERROR)
        {
            throw std::runtime_error(
                "GPIO input read failed"
            );
        }

        return value == GPIOD_LINE_VALUE_INACTIVE
            ? 1
            : 0;
    }

    bool writeOutput(int value)
    {
        auto lineValue = value == 1
            ? GPIOD_LINE_VALUE_ACTIVE
            : GPIOD_LINE_VALUE_INACTIVE;

        return gpiod_line_request_set_value(
            request_,
            OutputGpio,
            lineValue
        ) == 0;
    }

private:
    gpiod_chip *chip_ = nullptr;
    gpiod_line_request *request_ = nullptr;
};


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
// It is a fixed ring of 64 results (oldest overwritten first) plus a
// 128-bucket chained hash index: O(1) lookup, insert and eviction, and no
// heap allocation after startup. It lives in RAM: fine for this idempotent
// set-state output. A non-idempotent actuator needs a durable command journal.
// ============================================================================

constexpr std::size_t MaxCommandId = 128;
constexpr std::size_t MaxErrorMessage = 256;

static std::uint64_t currentUnixMilliseconds()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count()
    );
}

class SequenceCounter
{
public:
    std::uint64_t next()
    {
        last_ = std::max(last_ + 1, currentUnixMilliseconds());
        return last_;
    }

private:
    std::uint64_t last_ = 0;
};

struct CommandResult
{
    bool used = false;
    std::int16_t nextInBucket = -1;
    std::uint8_t idLength = 0;
    std::array<char, MaxCommandId> commandId{};
    bool success = false;
    int appliedValue = 0;
    std::uint16_t errorLength = 0;
    std::array<char, MaxErrorMessage + 1> errorMessage{};

    std::string_view id() const { return {commandId.data(), idLength}; }
    std::string_view error() const { return {errorMessage.data(), errorLength}; }
};

class CommandResultCache
{
public:
    static constexpr std::size_t Capacity = 64;

    CommandResultCache() { buckets_.fill(-1); }

    const CommandResult *find(std::string_view id) const
    {
        for (auto index = buckets_[bucketOf(id)]; index >= 0; index = entries_[index].nextInBucket)
            if (entries_[index].id() == id) return &entries_[index];
        return nullptr;
    }

    // Reserves the oldest slot for a new command Id (evicting what was there).
    CommandResult &reserve(std::string_view id)
    {
        const auto slot = static_cast<std::int16_t>(oldest_);
        oldest_ = (oldest_ + 1) % Capacity;
        CommandResult &entry = entries_[slot];

        if (entry.used)                                   // unlink the evicted Id
        {
            std::int16_t *link = &buckets_[bucketOf(entry.id())];
            while (*link != slot) link = &entries_[*link].nextInBucket;
            *link = entry.nextInBucket;
        }

        entry = CommandResult{};
        entry.used = true;
        entry.idLength = static_cast<std::uint8_t>(id.size());
        std::memcpy(entry.commandId.data(), id.data(), id.size());

        const auto bucket = bucketOf(id);
        entry.nextInBucket = buckets_[bucket];
        buckets_[bucket] = slot;
        return entry;
    }

private:
    static constexpr std::size_t Buckets = 128;           // power of two, load <= 0.5

    static std::size_t bucketOf(std::string_view id)
    {
        std::uint32_t hash = 2166136261u;                 // FNV-1a
        for (unsigned char c : id) hash = (hash ^ c) * 16777619u;
        return hash & (Buckets - 1);
    }

    std::array<CommandResult, Capacity> entries_{};
    std::array<std::int16_t, Buckets> buckets_{};
    std::size_t oldest_ = 0;
};


// ============================================================================
// STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
//
//   MQTT 3.1.1, CleanSession=true, keep-alive 60 s
//   TLS 1.2+ trusting only the copied CA, host name verified
//   username = mqtt.username, password = mqtt.password (the API key)
//
// Paho MQTT C++ (through Paho C) reads the trust anchor only from a file
// path, so the copied PEM is written once at startup to a private (0600)
// temporary file that is deleted at exit. When a trust store is given, Paho
// does not load the system CA store, so only the copied CA is trusted.
// TLS 1.0/1.1 are refused by OpenSSL 3 at its default security level, which
// is why OpenSSL 3 is required. There is no plaintext fallback and no
// "insecure" switch.
// ============================================================================

constexpr int MqttQos = 1;
constexpr auto KeepAlive = 60s;
constexpr auto ConnectTimeout = 15s;
constexpr auto OperationTimeout = 20s;                    // longer than ConnectTimeout, so no connect is left running

class PrivateCaFile
{
public:
    explicit PrivateCaFile(std::string pem) : pem_(std::move(pem))
    {
        if (OpenSSL_version_num() < 0x30000000L)
            throw std::runtime_error("OpenSSL 3.0 or newer is required (TLS 1.2 minimum)");
        write();
    }

    PrivateCaFile(const PrivateCaFile &) = delete;
    PrivateCaFile &operator=(const PrivateCaFile &) = delete;
    ~PrivateCaFile() { remove(); }

    // Paho reads the file again at every connect, and a system that cleans /tmp can delete it
    // while a long session is open.
    void ensure()
    {
        if (path_.empty() || ::access(path_.c_str(), R_OK) != 0) write();
    }

    const std::string &path() const { return path_; }

    void remove()
    {
        if (!path_.empty()) ::unlink(path_.c_str());
        path_.clear();
    }

private:
    void write()
    {
        const char *directory = std::getenv("TMPDIR");
        path_ = std::string(directory != nullptr && *directory != '\0' ? directory : "/tmp") + "/scadalgeria-ca-XXXXXX";

        const int descriptor = ::mkstemp(path_.data());   // created with mode 0600
        if (descriptor < 0)
        {
            path_.clear();
            throw std::runtime_error("Unable to create the private CA file");
        }
        const bool written = ::fchmod(descriptor, 0600) == 0
            && ::write(descriptor, pem_.data(), pem_.size()) == static_cast<ssize_t>(pem_.size());
        if (::close(descriptor) != 0 || !written)
        {
            remove();
            throw std::runtime_error("Unable to write the private CA file");
        }
    }

    std::string pem_;
    std::string path_;
};

static mqtt::connect_options buildConnectOptions(
    const Configuration &configuration,
    const PrivateCaFile &caFile
)
{
    auto tls = mqtt::ssl_options_builder()
        .trust_store(caFile.path())                      // only the copied CA is trusted
        .enable_server_cert_auth(true)                   // verify the certificate chain
        .verify(true)                                    // verify the host name
        .ssl_version(MQTT_SSL_VERSION_TLS_1_2)
        // No error_handler: Paho C++ 1.7.0 calls it through a pointer to options that no longer
        // exist, and every TLS failure would crash the client.
        .finalize();

    return mqtt::connect_options_builder()
        .mqtt_version(MQTTVERSION_3_1_1)
        .clean_session(true)
        .keep_alive_interval(KeepAlive)
        .connect_timeout(ConnectTimeout)
        .user_name(configuration.username)
        .password(configuration.password)                // never logged
        .ssl(std::move(tls))
        .finalize();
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
// fills one reused fixed buffer; the reader walks the received payload in
// place with std::string_view fields.
// ============================================================================

constexpr int PacketVersion = 2;
constexpr std::size_t MaxPacketBytes = 1048576;
constexpr int QualityGood = 192;

class PacketWriter
{
public:
    std::span<const std::uint8_t> bytes() const { return {buffer_.data(), length_}; }
    bool overflow() const { return overflow_; }

    void beginPacket(std::uint64_t sequence)
    {
        length_ = 0;
        overflow_ = false;
        array(4);
        unsignedInt(PacketVersion);
        unsignedInt(sequence);
        unsignedInt(currentUnixMilliseconds());
    }

    void nil() { put(0xc0); }
    void boolean(bool value) { put(value ? 0xc3 : 0xc2); }
    void array(std::uint8_t count) { put(static_cast<std::uint8_t>(0x90 | count)); }   // our arrays are < 16

    void unsignedInt(std::uint64_t value)
    {
        if (value <= 0x7F) put(static_cast<std::uint8_t>(value));
        else if (value <= 0xFF) bigEndian(0xcc, value, 1);
        else if (value <= 0xFFFF) bigEndian(0xcd, value, 2);
        else if (value <= 0xFFFFFFFFu) bigEndian(0xce, value, 4);
        else bigEndian(0xcf, value, 8);
    }

    void float64(double value)                                  // always 0xcb
    {
        std::uint64_t bits;
        std::memcpy(&bits, &value, sizeof bits);
        bigEndian(0xcb, bits, 8);
    }

    void text(std::string_view value)                           // bounded strings only
    {
        if (value.size() < 32) put(static_cast<std::uint8_t>(0xa0 | value.size()));
        else if (value.size() <= 0xFF) bigEndian(0xd9, value.size(), 1);
        else bigEndian(0xda, value.size(), 2);
        putBytes(value.data(), value.size());
    }

private:
    void put(std::uint8_t byte) { putBytes(&byte, 1); }

    void putBytes(const void *data, std::size_t count)
    {
        if (overflow_ || count > buffer_.size() - length_)
        {
            overflow_ = true;
            return;
        }
        std::memcpy(buffer_.data() + length_, data, count);
        length_ += count;
    }

    void bigEndian(std::uint8_t marker, std::uint64_t value, int byteCount)
    {
        put(marker);
        for (int i = byteCount - 1; i >= 0; --i) put(static_cast<std::uint8_t>(value >> (8 * i)));
    }

    std::array<std::uint8_t, 1024> buffer_{};   // largest packet: result with 128-byte Id + 256-byte error
    std::size_t length_ = 0;
    bool overflow_ = false;
};

struct Value
{
    enum class Kind { Nil, Bool, Int, BigUint, Float, Text, Other };
    Kind kind = Kind::Other;
    bool boolean = false;
    std::int64_t integer = 0;           // Kind::Int: any value that fits int64
    double number = 0;
    std::string_view text;              // Kind::Text: points into the payload
};

class PacketReader
{
public:
    explicit PacketReader(std::span<const std::uint8_t> payload) : cursor_(payload.data()), end_(payload.data() + payload.size()) {}

    bool atEnd() const { return cursor_ == end_; }

    bool arrayHeader(std::uint32_t &count)
    {
        std::uint8_t marker;
        std::uint64_t raw;
        if (!byte(marker)) return false;
        if ((marker & 0xf0) == 0x90) { count = marker & 0x0f; return true; }
        if (marker == 0xdc && bigEndian(2, raw)) { count = static_cast<std::uint32_t>(raw); return true; }
        if (marker == 0xdd && bigEndian(4, raw)) { count = static_cast<std::uint32_t>(raw); return true; }
        return false;
    }

    // Reads one value. Scalars are decoded; bin, ext (including the Timestamp
    // extension type -1), arrays and maps are skipped and reported as Other.
    bool value(Value &out, int depth = 0)
    {
        std::uint8_t marker;
        std::uint64_t raw = 0;
        if (depth > MaxSkipDepth || !byte(marker)) return false;
        out = Value{};

        if (marker <= 0x7f) return integer(out, marker);
        if (marker >= 0xe0) return integer(out, static_cast<std::int8_t>(marker));
        if ((marker & 0xe0) == 0xa0) return text(out, marker & 0x1f);
        if ((marker & 0xf0) == 0x90) return skip(marker & 0x0f, depth + 1);
        if ((marker & 0xf0) == 0x80) return skip((marker & 0x0f) * 2ULL, depth + 1);

        switch (marker)
        {
        case 0xc0: out.kind = Value::Kind::Nil; return true;
        case 0xc2: case 0xc3: out.kind = Value::Kind::Bool; out.boolean = marker == 0xc3; return true;
        case 0xcc: case 0xcd: case 0xce: case 0xcf:
            if (!bigEndian(1 << (marker - 0xcc), raw)) return false;
            if (raw > static_cast<std::uint64_t>(INT64_MAX)) { out.kind = Value::Kind::BigUint; return true; }
            return integer(out, static_cast<std::int64_t>(raw));
        case 0xd0: case 0xd1: case 0xd2: case 0xd3:
        {
            const int byteCount = 1 << (marker - 0xd0);
            if (!bigEndian(byteCount, raw)) return false;
            const int shift = 64 - 8 * byteCount;                 // sign-extend
            return integer(out, shift ? static_cast<std::int64_t>(raw << shift) >> shift : static_cast<std::int64_t>(raw));
        }
        case 0xca:
        {
            if (!bigEndian(4, raw)) return false;
            const auto bits = static_cast<std::uint32_t>(raw);
            float number;
            std::memcpy(&number, &bits, sizeof number);
            out.kind = Value::Kind::Float;
            out.number = number;
            return true;
        }
        case 0xcb:
            if (!bigEndian(8, raw)) return false;
            std::memcpy(&out.number, &raw, sizeof out.number);
            out.kind = Value::Kind::Float;
            return true;
        case 0xd9: case 0xda: case 0xdb:
            return bigEndian(1 << (marker - 0xd9), raw) && text(out, raw);
        case 0xc4: case 0xc5: case 0xc6:                           // bin 8/16/32
            return bigEndian(1 << (marker - 0xc4), raw) && take(raw) != nullptr;
        case 0xd4: return take(1 + 1) != nullptr;                  // fixext 1..16: type + data
        case 0xd5: return take(1 + 2) != nullptr;
        case 0xd6: return take(1 + 4) != nullptr;                  // Timestamp 32
        case 0xd7: return take(1 + 8) != nullptr;                  // Timestamp 64
        case 0xd8: return take(1 + 16) != nullptr;
        case 0xc7: case 0xc8: case 0xc9:                           // ext 8/16/32 (Timestamp 96 = ext8 len 12)
            return bigEndian(1 << (marker - 0xc7), raw) && take(1 + raw) != nullptr;
        case 0xdc: case 0xdd:                                      // array 16/32
            return bigEndian(2 << (marker - 0xdc), raw) && skip(raw, depth + 1);
        case 0xde: case 0xdf:                                      // map 16/32
            return bigEndian(2 << (marker - 0xde), raw) && skip(raw * 2, depth + 1);
        default:
            return false;                                          // 0xc1 is never used
        }
    }

private:
    static constexpr int MaxSkipDepth = 16;

    const std::uint8_t *take(std::uint64_t count)
    {
        if (static_cast<std::uint64_t>(end_ - cursor_) < count) return nullptr;
        const auto *start = cursor_;
        cursor_ += count;
        return start;
    }

    bool byte(std::uint8_t &out)
    {
        const auto *data = take(1);
        if (data != nullptr) out = *data;
        return data != nullptr;
    }

    bool bigEndian(int byteCount, std::uint64_t &out)
    {
        const auto *data = take(static_cast<std::uint64_t>(byteCount));
        if (data == nullptr) return false;
        out = 0;
        for (int i = 0; i < byteCount; ++i) out = (out << 8) | data[i];
        return true;
    }

    static bool integer(Value &out, std::int64_t value)
    {
        out.kind = Value::Kind::Int;
        out.integer = value;
        return true;
    }

    bool text(Value &out, std::uint64_t length)
    {
        const auto *data = take(length);
        if (data == nullptr) return false;
        out.kind = Value::Kind::Text;
        out.text = {reinterpret_cast<const char *>(data), static_cast<std::size_t>(length)};
        return true;
    }

    // Every item consumes at least one byte, so skipping is O(payload length).
    bool skip(std::uint64_t count, int depth)
    {
        Value ignored;
        for (std::uint64_t i = 0; i < count; ++i)
            if (!value(ignored, depth)) return false;
        return true;
    }

    const std::uint8_t *cursor_;
    const std::uint8_t *end_;
};

constexpr std::uint32_t CommandFields = 10;

struct Command
{
    std::uint32_t fieldCount = 0;
    std::array<Value, CommandFields> fields{};   // fields beyond 10 are read and discarded
};

static bool isPositiveInteger(const Value &value)
{
    return value.kind == Value::Kind::BigUint || (value.kind == Value::Kind::Int && value.integer > 0);
}

// Validates the packet envelope and decodes the Command body in place.
static bool decodeCommand(std::span<const std::uint8_t> payload, Command &command)
{
    if (payload.empty() || payload.size() > MaxPacketBytes) return false;
    PacketReader reader(payload);
    std::uint32_t packetFields = 0;
    Value version, sequence, timestamp;

    if (!reader.arrayHeader(packetFields) || packetFields != 4
        || !reader.value(version) || version.kind != Value::Kind::Int || version.integer != PacketVersion
        || !reader.value(sequence) || !isPositiveInteger(sequence)
        || !reader.value(timestamp) || !isPositiveInteger(timestamp)
        || !reader.arrayHeader(command.fieldCount))
        return false;

    for (std::uint32_t i = 0; i < command.fieldCount; ++i)
    {
        Value extra;
        if (!reader.value(i < CommandFields ? command.fields[i] : extra, 1)) return false;
    }
    return reader.atEnd();                       // no trailing bytes
}


// ============================================================================
// STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
//
// di.input1 is sent when it changes and re-sent every
// heartbeatTimeoutSeconds/2 so the connection stays online. The token bucket
// enforces the copied sustainedBatchesPerSecond / burstCapacity. When no
// token is available only a "pending" flag is kept: the latest value wins,
// nothing queues. TsUnixMs = 0 asks the platform to stamp the capture time.
// ============================================================================

class TokenBucket
{
public:
    // A quarter token stays in reserve: network delay can bring two batches closer
    // together than they were sent, and the platform discards what exceeds the limit.
    TokenBucket(double ratePerSecond, double burstCapacity)
        : rate_(ratePerSecond), capacity_(std::max(1.0, burstCapacity - 0.25)), tokens_(capacity_), updated_(std::chrono::steady_clock::now()) {}

    bool take(std::chrono::steady_clock::time_point now)
    {
        const std::chrono::duration<double> elapsed = now - updated_;
        tokens_ = std::min(capacity_, tokens_ + elapsed.count() * rate_);
        updated_ = now;
        if (tokens_ < 1.0) return false;
        tokens_ -= 1.0;
        return true;
    }

private:
    double rate_;
    double capacity_;
    double tokens_;
    std::chrono::steady_clock::time_point updated_;
};

class ScadalgeriaDevice
{
public:
    ScadalgeriaDevice(const Configuration &configuration, mqtt::client &client, DigitalIo &io)
        : configuration_(configuration),
          client_(client),
          io_(io),
          telemetryTopic_(configuration.telemetryTopic),   // resolved once, shared by every publish
          resultsTopic_(configuration.resultsTopic),
          bucket_(configuration.batchesPerSecond, configuration.burstCapacity) {}

    void startSession() { lastSentValue_ = -1; }           // re-send after every new session

    // Called at the input sampling rate while the session is ready.
    void serviceTelemetry()
    {
        const int value = io_.readInput();
        const auto now = std::chrono::steady_clock::now();
        if (value != lastSentValue_ || now >= nextHeartbeat_) pending_ = true;
        if (pending_ && bucket_.take(now))
        {
            writer_.beginPacket(sequence_.next());
            writer_.array(3);                          // TagFrameBatch
            writer_.array(1);                          // Frames
            writer_.array(5);                          // TagFrame
            writer_.text(InputTagAddress);
            writer_.float64(value ? 1.0 : 0.0);        // Boolean -> ValNum 0.0 / 1.0
            writer_.nil();                             // ValStr
            writer_.unsignedInt(0);                    // TsUnixMs 0: platform stamps capture time
            writer_.unsignedInt(QualityGood);
            writer_.nil();                             // TraceId
            writer_.unsignedInt(1);                    // SchemaVersion
            publish(telemetryTopic_);

            std::cout << "Telemetry sent: " << InputTagAddress << '=' << value << '\n';
            lastSentValue_ = value;
            pending_ = false;
            nextHeartbeat_ = now + configuration_.heartbeatInterval;
        }
    }


// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent, no actuation) →
// validate (field count, schema, address, expiry, confirmation, value) →
// actuate → cache → publish result.
// ============================================================================

    void handleCommand(std::span<const std::uint8_t> payload)
    {
        Command command;
        if (!decodeCommand(payload, command))
        {
            std::cerr << "Command packet dropped: Unsupported command packet\n";
            return;
        }
        const Value &id = command.fields[0];
        if (command.fieldCount == 0 || id.kind != Value::Kind::Text || id.text.empty() || id.text.size() > MaxCommandId)
        {
            std::cerr << "Command packet dropped: Command without a valid Id\n";
            return;
        }

        if (const CommandResult *cached = results_.find(id.text))
        {
            std::cout << "Command redelivery " << id.text << ": re-sending cached result\n";
            publishResult(*cached);
            return;
        }

        CommandResult &result = results_.reserve(id.text);
        execute(command, result);                      // the result is cached before it is published
        publishResult(result);
    }

private:
    static bool parseOutputBit(const Value &value, int &bit)
    {
        switch (value.kind)
        {
        case Value::Kind::Bool: bit = value.boolean ? 1 : 0; return true;
        case Value::Kind::Int: bit = static_cast<int>(value.integer); return value.integer == 0 || value.integer == 1;
        case Value::Kind::Float: bit = value.number == 1.0 ? 1 : 0; return value.number == 0.0 || value.number == 1.0;
        default: return false;
        }
    }

    __attribute__((format(printf, 2, 3)))
    static void reject(CommandResult &result, const char *format, ...)
    {
        std::va_list arguments;
        va_start(arguments, format);
        const int length = std::vsnprintf(result.errorMessage.data(), result.errorMessage.size(), format, arguments);
        va_end(arguments);
        result.success = false;
        result.errorLength = static_cast<std::uint16_t>(std::clamp(length, 0, static_cast<int>(MaxErrorMessage)));
        std::cout << "Command rejected: " << result.error() << '\n';
    }

    void execute(const Command &command, CommandResult &result)
    {
        const auto &fields = command.fields;
        const auto nowSeconds = static_cast<std::int64_t>(currentUnixMilliseconds() / 1000);
        int outputValue = 0;

        if (command.fieldCount != CommandFields)
            reject(result, "Command must contain exactly 10 fields");
        else if (fields[9].kind != Value::Kind::Int || fields[9].integer != 2)
        {
            if (fields[9].kind == Value::Kind::Int) reject(result, "Unsupported command schema version %lld", static_cast<long long>(fields[9].integer));
            else reject(result, "Unsupported command schema version");
        }
        else if (fields[1].kind != Value::Kind::Text || fields[1].text != OutputTagAddress)
        {
            if (fields[1].kind == Value::Kind::Text) reject(result, "Unsupported command address: %.*s", static_cast<int>(std::min<std::size_t>(fields[1].text.size(), 128)), fields[1].text.data());
            else reject(result, "Unsupported command address");
        }
        else if (fields[4].kind != Value::Kind::BigUint && (fields[4].kind != Value::Kind::Int || fields[4].integer <= nowSeconds))
            reject(result, "Command expired");
        else if (fields[7].kind == Value::Kind::Bool && fields[7].boolean && !(fields[8].kind == Value::Kind::Bool && fields[8].boolean))
            reject(result, "Command requires operator confirmation");
        else if (!parseOutputBit(fields[2], outputValue))
            reject(result, "do.output1 accepts only 0 or 1");
        else if (!io_.writeOutput(outputValue))
            reject(result, "Unable to write do.output1");
        else
        {
            result.success = true;
            result.appliedValue = outputValue;
            std::cout << "Command applied: " << OutputTagAddress << '=' << outputValue << '\n';
        }
    }

    void publishResult(const CommandResult &result)
    {
        writer_.beginPacket(sequence_.next());
        writer_.array(5);
        writer_.text(result.id());
        writer_.boolean(result.success);
        if (result.success)
        {
            std::array<char, 32> data{};
            const int length = std::snprintf(data.data(), data.size(), "{\"appliedValue\":%d}", result.appliedValue);
            writer_.nil();
            writer_.text({data.data(), static_cast<std::size_t>(length)});
        }
        else
        {
            writer_.text(result.error());
            writer_.nil();
        }
        writer_.unsignedInt(1);
        publish(resultsTopic_);
    }

    // QoS 1, retain=false; the synchronous client waits for PUBACK. A failure
    // throws mqtt::exception and the main loop reconnects.
    void publish(const mqtt::string_ref &topic)
    {
        if (writer_.overflow()) throw std::runtime_error("Packet does not fit the encode buffer");
        const auto bytes = writer_.bytes();
        client_.publish(topic, bytes.data(), bytes.size(), MqttQos, false);
    }

    const Configuration &configuration_;
    mqtt::client &client_;
    DigitalIo &io_;
    const mqtt::string_ref telemetryTopic_;
    const mqtt::string_ref resultsTopic_;
    TokenBucket bucket_;
    SequenceCounter sequence_;
    CommandResultCache results_;
    PacketWriter writer_;
    int lastSentValue_ = -1;                           // -1: nothing sent in this session
    bool pending_ = false;
    std::chrono::steady_clock::time_point nextHeartbeat_{};
};


// ============================================================================
// STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
//
// CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop
// instead of hammering the broker. Other failures reconnect with backoff
// 1 s → 60 s plus jitter. The session is ready after the commands SUBACK
// grants QoS 1. try_consume_message_for() with a short timeout lets one
// thread serve commands and 20 Hz input sampling.
// ============================================================================

static std::atomic<bool> stopRequested{false};

enum class SessionOutcome { Ready, Retry, Stop };

static SessionOutcome openSession(mqtt::client &client, PrivateCaFile &caFile, const Configuration &configuration, const std::string &clientId)
{
    try
    {
        caFile.ensure();
        client.connect(buildConnectOptions(configuration, caFile));
    }
    catch (const mqtt::exception &error)
    {
        const int code = error.get_return_code();
        if (code == 4 || code == 5)
        {
            std::cerr << "MQTT CONNECT rejected: return code " << code << '\n'
                      << "Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection\n";
            return SessionOutcome::Stop;
        }
        std::cerr << "Connect failed: " << error.what() << '\n';
        if (client.is_connected()) try { client.disconnect(); } catch (const mqtt::exception &) {}
        return SessionOutcome::Retry;
    }
    catch (const std::runtime_error &error)            // the CA file could not be written again
    {
        std::cerr << error.what() << '\n';
        return SessionOutcome::Retry;
    }
    std::cout << "MQTTS connected as " << clientId << "; subscribing to commands\n";

    try
    {
        const auto response = client.subscribe(configuration.commandsTopic, MqttQos);   // waits for SUBACK
        const auto &granted = response.get_reason_codes();
        if (granted.size() == 1 && granted[0] == mqtt::ReasonCode::GRANTED_QOS_1)
        {
            std::cout << "Session ready: telemetry and commands enabled\n";
            return SessionOutcome::Ready;
        }
    }
    catch (const mqtt::exception &error)
    {
        if (error.get_return_code() != MQTT_BAD_SUBSCRIBE)
        {
            std::cerr << "Command subscription failed: " << error.what() << '\n';
            try { client.disconnect(); } catch (const mqtt::exception &) {}
            return SessionOutcome::Retry;
        }
    }
    std::cerr << "Command subscription refused (does the API key have the 'Read commands' scope?)\n";
    try { client.disconnect(); } catch (const mqtt::exception &) {}
    return SessionOutcome::Stop;
}

static void waitBeforeReconnect(double &delaySeconds)
{
    std::uint16_t random = 0;
    (void)RAND_bytes(reinterpret_cast<unsigned char *>(&random), sizeof random);
    const double wait = delaySeconds + delaySeconds / 2 * (random / 65535.0);
    std::printf("Reconnecting in %.1f s\n", wait);
    std::fflush(stdout);

    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(wait);
    while (!stopRequested && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(100ms);
    delaySeconds = std::min(delaySeconds * 2, 60.0);
}

int main()
{
    std::signal(SIGINT, [](int) { stopRequested = true; });
    std::signal(SIGTERM, [](int) { stopRequested = true; });
    std::cout << std::unitbuf;

    try
    {
        const Configuration configuration = loadConfiguration();
        const std::string clientId = createClientId();

        const char *gpioChip = std::getenv("SCADALGERIA_GPIO_CHIP");
        DigitalIo io(gpioChip != nullptr && *gpioChip != '\0' ? gpioChip : "/dev/gpiochip0");

        PrivateCaFile caFile(configuration.caPem);
        const std::string serverUri = "ssl://" + configuration.host + ":" + std::to_string(configuration.port);
        mqtt::client client(serverUri, clientId, mqtt::create_options(MQTTVERSION_3_1_1));
        client.set_timeout(OperationTimeout);

        ScadalgeriaDevice device(configuration, client, io);
        double reconnectDelay = 1.0;
        bool sessionReady = false;
        bool permanentFailure = false;

        while (!stopRequested)
        {
            if (!sessionReady)
            {
                const auto outcome = openSession(client, caFile, configuration, clientId);
                if (outcome == SessionOutcome::Stop) { permanentFailure = true; break; }
                if (outcome == SessionOutcome::Retry) { waitBeforeReconnect(reconnectDelay); continue; }
                sessionReady = true;
                reconnectDelay = 1.0;
                device.startSession();
            }

            bool connectionLost = false;
            try
            {
                mqtt::const_message_ptr message;
                if (client.try_consume_message_for(&message, 50ms) && message                 // 20 Hz input sampling
                    && message->get_topic() == configuration.commandsTopic)
                {
                    const auto &payload = message->get_payload();
                    device.handleCommand({reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size()});
                }
                connectionLost = !client.is_connected();
                if (!connectionLost) device.serviceTelemetry();
            }
            catch (const mqtt::exception &error)      // publish timeout or failure
            {
                std::cerr << "MQTT error: " << error.what() << '\n';
                connectionLost = true;
            }

            if (connectionLost)
            {
                std::cerr << "MQTT disconnected\n";
                sessionReady = false;
                try { if (client.is_connected()) client.disconnect(); } catch (const mqtt::exception &) {}
                waitBeforeReconnect(reconnectDelay);
            }
        }

        try { if (client.is_connected()) client.disconnect(); } catch (const mqtt::exception &) {}
        return permanentFailure ? 1 : 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Fatal: " << error.what() << '\n';
        return 2;
    }
}
