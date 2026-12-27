/*
 * SCADALGERIA Direct Firmware example — C++ / ESP32 / ESP-IDF 6.1
 *
 * This single file demonstrates the complete device-side lifecycle of the
 * current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
 * packet v2) on an ESP32:
 *
 *   1. Load the firmware configuration file (schema v4) from SPIFFS; it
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
 * This is a protocol + GPIO reference, not a complete ESP-IDF project. The
 * surrounding firmware owns Wi-Fi/Ethernet (esp_netif + default event loop),
 * secure storage of the configuration file, watchdogs, OTA and production
 * diagnostics.
 */


// ============================================================================
// STEP 1 OF 9 — IMPORTS AND TARGET NOTES
//
//   ESP-IDF 6.1 components : esp_driver_gpio, nvs_flash, spiffs, esp_netif,
//                            esp_timer, esp_hw_support (RNG), log, freertos
//   Component registry     : espressif/mqtt  (ESP-MQTT, moved out of IDF 6)
//                            espressif/cjson (cJSON,    moved out of IDF 6)
//
// MessagePack is written and read by the small, allocation-free codec in
// STEP 6: the packets have fixed shapes, so no MessagePack library is needed.
// ============================================================================

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "nvs_flash.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>
#include <sys/time.h>

static const char *LogTag = "scadalgeria";

// Configuration errors are permanent: log once and park the task instead of
// rebooting in a loop. GPIO18 is already in its safe OFF state by then.
[[noreturn]] static void StopForever()
{
    ESP_LOGE(LogTag, "SCADALGERIA client stopped; fix the provisioning and reboot");
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}


// ============================================================================
// STEP 2 OF 9 — FIRMWARE CONFIGURATION FILE (schema v4)
//
//   Connections → your connection → Copy firmware configuration → Download JSON
//   saves "scadalgeria-firmware.json". Flash it into the SPIFFS partition so
//   it is readable at /spiffs/scadalgeria-firmware.json:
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
// The file contains the broker CA as PEM (about 6 KB, three certificates). The
// CA is kept in one heap copy of its exact size, so it has no fixed limit here.
// ============================================================================

namespace ScadaConfig {

constexpr const char *ConfigFilePath = "/spiffs/scadalgeria-firmware.json";
constexpr long ConfigFileMaxBytes = 32 * 1024;
constexpr std::string_view Schema = "scadalgeria.direct-firmware.provisioning";
constexpr int SchemaVersion = 4;

constexpr std::string_view InputTag = "di.input1";
constexpr std::string_view OutputTag = "do.output1";

char mqttUri[300]{};             // "mqtts://<host>:<port>"
const char *caCertificatePem{};  // heap copy; ESP-MQTT keeps the pointer: never freed
char mqttUsername[384]{};
char telemetryTopic[256]{};
char commandsTopic[256]{};
char resultsTopic[256]{};
char mqttPassword[513]{};        // the API key (at most 512 chars): never logged
char clientId[23]{};             // "scada-" + 16 hex + NUL

std::uint32_t batchesPerSecond{};
std::uint32_t burstCapacity{};
std::uint64_t heartbeatIntervalMs{};

static const char *RequireText(const cJSON *parent, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsString(value) || value->valuestring == nullptr || value->valuestring[0] == '\0') {
        ESP_LOGE(LogTag, "Configuration field '%s' is missing or empty; download the configuration again", key);
        StopForever();
    }
    return value->valuestring;
}

static std::uint32_t RequirePositiveInt(const cJSON *parent, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsNumber(value) || value->valuedouble < 1 || value->valuedouble > 2147483647.0 ||
        value->valuedouble != static_cast<double>(value->valueint)) {
        ESP_LOGE(LogTag, "Copied configuration field '%s' must be a positive integer", key);
        StopForever();
    }
    return static_cast<std::uint32_t>(value->valueint);
}

// SCADALGERIA API keys are 1 to 512 ASCII characters with no line breaks; the
// broker receives the value verbatim as the MQTT CONNECT password.
constexpr std::size_t PasswordMaxCharacters = 512;

static const char *RequirePassword(const cJSON *broker)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(broker, "password");
    const std::size_t length = cJSON_IsString(value) && value->valuestring != nullptr ? std::strlen(value->valuestring) : 0;
    if (length == 0 || length > PasswordMaxCharacters || std::strpbrk(value->valuestring, "\r\n") != nullptr) {
        ESP_LOGE(LogTag, "Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
        StopForever();
    }
    return value->valuestring;
}

