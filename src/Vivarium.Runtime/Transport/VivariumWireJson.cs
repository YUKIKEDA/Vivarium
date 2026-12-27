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
}
