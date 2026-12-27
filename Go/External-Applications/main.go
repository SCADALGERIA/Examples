// SCADALGERIA Direct Firmware example — Raspberry Pi 5 / Go
//
// This single file demonstrates the complete device-side lifecycle of the
// current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
// packet v2):
//
//   1. Load the firmware configuration file (schema v4); it already contains the API key.
//   2. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the copied CA.
//   3. Authenticate with the CONNECT password (the API key from the file).
//   4. Subscribe to the exact commands topic at QoS 1.
//   5. Publish the digital input on change and as a heartbeat, within the copied
//      telemetry policy.
//   6. Receive a digital-output command, validate and deduplicate it, apply it,
//      and publish the command result.
//   7. Reconnect with exponential backoff and jitter.
//
// Hardware used by the snippet:
//
//   GPIO17 -> active-low digital input -> SCADALGERIA tag "di.input1"
//   GPIO27 -> digital output          <- SCADALGERIA tag "do.output1"
//
// This is a protocol + GPIO reference, not a complete deployment. The
// surrounding application owns service management, watchdogs, network
// provisioning, OTA, secure storage of the configuration file, and production
// diagnostics.

package main

// ============================================================================
// STEP 1 OF 9 — IMPORTS AND TARGET NOTES
//
//   eclipse/paho.mqtt.golang -> MQTT 3.1.1 over TLS
//   warthog618/go-gpiocdev   -> Linux GPIO character device (Raspberry Pi 5)
//
// TLS, JSON, and the CSPRNG come from the Go standard library. The two fixed
// MessagePack shapes this device sends, and the one it receives, are encoded
// and decoded by the small allocation-free helpers in STEP 6, so no
// MessagePack package is needed.
// ============================================================================

import (
	"context"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	mathrand "math/rand/v2"
	"net"
	"os"
	"os/signal"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	"unicode/utf8"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	"github.com/warthog618/go-gpiocdev"
)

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

const (
	configSchema        = "scadalgeria.direct-firmware.provisioning"
	configSchemaVersion = 4

	inputTagAddress  = "di.input1"
	outputTagAddress = "do.output1"
)

// copiedConfiguration mirrors only the fields of the copied JSON this device
// uses; anything else in the file is ignored.
type copiedConfiguration struct {
	Schema        string `json:"schema"`
	SchemaVersion int    `json:"schemaVersion"`
	MQTT          struct {
		Host             string `json:"host"`
		Port             int    `json:"port"`
		CACertificatePEM string `json:"caCertificatePem"`
		Username         string `json:"username"`
		Password         string `json:"password"`
		Topics           struct {
			Telemetry      string `json:"telemetry"`
			Commands       string `json:"commands"`
			CommandResults string `json:"commandResults"`
		} `json:"topics"`
	} `json:"mqtt"`
	TelemetryPolicy struct {
		SustainedBatchesPerSecond int `json:"sustainedBatchesPerSecond"`
		BurstCapacity             int `json:"burstCapacity"`
		MaxOrdinaryFramesPerBatch int `json:"maxOrdinaryFramesPerBatch"`
		HeartbeatTimeoutSeconds   int `json:"heartbeatTimeoutSeconds"`
	} `json:"telemetryPolicy"`
	Tags []struct {
		Address   string `json:"address"`
		DataType  string `json:"dataType"`
		Direction string `json:"direction"`
	} `json:"tags"`
}

// Configuration is the validated, ready-to-use form: resolved once at startup.
type Configuration struct {
	Host              string
	Port              int
	CACertificatePEM  string
	Username          string
	Password          string // the API key; never print or log it
	TelemetryTopic    string
	CommandsTopic     string
	ResultsTopic      string
	BatchesPerSecond  float64
	BurstCapacity     float64
	HeartbeatInterval time.Duration
}

func requireText(value, key string) (string, error) {
	if value == "" {
		return "", fmt.Errorf("copied configuration field '%s' is missing or empty; download the configuration again", key)
	}
	return value, nil
}

// SCADALGERIA API keys are 1 to 512 characters with no line breaks; the broker
// receives the value verbatim as the MQTT CONNECT password.
const passwordMaxCharacters = 512

func requirePassword(value string) error {
	if length := utf8.RuneCountInString(value); length == 0 || length > passwordMaxCharacters || strings.ContainsAny(value, "\r\n\x00") {
		return errors.New("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again")
	}
	return nil
}

// String and GoString keep the API key out of fmt output (%v, %+v, %#v, %s).
func (c Configuration) String() string {
	return fmt.Sprintf("Configuration{Host:%s Port:%d Username:%s Password:*** TelemetryTopic:%s CommandsTopic:%s ResultsTopic:%s}",
		c.Host, c.Port, c.Username, c.TelemetryTopic, c.CommandsTopic, c.ResultsTopic)
}

