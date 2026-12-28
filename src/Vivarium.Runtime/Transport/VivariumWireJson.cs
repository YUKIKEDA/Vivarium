using System.Buffers;
using System.Text.Json;
using System.Text.Json.Serialization.Metadata;
using Vivarium.Abstractions;
using Vivarium.Runtime.Schema;

namespace Vivarium.Runtime.Transport;

/// <summary>
/// AOT-safe wire serialization helpers invoked by generated <see cref="IVivariumRouter"/> implementations.
/// </summary>
public static class VivariumWireJson
{
    private const int InitialWriterBufferCapacity = 256;
    private const int MaxRetainedWriterBufferCapacity = 256 * 1024;

    [ThreadStatic]
    private static ReusableWriterSlot? t_writerSlot;

    /// <summary>
    /// Rents a thread-local reusable <see cref="Utf8JsonWriter"/> backed by an <see cref="ArrayBufferWriter{T}"/>.
    /// Dispose the returned value without holding it across an <see langword="await"/> boundary.
    /// </summary>
    public static PooledUtf8JsonWriter RentWriter()
    {
        ReusableWriterSlot? slot = t_writerSlot;
        t_writerSlot = null;
        return new PooledUtf8JsonWriter(slot ?? new ReusableWriterSlot());
    }

    /// <summary>
    /// Runs <paramref name="writeAction"/> against a pooled <see cref="Utf8JsonWriter"/> and returns the UTF-8 bytes.
    /// </summary>
    public static byte[] WriteToUtf8Bytes(Action<Utf8JsonWriter> writeAction)
    {
        ArgumentNullException.ThrowIfNull(writeAction);
        using PooledUtf8JsonWriter rented = RentWriter();
        writeAction(rented.Writer);
        return rented.ToUtf8Bytes();
    }

    /// <summary>
    /// Deserializes a <see cref="TensorRef"/> from a JSON element using AOT metadata.
    /// </summary>
    public static TensorRef ReadTensorRef(JsonElement element) =>
        element.Deserialize(VivariumRuntimeJsonContext.Default.TensorRef)
        ?? throw new JsonException("Expected non-null TensorRef object.");

    /// <summary>
    /// Serializes a <see cref="TensorRef"/> to <paramref name="writer"/> using AOT metadata.
    /// </summary>
    public static void WriteTensorRef(Utf8JsonWriter writer, TensorRef value) =>
        JsonSerializer.Serialize(writer, value, VivariumRuntimeJsonContext.Default.TensorRef);

    /// <summary>
    /// Deserializes a <see cref="Guid"/> from a JSON string element.
    /// </summary>
    public static Guid ReadGuid(JsonElement element) =>
        ReadViaContext(element, VivariumRuntimeJsonContext.Default.Guid, "Guid");

    /// <summary>
    /// Serializes a <see cref="Guid"/> as a JSON string.
    /// </summary>
    public static void WriteGuid(Utf8JsonWriter writer, Guid value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        writer.WriteStringValue(value);
    }

    /// <summary>
    /// Deserializes a <see cref="DateTime"/> from an ISO-8601 JSON string element.
    /// </summary>
    public static DateTime ReadDateTime(JsonElement element) =>
        ReadViaContext(element, VivariumRuntimeJsonContext.Default.DateTime, "DateTime");

    /// <summary>
    /// Serializes a <see cref="DateTime"/> as an ISO-8601 JSON string.
    /// </summary>
    public static void WriteDateTime(Utf8JsonWriter writer, DateTime value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        writer.WriteStringValue(value);
    }

    /// <summary>
    /// Deserializes a <see cref="DateTimeOffset"/> from an ISO-8601 JSON string element.
    /// </summary>
    public static DateTimeOffset ReadDateTimeOffset(JsonElement element) =>
        ReadViaContext(element, VivariumRuntimeJsonContext.Default.DateTimeOffset, "DateTimeOffset");

