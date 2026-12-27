// SCADALGERIA Direct Firmware example — Raspberry Pi 5 / C# (.NET 10)
//
// This single source file demonstrates the complete device-side lifecycle of
// the current SCADALGERIA Direct Firmware protocol (MQTTS 3.1.1 + MessagePack
// packet v2):
//
//   1. Load the firmware configuration file (schema v4); it already contains the API key.
//   2. Open MQTT 3.1.1 over TLS with CleanSession=true, verified with the
//      copied CA (loaded from memory) and the broker host name.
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
// This is a protocol + GPIO reference, not a complete deployment. The
// surrounding application owns service management, watchdogs, network
// provisioning, OTA, secure storage of the configuration file, and production
// diagnostics.


// ============================================================================
// STEP 1 OF 9 — IMPORTS AND TARGET NOTES
//
//   MQTTnet            -> MQTT 3.1.1 over TLS
//   MessagePack        -> MessagePackWriter / MessagePackReader (no reflection-based mapping)
//   System.Device.Gpio -> Raspberry Pi 5 GPIO (libgpiod driver)
//
// TLS, X.509, JSON, and the CSPRNG come from the .NET base library. The project
// is a plain "dotnet new console" project (implicit usings enabled).
// ============================================================================

using System.Buffers;
using System.Device.Gpio;
using System.Diagnostics;
using System.Net.Security;
using System.Runtime.InteropServices;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text.Json;
using MessagePack;
using MQTTnet;
using MQTTnet.Formatter;
using MQTTnet.Protocol;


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

const string ConfigSchema = "scadalgeria.direct-firmware.provisioning";
const int ConfigSchemaVersion = 4;

const string InputTagAddress = "di.input1";
const string OutputTagAddress = "do.output1";

static string RequireText(JsonElement parent, string key)
{
    if (parent.ValueKind != JsonValueKind.Object ||
        !parent.TryGetProperty(key, out var value) ||
        value.ValueKind != JsonValueKind.String ||
        string.IsNullOrEmpty(value.GetString()))
        throw new InvalidOperationException($"Copied configuration field '{key}' is missing or empty; download the configuration again");
    return value.GetString()!;
}

static int RequirePositiveInt(JsonElement parent, string key)
{
    if (parent.ValueKind != JsonValueKind.Object ||
        !parent.TryGetProperty(key, out var value) ||
        value.ValueKind != JsonValueKind.Number ||
        !value.TryGetInt32(out var number) ||
        number <= 0)
        throw new InvalidOperationException($"Copied configuration field '{key}' must be a positive integer");
    return number;
}

static JsonElement Child(JsonElement parent, string key) =>
    parent.ValueKind == JsonValueKind.Object && parent.TryGetProperty(key, out var value) ? value : default;

static bool HasText(JsonElement parent, string key, string expected) =>
    Child(parent, key) is { ValueKind: JsonValueKind.String } value && value.ValueEquals(expected);

static void RequireTag(JsonElement tags, string address, string direction)
{
    var matches = 0;
    JsonElement match = default;
    foreach (var tag in tags.EnumerateArray())
    {
        if (HasText(tag, "address", address))
        {
            matches++;
            match = tag;
        }
    }

    if (matches != 1 || !HasText(match, "dataType", "Boolean") || !HasText(match, "direction", direction))
        throw new InvalidOperationException($"Configuration must contain exactly one Boolean/{direction} tag '{address}'");
}

// SCADALGERIA API keys are 1 to 512 characters with no line breaks; the broker
// receives the value verbatim as the MQTT CONNECT password.
static string RequirePassword(JsonElement broker)
{
    const int passwordMaxCharacters = 512;
    if (Child(broker, "password") is not { ValueKind: JsonValueKind.String } value ||
        value.GetString() is not { Length: > 0 and <= passwordMaxCharacters } password ||
        password.AsSpan().IndexOfAny('\r', '\n', '\0') >= 0)
        throw new InvalidOperationException("Copied configuration field 'password' must be 1 to 512 characters with no line breaks; download the configuration again");
    return password;
}