func (c Configuration) GoString() string { return c.String() }

func requirePositive(value int, key string) error {
	if value <= 0 {
		return fmt.Errorf("copied configuration field '%s' must be a positive integer", key)
	}
	return nil
}

func requireTag(document *copiedConfiguration, address, direction string) error {
	matches, valid := 0, false
	for _, tag := range document.Tags {
		if tag.Address == address {
			matches++
			valid = tag.DataType == "Boolean" && tag.Direction == direction
		}
	}
	if matches != 1 || !valid {
		return fmt.Errorf("configuration must contain exactly one Boolean/%s tag '%s'", direction, address)
	}
	return nil
}

func loadConfiguration() (Configuration, error) {
	path := os.Getenv("SCADALGERIA_CONFIG_FILE")
	if path == "" {
		path = "scadalgeria-firmware.json"
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return Configuration{}, fmt.Errorf("cannot read the copied configuration: %w", err)
	}

	var document copiedConfiguration
	if err := json.Unmarshal(raw, &document); err != nil {
		return Configuration{}, fmt.Errorf("copied configuration is not valid JSON for schema v4: %w", err)
	}
	if document.Schema != configSchema || document.SchemaVersion != configSchemaVersion {
		return Configuration{}, errors.New("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)")
	}

	broker, topics, policy := &document.MQTT, &document.MQTT.Topics, &document.TelemetryPolicy
	if err := requirePositive(broker.Port, "port"); err != nil {
		return Configuration{}, err
	}
	if broker.Port > 65535 || broker.Port == 1883 {
		return Configuration{}, errors.New("the copied port is not an MQTTS port")
	}
	if !strings.Contains(broker.CACertificatePEM, "-----BEGIN CERTIFICATE-----") {
		return Configuration{}, errors.New("copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again")
	}
	for _, check := range []struct{ value, key string }{
		{broker.Host, "host"}, {broker.Username, "username"},
		{topics.Telemetry, "telemetry"}, {topics.Commands, "commands"}, {topics.CommandResults, "commandResults"},
	} {
		if _, err := requireText(check.value, check.key); err != nil {
			return Configuration{}, err
		}
	}
	if err := requirePassword(broker.Password); err != nil {
		return Configuration{}, err
	}
	for _, check := range []struct {
		value int
		key   string
	}{
		{policy.SustainedBatchesPerSecond, "sustainedBatchesPerSecond"},
		{policy.BurstCapacity, "burstCapacity"},
		{policy.MaxOrdinaryFramesPerBatch, "maxOrdinaryFramesPerBatch"},
		{policy.HeartbeatTimeoutSeconds, "heartbeatTimeoutSeconds"},
	} {
		if err := requirePositive(check.value, check.key); err != nil {
			return Configuration{}, err
		}
	}
	if err := requireTag(&document, inputTagAddress, "Input"); err != nil {
		return Configuration{}, err
	}
	if err := requireTag(&document, outputTagAddress, "Output"); err != nil {
		return Configuration{}, err
	}

	return Configuration{
		Host:              broker.Host,
		Port:              broker.Port,
		CACertificatePEM:  broker.CACertificatePEM,
		Username:          broker.Username,
		Password:          broker.Password,
		TelemetryTopic:    topics.Telemetry,
		CommandsTopic:     topics.Commands,
		ResultsTopic:      topics.CommandResults,
		BatchesPerSecond:  float64(policy.SustainedBatchesPerSecond),
		BurstCapacity:     float64(policy.BurstCapacity),
		HeartbeatInterval: time.Duration(policy.HeartbeatTimeoutSeconds) * time.Second / 2,
	}, nil
}

// One cryptographically random ClientId per running process; reused on reconnect.
func createClientID() (string, error) {
	random := make([]byte, 8)
	if _, err := rand.Read(random); err != nil {
		return "", err
	}
	return "scada-" + hex.EncodeToString(random), nil
}

// Set once in run() before any goroutine starts; read-only afterwards.
var configuration Configuration

// ============================================================================
// STEP 3 OF 9 — LOCAL DIGITAL I/O
//
//   GPIO17 -> input with internal pull-up, switch to GND (active low)
//   GPIO27 -> output, drive only a logic input or a current-limited LED
//
// The example uses the Linux GPIO character-device API via go-gpiocdev.
// On Raspberry Pi 5 verify the chip with "gpioinfo" (SCADALGERIA_GPIO_CHIP).
// Never connect an industrial load directly to a Raspberry Pi GPIO.
// ============================================================================

const (
	inputGPIO  = 17
	outputGPIO = 27
)

var inputLine, outputLine *gpiocdev.Line

