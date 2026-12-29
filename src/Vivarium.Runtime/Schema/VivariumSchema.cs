using System.Text.Json.Serialization;

namespace Vivarium.Runtime.Schema;

/// <summary>
/// Root language-neutral intermediate schema (<c>vivarium.schema.json</c>) shared between C# and future C++ hosts.
/// </summary>
public sealed record VivariumSchema(
    string SchemaVersion,
    string PackageName,
    string EnvPrefix,
    string AppFolderName,
    VivariumEnumSchema[] Enums,
    VivariumDtoSchema[] Dtos,
    VivariumMethodSchema[] Methods,
    VivariumEventSchema[] Events);

/// <summary>
/// Describes an enum exposed in the Vivarium contract.
/// </summary>
public sealed record VivariumEnumSchema(
    string Name,
    string? Summary,
    VivariumEnumMemberSchema[] Members);

/// <summary>
/// Describes a single named integer member of a <see cref="VivariumEnumSchema"/>.
/// </summary>
public sealed record VivariumEnumMemberSchema(
    string Name,
    decimal Value,
    [property: JsonPropertyName("summary"), JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    string? Summary = null);

/// <summary>
/// Describes a structured DTO record/class exposed as a nested field or return value.
/// </summary>
public sealed record VivariumDtoSchema(
    string Name,
    string? Summary,
    VivariumFieldSchema[] Fields);

/// <summary>
/// Describes a command or query RPC endpoint.
/// </summary>
public sealed record VivariumMethodSchema(
    string Method,
    string Namespace,
    string ActionName,
    string Kind,
    string? Summary,
    VivariumFieldSchema[] Parameters,
    VivariumTypeDescriptor? ReturnType,
    [property: JsonPropertyName("returnSummary"), JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    string? ReturnSummary = null);

/// <summary>
/// Describes a host-to-client push event topic.
/// </summary>
public sealed record VivariumEventSchema(
    string Topic,
    string? Summary,
    VivariumTypeDescriptor PayloadType);

/// <summary>
/// Describes a single parameter or DTO property.
/// </summary>
public sealed record VivariumFieldSchema(
    string CSharpName,
    string WireName,
    string PythonName,
    VivariumTypeDescriptor Type,
    bool HasDefault,
    string? DefaultPythonLiteral,
    string? Summary);

/// <summary>
/// Recursive type descriptor mapping wire JSON types to Python type annotations and runtime converters.
/// </summary>
/// <param name="Kind">
/// One of: <c>bool</c>, <c>int</c>, <c>float</c>, <c>str</c>, <c>any</c>, <c>tensor_ref</c>,
/// <c>dto</c>, <c>enum</c>, <c>array</c>, <c>dict</c>.
/// </param>
/// <param name="TargetName">DTO or Enum simple name when <paramref name="Kind"/> is <c>dto</c> or <c>enum</c>.</param>
/// <param name="ElementType">Element type when <paramref name="Kind"/> is <c>array</c>, or value type when <c>dict</c>.</param>
/// <param name="Nullable">Whether <see langword="null"/> (<c>None</c> in Python) is permitted.</param>
public sealed record VivariumTypeDescriptor(
    string Kind,
    string? TargetName = null,
    VivariumTypeDescriptor? ElementType = null,
    bool Nullable = false);

/// <summary>
/// Internal wire DTOs and AOT-compatible serializer context for Vivarium runtime messages.
/// </summary>
internal sealed record HandshakeParams(
    string ProtocolVersion,
    string Token,
    string? ClientName = null,
    int? ClientPid = null);

internal sealed record HandshakeResult(
    string ProtocolVersion,
    string PackageName,
    int HostPid,
    string? WindowTitle);

internal sealed record BatchCommandItem(
    string Method,
    System.Text.Json.JsonElement? Params);

internal sealed record BatchTransactionParams(
    string Label,
    BatchCommandItem[] Commands);

internal sealed record BatchTransactionResult(
    int ExecutedCount);

internal sealed record TxBeginParams(
    string Label);

internal sealed record TxBeginResult(
    string TxId);

internal sealed record TxEndParams(
    string TxId);

internal sealed record TxEndResult(
    bool Ok);

internal sealed record ShmReleaseParams(
    string LeaseId);

internal sealed record ShmReleaseResult(
    bool Released);

internal sealed record CancelRequestParams(
    System.Text.Json.JsonElement Id);

/// <summary>
/// Session metadata written to disk for external IDE / Jupyter auto-discovery.
/// </summary>
public sealed record VivariumSessionInfo(
    int Pid,
    string InstanceId,
    string PackageName,
    string Transport,
    string Endpoint,
    string Token,
    string? WindowTitle,
    string StartedAtUtc);

[JsonSourceGenerationOptions(
    PropertyNamingPolicy = JsonKnownNamingPolicy.CamelCase,
    DefaultIgnoreCondition = JsonIgnoreCondition.WhenWritingNull,
    WriteIndented = false)]
[JsonSerializable(typeof(VivariumSchema))]
[JsonSerializable(typeof(HandshakeParams))]
[JsonSerializable(typeof(HandshakeResult))]
[JsonSerializable(typeof(BatchTransactionParams))]
[JsonSerializable(typeof(BatchTransactionResult))]
[JsonSerializable(typeof(TxBeginParams))]
[JsonSerializable(typeof(TxBeginResult))]
[JsonSerializable(typeof(TxEndParams))]
[JsonSerializable(typeof(TxEndResult))]
[JsonSerializable(typeof(ShmReleaseParams))]
[JsonSerializable(typeof(ShmReleaseResult))]
[JsonSerializable(typeof(CancelRequestParams))]
[JsonSerializable(typeof(VivariumSessionInfo))]
[JsonSerializable(typeof(Vivarium.Abstractions.TensorRef))]
[JsonSerializable(typeof(Guid))]
[JsonSerializable(typeof(DateTime))]
[JsonSerializable(typeof(DateTimeOffset))]
[JsonSerializable(typeof(TimeSpan))]
[JsonSerializable(typeof(DateOnly))]
[JsonSerializable(typeof(TimeOnly))]
[JsonSerializable(typeof(Uri))]
internal sealed partial class VivariumRuntimeJsonContext : JsonSerializerContext
{
}