template <std::size_t Capacity>
static void CopyText(char (&destination)[Capacity], const char *value, const char *key)
{
    const std::size_t length = std::strlen(value);
    if (length >= Capacity) {
        ESP_LOGE(LogTag, "Copied configuration field '%s' is longer than this example allows", key);
        StopForever();
    }
    std::memcpy(destination, value, length + 1);
}

static bool IsText(const cJSON *value, std::string_view expected)
{
    return cJSON_IsString(value) && expected == value->valuestring;
}

static void RequireTag(const cJSON *tags, std::string_view address, std::string_view direction)
{
    int matches = 0;
    bool shapeOk = false;
    const cJSON *tag = nullptr;
    cJSON_ArrayForEach(tag, tags) {
        if (IsText(cJSON_GetObjectItemCaseSensitive(tag, "address"), address)) {
            ++matches;
            shapeOk = IsText(cJSON_GetObjectItemCaseSensitive(tag, "dataType"), "Boolean") &&
                      IsText(cJSON_GetObjectItemCaseSensitive(tag, "direction"), direction);
        }
    }
    if (matches != 1 || !shapeOk) {
        ESP_LOGE(LogTag, "Configuration must contain exactly one Boolean/%.*s tag '%.*s'",
                 static_cast<int>(direction.size()), direction.data(),
                 static_cast<int>(address.size()), address.data());
        StopForever();
    }
}

static cJSON *ReadConfigurationDocument()
{
    esp_vfs_spiffs_conf_t spiffs{};
    spiffs.base_path = "/spiffs";
    spiffs.partition_label = nullptr;
    spiffs.max_files = 2;
    spiffs.format_if_mount_failed = false;
    const esp_err_t mountResult = esp_vfs_spiffs_register(&spiffs);
    if (mountResult != ESP_OK && mountResult != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(LogTag, "Cannot mount SPIFFS: %s", esp_err_to_name(mountResult));
        StopForever();
    }

    FILE *file = std::fopen(ConfigFilePath, "rb");
    if (file == nullptr) {
        ESP_LOGE(LogTag, "Missing %s; download it from SCADALGERIA", ConfigFilePath);
        StopForever();
    }
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::rewind(file);
    if (size <= 0 || size > ConfigFileMaxBytes) {
        ESP_LOGE(LogTag, "%s is empty or larger than %ld bytes", ConfigFilePath, ConfigFileMaxBytes);
        StopForever();
    }

    // Startup only: the text and the cJSON tree are freed after validation.
    auto *text = static_cast<char *>(std::malloc(static_cast<std::size_t>(size)));
    if (text == nullptr || std::fread(text, 1, static_cast<std::size_t>(size), file) != static_cast<std::size_t>(size)) {
        ESP_LOGE(LogTag, "Cannot read %s", ConfigFilePath);
        StopForever();
    }
    std::fclose(file);

    cJSON *document = cJSON_ParseWithLength(text, static_cast<std::size_t>(size));
    std::free(text);
    if (document == nullptr) {
        ESP_LOGE(LogTag, "%s is not valid JSON", ConfigFilePath);
        StopForever();
    }
    return document;
}

