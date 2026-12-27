/*
 * SCADALGERIA Direct Firmware example — Raspberry Pi 5 / C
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


/* ========================================================================== */
/* STEP 1 OF 9 — IMPORTS AND TARGET NOTES                                     */
/*                                                                            */
/*   Paho MQTT C (MQTTClient, SSL build "paho-mqtt3cs") -> MQTT 3.1.1 + TLS   */
/*   cJSON                                               -> copied JSON       */
/*   libgpiod v2                                         -> Pi 5 GPIO         */
/*   OpenSSL                                             -> CSPRNG + TLS      */
/*                                                                            */
/* MessagePack is written and read by a small codec in STEP 6: the packets    */
/* have fixed shapes, so the hot path needs no heap allocation at all.        */
/*                                                                            */
/* Build (Raspberry Pi OS 64-bit, libraries installed):                       */
/*   gcc -std=c17 -O2 -Wall -Wextra main.c -o scadalgeria-example \           */
/*       -lpaho-mqtt3cs -lcjson -lgpiod -lcrypto                              */
/* ========================================================================== */

#define _POSIX_C_SOURCE 200809L   /* clock_gettime, mkstemp, fchmod, strdup */

#include <MQTTClient.h>
#include <cjson/cJSON.h>
#include <gpiod.h>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


/* ========================================================================== */
/* STEP 2 OF 9 — FIRMWARE CONFIGURATION FILE (schema v4)                      */
/*                                                                            */
/*   Connections → your connection → Copy firmware configuration →            */
/*   Download JSON saves "scadalgeria-firmware.json":                         */
/*                                                                            */
/*       mqtt.host / mqtt.port / mqtt.caCertificatePem                        */
/*       mqtt.username / mqtt.password (the API key)                          */
/*       mqtt.topics.telemetry / commands / commandResults                    */
/*       telemetryPolicy.sustainedBatchesPerSecond / burstCapacity /          */
/*                       maxOrdinaryFramesPerBatch / heartbeatTimeoutSeconds  */
/*       tags[] = { address, dataType, direction [, sourceAddress] }          */
/*                                                                            */
/* The file contains the API key, so keep it private: never commit, log or    */
/* share it.                                                                  */
/*                                                                            */
/* The JSON is parsed and validated once; only the fields needed for the      */
/* session are copied out and the parsed document is freed.                   */
/* ========================================================================== */

#define CONFIG_SCHEMA         "scadalgeria.direct-firmware.provisioning"
#define CONFIG_SCHEMA_VERSION 4
#define MAX_CONFIG_BYTES      (1024 * 1024)

#define INPUT_TAG_ADDRESS  "di.input1"
#define OUTPUT_TAG_ADDRESS "do.output1"

typedef struct
{
    char *host;
    int port;
    char *ca_pem;                  /* written to the private CA file */
    char *username;
    char *password;                /* the API key: never logged */
    char *telemetry_topic;
    char *commands_topic;
    char *results_topic;
    double batches_per_second;
    double burst_capacity;
    uint64_t heartbeat_interval_ms; /* heartbeatTimeoutSeconds / 2 */
} scada_configuration_t;

static scada_configuration_t configuration;
static char client_id[23];          /* "scada-" + 16 hex chars + NUL */

static void fail_configuration(const char *message)
{
    fprintf(stderr, "Configuration error: %s\n", message);
    exit(2);
}

static char *read_text_file(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) return NULL;

    char *text = malloc(MAX_CONFIG_BYTES + 1);
    size_t length = text != NULL ? fread(text, 1, MAX_CONFIG_BYTES + 1, file) : 0;
    fclose(file);

    if (text == NULL || length == 0 || length > MAX_CONFIG_BYTES) { free(text); return NULL; }
    text[length] = '\0';
    return text;
}

static char *require_text(const cJSON *object, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(value) || value->valuestring == NULL || value->valuestring[0] == '\0') {
        char message[160];
        snprintf(message, sizeof message, "Configuration field '%s' is missing or empty; download the configuration again", key);
        fail_configuration(message);
    }
    char *copy = strdup(value->valuestring);
    if (copy == NULL) fail_configuration("Out of memory");
    return copy;
}

/* SCADALGERIA API keys are 1 to 512 ASCII characters with no line breaks; the
 * broker receives the value verbatim as the MQTT CONNECT password. */
#define PASSWORD_MAX_CHARACTERS 512

static char *require_password(const cJSON *broker)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(broker, "password");
    size_t length = cJSON_IsString(value) && value->valuestring != NULL ? strlen(value->valuestring) : 0;
    if (length == 0 || length > PASSWORD_MAX_CHARACTERS || strpbrk(value->valuestring, "\r\n") != NULL)
        fail_configuration("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
    char *copy = strdup(value->valuestring);
    if (copy == NULL) fail_configuration("Out of memory");
    return copy;
}

static int require_positive_int(const cJSON *object, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(value) || value->valuedouble <= 0 || value->valuedouble > INT_MAX
        || value->valuedouble != (double)(int)value->valuedouble) {
        char message[160];
        snprintf(message, sizeof message, "Copied configuration field '%s' must be a positive integer", key);
        fail_configuration(message);
    }
    return (int)value->valuedouble;
}

static bool text_equals(const cJSON *object, const char *key, const char *expected)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(value) && strcmp(value->valuestring, expected) == 0;
}

static void require_tag(const cJSON *tags, const char *address, const char *direction)
{
    const cJSON *match = NULL;
    int matches = 0;
    const cJSON *tag = NULL;
    cJSON_ArrayForEach(tag, tags) {
        if (cJSON_IsObject(tag) && text_equals(tag, "address", address)) { match = tag; ++matches; }
    }
    if (matches != 1 || !text_equals(match, "dataType", "Boolean") || !text_equals(match, "direction", direction)) {
        char message[160];
        snprintf(message, sizeof message, "Configuration must contain exactly one Boolean/%s tag '%s'", direction, address);
        fail_configuration(message);
    }
}