static ScadalgeriaConfiguration LoadConfiguration(string path)
{
    using var document = JsonDocument.Parse(File.ReadAllText(path));
    var root = document.RootElement;

    if (!HasText(root, "schema", ConfigSchema) ||
        Child(root, "schemaVersion") is not { ValueKind: JsonValueKind.Number } version ||
        !version.TryGetInt32(out var schemaVersion) || schemaVersion != ConfigSchemaVersion)
        throw new InvalidOperationException("Unsupported configuration file: download it again in SCADALGERIA (Connections → your connection → Copy firmware configuration → Download JSON)");

    var broker = Child(root, "mqtt");
    var topics = Child(broker, "topics");
    var policy = Child(root, "telemetryPolicy");
    var tags = Child(root, "tags");
    if (tags.ValueKind != JsonValueKind.Array)
        throw new InvalidOperationException("Copied configuration field 'tags' must be an array");

    var port = RequirePositiveInt(broker, "port");
    if (port > 65535 || port == 1883)
        throw new InvalidOperationException("The copied port is not an MQTTS port");
    var caPem = RequireText(broker, "caCertificatePem");
    if (!caPem.Contains("-----BEGIN CERTIFICATE-----", StringComparison.Ordinal))
        throw new InvalidOperationException("Copied configuration field 'caCertificatePem' does not contain a PEM certificate; download the configuration again");

    RequireTag(tags, InputTagAddress, "Input");
    RequireTag(tags, OutputTagAddress, "Output");
    RequirePositiveInt(policy, "maxOrdinaryFramesPerBatch"); // this example sends 1 frame per batch

    return new ScadalgeriaConfiguration(
        Host: RequireText(broker, "host"),
        Port: port,
        CaCertificatePem: caPem,
        Username: RequireText(broker, "username"),
        Password: RequirePassword(broker),
        TelemetryTopic: RequireText(topics, "telemetry"),
        CommandsTopic: RequireText(topics, "commands"),
        ResultsTopic: RequireText(topics, "commandResults"),
        BatchesPerSecond: RequirePositiveInt(policy, "sustainedBatchesPerSecond"),
        BurstCapacity: RequirePositiveInt(policy, "burstCapacity"),
        HeartbeatSeconds: RequirePositiveInt(policy, "heartbeatTimeoutSeconds"));
}

var configurationPath = Environment.GetEnvironmentVariable("SCADALGERIA_CONFIG_FILE") is { Length: > 0 } customPath
    ? customPath
    : "scadalgeria-firmware.json";

var config = LoadConfiguration(configurationPath);

// One cryptographically random ClientId per running process; reused on reconnect.
var clientId = "scada-" + RandomNumberGenerator.GetHexString(16, lowercase: true);

var heartbeatInterval = TimeSpan.FromSeconds(config.HeartbeatSeconds / 2.0);


// ============================================================================
// STEP 3 OF 9 — LOCAL DIGITAL I/O
//
//   BCM17 -> input with internal pull-up, switch to GND (active low)
//   BCM27 -> output, drive only a logic input or a current-limited LED
//
// Never drive an industrial load directly from a Raspberry Pi GPIO. Use the
// correct isolation/driver hardware for the actual field device.
// ============================================================================

const int InputGpio = 17;
const int OutputGpio = 27;

using var gpio = new GpioController();
gpio.OpenPin(InputGpio, PinMode.InputPullUp);
gpio.OpenPin(OutputGpio, PinMode.Output);
gpio.Write(OutputGpio, PinValue.Low);

// Returns 1 when the active-low switch is asserted, otherwise 0.
int ReadDigitalInput() => gpio.Read(InputGpio) == PinValue.Low ? 1 : 0;

void WriteDigitalOutput(int value) => gpio.Write(OutputGpio, value == 1 ? PinValue.High : PinValue.Low);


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
// a Dictionary for O(1) lookup plus a fixed 64-slot ring that names the
// oldest entry for O(1) eviction. It lives in RAM: fine for this idempotent
// set-state output. A non-idempotent actuator needs a durable command journal.
// ============================================================================

const int MaxCachedResults = 64;

ulong lastSequence = 0;
var cachedResults = new Dictionary<string, CommandResult>(MaxCachedResults, StringComparer.Ordinal);
var cacheRing = new string?[MaxCachedResults];
var cacheRingNext = 0;

static ulong CurrentUnixMilliseconds() => (ulong)DateTimeOffset.UtcNow.ToUnixTimeMilliseconds();