static void LoadConfiguration()
{
    cJSON *document = ReadConfigurationDocument();

    const cJSON *schemaVersion = cJSON_GetObjectItemCaseSensitive(document, "schemaVersion");
    if (!IsText(cJSON_GetObjectItemCaseSensitive(document, "schema"), Schema) ||
        !cJSON_IsNumber(schemaVersion) || schemaVersion->valuedouble != SchemaVersion) {
        ESP_LOGE(LogTag, "Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");
        StopForever();
    }

    // A missing object yields nullptr, and every Require* below then reports
    // the exact missing field.
    const cJSON *broker = cJSON_GetObjectItemCaseSensitive(document, "mqtt");
    const cJSON *topics = cJSON_GetObjectItemCaseSensitive(broker, "topics");
    const cJSON *policy = cJSON_GetObjectItemCaseSensitive(document, "telemetryPolicy");
    const cJSON *tags = cJSON_GetObjectItemCaseSensitive(document, "tags");
    if (!cJSON_IsArray(tags)) {
        ESP_LOGE(LogTag, "Copied configuration field 'tags' must be an array");
        StopForever();
    }

    const std::uint32_t port = RequirePositiveInt(broker, "port");
    if (port > 65535 || port == 1883) {
        ESP_LOGE(LogTag, "The copied port is not an MQTTS port");
        StopForever();
    }
    const char *caPem = RequireText(broker, "caCertificatePem");
    if (std::strstr(caPem, "-----BEGIN CERTIFICATE-----") == nullptr) {
        ESP_LOGE(LogTag, "Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");
        StopForever();
    }

    RequireTag(tags, InputTag, "Input");
    RequireTag(tags, OutputTag, "Output");

    const int written = std::snprintf(mqttUri, sizeof(mqttUri), "mqtts://%s:%u",
                                      RequireText(broker, "host"), static_cast<unsigned>(port));
    if (written < 0 || static_cast<std::size_t>(written) >= sizeof(mqttUri)) {
        ESP_LOGE(LogTag, "Copied configuration field 'host' is longer than this example allows");
        StopForever();
    }
    caCertificatePem = strdup(caPem);
    if (caCertificatePem == nullptr) {
        ESP_LOGE(LogTag, "Not enough memory for the CA certificates");
        StopForever();
    }
    CopyText(mqttUsername, RequireText(broker, "username"), "username");
    CopyText(mqttPassword, RequirePassword(broker), "password");
    CopyText(telemetryTopic, RequireText(topics, "telemetry"), "telemetry");
    CopyText(commandsTopic, RequireText(topics, "commands"), "commands");
    CopyText(resultsTopic, RequireText(topics, "commandResults"), "commandResults");

    batchesPerSecond = RequirePositiveInt(policy, "sustainedBatchesPerSecond");
    burstCapacity = RequirePositiveInt(policy, "burstCapacity");
    (void)RequirePositiveInt(policy, "maxOrdinaryFramesPerBatch");  // one frame per batch here
    heartbeatIntervalMs = static_cast<std::uint64_t>(RequirePositiveInt(policy, "heartbeatTimeoutSeconds")) * 500U;

    cJSON_Delete(document);
}

// One random ClientId per boot; reused for every reconnect of this boot.
// esp_fill_random() is cryptographically strong while Wi-Fi/BT is running.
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

void Load()
{
    LoadConfiguration();
    CreateClientId();
}

} // namespace ScadaConfig


// ============================================================================
// STEP 3 OF 9 — LOCAL DIGITAL I/O
//
// Example wiring:
//   GPIO4  -> dry-contact / push-button to GND, using the ESP32 pull-up.
//   GPIO18 -> LED / logic-level isolated interface.
//
// Never connect industrial field voltage, relay coils, contactors, motors, or
// other inductive loads directly to ESP32 GPIO.
// ============================================================================

class DigitalIo {
public:
    static constexpr gpio_num_t InputPin = GPIO_NUM_4;
    static constexpr gpio_num_t OutputPin = GPIO_NUM_18;

    void Initialize() const
    {
        gpio_config_t input{};
        input.pin_bit_mask = 1ULL << InputPin;
        input.mode = GPIO_MODE_INPUT;
        input.pull_up_en = GPIO_PULLUP_ENABLE;
        input.pull_down_en = GPIO_PULLDOWN_DISABLE;
        input.intr_type = GPIO_INTR_DISABLE;

        gpio_config_t output{};
        output.pin_bit_mask = 1ULL << OutputPin;
        output.mode = GPIO_MODE_OUTPUT;
        output.pull_up_en = GPIO_PULLUP_DISABLE;
        output.pull_down_en = GPIO_PULLDOWN_DISABLE;
        output.intr_type = GPIO_INTR_DISABLE;

        ESP_ERROR_CHECK(gpio_config(&input));
        ESP_ERROR_CHECK(gpio_config(&output));

        // Safe initial state for the example.
        ESP_ERROR_CHECK(gpio_set_level(OutputPin, 0));
    }

    int ReadInput() const
    {
        // GPIO4 uses a pull-up, so closing the contact to GND means logical 1.
        return gpio_get_level(InputPin) == 0 ? 1 : 0;
    }

    bool WriteOutput(int value) const
    {
        if (value != 0 && value != 1) {
            return false;
        }
        return gpio_set_level(OutputPin, static_cast<std::uint32_t>(value)) == ESP_OK;
    }
};