func initializeDigitalIO() error {
	chip := os.Getenv("SCADALGERIA_GPIO_CHIP")
	if chip == "" {
		chip = "/dev/gpiochip0"
	}
	var err error
	inputLine, err = gpiocdev.RequestLine(chip, inputGPIO,
		gpiocdev.AsInput, gpiocdev.WithPullUp, gpiocdev.WithConsumer("scadalgeria-example"))
	if err != nil {
		return fmt.Errorf("cannot request GPIO%d on %s: %w", inputGPIO, chip, err)
	}
	outputLine, err = gpiocdev.RequestLine(chip, outputGPIO,
		gpiocdev.AsOutput(0), gpiocdev.WithConsumer("scadalgeria-example"))
	if err != nil {
		_ = inputLine.Close()
		return fmt.Errorf("cannot request GPIO%d on %s: %w", outputGPIO, chip, err)
	}
	return nil
}

func closeDigitalIO() {
	_ = outputLine.Close()
	_ = inputLine.Close()
}

// readDigitalInput returns 1 when the active-low switch is asserted, otherwise 0.
func readDigitalInput() (int, error) {
	raw, err := inputLine.Value()
	if err != nil {
		return 0, err
	}
	if raw == 0 {
		return 1, nil
	}
	return 0, nil
}