// Called only while holding publishGate (STEP 6), so packets leave in sequence order.
ulong NextSequence()
{
    lastSequence = Math.Max(lastSequence + 1, CurrentUnixMilliseconds());
    return lastSequence;
}

CommandResult? FindCachedResult(string commandId)
{
    lock (cachedResults)
        return cachedResults.GetValueOrDefault(commandId);
}

void RememberResult(CommandResult result)
{
    lock (cachedResults)
    {
        if (cacheRing[cacheRingNext] is { } oldest)
            cachedResults.Remove(oldest);
        cacheRing[cacheRingNext] = result.CommandId;
        cachedResults[result.CommandId] = result;
        cacheRingNext = (cacheRingNext + 1) % MaxCachedResults;
    }
}


// ============================================================================
// STEP 5 OF 9 — TLS + MQTT 3.1.1 SESSION SETTINGS
//
//   MQTT 3.1.1, CleanSession=true, keep-alive 60 s
//   TLS 1.2+ trusting ONLY the copied CA (loaded from memory), host name verified
//   username = mqtt.username, password = mqtt.password (the API key)
//
// SslStream checks the certificate host name against TargetHost and reports a
// mismatch in SslPolicyErrors. The chain is then rebuilt against the copied CA
// alone (CustomRootTrust), so the operating-system trust store is not used.
// There is no plaintext fallback and no "insecure" switch.
// ============================================================================

var caCertificates = new X509Certificate2Collection(); // the copied PEM can hold several CA certificates: trust all of them
caCertificates.ImportFromPem(config.CaCertificatePem);
if (caCertificates.Count == 0)
    throw new InvalidOperationException("The copied CA certificate cannot be parsed");

bool ValidateBrokerCertificate(MqttClientCertificateValidationEventArgs args)
{
    const SslPolicyErrors HostErrors =
        SslPolicyErrors.RemoteCertificateNotAvailable | SslPolicyErrors.RemoteCertificateNameMismatch;
    if ((args.SslPolicyErrors & HostErrors) != 0 || args.Certificate is null)
        return false;

    using var chain = new X509Chain();
    chain.ChainPolicy.TrustMode = X509ChainTrustMode.CustomRootTrust;
    chain.ChainPolicy.CustomTrustStore.AddRange(caCertificates);
    chain.ChainPolicy.RevocationMode = X509RevocationMode.NoCheck;
    if (args.Chain is not null)
        foreach (var element in args.Chain.ChainElements)
            chain.ChainPolicy.ExtraStore.Add(element.Certificate); // server-sent intermediates (untrusted)

    using var serverCertificate = X509CertificateLoader.LoadCertificate(args.Certificate.GetRawCertData());
    return chain.Build(serverCertificate);
}

var mqttClient = new MqttClientFactory().CreateMqttClient();

var mqttOptions = new MqttClientOptionsBuilder()
    .WithTcpServer(config.Host, config.Port)
    .WithTlsOptions(tls => tls
        .UseTls()
        .WithTargetHost(config.Host)
        .WithSslProtocols(SslProtocols.Tls12 | SslProtocols.Tls13)
        .WithCertificateValidationHandler(ValidateBrokerCertificate))
    .WithProtocolVersion(MqttProtocolVersion.V311)
    .WithClientId(clientId)
    .WithCredentials(config.Username, config.Password)
    .WithCleanSession(true)
    .WithKeepAlivePeriod(TimeSpan.FromSeconds(60))
    .WithTimeout(TimeSpan.FromSeconds(15))
    .Build();

var commandSubscription = new MqttClientSubscribeOptionsBuilder()
    .WithTopicFilter(config.CommandsTopic, MqttQualityOfServiceLevel.AtLeastOnce)
    .Build();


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
// Body is a nested native MessagePack value, never a byte string. Packets are
// written by a MessagePackWriter into ONE reused ArrayBufferWriter and sent
// through two reused MqttApplicationMessage objects (one per topic, resolved
// once). publishGate serializes sequence + encode + publish, and the buffer is
// reused only after PublishAsync has returned (PUBACK received).
// Commands are read with a MessagePackReader directly over the received
// payload sequence: no object mapping, no reflection, unknown fields are skipped.
// ============================================================================