static const cJSON *optional_object(const cJSON *parent, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(parent, key);
    return cJSON_IsObject(value) ? value : NULL;   /* missing -> "field missing" below */
}

static void load_configuration(void)
{
    const char *path = getenv("SCADALGERIA_CONFIG_FILE");
    if (path == NULL || path[0] == '\0') path = "scadalgeria-firmware.json";

    char *json_text = read_text_file(path);
    if (json_text == NULL) {
        fprintf(stderr, "Configuration error: unable to read %s\n", path);
        exit(2);
    }
    cJSON *document = cJSON_Parse(json_text);
    free(json_text);
    if (!cJSON_IsObject(document)) fail_configuration("The copied configuration is not a JSON object");

    const cJSON *schema_version = cJSON_GetObjectItemCaseSensitive(document, "schemaVersion");
    if (!text_equals(document, "schema", CONFIG_SCHEMA)
        || !cJSON_IsNumber(schema_version) || schema_version->valuedouble != CONFIG_SCHEMA_VERSION)
        fail_configuration("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");

    const cJSON *broker = optional_object(document, "mqtt");
    const cJSON *topics = optional_object(broker, "topics");
    const cJSON *policy = optional_object(document, "telemetryPolicy");
    const cJSON *tags = cJSON_GetObjectItemCaseSensitive(document, "tags");
    if (!cJSON_IsArray(tags)) fail_configuration("Copied configuration field 'tags' must be an array");

    int port = require_positive_int(broker, "port");
    if (port > 65535 || port == 1883) fail_configuration("The copied port is not an MQTTS port");
    char *ca_pem = require_text(broker, "caCertificatePem");
    if (strstr(ca_pem, "-----BEGIN CERTIFICATE-----") == NULL) fail_configuration("Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");

    require_tag(tags, INPUT_TAG_ADDRESS, "Input");
    require_tag(tags, OUTPUT_TAG_ADDRESS, "Output");

    configuration.host = require_text(broker, "host");
    configuration.port = port;
    configuration.ca_pem = ca_pem;
    configuration.username = require_text(broker, "username");
    configuration.password = require_password(broker);
    configuration.telemetry_topic = require_text(topics, "telemetry");
    configuration.commands_topic = require_text(topics, "commands");
    configuration.results_topic = require_text(topics, "commandResults");
    configuration.batches_per_second = require_positive_int(policy, "sustainedBatchesPerSecond");
    configuration.burst_capacity = require_positive_int(policy, "burstCapacity");
    (void)require_positive_int(policy, "maxOrdinaryFramesPerBatch");   /* >= 1: one frame per batch */
    configuration.heartbeat_interval_ms = (uint64_t)require_positive_int(policy, "heartbeatTimeoutSeconds") * 500u;

    cJSON_Delete(document);   /* nothing else from the document is kept */
}

/* One cryptographically random ClientId per running process; reused on reconnect. */
static void create_client_id(void)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char random_bytes[8];
    if (RAND_bytes(random_bytes, sizeof random_bytes) != 1) fail_configuration("RAND_bytes failed");

    memcpy(client_id, "scada-", 6);
    for (size_t i = 0; i < sizeof random_bytes; ++i) {
        client_id[6 + i * 2] = hex[random_bytes[i] >> 4];
        client_id[7 + i * 2] = hex[random_bytes[i] & 0x0F];
    }
    client_id[22] = '\0';
}


/* ========================================================================== */
/* STEP 3 OF 9 — LOCAL DIGITAL I/O                                            */
/*                                                                            */
/* BCM17: input with internal pull-up, switch to GND (active low).            */
/* BCM27: set-state digital output.                                           */
/*                                                                            */
/* Never connect industrial loads directly to Raspberry Pi GPIO. Drive only   */
/* a current-limited LED or an isolated logic input. Verify the gpiochip with */
/* "gpioinfo" on the target image.                                            */
/* ========================================================================== */

#define INPUT_GPIO  17
#define OUTPUT_GPIO 27

typedef struct
{
    struct gpiod_chip *chip;
    struct gpiod_line_request *request;
} digital_io_t;

static digital_io_t digital_io;

static void initialize_digital_io(void)
{
    const unsigned int input_offset = INPUT_GPIO;
    const unsigned int output_offset = OUTPUT_GPIO;
    const char *gpio_chip = getenv("SCADALGERIA_GPIO_CHIP");
    if (gpio_chip == NULL || gpio_chip[0] == '\0') gpio_chip = "/dev/gpiochip0";

    struct gpiod_line_settings *input_settings =
        gpiod_line_settings_new();

    struct gpiod_line_settings *output_settings =
        gpiod_line_settings_new();

    struct gpiod_line_config *line_config =
        gpiod_line_config_new();

    struct gpiod_request_config *request_config =
        gpiod_request_config_new();

    if (
        input_settings == NULL
        || output_settings == NULL
        || line_config == NULL
        || request_config == NULL
    )
    {
        fprintf(stderr, "Unable to allocate libgpiod configuration\n");
        exit(2);
    }

    gpiod_line_settings_set_direction(
        input_settings,
        GPIOD_LINE_DIRECTION_INPUT
    );

    gpiod_line_settings_set_bias(
        input_settings,
        GPIOD_LINE_BIAS_PULL_UP
    );

    gpiod_line_settings_set_direction(
        output_settings,
        GPIOD_LINE_DIRECTION_OUTPUT
    );

    gpiod_line_settings_set_output_value(
        output_settings,
        GPIOD_LINE_VALUE_INACTIVE
    );

    if (
        gpiod_line_config_add_line_settings(
            line_config,
            &input_offset,
            1,
            input_settings
        ) < 0
        || gpiod_line_config_add_line_settings(
            line_config,
            &output_offset,
            1,
            output_settings
        ) < 0
    )
    {
        fprintf(stderr, "Unable to configure GPIO lines\n");
        exit(2);
    }

    gpiod_request_config_set_consumer(
        request_config,
        "scadalgeria-example"
    );

    digital_io.chip = gpiod_chip_open(
        gpio_chip
    );

    if (digital_io.chip == NULL)
    {
        perror("gpiod_chip_open");
        exit(2);
    }

    digital_io.request = gpiod_chip_request_lines(
        digital_io.chip,
        request_config,
        line_config
    );

    gpiod_request_config_free(request_config);
    gpiod_line_config_free(line_config);
    gpiod_line_settings_free(input_settings);
    gpiod_line_settings_free(output_settings);

    if (digital_io.request == NULL)
    {
        perror("gpiod_chip_request_lines");
        exit(2);
    }
}