static DigitalIo digitalIo;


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
// ============================================================================

static std::uint64_t CurrentUnixMs()
{
    timeval now{};
    gettimeofday(&now, nullptr);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000ULL + static_cast<std::uint64_t>(now.tv_usec) / 1000ULL;
}

static std::uint64_t MonotonicMs()
{
    return static_cast<std::uint64_t>(esp_timer_get_time() / 1000);
}

class SequenceGenerator {
public:
    // Called from the telemetry task and the MQTT task, hence the spinlock.
    std::uint64_t Next(std::uint64_t nowUnixMs)
    {
        taskENTER_CRITICAL(&lock_);
        last_ = std::max(last_ + 1, nowUnixMs);
        const std::uint64_t sequence = last_;
        taskEXIT_CRITICAL(&lock_);
        return sequence;
    }

private:
    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    std::uint64_t last_ = 0;
};

static SequenceGenerator sequenceGenerator;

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
//   MQTT 3.1.1, CleanSession=true, keep-alive 60 s
//   TLS trusting only the copied CA (from memory), hostname verified
//   username = mqtt.username, password = mqtt.password (the API key)
//
// ESP-TLS uses mbedTLS, whose ESP-IDF build has no TLS 1.0/1.1: the floor is
// TLS 1.2 (TLS 1.3 when CONFIG_MBEDTLS_SSL_PROTO_TLS1_3 is enabled). There
// is no plaintext fallback and no "insecure" switch.
// ============================================================================

static esp_mqtt_client_handle_t mqttClient = nullptr;

static std::atomic<bool> sessionReady{false};    // true after the commands SUBACK grants QoS 1
static std::atomic<bool> connectionLost{false};  // set by the MQTT task, consumed by STEP 9
static std::atomic<bool> stopRequested{false};   // CONNACK 4/5 or refused subscription
static int commandSubscriptionId = -1;

static void CreateMqttClient()
{
    esp_mqtt_client_config_t config{};

    config.broker.address.uri = ScadaConfig::mqttUri;
    config.broker.verification.certificate = ScadaConfig::caCertificatePem;  // NUL-terminated PEM
    config.broker.verification.skip_cert_common_name_check = false;

    config.credentials.client_id = ScadaConfig::clientId;
    config.credentials.username = ScadaConfig::mqttUsername;
    config.credentials.authentication.password = ScadaConfig::mqttPassword;

    config.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
    config.session.disable_clean_session = false;  // CleanSession = true
    config.session.keepalive = 60;

    // STEP 9 owns reconnects so it can apply backoff with jitter.
    config.network.disable_auto_reconnect = true;

    mqttClient = esp_mqtt_client_init(&config);
    if (mqttClient == nullptr) {
        ESP_LOGE(LogTag, "esp_mqtt_client_init failed");
        StopForever();
    }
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
        Uint(sequenceGenerator.Next(now));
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
    writer.Str(ScadaConfig::InputTag);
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
                                    static_cast<std::int64_t>(ScadaConfig::batchesPerSecond);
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
        return ScadaConfig::burstCapacity > 1 ? static_cast<std::int64_t>(ScadaConfig::burstCapacity) * 1000 - 250 : 1000;
    }

    std::int64_t milliTokens_ = 0;
    std::uint64_t updatedMs_ = 0;
};

static TokenBucket telemetryBucket;

static bool PublishDigitalInput(int value)
{
    const std::size_t length = EncodeTelemetry(value);
    if (length == 0 ||
        esp_mqtt_client_publish(mqttClient, ScadaConfig::telemetryTopic,
                                reinterpret_cast<const char *>(telemetryBuffer.data()),
                                static_cast<int>(length), 1, 0) < 0) {
        return false;
    }
    ESP_LOGI(LogTag, "Telemetry sent: di.input1=%d", value);
    return true;
}


// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent with a new sequence,
// no actuation) → validate (field count, schema, address, expiry,
// confirmation, value) → actuate → cache → publish result.
// ============================================================================