const int PacketVersion = 2;
const int MaxPacketBytes = 1_048_576;
const int QualityGood = 192;
const string AppliedZero = "{\"appliedValue\":0}";
const string AppliedOne = "{\"appliedValue\":1}";

var encodeBuffer = new ArrayBufferWriter<byte>(256);
var publishGate = new SemaphoreSlim(1, 1);

var telemetryMessage = new MqttApplicationMessage
{
    Topic = config.TelemetryTopic,
    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
    Retain = false,
};
var resultMessage = new MqttApplicationMessage
{
    Topic = config.ResultsTopic,
    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
    Retain = false,
};

void WritePacketHeader(ref MessagePackWriter writer)
{
    writer.WriteArrayHeader(4);
    writer.Write(PacketVersion);
    writer.Write(NextSequence());
    writer.Write(CurrentUnixMilliseconds());
}

void EncodeTelemetry(int inputValue)
{
    encodeBuffer.ResetWrittenCount();
    var writer = new MessagePackWriter(encodeBuffer);
    WritePacketHeader(ref writer);
    writer.WriteArrayHeader(3);                 // TagFrameBatch
    writer.WriteArrayHeader(1);                 //   Frames
    writer.WriteArrayHeader(5);                 //     TagFrame
    writer.WriteString("di.input1"u8);          //       Address (pre-encoded UTF-8)
    writer.Write((double)inputValue);           //       ValNum: always float64 (0xcb)
    writer.WriteNil();                          //       ValStr
    writer.Write(0);                            //       TsUnixMs = 0 -> platform stamps
    writer.Write(QualityGood);                  //       Quality
    writer.WriteNil();                          //   TraceId
    writer.Write(1);                            //   SchemaVersion
    writer.Flush();
}

void EncodeResult(CommandResult result)
{
    encodeBuffer.ResetWrittenCount();
    var writer = new MessagePackWriter(encodeBuffer);
    WritePacketHeader(ref writer);
    writer.WriteArrayHeader(5);                 // CommandResult
    writer.Write(result.CommandId);
    writer.Write(result.Success);
    writer.Write(result.ErrorMessage);          // null -> nil
    writer.Write(result.Data);                  // null -> nil
    writer.Write(1);                            // SchemaVersion
    writer.Flush();
}

async Task PublishTelemetryAsync(int inputValue, CancellationToken cancellationToken)
{
    await publishGate.WaitAsync(cancellationToken);
    try
    {
        EncodeTelemetry(inputValue);
        telemetryMessage.Payload = new ReadOnlySequence<byte>(encodeBuffer.WrittenMemory);
        await mqttClient.PublishAsync(telemetryMessage, cancellationToken);
    }
    finally
    {
        publishGate.Release();
    }
}

async Task PublishResultAsync(CommandResult result)
{
    await publishGate.WaitAsync();
    try
    {
        EncodeResult(result);
        resultMessage.Payload = new ReadOnlySequence<byte>(encodeBuffer.WrittenMemory);
        await mqttClient.PublishAsync(resultMessage);
    }
    finally
    {
        publishGate.Release();
    }
}

// Reads any MessagePack integer; uint64 values above long.MaxValue saturate.
static long ReadInteger(ref MessagePackReader reader)
{
    if (reader.NextCode == MessagePackCode.UInt64)
    {
        var unsigned = reader.ReadUInt64();
        return unsigned > long.MaxValue ? long.MaxValue : (long)unsigned;
    }
    return reader.ReadInt64();
}

// Command Value -> 0 / 1, or -1 when it is not true/false or numeric 0/1.
static int ReadOutputBit(ref MessagePackReader reader)
{
    switch (reader.NextMessagePackType)
    {
        case MessagePackType.Boolean:
            return reader.ReadBoolean() ? 1 : 0;
        case MessagePackType.Integer:
            var integer = ReadInteger(ref reader);
            return integer is 0 or 1 ? (int)integer : -1;
        case MessagePackType.Float:
            var number = reader.ReadDouble();
            return number == 0 ? 0 : number == 1 ? 1 : -1;
        default:
            reader.Skip(); // string, nil, ...: not a valid output value
            return -1;
    }
}