/* Return 1 when the active-low switch is asserted, otherwise 0. */
static int read_digital_input(void)
{
    enum gpiod_line_value raw_value =
        gpiod_line_request_get_value(
            digital_io.request,
            INPUT_GPIO
        );

    if (raw_value == GPIOD_LINE_VALUE_ERROR)
    {
        perror("gpiod_line_request_get_value");
        exit(2);
    }

    return raw_value == GPIOD_LINE_VALUE_INACTIVE
        ? 1
        : 0;
}

static bool write_digital_output(int value)
{
    enum gpiod_line_value line_value = value == 1
        ? GPIOD_LINE_VALUE_ACTIVE
        : GPIOD_LINE_VALUE_INACTIVE;

    return gpiod_line_request_set_value(
        digital_io.request,
        OUTPUT_GPIO,
        line_value
    ) == 0;
}

static void release_digital_io(void)
{
    if (digital_io.request != NULL) gpiod_line_request_release(digital_io.request);
    if (digital_io.chip != NULL) gpiod_chip_close(digital_io.chip);
    digital_io.request = NULL;
    digital_io.chip = NULL;
}


/* ========================================================================== */
/* STEP 4 OF 9 — SEQUENCE + COMMAND-RESULT CACHE (O(1), bounded)              */
/*                                                                            */
/* Sequence must keep increasing for the life of the device: the platform     */
/* discards a Sequence it has already seen. With a                            */
/* UTC-synchronized clock this needs no disk writes:                          */
/*                                                                            */
/*     seq = max(lastSeq + 1, currentUnixMs)                                  */
/*                                                                            */
/* The command-result cache answers QoS-1 redelivery without actuating twice. */
/* It is a fixed ring of 64 results (oldest overwritten first) plus a         */
/* 128-bucket chained hash index: O(1) lookup, insert and eviction, no heap.  */
/* It lives in RAM: fine for this idempotent set-state output. A              */
/* non-idempotent actuator needs a durable command journal.                   */
/* ========================================================================== */

#define MAX_CACHED_RESULTS   64
#define CACHE_BUCKETS        128          /* power of two, load factor <= 0.5 */
#define MAX_COMMAND_ID       128
#define MAX_ERROR_MESSAGE    256

typedef struct
{
    bool used;
    int16_t next_in_bucket;               /* index of the next entry, -1 = end */
    uint8_t id_length;
    char command_id[MAX_COMMAND_ID];
    bool success;
    int applied_value;
    uint16_t error_length;
    char error_message[MAX_ERROR_MESSAGE + 1];
} command_result_t;

static uint64_t last_sequence = 0;
static command_result_t cached_results[MAX_CACHED_RESULTS];
static int16_t cache_buckets[CACHE_BUCKETS];
static size_t oldest_cached_result = 0;

static uint64_t current_unix_milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

static uint64_t monotonic_milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

static uint64_t next_sequence(void)
{
    uint64_t now = current_unix_milliseconds();
    last_sequence = last_sequence + 1 > now ? last_sequence + 1 : now;
    return last_sequence;
}

static size_t command_id_bucket(const char *id, size_t length)
{
    uint32_t hash = 2166136261u;                       /* FNV-1a */
    for (size_t i = 0; i < length; ++i) hash = (hash ^ (uint8_t)id[i]) * 16777619u;
    return hash & (CACHE_BUCKETS - 1);
}

static void initialize_result_cache(void)
{
    for (size_t i = 0; i < CACHE_BUCKETS; ++i) cache_buckets[i] = -1;
}

static command_result_t *find_cached_result(const char *id, size_t length)
{
    for (int16_t index = cache_buckets[command_id_bucket(id, length)]; index >= 0;
         index = cached_results[index].next_in_bucket) {
        command_result_t *entry = &cached_results[index];
        if (entry->id_length == length && memcmp(entry->command_id, id, length) == 0) return entry;
    }
    return NULL;
}

/* Reserves the oldest slot for a new command Id (evicting what was there). */
static command_result_t *reserve_cached_result(const char *id, size_t length)
{
    int16_t slot = (int16_t)oldest_cached_result;
    oldest_cached_result = (oldest_cached_result + 1) % MAX_CACHED_RESULTS;
    command_result_t *entry = &cached_results[slot];

    if (entry->used) {                                 /* unlink the evicted Id */
        int16_t *link = &cache_buckets[command_id_bucket(entry->command_id, entry->id_length)];
        while (*link != slot) link = &cached_results[*link].next_in_bucket;
        *link = entry->next_in_bucket;
    }

    memset(entry, 0, sizeof *entry);
    entry->used = true;
    entry->id_length = (uint8_t)length;
    memcpy(entry->command_id, id, length);

    size_t bucket = command_id_bucket(id, length);
    entry->next_in_bucket = cache_buckets[bucket];
    cache_buckets[bucket] = slot;
    return entry;
}