    /// <summary>
    /// Serializes a <see cref="DateTimeOffset"/> as an ISO-8601 JSON string.
    /// </summary>
    public static void WriteDateTimeOffset(Utf8JsonWriter writer, DateTimeOffset value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        writer.WriteStringValue(value);
    }

    /// <summary>
    /// Deserializes a <see cref="TimeSpan"/> from a JSON string element.
    /// </summary>
    public static TimeSpan ReadTimeSpan(JsonElement element) =>
        ReadViaContext(element, VivariumRuntimeJsonContext.Default.TimeSpan, "TimeSpan");

    /// <summary>
    /// Serializes a <see cref="TimeSpan"/> as a JSON string using <see cref="VivariumRuntimeJsonContext"/>.
    /// </summary>
    public static void WriteTimeSpan(Utf8JsonWriter writer, TimeSpan value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        JsonSerializer.Serialize(writer, value, VivariumRuntimeJsonContext.Default.TimeSpan);
    }

    /// <summary>
    /// Deserializes a <see cref="DateOnly"/> from an ISO-8601 JSON string element.
    /// </summary>
    public static DateOnly ReadDateOnly(JsonElement element) =>
        ReadViaContext(element, VivariumRuntimeJsonContext.Default.DateOnly, "DateOnly");

    /// <summary>
    /// Serializes a <see cref="DateOnly"/> as an ISO-8601 JSON string.
    /// </summary>
    public static void WriteDateOnly(Utf8JsonWriter writer, DateOnly value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        JsonSerializer.Serialize(writer, value, VivariumRuntimeJsonContext.Default.DateOnly);
    }

    /// <summary>
    /// Deserializes a <see cref="TimeOnly"/> from an ISO-8601 JSON string element.
    /// </summary>
    public static TimeOnly ReadTimeOnly(JsonElement element) =>
        ReadViaContext(element, VivariumRuntimeJsonContext.Default.TimeOnly, "TimeOnly");

    /// <summary>
    /// Serializes a <see cref="TimeOnly"/> as an ISO-8601 JSON string.
    /// </summary>
    public static void WriteTimeOnly(Utf8JsonWriter writer, TimeOnly value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        JsonSerializer.Serialize(writer, value, VivariumRuntimeJsonContext.Default.TimeOnly);
    }

    /// <summary>
    /// Deserializes a <see cref="Uri"/> from a JSON string element.
    /// </summary>
    public static Uri ReadUri(JsonElement element)
    {
        if (element.ValueKind != JsonValueKind.String)
        {
            throw new JsonException($"Expected JSON string for Uri, got {element.ValueKind}.");
        }

        string? raw = element.GetString();
        if (raw is null || !Uri.TryCreate(raw, UriKind.RelativeOrAbsolute, out Uri? uri))
        {
            throw new JsonException($"Invalid Uri value '{raw}'.");
        }

        return uri;
    }

    /// <summary>
    /// Serializes a <see cref="Uri"/> using its original string representation.
    /// </summary>
    public static void WriteUri(Utf8JsonWriter writer, Uri value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        ArgumentNullException.ThrowIfNull(value);
        writer.WriteStringValue(value.OriginalString);
    }

    /// <summary>
    /// Writes a <see cref="JsonElement"/> value, emitting JSON <c>null</c> when <see cref="JsonValueKind.Undefined"/>.
    /// </summary>
    public static void WriteJsonElement(Utf8JsonWriter writer, JsonElement value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        if (value.ValueKind == JsonValueKind.Undefined)
        {
            writer.WriteNullValue();
            return;
        }

        value.WriteTo(writer);
    }

