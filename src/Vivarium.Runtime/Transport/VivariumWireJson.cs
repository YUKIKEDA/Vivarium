using System.Buffers;
using System.Text.Json;
using Vivarium.Abstractions;
using Vivarium.Runtime.Schema;

namespace Vivarium.Runtime.Transport;

/// <summary>
/// AOT-safe wire serialization helpers invoked by generated <see cref="IVivariumRouter"/> implementations.
/// </summary>
public static class VivariumWireJson
{
    /// <summary>
    /// Runs <paramref name="writeAction"/> against a pooled <see cref="Utf8JsonWriter"/> and returns the UTF-8 bytes.
    /// </summary>
    public static byte[] WriteToUtf8Bytes(Action<Utf8JsonWriter> writeAction)
    {
        ArgumentNullException.ThrowIfNull(writeAction);
        var buffer = new ArrayBufferWriter<byte>(256);
        using var writer = new Utf8JsonWriter(buffer);
        writeAction(writer);
        writer.Flush();
        return buffer.WrittenSpan.ToArray();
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
            default:
                throw new JsonException($"Unsupported dynamic value type '{value.GetType().FullName}' for AOT serialization.");
        }
    }
}