/* ========================================================================== */
/* STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS                            */
/*                                                                            */
/*   MQTT 3.1.1, CleanSession=true, keep-alive 60 s                           */
/*   TLS 1.2+ trusting only the copied CA, host name verified                 */
/*   username = mqtt.username, password = mqtt.password (the API key)         */
/*                                                                            */
/* Paho MQTT C reads the trust anchor only from a file path, so the copied    */
/* PEM is written once at startup to a private (0600) temporary file that is  */
/* deleted at exit. When a trustStore is given, Paho does not load the system */
/* CA store, so only the copied CA is trusted. TLS 1.0/1.1 are refused by     */
/* OpenSSL 3 at its default security level, which is why OpenSSL 3 is        */
/* required. There is no plaintext fallback and no "insecure" switch.         */
/* ========================================================================== */

#define MQTT_QOS                1
#define KEEP_ALIVE_SECONDS      60
#define CONNECT_TIMEOUT_SECONDS 15
#define PUBLISH_TIMEOUT_MS      10000UL

static MQTTClient mqtt_client;
static char ca_file_path[4096];
static bool session_ready = false;
static volatile sig_atomic_t stop_requested = 0;

static void remove_ca_file(void)
{
    if (ca_file_path[0] != '\0') unlink(ca_file_path);
    ca_file_path[0] = '\0';
}

static bool write_private_ca_file(void)
{
    const char *directory = getenv("TMPDIR");
    if (directory == NULL || directory[0] == '\0') directory = "/tmp";
    int written = snprintf(ca_file_path, sizeof ca_file_path, "%s/scadalgeria-ca-XXXXXX", directory);
    if (written < 0 || (size_t)written >= sizeof ca_file_path) fail_configuration("TMPDIR path is too long");

    int descriptor = mkstemp(ca_file_path);            /* created with mode 0600 */
    if (descriptor < 0) { ca_file_path[0] = '\0'; perror("mkstemp"); return false; }

    size_t length = strlen(configuration.ca_pem);
    bool ok = fchmod(descriptor, S_IRUSR | S_IWUSR) == 0
        && write(descriptor, configuration.ca_pem, length) == (ssize_t)length;
    ok = close(descriptor) == 0 && ok;
    if (!ok) { perror("write CA file"); remove_ca_file(); }
    return ok;
}

static void initialize_ca_file(void)
{
    if (OpenSSL_version_num() < 0x30000000L) fail_configuration("OpenSSL 3.0 or newer is required (TLS 1.2 minimum)");
    atexit(remove_ca_file);
    if (!write_private_ca_file()) exit(2);
}

/* Paho reads the file again at every connect, and a system that cleans /tmp can
 * delete it while a long session is open. */
static bool ensure_ca_file(void)
{
    return (ca_file_path[0] != '\0' && access(ca_file_path, R_OK) == 0) || write_private_ca_file();
}

static int print_tls_error(const char *text, size_t length, void *context)
{
    (void)context;
    fprintf(stderr, "TLS: %.*s", (int)length, text);
    return 1;
}

static void create_mqtt_client(void)
{
    char server_uri[512];
    int written = snprintf(server_uri, sizeof server_uri, "ssl://%s:%d", configuration.host, configuration.port);
    if (written < 0 || (size_t)written >= sizeof server_uri) fail_configuration("The copied host is too long");

    int rc = MQTTClient_create(&mqtt_client, server_uri, client_id, MQTTCLIENT_PERSISTENCE_NONE, NULL);
    if (rc != MQTTCLIENT_SUCCESS) {
        fprintf(stderr, "MQTTClient_create failed: %s\n", MQTTClient_strerror(rc));
        exit(2);
    }
}


/* ========================================================================== */
/* STEP 6 OF 9 — MESSAGEPACK PACKET v2 CODEC                                  */
/*                                                                            */
/*   Packet        = [ 2, Sequence:uint64, TransmitTimestampUnixMs:uint64,    */
/*                     Body ]                                                 */
/*   TagFrameBatch = [ Frames, TraceId|nil, 1 ]                               */
/*   TagFrame      = [ Address, ValNum|nil, ValStr|nil, TsUnixMs, Quality ]   */
/*   Command       = [ Id, TagAddress, Value, Timestamp(ext -1), Expiry,      */
/*                     LeasedUntil|nil, TraceId|nil, RequiresConfirmation,    */
/*                     Confirmed, 2 ]                                         */
/*   CommandResult = [ CommandId, Success, ErrorMessage|nil, Data|nil, 1 ]    */
/*                                                                            */
/* Body is a nested native MessagePack value, never a byte string. The writer */
/* fills one static buffer; the reader walks the received payload in place.   */
/* ========================================================================== */

#define PACKET_VERSION   2
#define MAX_PACKET_BYTES 1048576
#define QUALITY_GOOD     192
#define MAX_SKIP_DEPTH   16

/* ---- writer ---------------------------------------------------------- */

typedef struct
{
    uint8_t data[1024];      /* largest packet: a result with a 128-byte Id + 256-byte error */
    size_t length;
    bool overflow;
} packet_writer_t;

static packet_writer_t packet_writer;

static void put_bytes(packet_writer_t *writer, const void *bytes, size_t count)
{
    if (writer->overflow || count > sizeof writer->data - writer->length) { writer->overflow = true; return; }
    memcpy(writer->data + writer->length, bytes, count);
    writer->length += count;
}

static void put_big_endian(packet_writer_t *writer, uint8_t marker, uint64_t value, int byte_count)
{
    uint8_t bytes[9];
    bytes[0] = marker;
    for (int i = 0; i < byte_count; ++i) bytes[1 + i] = (uint8_t)(value >> (8 * (byte_count - 1 - i)));
    put_bytes(writer, bytes, (size_t)byte_count + 1);
}

static void write_nil(packet_writer_t *writer) { put_bytes(writer, "\xc0", 1); }

static void write_bool(packet_writer_t *writer, bool value) { put_bytes(writer, value ? "\xc3" : "\xc2", 1); }

static void write_array(packet_writer_t *writer, uint8_t count)      /* our arrays are < 16 */
{
    uint8_t marker = (uint8_t)(0x90 | count);
    put_bytes(writer, &marker, 1);
}