static void PublishCommandResult(const CachedResult &result)
{
    const std::size_t length = EncodeCommandResult(result);
    if (length == 0 ||
        esp_mqtt_client_publish(mqttClient, ScadaConfig::resultsTopic,
                                reinterpret_cast<const char *>(resultBuffer.data()),
                                static_cast<int>(length), 1, 0) < 0) {
        ESP_LOGW(LogTag, "Command result could not be queued");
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
    if (command.address.kind != Kind::Str || command.address.text != ScadaConfig::OutputTag) {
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
    if (!digitalIo.WriteOutput(appliedValue)) {
        return "Local output write failed";
    }
    ESP_LOGI(LogTag, "Command applied: do.output1=%d", appliedValue);
    return nullptr;
}

// Runs in the ESP-MQTT task (the only user of the cache and result buffer).
static void HandleCommand(const std::uint8_t *payload, std::size_t length)
{
    Command command;
    const char *dropReason = DecodeCommand(payload, length, command);
    if (dropReason != nullptr) {
        ESP_LOGW(LogTag, "Command packet dropped: %s", dropReason);
        return;
    }

    if (const CachedResult *cached = resultCache.Find(command.id)) {
        ESP_LOGI(LogTag, "Command redelivery %.*s: re-sending cached result",
                 static_cast<int>(command.id.size()), command.id.data());
        PublishCommandResult(*cached);
        return;
    }

    char error[ErrorMessageMaxBytes + 1];
    int appliedValue = 0;
    const char *failure = ExecuteCommand(command, appliedValue, error, sizeof(error));
    if (failure != nullptr) {
        ESP_LOGW(LogTag, "Command rejected: %s", failure);
    }

    PublishCommandResult(resultCache.Store(command.id, failure == nullptr, appliedValue, failure));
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
constexpr std::uint32_t LoopPeriodMs = 50;  // 20 Hz input sampling; telemetry stays policy-limited

static std::array<std::uint8_t, 4096> incomingPayload{};  // ESP-MQTT may deliver it in fragments
static int incomingTotalLength = 0;
static int incomingReceivedLength = 0;
static bool incomingIsCommand = false;

static void OnMqttData(const esp_mqtt_event_handle_t event)
{
    if (event->current_data_offset == 0) {
        incomingTotalLength = 0;
        incomingReceivedLength = 0;
        incomingIsCommand = std::string_view(event->topic, static_cast<std::size_t>(std::max(event->topic_len, 0))) ==
                            ScadaConfig::commandsTopic;
        if (!incomingIsCommand) {
            return;
        }
        if (event->total_data_len <= 0 || event->total_data_len > static_cast<int>(incomingPayload.size())) {
            ESP_LOGW(LogTag, "Command packet dropped: larger than the %u-byte buffer",
                     static_cast<unsigned>(incomingPayload.size()));
            incomingIsCommand = false;
            return;
        }
        incomingTotalLength = event->total_data_len;
    }

    if (!incomingIsCommand || event->current_data_offset < 0 || event->data_len < 0 ||
        event->current_data_offset + event->data_len > incomingTotalLength) {
        return;
    }
    std::memcpy(incomingPayload.data() + event->current_data_offset, event->data, static_cast<std::size_t>(event->data_len));
    incomingReceivedLength += event->data_len;

    if (incomingReceivedLength == incomingTotalLength) {
        incomingIsCommand = false;
        HandleCommand(incomingPayload.data(), static_cast<std::size_t>(incomingTotalLength));
    }
}

static void MqttEventHandler(void *, esp_event_base_t, std::int32_t eventId, void *eventData)
{
    auto *event = static_cast<esp_mqtt_event_handle_t>(eventData);

    switch (static_cast<esp_mqtt_event_id_t>(eventId)) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(LogTag, "MQTTS connected as %s; subscribing to commands", ScadaConfig::clientId);
            commandSubscriptionId = esp_mqtt_client_subscribe_single(mqttClient, ScadaConfig::commandsTopic, 1);
            break;

        case MQTT_EVENT_SUBSCRIBED:
            if (event->msg_id != commandSubscriptionId) {
                break;
            }
            // event->data holds the SUBACK return codes: require exactly one, = QoS 1.
            if (event->error_handle->error_type != MQTT_ERROR_TYPE_NONE ||
                event->data_len != 1 || static_cast<std::uint8_t>(event->data[0]) != 0x01) {
                ESP_LOGE(LogTag, "Command subscription refused (does the API key have the 'Read commands' scope?)");
                stopRequested = true;
                break;
            }
            sessionReady = true;
            ESP_LOGI(LogTag, "Session ready: telemetry and commands enabled");
            break;

        case MQTT_EVENT_DATA:
            OnMqttData(event);
            break;

        case MQTT_EVENT_ERROR:
            if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                const esp_mqtt_connect_return_code_t code = event->error_handle->connect_return_code;
                ESP_LOGE(LogTag, "MQTT CONNECT rejected: return code %d", static_cast<int>(code));
                if (code == MQTT_CONNECTION_REFUSE_BAD_USERNAME || code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED) {
                    ESP_LOGE(LogTag, "Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection");
                    stopRequested = true;
                }
            } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                ESP_LOGW(LogTag, "TLS/TCP error 0x%x, certificate flags 0x%x",
                         static_cast<unsigned>(event->error_handle->esp_tls_last_esp_err),
                         static_cast<unsigned>(event->error_handle->esp_tls_cert_verify_flags));
            }
            break;

        case MQTT_EVENT_DISCONNECTED:
            sessionReady = false;
            connectionLost = true;
            ESP_LOGW(LogTag, "MQTT disconnected");
            break;

        default:
            break;
    }
}