    /// <summary>
    /// Writes a dynamic scalar or <see cref="JsonElement"/> value without reflection.
    /// </summary>
    public static void WriteAny(Utf8JsonWriter writer, object? value)
    {
        ArgumentNullException.ThrowIfNull(writer);
        switch (value)
        {
            case null:
                writer.WriteNullValue();
                break;
            case JsonElement je:
                WriteJsonElement(writer, je);
                break;
            case bool b:
                writer.WriteBooleanValue(b);
                break;
            case byte v:
                writer.WriteNumberValue(v);
                break;
            case sbyte v:
                writer.WriteNumberValue(v);
                break;
            case short v:
                writer.WriteNumberValue(v);
                break;
            case ushort v:
                writer.WriteNumberValue(v);
                break;
            case int v:
                writer.WriteNumberValue(v);
                break;
            case uint v:
                writer.WriteNumberValue(v);
                break;
            case long v:
                writer.WriteNumberValue(v);
                break;
            case ulong v:
                writer.WriteNumberValue(v);
                break;
            case float v:
                writer.WriteNumberValue(v);
                break;
            case double v:
                writer.WriteNumberValue(v);
                break;
            case decimal v:
                writer.WriteNumberValue(v);
                break;
            case string s:
                writer.WriteStringValue(s);
                break;
            case Guid g:
                WriteGuid(writer, g);
                break;
            case DateTime dt:
                WriteDateTime(writer, dt);
                break;
            case DateTimeOffset dto:
                WriteDateTimeOffset(writer, dto);
                break;
            case TimeSpan ts:
                WriteTimeSpan(writer, ts);
                break;
            case DateOnly d:
                WriteDateOnly(writer, d);
                break;
            case TimeOnly t:
                WriteTimeOnly(writer, t);
                break;
            case Uri u:
                WriteUri(writer, u);
                break;
            default:
                throw new JsonException($"Unsupported dynamic value type '{value.GetType().FullName}' for AOT serialization.");
        }
    }

    private static T ReadViaContext<T>(JsonElement element, JsonTypeInfo<T> typeInfo, string typeName)
        where T : struct
    {
        if (element.ValueKind != JsonValueKind.String)
        {
            throw new JsonException($"Expected JSON string for {typeName}, got {element.ValueKind}.");
        }

        try
        {
            return element.Deserialize(typeInfo);
        }
        catch (Exception ex) when (ex is FormatException or InvalidOperationException or OverflowException)
        {
            throw new JsonException($"Invalid {typeName} value '{element.GetString()}'.", ex);
        }
    }

    /// <summary>
    /// Scoped rental wrapping a reusable <see cref="Utf8JsonWriter"/> and <see cref="ArrayBufferWriter{T}"/>.
    /// </summary>
    public struct PooledUtf8JsonWriter : IDisposable
    {
        private ReusableWriterSlot? _slot;

        internal PooledUtf8JsonWriter(ReusableWriterSlot slot)
        {
            _slot = slot;
        }

        /// <summary>Gets the active <see cref="Utf8JsonWriter"/> for this rental.</summary>
        public Utf8JsonWriter Writer =>
            _slot?.Writer ?? throw new ObjectDisposedException(nameof(PooledUtf8JsonWriter));

        /// <summary>Flushes the writer and returns a copy of the written UTF-8 bytes.</summary>
        public byte[] ToUtf8Bytes()
        {
            ReusableWriterSlot slot = _slot ?? throw new ObjectDisposedException(nameof(PooledUtf8JsonWriter));
            slot.Writer.Flush();
            return slot.Buffer.WrittenSpan.ToArray();
        }

        /// <summary>Returns the underlying buffer and writer to the current thread's pool.</summary>
        public void Dispose()
        {
            ReusableWriterSlot? slot = Interlocked.Exchange(ref _slot, null);
            if (slot is null)
            {
                return;
            }

            if (slot.Buffer.Capacity <= MaxRetainedWriterBufferCapacity && t_writerSlot is null)
            {
                slot.Buffer.ResetWrittenCount();
                slot.Writer.Reset(slot.Buffer);
                t_writerSlot = slot;
            }
            else
            {
                slot.Writer.Dispose();
            }
        }
    }

    internal sealed class ReusableWriterSlot
    {
        public ReusableWriterSlot()
        {
            Buffer = new ArrayBufferWriter<byte>(InitialWriterBufferCapacity);
            Writer = new Utf8JsonWriter(Buffer);
        }

        public ArrayBufferWriter<byte> Buffer { get; }

        public Utf8JsonWriter Writer { get; }
    }
}