func writeDigitalOutput(value int) error {
	return outputLine.SetValue(value)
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
// The command-result cache answers QoS-1 redelivery without actuating twice:
// a map from command Id to a slot of a fixed 64-entry ring gives O(1) lookup,
// insert and oldest-first eviction with bounded memory. It lives in RAM: fine
// for this idempotent set-state output. A non-idempotent actuator needs a
// durable command journal.
// ============================================================================

const maxCachedResults = 64

var (
	sequenceLock sync.Mutex
	lastSequence uint64
)

func currentUnixMilliseconds() uint64 {
	return uint64(time.Now().UnixMilli())
}

func nextSequence() uint64 {
	sequenceLock.Lock()
	defer sequenceLock.Unlock()
	lastSequence = max(lastSequence+1, currentUnixMilliseconds())
	return lastSequence
}

// commandResult is the semantic result; it is encoded with a NEW sequence
// every time it is published (first time or redelivery).
type commandResult struct {
	commandID    string
	success      bool
	errorMessage string // sent only when success == false
	data         string // sent only when success == true
}

type resultCache struct {
	index map[string]int // command Id -> ring slot
	ring  [maxCachedResults]commandResult
	next  int // slot that is overwritten (oldest) on the next insert
}

func newResultCache() *resultCache {
	return &resultCache{index: make(map[string]int, maxCachedResults)}
}

// lookup takes the Id as bytes; Go does not allocate for map[string(bytes)].
func (cache *resultCache) lookup(commandID []byte) (commandResult, bool) {
	slot, found := cache.index[string(commandID)]
	if !found {
		return commandResult{}, false
	}
	return cache.ring[slot], true
}

func (cache *resultCache) remember(result commandResult) {
	if oldest := cache.ring[cache.next].commandID; oldest != "" {
		delete(cache.index, oldest)
	}
	cache.ring[cache.next] = result
	cache.index[result.commandID] = cache.next
	cache.next = (cache.next + 1) % maxCachedResults
}

// ============================================================================
// STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
//
//   MQTT 3.1.1, CleanSession=true, keep-alive 60 s
//   TLS 1.2+ trusting only the copied CA (loaded from memory), hostname verified
//   username = mqtt.username, password = mqtt.password (the API key)
//
// There is no plaintext fallback and no "insecure" switch. Paho's own
// auto-reconnect is off: STEP 9 owns reconnects so that CONNACK 4/5 and a
// refused SUBACK can stop the program instead of looping.
// ============================================================================

const (
	connackBadUsernameOrPassword = 4
	connackNotAuthorized         = 5
)

var sessionReady atomic.Bool

func newTLSConfig() (*tls.Config, error) {
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM([]byte(configuration.CACertificatePEM)) {
		return nil, errors.New("the copied CA certificate cannot be parsed")
	}
	return &tls.Config{
		RootCAs:    roots,
		ServerName: configuration.Host, // hostname verification against mqtt.host
		MinVersion: tls.VersionTLS12,   // TLS 1.3 is negotiated when the broker offers it
	}, nil
}

func newMQTTOptions(clientID string, tlsConfig *tls.Config, connectionLost chan<- struct{}) *mqtt.ClientOptions {
	options := mqtt.NewClientOptions()
	options.AddBroker("ssl://" + net.JoinHostPort(configuration.Host, strconv.Itoa(configuration.Port)))
	options.SetTLSConfig(tlsConfig)
	options.SetClientID(clientID)
	options.SetUsername(configuration.Username)
	options.SetPassword(configuration.Password)
	options.SetProtocolVersion(4) // MQTT 3.1.1, no fallback
	options.SetCleanSession(true)
	options.SetKeepAlive(60 * time.Second)
	options.SetConnectTimeout(30 * time.Second)
	options.SetAutoReconnect(false)
	options.SetConnectRetry(false)
	options.SetResumeSubs(false)
	options.SetOrderMatters(true) // command handler runs on one goroutine, in order
	options.SetConnectionLostHandler(func(_ mqtt.Client, reason error) {
		sessionReady.Store(false)
		fmt.Println("MQTT disconnected:", reason)
		select {
		case connectionLost <- struct{}{}:
		default:
		}
	})
	return options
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
// Encoding appends into a reused []byte; decoding walks the received bytes
// in place (strings are sub-slices, nothing is copied). Both are O(size).
// ============================================================================

const (
	packetVersion  = 2
	maxPacketBytes = 1_048_576
	qualityGood    = 192
)

// ---- encoder: the only MessagePack types this device sends -----------------

func appendArrayHeader(buffer []byte, length int) []byte {
	if length < 16 {
		return append(buffer, 0x90|byte(length)) // fixarray
	}
	return append(buffer, 0xdc, byte(length>>8), byte(length)) // array16
}

func appendUint(buffer []byte, value uint64) []byte {
	switch {
	case value < 128:
		return append(buffer, byte(value)) // positive fixint
	case value <= math.MaxUint8:
		return append(buffer, 0xcc, byte(value))
	case value <= math.MaxUint16:
		return binary.BigEndian.AppendUint16(append(buffer, 0xcd), uint16(value))
	case value <= math.MaxUint32:
		return binary.BigEndian.AppendUint32(append(buffer, 0xce), uint32(value))
	default:
		return binary.BigEndian.AppendUint64(append(buffer, 0xcf), value)
	}
}

func appendString(buffer []byte, text string) []byte {
	length := len(text)
	switch {
	case length < 32:
		buffer = append(buffer, 0xa0|byte(length)) // fixstr
	case length <= math.MaxUint8:
		buffer = append(buffer, 0xd9, byte(length))
	case length <= math.MaxUint16:
		buffer = binary.BigEndian.AppendUint16(append(buffer, 0xda), uint16(length))
	default:
		buffer = binary.BigEndian.AppendUint32(append(buffer, 0xdb), uint32(length))
	}
	return append(buffer, text...)
}

func appendFloat64(buffer []byte, value float64) []byte {
	return binary.BigEndian.AppendUint64(append(buffer, 0xcb), math.Float64bits(value))
}

func appendNil(buffer []byte) []byte { return append(buffer, 0xc0) }

func appendBool(buffer []byte, value bool) []byte {
	if value {
		return append(buffer, 0xc3)
	}
	return append(buffer, 0xc2)
}

// appendPacketHeader writes [2, seq, tsMs, ... — the caller appends the Body.
func appendPacketHeader(buffer []byte) []byte {
	buffer = appendArrayHeader(buffer, 4)
	buffer = appendUint(buffer, packetVersion)
	buffer = appendUint(buffer, nextSequence())
	return appendUint(buffer, currentUnixMilliseconds())
}

// encodeTelemetry: [2, seq, ts, [[["di.input1", 0.0|1.0, nil, 0, 192]], nil, 1]]
func encodeTelemetry(buffer []byte, value int) []byte {
	buffer = appendPacketHeader(buffer[:0])
	buffer = appendArrayHeader(buffer, 3) // TagFrameBatch
	buffer = appendArrayHeader(buffer, 1) // Frames
	buffer = appendArrayHeader(buffer, 5) // TagFrame
	buffer = appendString(buffer, inputTagAddress)
	buffer = appendFloat64(buffer, float64(value)) // Boolean -> ValNum 0.0 / 1.0
	buffer = appendNil(buffer)                     // ValStr
	buffer = appendUint(buffer, 0)                 // TsUnixMs = 0 -> platform stamps it
	buffer = appendUint(buffer, qualityGood)
	buffer = appendNil(buffer)   // TraceId
	return appendUint(buffer, 1) // batch SchemaVersion
}

// encodeResult: [2, seq, ts, [CommandId, Success, ErrorMessage|nil, Data|nil, 1]]
func encodeResult(buffer []byte, result *commandResult) []byte {
	buffer = appendPacketHeader(buffer[:0])
	buffer = appendArrayHeader(buffer, 5)
	buffer = appendString(buffer, result.commandID)
	buffer = appendBool(buffer, result.success)
	if result.success {
		buffer = appendNil(buffer)
		buffer = appendString(buffer, result.data)
	} else {
		buffer = appendString(buffer, result.errorMessage)
		buffer = appendNil(buffer)
	}
	return appendUint(buffer, 1) // result SchemaVersion
}

// ---- decoder: a small in-place reader for the command packet ---------------

type valueKind uint8

const (
	kindNil valueKind = iota
	kindBool
	kindInt  // fits in int64
	kindUint // uint64 above math.MaxInt64
	kindFloat
	kindString
	kindOther // bin, ext (incl. the Timestamp ext -1), array, map: skipped
)

type msgpackValue struct {
	kind    valueKind
	boolean bool
	integer int64
	float   float64
	text    []byte // sub-slice of the received payload, valid during the handler
}

func (value *msgpackValue) asInteger() (int64, bool) {
	return value.integer, value.kind == kindInt
}

func (value *msgpackValue) describe() string {
	switch value.kind {
	case kindNil:
		return "nil"
	case kindBool:
		return strconv.FormatBool(value.boolean)
	case kindInt:
		return strconv.FormatInt(value.integer, 10)
	case kindFloat:
		return strconv.FormatFloat(value.float, 'g', -1, 64)
	case kindString:
		return string(value.text[:min(len(value.text), 128)])
	default:
		return "<unsupported type>"
	}
}

var errMalformed = errors.New("malformed MessagePack")

const maxNestingDepth = 8

type msgpackReader struct {
	data     []byte
	position int
}

func (reader *msgpackReader) take(count uint64) ([]byte, error) {
	if count > uint64(len(reader.data)-reader.position) {
		return nil, errMalformed
	}
	start := reader.position
	reader.position += int(count)
	return reader.data[start:reader.position], nil
}

func (reader *msgpackReader) readUintN(size uint64) (uint64, error) {
	raw, err := reader.take(size)
	if err != nil {
		return 0, err
	}
	var value uint64
	for _, b := range raw {
		value = value<<8 | uint64(b)
	}
	return value, nil
}

// readValue reads one value of any type. Scalars are stored in *value;
// containers, bin and ext values (the command Timestamp is ext type -1) are
// skipped and reported as kindOther.
func (reader *msgpackReader) readValue(value *msgpackValue, depth int) error {
	*value = msgpackValue{}
	head, err := reader.take(1)
	if err != nil {
		return err
	}
	code := head[0]
	switch {
	case code <= 0x7f: // positive fixint
		value.kind, value.integer = kindInt, int64(code)
		return nil
	case code >= 0xe0: // negative fixint
		value.kind, value.integer = kindInt, int64(int8(code))
		return nil
	case code >= 0xa0 && code <= 0xbf: // fixstr
		value.kind = kindString
		value.text, err = reader.take(uint64(code & 0x1f))
		return err
	case code >= 0x90 && code <= 0x9f: // fixarray
		return reader.skipItems(uint64(code&0x0f), value, depth)
	case code >= 0x80 && code <= 0x8f: // fixmap
		return reader.skipItems(2*uint64(code&0x0f), value, depth)
	}

	switch code {
	case 0xc0:
		value.kind = kindNil
	case 0xc2, 0xc3:
		value.kind, value.boolean = kindBool, code == 0xc3
	case 0xca:
		bits, err := reader.readUintN(4)
		value.kind, value.float = kindFloat, float64(math.Float32frombits(uint32(bits)))
		return err
	case 0xcb:
		bits, err := reader.readUintN(8)
		value.kind, value.float = kindFloat, math.Float64frombits(bits)
		return err
	case 0xcc, 0xcd, 0xce, 0xcf: // uint 8/16/32/64
		number, err := reader.readUintN(1 << (code - 0xcc))
		if number > math.MaxInt64 {
			value.kind = kindUint
		} else {
			value.kind, value.integer = kindInt, int64(number)
		}
		return err
	case 0xd0, 0xd1, 0xd2, 0xd3: // int 8/16/32/64 (sign-extend)
		size := uint64(1) << (code - 0xd0)
		number, err := reader.readUintN(size)
		shift := 64 - 8*size
		value.kind, value.integer = kindInt, int64(number<<shift)>>shift
		return err
	case 0xd9, 0xda, 0xdb: // str 8/16/32
		length, err := reader.readUintN(1 << (code - 0xd9))
		if err != nil {
			return err
		}
		value.kind = kindString
		value.text, err = reader.take(length)
		return err
	case 0xc4, 0xc5, 0xc6: // bin 8/16/32
		length, err := reader.readUintN(1 << (code - 0xc4))
		if err == nil {
			_, err = reader.take(length)
		}
		value.kind = kindOther
		return err
	case 0xd4, 0xd5, 0xd6, 0xd7, 0xd8: // fixext 1/2/4/8/16: type byte + data
		_, err := reader.take(1 + (uint64(1) << (code - 0xd4)))
		value.kind = kindOther
		return err
	case 0xc7, 0xc8, 0xc9: // ext 8/16/32: length + type byte + data
		length, err := reader.readUintN(1 << (code - 0xc7))
		if err == nil {
			_, err = reader.take(1 + length)
		}
		value.kind = kindOther
		return err
	case 0xdc, 0xdd: // array 16/32
		count, err := reader.readUintN(2 << (code - 0xdc))
		if err != nil {
			return err
		}
		return reader.skipItems(count, value, depth)
	case 0xde, 0xdf: // map 16/32
		count, err := reader.readUintN(2 << (code - 0xde))
		if err != nil {
			return err
		}
		return reader.skipItems(2*count, value, depth)
	default: // 0xc1 is never used
		return errMalformed
	}
	return nil
}

func (reader *msgpackReader) skipItems(count uint64, value *msgpackValue, depth int) error {
	if depth >= maxNestingDepth || count > uint64(len(reader.data)-reader.position) {
		return errMalformed // every item needs at least one byte
	}
	var item msgpackValue
	for ; count > 0; count-- {
		if err := reader.readValue(&item, depth+1); err != nil {
			return err
		}
	}
	value.kind = kindOther
	return nil
}

// readArrayHeader reads the next header and requires an array.
func (reader *msgpackReader) readArrayHeader() (int, bool) {
	head, err := reader.take(1)
	if err != nil {
		return 0, false
	}
	switch code := head[0]; {
	case code >= 0x90 && code <= 0x9f:
		return int(code & 0x0f), true
	case code == 0xdc || code == 0xdd:
		count, err := reader.readUintN(2 << (code - 0xdc))
		if err != nil || count > uint64(len(reader.data)-reader.position) {
			return 0, false
		}
		return int(count), true
	}
	return 0, false
}

const commandFieldCount = 10

// commandFields holds the first 10 Body fields; fieldCount is the real length.
type commandFields struct {
	fieldCount int
	field      [commandFieldCount]msgpackValue
}

var errUnsupportedPacket = errors.New("unsupported command packet")

// decodeCommand validates the packet envelope and reads the Command Body in
// place. The platform's Sequence/Timestamp are validated, then ignored.
func decodeCommand(payload []byte, command *commandFields) error {
	if len(payload) == 0 || len(payload) > maxPacketBytes {
		return errors.New("command packet is empty or too large")
	}
	reader := msgpackReader{data: payload}
	length, isArray := reader.readArrayHeader()
	if !isArray || length != 4 {
		return errUnsupportedPacket
	}
	var header msgpackValue
	for index := 0; index < 3; index++ { // Version, Sequence, Timestamp
		if err := reader.readValue(&header, 0); err != nil {
			return err
		}
		number, isInteger := header.asInteger()
		if !isInteger || number <= 0 || (index == 0 && number != packetVersion) {
			return errUnsupportedPacket
		}
	}
	command.fieldCount, isArray = reader.readArrayHeader()
	if !isArray {
		return errUnsupportedPacket
	}
	var extra msgpackValue
	for index := 0; index < command.fieldCount; index++ {
		target := &extra
		if index < commandFieldCount {
			target = &command.field[index]
		}
		if err := reader.readValue(target, 1); err != nil {
			return err
		}
	}
	if reader.position != len(payload) {
		return errMalformed // trailing bytes
	}
	return nil
}

// publishPacket hands Paho an owned copy: Paho keeps the payload slice until
// the PUBACK arrives, so the reused encode buffer must not be passed directly.
// This exact-size copy is the only allocation of an outgoing message here.
func publishPacket(client mqtt.Client, topic string, encoded []byte) error {
	token := client.Publish(topic, 1, false, append([]byte(nil), encoded...))
	select {
	case <-token.Done(): // completes immediately only on a local failure
		return token.Error()
	default:
		return nil
	}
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

type tokenBucket struct {
	tokens, capacity, refillPerSecond float64
	updated                           time.Time
}

// A quarter token stays in reserve: network delay can bring two batches closer
// together than they were sent, and the platform discards what exceeds the limit.
func newTokenBucket() tokenBucket {
	capacity := max(1, configuration.BurstCapacity-0.25)
	return tokenBucket{
		tokens:          capacity,
		capacity:        capacity,
		refillPerSecond: configuration.BatchesPerSecond,
		updated:         time.Now(),
	}
}

func (bucket *tokenBucket) take(now time.Time) bool {
	bucket.tokens = min(bucket.capacity, bucket.tokens+now.Sub(bucket.updated).Seconds()*bucket.refillPerSecond)
	bucket.updated = now
	if bucket.tokens >= 1 {
		bucket.tokens--
		return true
	}
	return false
}

// Only the main goroutine encodes telemetry, so this buffer needs no lock.
var telemetryBuffer = make([]byte, 0, 64)

func publishDigitalInput(client mqtt.Client, value int) error {
	telemetryBuffer = encodeTelemetry(telemetryBuffer, value)
	if err := publishPacket(client, configuration.TelemetryTopic, telemetryBuffer); err != nil {
		return err
	}
	fmt.Printf("Telemetry sent: %s=%d\n", inputTagAddress, value)
	return nil
}

// runTelemetry samples the input at 20 Hz until the session ends.
func runTelemetry(ctx context.Context, client mqtt.Client, bucket *tokenBucket, connectionLost <-chan struct{}) {
	ticker := time.NewTicker(50 * time.Millisecond)
	defer ticker.Stop()

	lastSentValue := -1 // re-send after every new session
	pending := false
	var nextHeartbeat time.Time

	for sessionReady.Load() {
		select {
		case <-ctx.Done():
			return
		case <-connectionLost:
			return
		case <-ticker.C:
		}

		value, err := readDigitalInput()
		if err != nil {
			fmt.Println("Digital input read failed:", err)
			continue
		}
		now := time.Now()
		if value != lastSentValue || !now.Before(nextHeartbeat) {
			pending = true
		}
		if pending && bucket.take(now) {
			if err := publishDigitalInput(client, value); err != nil {
				fmt.Println("Telemetry publish failed locally:", err)
				continue
			}
			lastSentValue, pending = value, false
			nextHeartbeat = now.Add(configuration.HeartbeatInterval)
		}
	}
}

// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent, no actuation) →
// validate (schema, address, expiry, confirmation, value) → actuate →
// cache → publish result.
// ============================================================================

const maxErrorMessageBytes = 256

var appliedValueData = [2]string{`{"appliedValue":0}`, `{"appliedValue":1}`}

var (
	commandLock   sync.Mutex // guards the cache and the result buffer
	cachedResults = newResultCache()
	resultBuffer  = make([]byte, 0, 512)
)

// boundedErrorText keeps at most 256 bytes without splitting a UTF-8 rune.
func boundedErrorText(text string) string {
	if len(text) <= maxErrorMessageBytes {
		return text
	}
	cut := maxErrorMessageBytes
	for cut > 0 && !utf8.RuneStart(text[cut]) {
		cut--
	}
	return text[:cut]
}

func parseOutputBit(value *msgpackValue) (int, error) {
	switch {
	case value.kind == kindBool && value.boolean:
		return 1, nil
	case value.kind == kindBool:
		return 0, nil
	case value.kind == kindInt && (value.integer == 0 || value.integer == 1):
		return int(value.integer), nil
	case value.kind == kindFloat && (value.float == 0 || value.float == 1):
		return int(value.float), nil
	}
	return 0, errors.New(outputTagAddress + " accepts only 0 or 1")
}

// executeCommand validates, then actuates. It never actuates on failure.
func executeCommand(command *commandFields) (int, error) {
	if command.fieldCount != commandFieldCount {
		return 0, errors.New("Command must contain exactly 10 fields")
	}
	address, value, expiry := &command.field[1], &command.field[2], &command.field[4]
	requiresConfirmation, confirmed, schema := &command.field[7], &command.field[8], &command.field[9]

	if version, ok := schema.asInteger(); !ok || version != 2 {
		return 0, fmt.Errorf("Unsupported command schema version %s", schema.describe())
	}
	if address.kind != kindString || string(address.text) != outputTagAddress {
		return 0, fmt.Errorf("Unsupported command address: %s", address.describe())
	}
	if expirySeconds, ok := expiry.asInteger(); !ok || expirySeconds <= time.Now().Unix() {
		return 0, errors.New("Command expired")
	}
	if requiresConfirmation.kind == kindBool && requiresConfirmation.boolean &&
		!(confirmed.kind == kindBool && confirmed.boolean) {
		return 0, errors.New("Command requires operator confirmation")
	}
	outputValue, err := parseOutputBit(value)
	if err != nil {
		return 0, err
	}
	if err := writeDigitalOutput(outputValue); err != nil {
		return 0, fmt.Errorf("Output write failed: %w", err)
	}
	fmt.Printf("Command applied: %s=%d\n", outputTagAddress, outputValue)
	return outputValue, nil
}

func publishResult(client mqtt.Client, result *commandResult) {
	resultBuffer = encodeResult(resultBuffer, result)
	if err := publishPacket(client, configuration.ResultsTopic, resultBuffer); err != nil {
		fmt.Println("Command result publish failed locally:", err)
	}
}

func handleCommandMessage(client mqtt.Client, message mqtt.Message) {
	if message.Topic() != configuration.CommandsTopic {
		return
	}
	commandLock.Lock()
	defer commandLock.Unlock()

	var command commandFields
	if err := decodeCommand(message.Payload(), &command); err != nil {
		fmt.Println("Command packet dropped:", err)
		return
	}
	id := &command.field[0]
	if command.fieldCount == 0 || id.kind != kindString || len(id.text) == 0 || len(id.text) > 128 {
		fmt.Println("Command packet dropped: command without a valid Id")
		return
	}

	if cached, found := cachedResults.lookup(id.text); found {
		fmt.Printf("Command redelivery %s: re-sending cached result\n", cached.commandID)
		publishResult(client, &cached)
		return
	}

	result := commandResult{commandID: string(id.text)}
	if outputValue, err := executeCommand(&command); err != nil {
		result.errorMessage = boundedErrorText(err.Error())
		fmt.Println("Command rejected:", result.errorMessage)
	} else {
		result.success, result.data = true, appliedValueData[outputValue]
	}

	cachedResults.remember(result)
	publishResult(client, &result)
}

// ============================================================================
// STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
//
// CONNACK 4 (bad credentials) and 5 (not authorized) are permanent: stop
// instead of hammering the broker. Other failures reconnect with exponential
// backoff (1 s -> 60 s) plus jitter. The session is ready after the commands
// SUBACK grants QoS 1; a refused subscription (0x80) is also permanent.
// ============================================================================

var errPermanent = errors.New("permanent failure")

func openSession(client mqtt.Client, clientID string) error {
	connectToken := client.Connect()
	if !connectToken.WaitTimeout(45 * time.Second) {
		return errors.New("MQTT CONNECT timed out")
	}
	if err := connectToken.Error(); err != nil {
		switch connectToken.(*mqtt.ConnectToken).ReturnCode() {
		case connackBadUsernameOrPassword, connackNotAuthorized:
			return fmt.Errorf("%w: MQTT CONNECT rejected (%v); check the API key in the configuration file (download it again if it was replaced), its scopes and its connection", errPermanent, err)
		}
		return err
	}
	fmt.Printf("MQTTS connected as %s; subscribing to commands\n", clientID)

	subscribeToken := client.Subscribe(configuration.CommandsTopic, 1, handleCommandMessage)
	if !subscribeToken.WaitTimeout(30*time.Second) || subscribeToken.Error() != nil {
		client.Disconnect(250)
		return fmt.Errorf("command subscription failed: %v", subscribeToken.Error())
	}
	granted, present := subscribeToken.(*mqtt.SubscribeToken).Result()[configuration.CommandsTopic]
	if !present || granted != 1 {
		client.Disconnect(250)
		return fmt.Errorf("%w: command subscription refused (granted 0x%02x; does the API key have the 'Read commands' scope?)", errPermanent, granted)
	}
	sessionReady.Store(true)
	fmt.Println("Session ready: telemetry and commands enabled")
	return nil
}

func run() error {
	var err error
	if configuration, err = loadConfiguration(); err != nil {
		return err
	}
	clientID, err := createClientID()
	if err != nil {
		return err
	}
	tlsConfig, err := newTLSConfig()
	if err != nil {
		return err
	}
	if err := initializeDigitalIO(); err != nil {
		return err
	}
	defer closeDigitalIO()

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	connectionLost := make(chan struct{}, 1)
	client := mqtt.NewClient(newMQTTOptions(clientID, tlsConfig, connectionLost))
	bucket := newTokenBucket()
	delay := time.Second

	for ctx.Err() == nil {
		select { // forget a signal from a previous session
		case <-connectionLost:
		default:
		}

		err := openSession(client, clientID)
		if errors.Is(err, errPermanent) {
			return err
		}
		if err != nil {
			fmt.Println("Connect failed:", err)
		} else {
			delay = time.Second
			runTelemetry(ctx, client, &bucket, connectionLost)
			if ctx.Err() != nil {
				break
			}
		}

		// A lost session waits like a failed attempt, so that many devices do not
		// reconnect at the same moment. A stop signal ends the wait at once.
		wait := delay + time.Duration(mathrand.Int64N(int64(delay/2)+1))
		fmt.Printf("Retrying in %.0f s\n", wait.Seconds())
		select {
		case <-ctx.Done():
		case <-time.After(wait):
		}
		delay = min(delay*2, 60*time.Second)
	}

	sessionReady.Store(false)
	if client.IsConnected() {
		client.Disconnect(250)
	}
	fmt.Println("Stopped")
	return nil
}

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, "Fatal:", err)
		os.Exit(1)
	}
}