static void write_uint(packet_writer_t *writer, uint64_t value)
{
    if (value <= 0x7F) { uint8_t fixint = (uint8_t)value; put_bytes(writer, &fixint, 1); }
    else if (value <= 0xFF) put_big_endian(writer, 0xcc, value, 1);
    else if (value <= 0xFFFF) put_big_endian(writer, 0xcd, value, 2);
    else if (value <= 0xFFFFFFFFu) put_big_endian(writer, 0xce, value, 4);
    else put_big_endian(writer, 0xcf, value, 8);
}

static void write_float64(packet_writer_t *writer, double value)    /* always 0xcb */
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    put_big_endian(writer, 0xcb, bits, 8);
}

static void write_str(packet_writer_t *writer, const char *text, size_t length)
{
    if (length < 32) { uint8_t marker = (uint8_t)(0xa0 | length); put_bytes(writer, &marker, 1); }
    else if (length <= 0xFF) put_big_endian(writer, 0xd9, length, 1);
    else put_big_endian(writer, 0xda, length, 2);                   /* bounded strings only */
    put_bytes(writer, text, length);
}

static void begin_packet(packet_writer_t *writer)
{
    writer->length = 0;
    writer->overflow = false;
    write_array(writer, 4);
    write_uint(writer, PACKET_VERSION);
    write_uint(writer, next_sequence());
    write_uint(writer, current_unix_milliseconds());
}

static void encode_telemetry(packet_writer_t *writer, int value)
{
    begin_packet(writer);
    write_array(writer, 3);                       /* TagFrameBatch */
    write_array(writer, 1);                       /* Frames */
    write_array(writer, 5);                       /* TagFrame */
    write_str(writer, INPUT_TAG_ADDRESS, sizeof INPUT_TAG_ADDRESS - 1);
    write_float64(writer, value ? 1.0 : 0.0);     /* Boolean -> ValNum 0.0 / 1.0 */
    write_nil(writer);                            /* ValStr */
    write_uint(writer, 0);                        /* TsUnixMs 0: platform stamps capture time */
    write_uint(writer, QUALITY_GOOD);
    write_nil(writer);                            /* TraceId */
    write_uint(writer, 1);                        /* SchemaVersion */
}

static void encode_command_result(packet_writer_t *writer, const command_result_t *result)
{
    begin_packet(writer);
    write_array(writer, 5);
    write_str(writer, result->command_id, result->id_length);
    write_bool(writer, result->success);
    if (result->success) {
        char data[32];
        int length = snprintf(data, sizeof data, "{\"appliedValue\":%d}", result->applied_value);
        write_nil(writer);
        write_str(writer, data, (size_t)length);
    } else {
        write_str(writer, result->error_message, result->error_length);
        write_nil(writer);
    }
    write_uint(writer, 1);
}

/* ---- reader ---------------------------------------------------------- */

typedef enum { VALUE_NIL, VALUE_BOOL, VALUE_INT, VALUE_UINT, VALUE_FLOAT, VALUE_STR, VALUE_OTHER } value_kind_t;

typedef struct
{
    value_kind_t kind;
    bool boolean;
    int64_t integer;          /* VALUE_INT: any value that fits int64 */
    uint64_t big_integer;     /* VALUE_UINT: uint64 above INT64_MAX */
    double number;
    const char *text;         /* VALUE_STR: points into the payload */
    uint32_t length;
} value_t;

typedef struct
{
    const uint8_t *cursor;
    const uint8_t *end;
} packet_reader_t;

static const uint8_t *take(packet_reader_t *reader, uint64_t count)
{
    if ((uint64_t)(reader->end - reader->cursor) < count) return NULL;
    const uint8_t *start = reader->cursor;
    reader->cursor += count;
    return start;
}

static bool take_big_endian(packet_reader_t *reader, int byte_count, uint64_t *value)
{
    const uint8_t *bytes = take(reader, (size_t)byte_count);
    if (bytes == NULL) return false;
    *value = 0;
    for (int i = 0; i < byte_count; ++i) *value = (*value << 8) | bytes[i];
    return true;
}

static bool skip_items(packet_reader_t *reader, uint64_t count, int depth);