static DecodedCommand DecodeCommand(ReadOnlySequence<byte> payload)
{
    if (payload.IsEmpty || payload.Length > MaxPacketBytes)
        throw new InvalidDataException("Command packet is empty or too large");

    var reader = new MessagePackReader(payload);
    if (reader.NextMessagePackType != MessagePackType.Array || reader.ReadArrayHeader() != 4 ||
        reader.NextMessagePackType != MessagePackType.Integer || ReadInteger(ref reader) != PacketVersion ||
        reader.NextMessagePackType != MessagePackType.Integer || ReadInteger(ref reader) <= 0 ||
        reader.NextMessagePackType != MessagePackType.Integer || ReadInteger(ref reader) <= 0 ||
        reader.NextMessagePackType != MessagePackType.Array)
        throw new InvalidDataException("Unsupported command packet");

    var command = new DecodedCommand { FieldCount = reader.ReadArrayHeader(), OutputBit = -1 };
    for (var field = 0; field < command.FieldCount; field++)
    {
        var type = reader.NextMessagePackType;
        switch (field)
        {
            case 0 when type == MessagePackType.String: command.Id = reader.ReadString(); break;
            case 1 when type == MessagePackType.String: command.TagAddress = reader.ReadString(); break;
            case 2: command.OutputBit = ReadOutputBit(ref reader); break;
            case 4 when type == MessagePackType.Integer: command.Expiry = ReadInteger(ref reader); break;
            case 7 when type == MessagePackType.Boolean: command.RequiresConfirmation = reader.ReadBoolean(); break;
            case 8 when type == MessagePackType.Boolean: command.Confirmed = reader.ReadBoolean(); break;
            case 9 when type == MessagePackType.Integer: command.SchemaVersion = ReadInteger(ref reader); break;
            // Timestamp (ext -1), LeasedUntil, TraceId and unexpected types are skipped.
            default: reader.Skip(); break;
        }
    }

    if (!reader.End)
        throw new InvalidDataException("Unexpected bytes after the command packet");
    return command;
}


// ============================================================================
// STEP 7 OF 9 — TELEMETRY: ON CHANGE + HEARTBEAT + TOKEN BUCKET
//
// di.input1 is sent when it changes and re-sent every heartbeatTimeoutSeconds/2
// so the connection stays online. The token bucket enforces the copied
// sustainedBatchesPerSecond / burstCapacity. When no token is available only
// a "pending" flag is kept: the latest value wins, nothing queues.
// TsUnixMs = 0 asks the platform to stamp the capture time.
// Only the main loop (STEP 9) touches this state.
// ============================================================================

// A quarter token stays in reserve: network delay can bring two batches closer
// together than they were sent, and the platform discards what exceeds the limit.
var bucketCapacity = Math.Max(1.0, config.BurstCapacity - 0.25);
var bucketTokens = bucketCapacity;
var bucketUpdated = Stopwatch.GetTimestamp();

bool TakeTelemetryToken()
{
    var now = Stopwatch.GetTimestamp();
    var elapsedSeconds = Stopwatch.GetElapsedTime(bucketUpdated, now).TotalSeconds;
    bucketTokens = Math.Min(bucketCapacity, bucketTokens + elapsedSeconds * config.BatchesPerSecond);
    bucketUpdated = now;
    if (bucketTokens >= 1.0)
    {
        bucketTokens -= 1.0;
        return true;
    }
    return false;
}

async Task PublishDigitalInputAsync(int inputValue, CancellationToken cancellationToken)
{
    await PublishTelemetryAsync(inputValue, cancellationToken);
    Console.WriteLine($"Telemetry sent: {InputTagAddress}={inputValue}");
}


// ============================================================================
// STEP 8 OF 9 — COMMAND VALIDATION, ACTUATION, AND RESULT
//
// Order: decode → dedupe by Id (cached result re-sent with a new sequence,
// no actuation) → validate (field count, schema, address, expiry,
// confirmation, value) → actuate → cache → publish result.
// ============================================================================