static void WaitForUtcTime()
{
    // If the surrounding firmware already runs SNTP, replace this function
    // with that firmware's own "time is synchronized" check.
    esp_sntp_config_t sntpConfig = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntpConfig);

    while (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) != ESP_OK || std::time(nullptr) < 1700000000) {
        ESP_LOGW(LogTag, "Waiting for SNTP time synchronization...");
    }
    ESP_LOGI(LogTag, "UTC time synchronized");
}

static void ScadalgeriaTask(void *)
{
    WaitForUtcTime();
    CreateMqttClient();
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(mqttClient, MQTT_EVENT_ANY, MqttEventHandler, nullptr));
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqttClient));

    std::uint32_t reconnectDelayMs = ReconnectMinMs;
    std::uint64_t reconnectAtMs = 0;
    bool reconnectScheduled = false;
    bool wasReady = false;

    int lastSentValue = -1;
    bool pending = false;
    std::uint64_t nextHeartbeatMs = 0;
    telemetryBucket.Initialize(MonotonicMs());

    for (;;) {
        const std::uint64_t now = MonotonicMs();

        if (stopRequested) {
            esp_mqtt_client_stop(mqttClient);
            StopForever();
        }

        // ---- reconnect with exponential backoff + jitter ----
        if (connectionLost.exchange(false)) {
            const std::uint32_t jitter = esp_random() % (reconnectDelayMs / 2 + 1);
            reconnectAtMs = now + reconnectDelayMs + jitter;
            reconnectScheduled = true;
            ESP_LOGI(LogTag, "Reconnecting in %u ms", static_cast<unsigned>(reconnectDelayMs + jitter));
            reconnectDelayMs = std::min(reconnectDelayMs * 2, ReconnectMaxMs);
        }
        if (reconnectScheduled && now >= reconnectAtMs && esp_mqtt_client_reconnect(mqttClient) == ESP_OK) {
            reconnectScheduled = false;
        }

        // ---- telemetry ----
        const bool ready = sessionReady;
        if (ready && !wasReady) {
            reconnectDelayMs = ReconnectMinMs;  // a healthy session resets the backoff
            lastSentValue = -1;                 // re-send after every new session
        }
        wasReady = ready;

        if (ready) {
            const int value = digitalIo.ReadInput();
            if (value != lastSentValue || now >= nextHeartbeatMs) {
                pending = true;
            }
            if (pending && telemetryBucket.TryTake(now) && PublishDigitalInput(value)) {
                lastSentValue = value;
                pending = false;
                nextHeartbeatMs = now + ScadaConfig::heartbeatIntervalMs;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(LoopPeriodMs));
    }
}

extern "C" void app_main(void)
{
    const esp_err_t nvsResult = nvs_flash_init();
    if (nvsResult == ESP_ERR_NVS_NO_FREE_PAGES || nvsResult == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(LogTag, "NVS partition needs erasing (Wi-Fi stores its settings there)");
    }
    ESP_ERROR_CHECK(nvsResult);

    digitalIo.Initialize();
    ScadaConfig::Load();

    // The surrounding firmware must already have started Wi-Fi/Ethernet
    // (esp_netif_init + esp_event_loop_create_default + connect).
    xTaskCreate(ScadalgeriaTask, "scadalgeria", 6144, nullptr, 5, nullptr);
}