/* Reads one value. Scalars are decoded; bin, ext (including the Timestamp  */
/* extension type -1), arrays and maps are skipped and reported as OTHER.   */
static bool read_value(packet_reader_t *reader, value_t *value, int depth)
{
    const uint8_t *marker_byte = take(reader, 1);
    if (marker_byte == NULL || depth > MAX_SKIP_DEPTH) return false;
    uint8_t marker = *marker_byte;
    uint64_t raw = 0;
    memset(value, 0, sizeof *value);
    value->kind = VALUE_OTHER;

    if (marker <= 0x7f) { value->kind = VALUE_INT; value->integer = marker; return true; }
    if (marker >= 0xe0) { value->kind = VALUE_INT; value->integer = (int8_t)marker; return true; }
    if ((marker & 0xe0) == 0xa0) { raw = marker & 0x1f; goto string; }
    if ((marker & 0xf0) == 0x90) return skip_items(reader, marker & 0x0f, depth + 1);
    if ((marker & 0xf0) == 0x80) return skip_items(reader, (uint64_t)(marker & 0x0f) * 2, depth + 1);

    switch (marker) {
    case 0xc0: value->kind = VALUE_NIL; return true;
    case 0xc2: case 0xc3: value->kind = VALUE_BOOL; value->boolean = marker == 0xc3; return true;
    case 0xcc: case 0xcd: case 0xce: case 0xcf:
        if (!take_big_endian(reader, 1 << (marker - 0xcc), &raw)) return false;
        if (raw > INT64_MAX) { value->kind = VALUE_UINT; value->big_integer = raw; }
        else { value->kind = VALUE_INT; value->integer = (int64_t)raw; }
        return true;
    case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        int byte_count = 1 << (marker - 0xd0);
        if (!take_big_endian(reader, byte_count, &raw)) return false;
        int shift = 64 - 8 * byte_count;                  /* sign-extend */
        value->kind = VALUE_INT;
        value->integer = shift ? (int64_t)(raw << shift) >> shift : (int64_t)raw;
        return true;
    }
    case 0xca: {
        if (!take_big_endian(reader, 4, &raw)) return false;
        uint32_t bits = (uint32_t)raw; float number;
        memcpy(&number, &bits, sizeof number);
        value->kind = VALUE_FLOAT; value->number = number;
        return true;
    }
    case 0xcb:
        if (!take_big_endian(reader, 8, &raw)) return false;
        memcpy(&value->number, &raw, sizeof value->number);
        value->kind = VALUE_FLOAT;
        return true;
    case 0xd9: case 0xda: case 0xdb:
        if (!take_big_endian(reader, 1 << (marker - 0xd9), &raw)) return false;
        goto string;
    case 0xc4: case 0xc5: case 0xc6:                       /* bin 8/16/32 */
        return take_big_endian(reader, 1 << (marker - 0xc4), &raw) && take(reader, raw) != NULL;
    case 0xd4: return take(reader, 1 + 1) != NULL;          /* fixext 1..16: type + data */
    case 0xd5: return take(reader, 1 + 2) != NULL;
    case 0xd6: return take(reader, 1 + 4) != NULL;          /* Timestamp 32 */
    case 0xd7: return take(reader, 1 + 8) != NULL;          /* Timestamp 64 */
    case 0xd8: return take(reader, 1 + 16) != NULL;
    case 0xc7: case 0xc8: case 0xc9:                        /* ext 8/16/32 (Timestamp 96 = ext8 len 12) */
        return take_big_endian(reader, 1 << (marker - 0xc7), &raw) && take(reader, 1 + raw) != NULL;
    case 0xdc: case 0xdd:                                   /* array 16/32 */
        return take_big_endian(reader, 2 << (marker - 0xdc), &raw) && skip_items(reader, raw, depth + 1);
    case 0xde: case 0xdf:                                   /* map 16/32 */
        return take_big_endian(reader, 2 << (marker - 0xde), &raw) && skip_items(reader, raw * 2, depth + 1);
    default:
        return false;                                       /* 0xc1 is never used */
    }

string:
    value->text = (const char *)take(reader, raw);
    value->kind = VALUE_STR;
    value->length = (uint32_t)raw;
    return value->text != NULL;
}

/* Every item consumes at least one byte, so skipping is O(payload length). */
static bool skip_items(packet_reader_t *reader, uint64_t count, int depth)
{
    value_t ignored;
    for (uint64_t i = 0; i < count; ++i)
        if (!read_value(reader, &ignored, depth)) return false;
    return true;
}

static bool read_array_header(packet_reader_t *reader, uint32_t *count)
{
    const uint8_t *marker = take(reader, 1);
    uint64_t raw = 0;
    if (marker == NULL) return false;
    if ((*marker & 0xf0) == 0x90) { *count = *marker & 0x0f; return true; }
    if (*marker == 0xdc && take_big_endian(reader, 2, &raw)) { *count = (uint32_t)raw; return true; }
    if (*marker == 0xdd && take_big_endian(reader, 4, &raw)) { *count = (uint32_t)raw; return true; }
    return false;
}

static bool is_positive_integer(const value_t *value)
{
    return value->kind == VALUE_UINT || (value->kind == VALUE_INT && value->integer > 0);
}

#define COMMAND_FIELDS 10

typedef struct
{
    uint32_t field_count;
    value_t fields[COMMAND_FIELDS];   /* fields beyond 10 are read and discarded */
} command_t;

/* Validates the packet envelope and decodes the Command body in place. */
static bool decode_command(const uint8_t *payload, size_t length, command_t *command)
{
    if (payload == NULL || length == 0 || length > MAX_PACKET_BYTES) return false;
    packet_reader_t reader = { payload, payload + length };
    uint32_t packet_fields = 0;
    value_t version, sequence, timestamp;

    if (!read_array_header(&reader, &packet_fields) || packet_fields != 4
        || !read_value(&reader, &version, 0) || version.kind != VALUE_INT || version.integer != PACKET_VERSION
        || !read_value(&reader, &sequence, 0) || !is_positive_integer(&sequence)
        || !read_value(&reader, &timestamp, 0) || !is_positive_integer(&timestamp)
        || !read_array_header(&reader, &command->field_count))
        return false;

    for (uint32_t i = 0; i < command->field_count; ++i) {
        value_t extra;
        if (!read_value(&reader, i < COMMAND_FIELDS ? &command->fields[i] : &extra, 1)) return false;
    }
    return reader.cursor == reader.end;           /* no trailing bytes */
}


/* ========================================================================== */
/* STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET              */
/*                                                                            */
/* di.input1 is sent when it changes and re-sent every                        */
/* heartbeatTimeoutSeconds/2 so the connection stays online. The token bucket */
/* enforces the copied sustainedBatchesPerSecond / burstCapacity. When no     */
/* token is available only a "pending" flag is kept: the latest value wins,  */
/* nothing queues. TsUnixMs = 0 asks the platform to stamp the capture time.  */
/* ========================================================================== */

/* A quarter token stays in reserve: network delay can bring two batches      */
/* closer together than they were sent, and the platform discards what        */
/* exceeds the limit.                                                         */
static double bucket_capacity;
static double bucket_tokens;
static uint64_t bucket_updated_ms;

static bool mqtt_publish(const char *topic, const packet_writer_t *writer)
{
    if (writer->overflow) { fprintf(stderr, "Packet does not fit the encode buffer\n"); return false; }

    MQTTClient_deliveryToken token = 0;
    int rc = MQTTClient_publish(mqtt_client, topic, (int)writer->length, writer->data, MQTT_QOS, 0, &token);
    if (rc == MQTTCLIENT_SUCCESS) rc = MQTTClient_waitForCompletion(mqtt_client, token, PUBLISH_TIMEOUT_MS);
    if (rc != MQTTCLIENT_SUCCESS) {
        fprintf(stderr, "MQTT publish failed: %s\n", MQTTClient_strerror(rc));
        session_ready = false;                   /* the main loop reconnects */
        return false;
    }
    return true;
}