static string? ValidateCommand(in DecodedCommand command)
{
    if (command.FieldCount != 10)
        return "Command must contain exactly 10 fields";
    if (command.SchemaVersion != 2)
        return $"Unsupported command schema version {command.SchemaVersion?.ToString() ?? "(missing)"}";
    if (command.TagAddress != OutputTagAddress)
        return $"Unsupported command address: {command.TagAddress ?? "(not a string)"}";
    if (command.Expiry is not { } expiry || expiry <= DateTimeOffset.UtcNow.ToUnixTimeSeconds())
        return "Command expired";
    if (command.RequiresConfirmation && !command.Confirmed)
        return "Command requires operator confirmation";
    if (command.OutputBit is not (0 or 1))
        return $"{OutputTagAddress} accepts only 0 or 1";
    return null;
}

CommandResult ExecuteCommand(in DecodedCommand command)
{
    var error = ValidateCommand(command);
    if (error is not null)
    {
        Console.WriteLine($"Command rejected: {error}");
        return new CommandResult(command.Id!, false, error.Length <= 256 ? error : error[..256], null);
    }

    WriteDigitalOutput(command.OutputBit);
    Console.WriteLine($"Command applied: {OutputTagAddress}={command.OutputBit}");
    return new CommandResult(command.Id!, true, null, command.OutputBit == 1 ? AppliedOne : AppliedZero);
}

async Task HandleCommandAsync(ReadOnlySequence<byte> payload)
{
    var command = DecodeCommand(payload);
    if (string.IsNullOrEmpty(command.Id) || command.Id.Length > 128)
        throw new InvalidDataException("Command without a valid Id");

    if (FindCachedResult(command.Id) is { } cached)
    {
        Console.WriteLine($"Command redelivery {command.Id}: re-sending cached result");
        await PublishResultAsync(cached);
        return;
    }

    var result = ExecuteCommand(command);
    RememberResult(result);
    await PublishResultAsync(result);
}


// ============================================================================
// STEP 9 OF 9 — MQTT LIFECYCLE, RECONNECT, AND MAIN LOOP
//
// The main loop owns the connection: connect → SUBACK check → telemetry.
// CONNACK 4 (bad credentials) and 5 (not authorized), or a refused command
// subscription, are permanent: stop instead of hammering the broker. Every
// other failure reconnects with exponential backoff (1 s → 60 s) and jitter.
// The session is ready after the commands SUBACK grants QoS 1.
// ============================================================================

mqttClient.ApplicationMessageReceivedAsync += async eventArgs =>
{
    if (eventArgs.ApplicationMessage.Topic != config.CommandsTopic)
        return;
    try
    {
        await HandleCommandAsync(eventArgs.ApplicationMessage.Payload);
    }
    catch (Exception error) // never let a malformed packet stop the client
    {
        Console.Error.WriteLine($"Command packet dropped: {error.Message}");
    }
};

mqttClient.DisconnectedAsync += eventArgs =>
{
    if (eventArgs.ClientWasConnected)
        Console.WriteLine($"MQTT disconnected: {eventArgs.Reason}");
    return Task.CompletedTask;
};

// Returns null when the session is ready, otherwise whether to retry.
async Task<bool?> ConnectSessionAsync(CancellationToken cancellationToken)
{
    // MQTTnet ignores WithTimeout when the caller passes a token, so the limit must be in the token.
    // Without it a link that dies before CONNACK stops the client for good.
    using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
    deadline.CancelAfter(TimeSpan.FromSeconds(30));
    try
    {
        var connack = await mqttClient.ConnectAsync(mqttOptions, deadline.Token);
        if (connack.ResultCode != MqttClientConnectResultCode.Success)
        {
            Console.Error.WriteLine($"MQTT CONNECT rejected: {connack.ResultCode}");
            if (connack.ResultCode is MqttClientConnectResultCode.BadUserNameOrPassword
                                   or MqttClientConnectResultCode.NotAuthorized)
            {
                Console.Error.WriteLine("Check the API key in the configuration file (download it again if it was replaced), its scopes and its connection");
                return false;
            }
            return true;
        }

        Console.WriteLine($"MQTTS connected as {clientId}; subscribing to commands");
        var suback = await mqttClient.SubscribeAsync(commandSubscription, deadline.Token);
        if (suback.Items.Count != 1 || suback.Items.First().ResultCode != MqttClientSubscribeResultCode.GrantedQoS1)
        {
            Console.Error.WriteLine("Command subscription refused (does the API key have the 'Read commands' scope?)");
            await mqttClient.DisconnectAsync();
            return false;
        }

        Console.WriteLine("Session ready: telemetry and commands enabled");
        return null;
    }
    catch (Exception error) when (!cancellationToken.IsCancellationRequested)
    {
        Console.Error.WriteLine($"Connect failed: {error.GetBaseException().Message}");
        // The broker can accept CONNECT and then miss the subscription. Close that session, or the main
        // loop would send telemetry without ever receiving commands.
        try { await mqttClient.DisconnectAsync(); }
        catch (Exception) { /* already closed; the retry opens a new session */ }
        return true;
    }
}

