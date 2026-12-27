/*
 * SCADALGERIA Direct Firmware example — C / ESP32 / ESP-IDF 6.1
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

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static const char *TAG = "scadalgeria";

// Configuration errors are permanent: log once and park the task instead of
// rebooting in a loop. GPIO18 is already in its safe OFF state by then.
static void stop_forever(void)
{
    ESP_LOGE(TAG, "SCADALGERIA client stopped; fix the provisioning and reboot");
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

#define CONFIG_FILE_PATH       "/spiffs/scadalgeria-firmware.json"
#define CONFIG_FILE_MAX_BYTES  (32U * 1024U)
#define CONFIG_SCHEMA          "scadalgeria.direct-firmware.provisioning"
#define CONFIG_SCHEMA_VERSION  4

#define INPUT_TAG_ADDRESS  "di.input1"
#define OUTPUT_TAG_ADDRESS "do.output1"

static char mqtt_uri[300];            // "mqtts://<host>:<port>"
static const char *ca_certificate_pem; // heap copy; ESP-MQTT keeps the pointer: never freed
static char mqtt_username[384];
static char telemetry_topic[256];
static char commands_topic[256];
static char results_topic[256];
static char mqtt_password[513];       // the API key (at most 512 chars): never logged
static char client_id[23];            // "scada-" + 16 hex + NUL

static uint32_t batches_per_second;
static uint32_t burst_capacity;
static uint64_t heartbeat_interval_ms;

static const char *require_text(const cJSON *parent, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsString(value) || value->valuestring == NULL || value->valuestring[0] == '\0') {
        ESP_LOGE(TAG, "Configuration field '%s' is missing or empty; download the configuration again", key);
        stop_forever();
    }
    return value->valuestring;
}

static uint32_t require_positive_int(const cJSON *parent, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsNumber(value) || value->valuedouble < 1 || value->valuedouble > 2147483647.0 ||
        value->valuedouble != (double)value->valueint) {
        ESP_LOGE(TAG, "Copied configuration field '%s' must be a positive integer", key);
        stop_forever();
    }
    return (uint32_t)value->valueint;
}

// SCADALGERIA API keys are 1 to 512 ASCII characters with no line breaks; the
// broker receives the value verbatim as the MQTT CONNECT password.
#define PASSWORD_MAX_CHARACTERS 512

static const char *require_password(const cJSON *broker)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(broker, "password");
    size_t length = cJSON_IsString(value) && value->valuestring != NULL ? strlen(value->valuestring) : 0;
    if (length == 0 || length > PASSWORD_MAX_CHARACTERS || strpbrk(value->valuestring, "\r\n") != NULL) {
        ESP_LOGE(TAG, "Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
        stop_forever();
    }
    return value->valuestring;
}

static void copy_text(char *destination, size_t capacity, const char *value, const char *key)
{
    size_t length = strlen(value);
    if (length >= capacity) {
        ESP_LOGE(TAG, "Copied configuration field '%s' is longer than this example allows", key);
        stop_forever();
    }
    memcpy(destination, value, length + 1);
}

static void require_tag(const cJSON *tags, const char *address, const char *direction)
{
    int matches = 0;
    bool shape_ok = false;
    const cJSON *tag = NULL;
    cJSON_ArrayForEach(tag, tags) {
        const cJSON *tag_address = cJSON_GetObjectItemCaseSensitive(tag, "address");
        if (cJSON_IsString(tag_address) && strcmp(tag_address->valuestring, address) == 0) {
            const cJSON *data_type = cJSON_GetObjectItemCaseSensitive(tag, "dataType");
            const cJSON *tag_direction = cJSON_GetObjectItemCaseSensitive(tag, "direction");
            ++matches;
            shape_ok = cJSON_IsString(data_type) && strcmp(data_type->valuestring, "Boolean") == 0 &&
                       cJSON_IsString(tag_direction) && strcmp(tag_direction->valuestring, direction) == 0;
        }
    }
    if (matches != 1 || !shape_ok) {
        ESP_LOGE(TAG, "Configuration must contain exactly one Boolean/%s tag '%s'", direction, address);
        stop_forever();
    }
}

static cJSON *read_configuration_document(void)
{
    esp_vfs_spiffs_conf_t spiffs = {
        .base_path = "/spiffs",
        .partition_label = NULL,
        .max_files = 2,
        .format_if_mount_failed = false,
    };
    esp_err_t mount_result = esp_vfs_spiffs_register(&spiffs);
    if (mount_result != ESP_OK && mount_result != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Cannot mount SPIFFS: %s", esp_err_to_name(mount_result));
        stop_forever();
    }

    FILE *file = fopen(CONFIG_FILE_PATH, "rb");
    if (file == NULL) {
        ESP_LOGE(TAG, "Missing %s; download it from SCADALGERIA", CONFIG_FILE_PATH);
        stop_forever();
    }
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    rewind(file);
    if (size <= 0 || (unsigned long)size > CONFIG_FILE_MAX_BYTES) {
        ESP_LOGE(TAG, "%s is empty or larger than %u bytes", CONFIG_FILE_PATH, CONFIG_FILE_MAX_BYTES);
        stop_forever();
    }

    // Startup only: the text and the cJSON tree are freed after validation.
    char *text = malloc((size_t)size);
    if (text == NULL || fread(text, 1, (size_t)size, file) != (size_t)size) {
        ESP_LOGE(TAG, "Cannot read %s", CONFIG_FILE_PATH);
        stop_forever();
    }
    fclose(file);

    cJSON *document = cJSON_ParseWithLength(text, (size_t)size);
    free(text);
    if (document == NULL) {
        ESP_LOGE(TAG, "%s is not valid JSON", CONFIG_FILE_PATH);
        stop_forever();
    }
    return document;
}

static void load_configuration(void)
{
    cJSON *document = read_configuration_document();

    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(document, "schema");
    const cJSON *schema_version = cJSON_GetObjectItemCaseSensitive(document, "schemaVersion");
    if (!cJSON_IsString(schema) || strcmp(schema->valuestring, CONFIG_SCHEMA) != 0 ||
        !cJSON_IsNumber(schema_version) || schema_version->valuedouble != CONFIG_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");
        stop_forever();
    }

    // A missing object yields NULL, and every require_* below then reports
    // the exact missing field.
    const cJSON *broker = cJSON_GetObjectItemCaseSensitive(document, "mqtt");
    const cJSON *topics = cJSON_GetObjectItemCaseSensitive(broker, "topics");
    const cJSON *policy = cJSON_GetObjectItemCaseSensitive(document, "telemetryPolicy");
    const cJSON *tags = cJSON_GetObjectItemCaseSensitive(document, "tags");
    if (!cJSON_IsArray(tags)) {
        ESP_LOGE(TAG, "Copied configuration field 'tags' must be an array");
        stop_forever();
    }

    uint32_t port = require_positive_int(broker, "port");
    if (port > 65535 || port == 1883) {
        ESP_LOGE(TAG, "The copied port is not an MQTTS port");
        stop_forever();
    }
    const char *ca_pem = require_text(broker, "caCertificatePem");
    if (strstr(ca_pem, "-----BEGIN CERTIFICATE-----") == NULL) {
        ESP_LOGE(TAG, "Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");
        stop_forever();
    }

    require_tag(tags, INPUT_TAG_ADDRESS, "Input");
    require_tag(tags, OUTPUT_TAG_ADDRESS, "Output");

    const char *host = require_text(broker, "host");
    int written = snprintf(mqtt_uri, sizeof(mqtt_uri), "mqtts://%s:%u", host, (unsigned)port);
    if (written < 0 || (size_t)written >= sizeof(mqtt_uri)) {
        ESP_LOGE(TAG, "Copied configuration field 'host' is longer than this example allows");
        stop_forever();
    }
    ca_certificate_pem = strdup(ca_pem);
    if (ca_certificate_pem == NULL) {
        ESP_LOGE(TAG, "Not enough memory for the CA certificates");
        stop_forever();
    }
    copy_text(mqtt_username, sizeof(mqtt_username), require_text(broker, "username"), "username");
    copy_text(mqtt_password, sizeof(mqtt_password), require_password(broker), "password");
    copy_text(telemetry_topic, sizeof(telemetry_topic), require_text(topics, "telemetry"), "telemetry");
    copy_text(commands_topic, sizeof(commands_topic), require_text(topics, "commands"), "commands");
    copy_text(results_topic, sizeof(results_topic), require_text(topics, "commandResults"), "commandResults");

    batches_per_second = require_positive_int(policy, "sustainedBatchesPerSecond");
    burst_capacity = require_positive_int(policy, "burstCapacity");
    (void)require_positive_int(policy, "maxOrdinaryFramesPerBatch"); // one frame per batch here
    heartbeat_interval_ms = (uint64_t)require_positive_int(policy, "heartbeatTimeoutSeconds") * 500U;

    cJSON_Delete(document);
}

// One random ClientId per boot; reused for every reconnect of this boot.
// esp_fill_random() is cryptographically strong while Wi-Fi/BT is running.
static void create_client_id(void)
{
    static const char hex[] = "0123456789abcdef";
    uint8_t random_bytes[8];
    esp_fill_random(random_bytes, sizeof(random_bytes));
    memcpy(client_id, "scada-", 6);
    for (size_t i = 0; i < sizeof(random_bytes); ++i) {
        client_id[6 + i * 2] = hex[random_bytes[i] >> 4];
        client_id[7 + i * 2] = hex[random_bytes[i] & 0x0F];
    }
    client_id[22] = '\0';
}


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

#define INPUT_GPIO  GPIO_NUM_4
#define OUTPUT_GPIO GPIO_NUM_18

static void initialize_digital_io(void)
{
    gpio_config_t input_config = {
        .pin_bit_mask = 1ULL << INPUT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    gpio_config_t output_config = {
        .pin_bit_mask = 1ULL << OUTPUT_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_ERROR_CHECK(gpio_config(&input_config));
    ESP_ERROR_CHECK(gpio_config(&output_config));

    // Fail-safe example state: output starts OFF.
    ESP_ERROR_CHECK(gpio_set_level(OUTPUT_GPIO, 0));
}

static int read_digital_input(void)
{
    // The input is active-low because GPIO4 uses the internal pull-up.
    return gpio_get_level(INPUT_GPIO) == 0 ? 1 : 0;
}

static esp_err_t write_digital_output(int value)
{
    if (value != 0 && value != 1) {
        return ESP_ERR_INVALID_ARG;
    }
    return gpio_set_level(OUTPUT_GPIO, (uint32_t)value);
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
// ============================================================================

#define RESULT_CACHE_CAPACITY    64U
#define RESULT_INDEX_SLOTS       128U   // power of two, 2 x capacity
#define COMMAND_ID_MAX_BYTES     128U
#define ERROR_MESSAGE_MAX_BYTES  96U    // protocol limit is 256; ours are shorter

static portMUX_TYPE sequence_lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t last_sequence = 0;

typedef struct {
    bool in_use;
    bool success;
    uint8_t applied_value;
    uint8_t id_length;
    uint32_t hash;
    char id[COMMAND_ID_MAX_BYTES];
    char error[ERROR_MESSAGE_MAX_BYTES + 1];
} cached_result_t;

static cached_result_t result_cache[RESULT_CACHE_CAPACITY];
static uint8_t result_index[RESULT_INDEX_SLOTS];  // 0 = empty, else entry + 1
static uint32_t result_cache_oldest = 0;          // next ring entry to overwrite

static uint64_t current_unix_ms(void)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    return (uint64_t)now.tv_sec * 1000ULL + (uint64_t)now.tv_usec / 1000ULL;
}

static uint64_t monotonic_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

// Called from the telemetry task and the MQTT task, hence the spinlock.
static uint64_t next_sequence(uint64_t now_unix_ms)
{
    taskENTER_CRITICAL(&sequence_lock);
    uint64_t candidate = last_sequence + 1;
    last_sequence = candidate > now_unix_ms ? candidate : now_unix_ms;
    uint64_t sequence = last_sequence;
    taskEXIT_CRITICAL(&sequence_lock);
    return sequence;
}

static uint32_t hash_command_id(const char *id, size_t length)
{
    uint32_t hash = 2166136261U;  // FNV-1a, 32-bit
    for (size_t i = 0; i < length; ++i) {
        hash = (hash ^ (uint8_t)id[i]) * 16777619U;
    }
    return hash;
}

static cached_result_t *find_cached_result(const char *id, size_t length)
{
    uint32_t hash = hash_command_id(id, length);
    for (uint32_t slot = hash & (RESULT_INDEX_SLOTS - 1); result_index[slot] != 0;
         slot = (slot + 1) & (RESULT_INDEX_SLOTS - 1)) {
        cached_result_t *entry = &result_cache[result_index[slot] - 1];
        if (entry->hash == hash && entry->id_length == length && memcmp(entry->id, id, length) == 0) {
            return entry;
        }
    }
    return NULL;
}

static void remove_from_index(uint32_t entry_number)
{
    uint32_t mask = RESULT_INDEX_SLOTS - 1;
    uint32_t hole = result_cache[entry_number].hash & mask;
    while (result_index[hole] != entry_number + 1) {
        hole = (hole + 1) & mask;
    }

    // Backward-shift delete keeps every probe chain intact without tombstones.
    for (uint32_t next = (hole + 1) & mask; result_index[next] != 0; next = (next + 1) & mask) {
        uint32_t home = result_cache[result_index[next] - 1].hash & mask;
        if (((next - home) & mask) >= ((next - hole) & mask)) {
            result_index[hole] = result_index[next];
            hole = next;
        }
    }
    result_index[hole] = 0;
}

static cached_result_t *store_result(const char *id, size_t length, bool success,
                                     int applied_value, const char *error)
{
    uint32_t entry_number = result_cache_oldest;
    result_cache_oldest = (result_cache_oldest + 1) % RESULT_CACHE_CAPACITY;

    cached_result_t *entry = &result_cache[entry_number];
    if (entry->in_use) {
        remove_from_index(entry_number);  // evict the oldest result
    }

    entry->in_use = true;
    entry->success = success;
    entry->applied_value = (uint8_t)applied_value;
    entry->id_length = (uint8_t)length;
    entry->hash = hash_command_id(id, length);
    memcpy(entry->id, id, length);
    snprintf(entry->error, sizeof(entry->error), "%s", error != NULL ? error : "");

    uint32_t slot = entry->hash & (RESULT_INDEX_SLOTS - 1);
    while (result_index[slot] != 0) {
        slot = (slot + 1) & (RESULT_INDEX_SLOTS - 1);
    }
    result_index[slot] = (uint8_t)(entry_number + 1);
    return entry;
}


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

static esp_mqtt_client_handle_t mqtt_client;

static atomic_bool session_ready = false;   // true after the commands SUBACK grants QoS 1
static atomic_bool connection_lost = false; // set by the MQTT task, consumed by STEP 9
static atomic_bool stop_requested = false;  // CONNACK 4/5 or refused subscription
static int command_subscription_id = -1;

static void create_mqtt_client(void)
{
    esp_mqtt_client_config_t config = {
        .broker.address.uri = mqtt_uri,
        .broker.verification.certificate = ca_certificate_pem,  // NUL-terminated PEM
        .broker.verification.skip_cert_common_name_check = false,

        .credentials.client_id = client_id,
        .credentials.username = mqtt_username,
        .credentials.authentication.password = mqtt_password,

        .session.protocol_ver = MQTT_PROTOCOL_V_3_1_1,
        .session.disable_clean_session = false,  // CleanSession = true
        .session.keepalive = 60,

        // STEP 9 owns reconnects so it can apply backoff with jitter.
        .network.disable_auto_reconnect = true,
    };

    mqtt_client = esp_mqtt_client_init(&config);
    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        stop_forever();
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

#define PACKET_VERSION    2
#define MAX_PACKET_BYTES  1048576U
#define QUALITY_GOOD      192

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t length;
    bool overflow;
} mp_writer_t;

static void mp_put(mp_writer_t *writer, const void *bytes, size_t count)
{
    if (writer->overflow || writer->capacity - writer->length < count) {
        writer->overflow = true;
        return;
    }
    memcpy(writer->data + writer->length, bytes, count);
    writer->length += count;
}

static void mp_put_tagged(mp_writer_t *writer, uint8_t tag, uint64_t value, int value_bytes)
{
    uint8_t bytes[9];
    bytes[0] = tag;
    for (int i = 0; i < value_bytes; ++i) {
        bytes[value_bytes - i] = (uint8_t)(value >> (8 * i));  // big-endian
    }
    mp_put(writer, bytes, (size_t)value_bytes + 1);
}

static void mp_write_nil(mp_writer_t *writer)            { mp_put_tagged(writer, 0xc0, 0, 0); }
static void mp_write_bool(mp_writer_t *writer, bool v)   { mp_put_tagged(writer, v ? 0xc3 : 0xc2, 0, 0); }

static void mp_write_array(mp_writer_t *writer, uint32_t count)
{
    if (count < 16) mp_put_tagged(writer, (uint8_t)(0x90 | count), 0, 0);
    else            mp_put_tagged(writer, 0xdc, count, 2);  // our arrays are tiny
}

static void mp_write_uint(mp_writer_t *writer, uint64_t value)
{
    if (value < 128)              mp_put_tagged(writer, (uint8_t)value, 0, 0);
    else if (value <= 0xff)       mp_put_tagged(writer, 0xcc, value, 1);
    else if (value <= 0xffff)     mp_put_tagged(writer, 0xcd, value, 2);
    else if (value <= 0xffffffff) mp_put_tagged(writer, 0xce, value, 4);
    else                          mp_put_tagged(writer, 0xcf, value, 8);
}

static void mp_write_float64(mp_writer_t *writer, double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    mp_put_tagged(writer, 0xcb, bits, 8);
}

static void mp_write_str(mp_writer_t *writer, const char *text, size_t length)
{
    if (length < 32)          mp_put_tagged(writer, (uint8_t)(0xa0 | length), 0, 0);
    else if (length <= 0xff)  mp_put_tagged(writer, 0xd9, length, 1);
    else                      mp_put_tagged(writer, 0xda, length, 2);
    mp_put(writer, text, length);
}

// Writes "[2, seq, tsMs," — the caller appends exactly one Body value.
static void mp_begin_packet(mp_writer_t *writer, uint8_t *buffer, size_t capacity)
{
    uint64_t now = current_unix_ms();
    *writer = (mp_writer_t){ .data = buffer, .capacity = capacity };
    mp_write_array(writer, 4);
    mp_write_uint(writer, PACKET_VERSION);
    mp_write_uint(writer, next_sequence(now));
    mp_write_uint(writer, now);
}

// ---- reader ----------------------------------------------------------------

typedef enum {
    MP_NIL, MP_BOOL, MP_INT, MP_FLOAT, MP_STR, MP_BIN, MP_ARRAY, MP_MAP, MP_EXT
} mp_kind_t;

typedef struct {
    mp_kind_t kind;
    bool boolean;
    bool above_int64;   // MP_INT: uint64 value larger than INT64_MAX
    int64_t integer;    // MP_INT
    double real;        // MP_FLOAT
    const char *text;   // MP_STR
    uint32_t length;    // MP_STR / MP_BIN length, MP_ARRAY / MP_MAP item count
} mp_value_t;

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t position;
} mp_reader_t;

static bool mp_take(mp_reader_t *reader, size_t count, uint64_t *value)
{
    if (reader->length - reader->position < count) {
        return false;
    }
    uint64_t result = 0;
    for (size_t i = 0; i < count; ++i) {
        result = (result << 8) | reader->data[reader->position++];
    }
    *value = result;
    return true;
}

static bool mp_skip_bytes(mp_reader_t *reader, uint64_t count)
{
    if (reader->length - reader->position < count) {
        return false;
    }
    reader->position += (size_t)count;
    return true;
}

// Reads one value. Strings, binaries and extensions are consumed whole;
// for arrays and maps only the header is consumed (length = item count).
static bool mp_read(mp_reader_t *reader, mp_value_t *value)
{
    uint64_t tag, raw = 0;
    if (!mp_take(reader, 1, &tag)) {
        return false;
    }
    *value = (mp_value_t){ .kind = MP_INT };

    if (tag <= 0x7f) { value->integer = (int64_t)tag; return true; }
    if (tag >= 0xe0) { value->integer = (int64_t)tag - 256; return true; }
    if ((tag & 0xf0) == 0x90) { value->kind = MP_ARRAY; value->length = (uint32_t)(tag & 0x0f); return true; }
    if ((tag & 0xf0) == 0x80) { value->kind = MP_MAP; value->length = (uint32_t)(tag & 0x0f); return true; }
    if ((tag & 0xe0) == 0xa0) { raw = tag & 0x1f; goto string_body; }

    switch (tag) {
        case 0xc0: value->kind = MP_NIL; return true;
        case 0xc2: case 0xc3: value->kind = MP_BOOL; value->boolean = (tag == 0xc3); return true;
        case 0xcc: case 0xcd: case 0xce: case 0xcf:
            if (!mp_take(reader, (size_t)1 << (tag - 0xcc), &raw)) return false;
            value->above_int64 = raw > (uint64_t)INT64_MAX;
            value->integer = (int64_t)(raw & (uint64_t)INT64_MAX);
            return true;
        case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
            size_t bytes = (size_t)1 << (tag - 0xd0);
            if (!mp_take(reader, bytes, &raw)) return false;
            if (bytes < 8 && (raw >> (bytes * 8 - 1)) != 0) {
                raw |= ~0ULL << (bytes * 8);  // sign-extend
            }
            value->integer = (int64_t)raw;
            return true;
        }
        case 0xca: {
            float single;
            uint32_t bits;
            if (!mp_take(reader, 4, &raw)) return false;
            bits = (uint32_t)raw;
            memcpy(&single, &bits, sizeof(single));
            value->kind = MP_FLOAT;
            value->real = single;
            return true;
        }
        case 0xcb:
            if (!mp_take(reader, 8, &raw)) return false;
            value->kind = MP_FLOAT;
            memcpy(&value->real, &raw, sizeof(value->real));
            return true;
        case 0xd9: case 0xda: case 0xdb:
            if (!mp_take(reader, (size_t)1 << (tag - 0xd9), &raw)) return false;
            goto string_body;
        case 0xc4: case 0xc5: case 0xc6:
            if (!mp_take(reader, (size_t)1 << (tag - 0xc4), &raw)) return false;
            value->kind = MP_BIN;
            value->length = (uint32_t)raw;
            return mp_skip_bytes(reader, raw);
        case 0xdc: case 0xdd:
            if (!mp_take(reader, tag == 0xdc ? 2 : 4, &raw)) return false;
            value->kind = MP_ARRAY;
            value->length = (uint32_t)raw;
            return true;
        case 0xde: case 0xdf:
            if (!mp_take(reader, tag == 0xde ? 2 : 4, &raw)) return false;
            value->kind = MP_MAP;
            value->length = (uint32_t)raw;
            return true;
        // Extensions, e.g. the Command Timestamp (type -1: fixext4, fixext8,
        // or ext8 with length 12). The payload is skipped; it is not used.
        case 0xd4: case 0xd5: case 0xd6: case 0xd7: case 0xd8:
            value->kind = MP_EXT;
            return mp_skip_bytes(reader, 1 + ((uint64_t)1 << (tag - 0xd4)));
        case 0xc7: case 0xc8: case 0xc9:
            if (!mp_take(reader, (size_t)1 << (tag - 0xc7), &raw)) return false;
            value->kind = MP_EXT;
            return mp_skip_bytes(reader, 1 + raw);
        default:
            return false;  // 0xc1 is never used
    }

string_body:
    if (reader->length - reader->position < raw) return false;
    value->kind = MP_STR;
    value->text = (const char *)reader->data + reader->position;
    value->length = (uint32_t)raw;
    reader->position += (size_t)raw;
    return true;
}

// Skips the items of a container whose header was just read. Iterative, no
// recursion: every item costs at least one byte, so the count stays bounded.
static bool mp_skip_items(mp_reader_t *reader, uint64_t pending)
{
    while (pending > 0) {
        mp_value_t value;
        if (pending > reader->length - reader->position || !mp_read(reader, &value)) {
            return false;
        }
        --pending;
        if (value.kind == MP_ARRAY) pending += value.length;
        if (value.kind == MP_MAP) pending += 2ULL * value.length;
    }
    return true;
}

// Reads one complete value (containers are skipped and reported by kind).
static bool mp_read_value(mp_reader_t *reader, mp_value_t *value)
{
    if (!mp_read(reader, value)) {
        return false;
    }
    if (value->kind == MP_ARRAY) return mp_skip_items(reader, value->length);
    if (value->kind == MP_MAP) return mp_skip_items(reader, 2ULL * value->length);
    return true;
}

static bool mp_is_positive(const mp_value_t *value)
{
    return value->kind == MP_INT && (value->above_int64 || value->integer > 0);
}

// ---- SCADALGERIA shapes ------------------------------------------------------

static uint8_t telemetry_buffer[96];
static uint8_t result_buffer[320];

static size_t encode_telemetry(int input_value)
{
    mp_writer_t writer;
    mp_begin_packet(&writer, telemetry_buffer, sizeof(telemetry_buffer));
    mp_write_array(&writer, 3);                        // TagFrameBatch
    mp_write_array(&writer, 1);                        //   Frames
    mp_write_array(&writer, 5);                        //     TagFrame
    mp_write_str(&writer, INPUT_TAG_ADDRESS, sizeof(INPUT_TAG_ADDRESS) - 1);
    mp_write_float64(&writer, (double)input_value);    //     ValNum 0.0 / 1.0
    mp_write_nil(&writer);                             //     ValStr
    mp_write_uint(&writer, 0);                         //     TsUnixMs 0 = platform stamps
    mp_write_uint(&writer, QUALITY_GOOD);              //     Quality
    mp_write_nil(&writer);                             //   TraceId
    mp_write_uint(&writer, 1);                         //   SchemaVersion
    return writer.overflow ? 0 : writer.length;
}

static size_t encode_command_result(const cached_result_t *result)
{
    mp_writer_t writer;
    mp_begin_packet(&writer, result_buffer, sizeof(result_buffer));
    mp_write_array(&writer, 5);                        // CommandResult
    mp_write_str(&writer, result->id, result->id_length);
    mp_write_bool(&writer, result->success);
    if (result->success) {
        mp_write_nil(&writer);                         // ErrorMessage
        mp_write_str(&writer, result->applied_value ? "{\"appliedValue\":1}" : "{\"appliedValue\":0}", 18);
    } else {
        mp_write_str(&writer, result->error, strlen(result->error));
        mp_write_nil(&writer);                         // Data
    }
    mp_write_uint(&writer, 1);                         // SchemaVersion
    return writer.overflow ? 0 : writer.length;
}

typedef struct {
    const char *id;
    size_t id_length;
    uint32_t field_count;
    mp_value_t address, value, expiry, requires_confirmation, confirmed, schema;
} command_t;

// Returns NULL on success, otherwise why the packet must be dropped. A
// dropped packet has no usable Id, so no result can be correlated.
static const char *decode_command(const uint8_t *payload, size_t length, command_t *command)
{
    if (length == 0 || length > MAX_PACKET_BYTES) {
        return "Command packet is empty or too large";
    }

    // 1) The whole payload must be exactly one well-formed MessagePack value.
    mp_reader_t check = { .data = payload, .length = length };
    if (!mp_skip_items(&check, 1) || check.position != length) {
        return "Command packet is not valid MessagePack";
    }

    // 2) Packet = [2, Sequence > 0, Timestamp > 0, Body:array]
    mp_reader_t reader = { .data = payload, .length = length };
    mp_value_t packet, version, sequence, timestamp, body;
    if (!mp_read(&reader, &packet) || packet.kind != MP_ARRAY || packet.length != 4 ||
        !mp_read_value(&reader, &version) || version.kind != MP_INT || version.integer != PACKET_VERSION ||
        !mp_read_value(&reader, &sequence) || !mp_is_positive(&sequence) ||
        !mp_read_value(&reader, &timestamp) || !mp_is_positive(&timestamp) ||
        !mp_read(&reader, &body) || body.kind != MP_ARRAY) {
        return "Unsupported command packet";
    }

    // 3) Body[0] = Id, a non-empty string of at most 128 bytes.
    mp_value_t id;
    if (body.length == 0 || !mp_read_value(&reader, &id) || id.kind != MP_STR ||
        id.length == 0 || id.length > COMMAND_ID_MAX_BYTES) {
        return "Command without a valid Id";
    }

    *command = (command_t){ .id = id.text, .id_length = id.length, .field_count = body.length };

    // 4) Remaining fields by position; anything beyond the tenth is ignored
    //    here because a 10-field check follows in STEP 8.
    mp_value_t ignored;
    mp_value_t *fields[10] = {
        NULL, &command->address, &command->value, &ignored, &command->expiry,
        &ignored, &ignored, &command->requires_confirmation, &command->confirmed, &command->schema,
    };
    for (uint32_t index = 1; index < body.length && index < 10; ++index) {
        if (!mp_read_value(&reader, fields[index])) {
            return "Command packet is not valid MessagePack";
        }
    }
    return NULL;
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

static int64_t bucket_milli_tokens;
static uint64_t bucket_updated_ms;

// A quarter token stays in reserve: network delay can bring two batches closer
// together than they were sent, and the platform discards what exceeds the limit.
static int64_t bucket_capacity_milli(void)
{
    return burst_capacity > 1 ? (int64_t)burst_capacity * 1000 - 250 : 1000;
}

// Called once: the platform keeps counting across reconnects.
static void initialize_token_bucket(void)
{
    bucket_milli_tokens = bucket_capacity_milli();
    bucket_updated_ms = monotonic_ms();
}

static bool take_telemetry_token(uint64_t now_ms)
{
    int64_t capacity = bucket_capacity_milli();
    // elapsed ms x tokens/s = milli-tokens
    int64_t refill = (int64_t)(now_ms - bucket_updated_ms) * (int64_t)batches_per_second;
    bucket_updated_ms = now_ms;
    bucket_milli_tokens = bucket_milli_tokens + refill > capacity ? capacity : bucket_milli_tokens + refill;
    if (bucket_milli_tokens >= 1000) {
        bucket_milli_tokens -= 1000;
        return true;
    }
    return false;
}

static bool publish_digital_input(int value)
{
    size_t length = encode_telemetry(value);
    if (length == 0 ||
        esp_mqtt_client_publish(mqtt_client, telemetry_topic, (const char *)telemetry_buffer,
                                (int)length, 1, 0) < 0) {
        return false;
    }
    ESP_LOGI(TAG, "Telemetry sent: %s=%d", INPUT_TAG_ADDRESS, value);
    return true;
}


// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent with a new sequence,
// no actuation) → validate (field count, schema, address, expiry,
// confirmation, value) → actuate → cache → publish result.
// ============================================================================

static void publish_command_result(const cached_result_t *result)
{
    size_t length = encode_command_result(result);
    if (length == 0 ||
        esp_mqtt_client_publish(mqtt_client, results_topic, (const char *)result_buffer,
                                (int)length, 1, 0) < 0) {
        ESP_LOGW(TAG, "Command result could not be queued");
    }
}

static bool parse_output_bit(const mp_value_t *value, int *bit)
{
    if (value->kind == MP_BOOL) {
        *bit = value->boolean ? 1 : 0;
        return true;
    }
    if (value->kind == MP_INT && !value->above_int64 && (value->integer == 0 || value->integer == 1)) {
        *bit = (int)value->integer;
        return true;
    }
    if (value->kind == MP_FLOAT && (value->real == 0.0 || value->real == 1.0)) {
        *bit = value->real == 1.0 ? 1 : 0;
        return true;
    }
    return false;
}

// Returns NULL when the command was applied, otherwise the error message.
static const char *execute_command(const command_t *command, int *applied_value,
                                   char *error, size_t error_capacity)
{
    if (command->field_count != 10) {
        return "Command must contain exactly 10 fields";
    }
    if (command->schema.kind != MP_INT || command->schema.above_int64 || command->schema.integer != 2) {
        if (command->schema.kind == MP_INT && !command->schema.above_int64) {
            snprintf(error, error_capacity, "Unsupported command schema version %lld",
                     (long long)command->schema.integer);
            return error;
        }
        return "Unsupported command schema version";
    }
    if (command->address.kind != MP_STR ||
        command->address.length != sizeof(OUTPUT_TAG_ADDRESS) - 1 ||
        memcmp(command->address.text, OUTPUT_TAG_ADDRESS, command->address.length) != 0) {
        if (command->address.kind == MP_STR) {
            snprintf(error, error_capacity, "Unsupported command address: %.*s",
                     (int)(command->address.length > 64 ? 64 : command->address.length),
                     command->address.text);
            return error;
        }
        return "Unsupported command address";
    }
    if (command->expiry.kind != MP_INT ||
        (!command->expiry.above_int64 && command->expiry.integer <= (int64_t)(current_unix_ms() / 1000))) {
        return "Command expired";
    }
    bool requires_confirmation = command->requires_confirmation.kind == MP_BOOL &&
                                 command->requires_confirmation.boolean;
    bool confirmed = command->confirmed.kind == MP_BOOL && command->confirmed.boolean;
    if (requires_confirmation && !confirmed) {
        return "Command requires operator confirmation";
    }
    if (!parse_output_bit(&command->value, applied_value)) {
        return OUTPUT_TAG_ADDRESS " accepts only 0 or 1";
    }
    if (write_digital_output(*applied_value) != ESP_OK) {
        return "Local output write failed";
    }
    ESP_LOGI(TAG, "Command applied: %s=%d", OUTPUT_TAG_ADDRESS, *applied_value);
    return NULL;
}

// Runs in the ESP-MQTT task (the only user of the cache and result buffer).
static void handle_command(const uint8_t *payload, size_t length)
{
    command_t command;
    const char *drop_reason = decode_command(payload, length, &command);
    if (drop_reason != NULL) {
        ESP_LOGW(TAG, "Command packet dropped: %s", drop_reason);
        return;
    }

    const cached_result_t *cached = find_cached_result(command.id, command.id_length);
    if (cached != NULL) {
        ESP_LOGI(TAG, "Command redelivery %.*s: re-sending cached result", (int)command.id_length, command.id);
        publish_command_result(cached);
        return;
    }

    char error[ERROR_MESSAGE_MAX_BYTES + 1];
    int applied_value = 0;
    const char *failure = execute_command(&command, &applied_value, error, sizeof(error));
    if (failure != NULL) {
        ESP_LOGW(TAG, "Command rejected: %s", failure);
    }

    publish_command_result(store_result(command.id, command.id_length, failure == NULL, applied_value, failure));
}


// ============================================================================
// STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
//
// CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop
// instead of hammering the broker. Other failures reconnect after 1 s, 2 s,
// 4 s ... 60 s plus up to 50 % random jitter. The session is ready after the
// commands SUBACK grants QoS 1.
// ============================================================================

#define RECONNECT_MIN_MS   1000U
#define RECONNECT_MAX_MS  60000U
#define LOOP_PERIOD_MS       50U   // 20 Hz input sampling; telemetry stays policy-limited

static uint8_t incoming_payload[4096];   // ESP-MQTT may deliver it in fragments
static int incoming_total_length = 0;
static int incoming_received_length = 0;
static bool incoming_is_command = false;

static void on_mqtt_data(const esp_mqtt_event_handle_t event)
{
    if (event->current_data_offset == 0) {
        incoming_total_length = 0;
        incoming_received_length = 0;
        incoming_is_command = event->topic_len == (int)strlen(commands_topic) &&
                              memcmp(event->topic, commands_topic, (size_t)event->topic_len) == 0;
        if (!incoming_is_command) {
            return;
        }
        if (event->total_data_len <= 0 || event->total_data_len > (int)sizeof(incoming_payload)) {
            ESP_LOGW(TAG, "Command packet dropped: larger than the %u-byte buffer",
                     (unsigned)sizeof(incoming_payload));
            incoming_is_command = false;
            return;
        }
        incoming_total_length = event->total_data_len;
    }

    if (!incoming_is_command || event->current_data_offset < 0 || event->data_len < 0 ||
        event->current_data_offset + event->data_len > incoming_total_length) {
        return;
    }
    memcpy(incoming_payload + event->current_data_offset, event->data, (size_t)event->data_len);
    incoming_received_length += event->data_len;

    if (incoming_received_length == incoming_total_length) {
        incoming_is_command = false;
        handle_command(incoming_payload, (size_t)incoming_total_length);
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "MQTTS connected as %s; subscribing to commands", client_id);
            command_subscription_id = esp_mqtt_client_subscribe(mqtt_client, commands_topic, 1);
            break;

        case MQTT_EVENT_SUBSCRIBED:
            if (event->msg_id != command_subscription_id) {
                break;
            }
            // event->data holds the SUBACK return codes: require exactly one, = QoS 1.
            if (event->error_handle->error_type != MQTT_ERROR_TYPE_NONE ||
                event->data_len != 1 || (uint8_t)event->data[0] != 0x01) {
                ESP_LOGE(TAG, "Command subscription refused (does the API key have the 'Read commands' scope?)");
                atomic_store(&stop_requested, true);
                break;
            }
            atomic_store(&session_ready, true);
            ESP_LOGI(TAG, "Session ready: telemetry and commands enabled");
            break;

        case MQTT_EVENT_DATA:
            on_mqtt_data(event);
            break;

        case MQTT_EVENT_ERROR:
            if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                esp_mqtt_connect_return_code_t code = event->error_handle->connect_return_code;
                ESP_LOGE(TAG, "MQTT CONNECT rejected: return code %d", (int)code);
                if (code == MQTT_CONNECTION_REFUSE_BAD_USERNAME || code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED) {
                    ESP_LOGE(TAG, "Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection");
                    atomic_store(&stop_requested, true);
                }
            } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                ESP_LOGW(TAG, "TLS/TCP error 0x%x, certificate flags 0x%x",
                         (unsigned)event->error_handle->esp_tls_last_esp_err,
                         (unsigned)event->error_handle->esp_tls_cert_verify_flags);
            }
            break;

        case MQTT_EVENT_DISCONNECTED:
            atomic_store(&session_ready, false);
            atomic_store(&connection_lost, true);
            ESP_LOGW(TAG, "MQTT disconnected");
            break;

        default:
            break;
    }
}

static void wait_for_utc_time(void)
{
    // If the surrounding firmware already runs SNTP, replace this function
    // with that firmware's own "time is synchronized" check.
    esp_sntp_config_t sntp_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp_config);

    while (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) != ESP_OK || time(NULL) < 1700000000) {
        ESP_LOGW(TAG, "Waiting for SNTP time synchronization...");
    }
    ESP_LOGI(TAG, "UTC time synchronized");
}

static void scadalgeria_task(void *argument)
{
    (void)argument;

    wait_for_utc_time();
    create_mqtt_client();
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt_client));

    uint32_t reconnect_delay_ms = RECONNECT_MIN_MS;
    uint64_t reconnect_at_ms = 0;
    bool reconnect_scheduled = false;
    bool was_ready = false;

    int last_sent_value = -1;
    bool pending = false;
    uint64_t next_heartbeat_ms = 0;
    initialize_token_bucket();

    for (;;) {
        uint64_t now = monotonic_ms();

        if (atomic_load(&stop_requested)) {
            esp_mqtt_client_stop(mqtt_client);
            stop_forever();
        }

        // ---- reconnect with exponential backoff + jitter ----
        if (atomic_exchange(&connection_lost, false)) {
            uint32_t jitter = esp_random() % (reconnect_delay_ms / 2 + 1);
            reconnect_at_ms = now + reconnect_delay_ms + jitter;
            reconnect_scheduled = true;
            ESP_LOGI(TAG, "Reconnecting in %u ms", (unsigned)(reconnect_delay_ms + jitter));
            reconnect_delay_ms = reconnect_delay_ms * 2 > RECONNECT_MAX_MS ? RECONNECT_MAX_MS : reconnect_delay_ms * 2;
        }
        if (reconnect_scheduled && now >= reconnect_at_ms && esp_mqtt_client_reconnect(mqtt_client) == ESP_OK) {
            reconnect_scheduled = false;
        }

        // ---- telemetry ----
        bool ready = atomic_load(&session_ready);
        if (ready && !was_ready) {
            reconnect_delay_ms = RECONNECT_MIN_MS;  // a healthy session resets the backoff
            last_sent_value = -1;                   // re-send after every new session
        }
        was_ready = ready;

        if (ready) {
            int value = read_digital_input();
            if (value != last_sent_value || now >= next_heartbeat_ms) {
                pending = true;
            }
            if (pending && take_telemetry_token(now) && publish_digital_input(value)) {
                last_sent_value = value;
                pending = false;
                next_heartbeat_ms = now + heartbeat_interval_ms;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(LOOP_PERIOD_MS));
    }
}

void app_main(void)
{
    esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result == ESP_ERR_NVS_NO_FREE_PAGES || nvs_result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS partition needs erasing (Wi-Fi stores its settings there)");
    }
    ESP_ERROR_CHECK(nvs_result);

    initialize_digital_io();
    load_configuration();
    create_client_id();

    // The surrounding firmware must already have started Wi-Fi/Ethernet
    // (esp_netif_init + esp_event_loop_create_default + connect).
    xTaskCreate(scadalgeria_task, "scadalgeria", 6144, NULL, 5, NULL);
}