static void initialize_token_bucket(void)
{
    bucket_capacity = configuration.burst_capacity > 1.0 ? configuration.burst_capacity - 0.25 : 1.0;
    bucket_tokens = bucket_capacity;
    bucket_updated_ms = monotonic_milliseconds();
}

static bool take_telemetry_token(uint64_t now_ms)
{
    bucket_tokens += (double)(now_ms - bucket_updated_ms) / 1000.0 * configuration.batches_per_second;
    if (bucket_tokens > bucket_capacity) bucket_tokens = bucket_capacity;
    bucket_updated_ms = now_ms;
    if (bucket_tokens >= 1.0) { bucket_tokens -= 1.0; return true; }
    return false;
}

static bool publish_digital_input(int value)
{
    encode_telemetry(&packet_writer, value);
    if (!mqtt_publish(configuration.telemetry_topic, &packet_writer)) return false;
    printf("Telemetry sent: %s=%d\n", INPUT_TAG_ADDRESS, value);
    return true;
}


/* ========================================================================== */
/* STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT                    */
/*                                                                            */
/* Order: decode → dedupe by Id (cached result re-sent, no actuation) →       */
/* validate (field count, schema, address, expiry, confirmation, value) →     */
/* actuate → cache → publish result.                                          */
/* ========================================================================== */

static bool parse_output_bit(const value_t *value, int *bit)
{
    if (value->kind == VALUE_BOOL) { *bit = value->boolean ? 1 : 0; return true; }
    if (value->kind == VALUE_INT && (value->integer == 0 || value->integer == 1)) { *bit = (int)value->integer; return true; }
    if (value->kind == VALUE_FLOAT && (value->number == 0.0 || value->number == 1.0)) { *bit = (int)value->number; return true; }
    return false;
}

static void reject(command_result_t *result, const char *format, ...) __attribute__((format(printf, 2, 3)));

static void reject(command_result_t *result, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(result->error_message, sizeof result->error_message, format, arguments);
    va_end(arguments);
    result->success = false;
    result->error_length = (uint16_t)(length < 0 ? 0 : length > MAX_ERROR_MESSAGE ? MAX_ERROR_MESSAGE : length);
    printf("Command rejected: %s\n", result->error_message);
}

static void execute_command(const command_t *command, command_result_t *result)
{
    const value_t *fields = command->fields;
    int output_value = 0;

    if (command->field_count != COMMAND_FIELDS) {
        reject(result, "Command must contain exactly 10 fields");
    } else if (fields[9].kind != VALUE_INT || fields[9].integer != 2) {
        if (fields[9].kind == VALUE_INT) reject(result, "Unsupported command schema version %lld", (long long)fields[9].integer);
        else reject(result, "Unsupported command schema version");
    } else if (fields[1].kind != VALUE_STR || fields[1].length != sizeof OUTPUT_TAG_ADDRESS - 1
               || memcmp(fields[1].text, OUTPUT_TAG_ADDRESS, fields[1].length) != 0) {
        if (fields[1].kind == VALUE_STR) reject(result, "Unsupported command address: %.*s", (int)(fields[1].length > 128 ? 128 : fields[1].length), fields[1].text);
        else reject(result, "Unsupported command address");
    } else if (fields[4].kind != VALUE_UINT
               && (fields[4].kind != VALUE_INT || fields[4].integer <= (int64_t)(current_unix_milliseconds() / 1000u))) {
        reject(result, "Command expired");
    } else if (fields[7].kind == VALUE_BOOL && fields[7].boolean
               && !(fields[8].kind == VALUE_BOOL && fields[8].boolean)) {
        reject(result, "Command requires operator confirmation");
    } else if (!parse_output_bit(&fields[2], &output_value)) {
        reject(result, "%s accepts only 0 or 1", OUTPUT_TAG_ADDRESS);
    } else if (!write_digital_output(output_value)) {
        reject(result, "Unable to write %s", OUTPUT_TAG_ADDRESS);
    } else {
        result->success = true;
        result->applied_value = output_value;
        printf("Command applied: %s=%d\n", OUTPUT_TAG_ADDRESS, output_value);
    }
}

static void publish_command_result(const command_result_t *result)
{
    encode_command_result(&packet_writer, result);
    (void)mqtt_publish(configuration.results_topic, &packet_writer);
}

static void handle_command(const uint8_t *payload, size_t length)
{
    command_t command;
    if (!decode_command(payload, length, &command)) {
        fprintf(stderr, "Command packet dropped: Unsupported command packet\n");
        return;
    }
    const value_t *id = &command.fields[0];
    if (command.field_count == 0 || id->kind != VALUE_STR || id->length == 0 || id->length > MAX_COMMAND_ID) {
        fprintf(stderr, "Command packet dropped: Command without a valid Id\n");
        return;
    }

    const command_result_t *cached = find_cached_result(id->text, id->length);
    if (cached != NULL) {
        printf("Command redelivery %.*s: re-sending cached result\n", (int)id->length, id->text);
        publish_command_result(cached);
        return;
    }

    command_result_t *result = reserve_cached_result(id->text, id->length);
    execute_command(&command, result);   /* the result is cached before it is published */
    publish_command_result(result);
}


/* ========================================================================== */
/* STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP                     */
/*                                                                            */
/* CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop     */
/* instead of hammering the broker. Other failures reconnect with backoff     */
/* 1 s → 60 s plus jitter. The session is ready after the commands SUBACK     */
/* grants QoS 1. MQTTClient_receive() with a short timeout lets one thread    */
/* serve broker traffic, keep-alive and 20 Hz input sampling.                 */
/* ========================================================================== */