using var stopping = new CancellationTokenSource();
Console.CancelKeyPress += (_, eventArgs) =>
{
    eventArgs.Cancel = true;
    stopping.Cancel();
};
using var terminate = PosixSignalRegistration.Create(PosixSignal.SIGTERM, context =>
{
    context.Cancel = true;
    stopping.Cancel();
});

var backoffSeconds = 1.0;
int? lastSentValue = null;
var nextHeartbeat = 0L;
var pending = false;
var hadSession = false;

try
{
    while (!stopping.IsCancellationRequested)
    {
        if (!mqttClient.IsConnected)
        {
            lastSentValue = null; // re-send after every new session
            // A lost session first waits like a failed attempt, so that many devices do not
            // reconnect at the same moment.
            var retry = hadSession ? true : await ConnectSessionAsync(stopping.Token);
            hadSession = false;
            if (retry == false)
            {
                Environment.ExitCode = 1; // tells a service manager that the client failed
                break;
            }
            if (retry == true)
            {
                var delay = backoffSeconds + Random.Shared.NextDouble() * backoffSeconds / 2;
                Console.WriteLine($"Retrying in {delay:F0} s");
                await Task.Delay(TimeSpan.FromSeconds(delay), stopping.Token);
                backoffSeconds = Math.Min(backoffSeconds * 2, 60);
                continue;
            }
            backoffSeconds = 1.0;
            hadSession = true;
        }

        var inputValue = ReadDigitalInput();
        var now = Stopwatch.GetTimestamp();
        if (inputValue != lastSentValue || now >= nextHeartbeat)
            pending = true;
        if (pending && TakeTelemetryToken())
        {
            try
            {
                await PublishDigitalInputAsync(inputValue, stopping.Token);
                lastSentValue = inputValue;
                pending = false;
                nextHeartbeat = now + (long)(heartbeatInterval.TotalSeconds * Stopwatch.Frequency);
            }
            catch (Exception error) when (!stopping.IsCancellationRequested)
            {
                Console.Error.WriteLine($"Telemetry publish failed: {error.Message}");
            }
        }

        await Task.Delay(50, stopping.Token); // 20 Hz input sampling; telemetry is still policy-limited
    }
}
catch (OperationCanceledException) when (stopping.IsCancellationRequested)
{
    // Ctrl+C / SIGTERM
}
finally
{
    if (mqttClient.IsConnected)
        await mqttClient.DisconnectAsync();
    mqttClient.Dispose();
}


// ============================================================================
// TYPES
// ============================================================================

sealed record ScadalgeriaConfiguration(
    string Host,
    int Port,
    string CaCertificatePem,
    string Username,
    string Password,
    string TelemetryTopic,
    string CommandsTopic,
    string ResultsTopic,
    int BatchesPerSecond,
    int BurstCapacity,
    int HeartbeatSeconds)
{
    // Records print every property by default; keep the API key out of logs and debuggers.
    public override string ToString() =>
        $"ScadalgeriaConfiguration {{ Host = {Host}, Port = {Port}, Username = {Username}, Password = ***, " +
        $"TelemetryTopic = {TelemetryTopic}, CommandsTopic = {CommandsTopic}, ResultsTopic = {ResultsTopic} }}";
}

sealed record CommandResult(string CommandId, bool Success, string? ErrorMessage, string? Data);

// Only the fields the example validates; filled by DecodeCommand without reflection.
struct DecodedCommand
{
    public int FieldCount;
    public string? Id;
    public string? TagAddress;
    public int OutputBit;
    public long? Expiry;
    public bool RequiresConfirmation;
    public bool Confirmed;
    public long? SchemaVersion;
}