typedef enum { SESSION_READY, SESSION_RETRY, SESSION_STOP } session_outcome_t;

static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static session_outcome_t open_session(void)
{
    if (!ensure_ca_file()) return SESSION_RETRY;

    MQTTClient_SSLOptions tls = MQTTClient_SSLOptions_initializer;
    tls.trustStore = ca_file_path;          /* only the copied CA is trusted */
    tls.enableServerCertAuth = 1;           /* verify the certificate chain */
    tls.verify = 1;                         /* verify the host name */
    tls.sslVersion = MQTT_SSL_VERSION_TLS_1_2;
    tls.ssl_error_cb = print_tls_error;

    MQTTClient_connectOptions options = MQTTClient_connectOptions_initializer;
    options.MQTTVersion = MQTTVERSION_3_1_1;
    options.cleansession = 1;
    options.keepAliveInterval = KEEP_ALIVE_SECONDS;
    options.connectTimeout = CONNECT_TIMEOUT_SECONDS;
    options.username = configuration.username;
    options.password = configuration.password;   /* never logged */
    options.ssl = &tls;

    int rc = MQTTClient_connect(mqtt_client, &options);
    if (rc == 4 || rc == 5) {
        fprintf(stderr, "MQTT CONNECT rejected: return code %d\n", rc);
        fprintf(stderr, "Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection\n");
        return SESSION_STOP;
    }
    if (rc != MQTTCLIENT_SUCCESS) {
        fprintf(stderr, "Connect failed: %s (%d)\n", rc > 0 ? "CONNACK refused" : MQTTClient_strerror(rc), rc);
        return SESSION_RETRY;
    }
    printf("MQTTS connected as %s; subscribing to commands\n", client_id);

    char *topics[1] = { configuration.commands_topic };
    int granted_qos[1] = { MQTT_QOS };
    rc = MQTTClient_subscribeMany(mqtt_client, 1, topics, granted_qos);   /* waits for SUBACK */
    if (rc != MQTTCLIENT_SUCCESS) {
        fprintf(stderr, "Command subscription failed: %s\n", MQTTClient_strerror(rc));
        MQTTClient_disconnect(mqtt_client, 0);
        return SESSION_RETRY;
    }
    if (granted_qos[0] != MQTT_QOS) {
        fprintf(stderr, "Command subscription refused (does the API key have the 'Read commands' scope?)\n");
        MQTTClient_disconnect(mqtt_client, 0);
        return SESSION_STOP;
    }
    printf("Session ready: telemetry and commands enabled\n");
    return SESSION_READY;
}

static void wait_before_reconnect(double *delay_seconds)
{
    uint16_t random_value = 0;
    (void)RAND_bytes((unsigned char *)&random_value, sizeof random_value);
    double wait = *delay_seconds + (*delay_seconds / 2) * (random_value / 65535.0);
    printf("Reconnecting in %.1f s\n", wait);

    uint64_t until = monotonic_milliseconds() + (uint64_t)(wait * 1000);
    const struct timespec slice = { 0, 100 * 1000 * 1000 };
    while (!stop_requested && monotonic_milliseconds() < until) nanosleep(&slice, NULL);

    *delay_seconds = *delay_seconds * 2 > 60 ? 60 : *delay_seconds * 2;
}

/* Returns false when the connection was lost. */
static bool service_incoming(unsigned long timeout_ms)
{
    char *topic = NULL;
    int topic_length = 0;
    MQTTClient_message *message = NULL;

    int rc = MQTTClient_receive(mqtt_client, &topic, &topic_length, &message, timeout_ms);
    if (rc != MQTTCLIENT_SUCCESS && rc != MQTTCLIENT_TOPICNAME_TRUNCATED) return false;

    if (message != NULL) {
        if (topic != NULL && strcmp(topic, configuration.commands_topic) == 0)
            handle_command(message->payload, (size_t)message->payloadlen);
        MQTTClient_freeMessage(&message);
    }
    if (topic != NULL) MQTTClient_free(topic);
    return true;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGINT, request_stop);
    signal(SIGTERM, request_stop);

    load_configuration();
    create_client_id();
    initialize_digital_io();
    initialize_result_cache();
    initialize_ca_file();
    create_mqtt_client();
    initialize_token_bucket();

    double reconnect_delay = 1.0;
    int last_sent_value = -1;               /* -1: nothing sent in this session */
    bool pending = false;
    uint64_t next_heartbeat_ms = 0;

    while (!stop_requested) {
        if (!session_ready) {
            session_outcome_t outcome = open_session();
            if (outcome == SESSION_STOP) break;
            if (outcome == SESSION_RETRY) { wait_before_reconnect(&reconnect_delay); continue; }
            session_ready = true;
            reconnect_delay = 1.0;
            last_sent_value = -1;           /* re-send after every new session */
        }

        if (!service_incoming(50) || !session_ready) {      /* 20 Hz input sampling */
            fprintf(stderr, "MQTT disconnected\n");
            session_ready = false;
            if (MQTTClient_isConnected(mqtt_client)) MQTTClient_disconnect(mqtt_client, 0);
            wait_before_reconnect(&reconnect_delay);
            continue;
        }

        int value = read_digital_input();
        uint64_t now_ms = monotonic_milliseconds();
        if (value != last_sent_value || now_ms >= next_heartbeat_ms) pending = true;
        if (pending && take_telemetry_token(now_ms) && publish_digital_input(value)) {
            last_sent_value = value;
            pending = false;
            next_heartbeat_ms = now_ms + configuration.heartbeat_interval_ms;
        }
    }

    if (MQTTClient_isConnected(mqtt_client)) MQTTClient_disconnect(mqtt_client, 1000);
    MQTTClient_destroy(&mqtt_client);
    release_digital_io();
    remove_ca_file();
    return stop_requested ? 0 : 1;
}
