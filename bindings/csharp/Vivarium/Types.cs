using System.Runtime.InteropServices;
using System.Text.Json;

namespace Vivarium;

/// <summary>Standard JSON-RPC 2.0 and Vivarium error codes.</summary>
public static class VivariumErrorCodes
{
    /// <summary>Authentication required or failed.</summary>
    public const int Unauthorized = -32001;
    /// <summary>Validation or typed domain error.</summary>
    public const int ValidationError = -32002;
    /// <summary>Cooperative cancellation.</summary>
    public const int OperationCancelled = -32003;
    /// <summary>Transaction aborted or rolled back.</summary>
    public const int TransactionAborted = -32004;
    /// <summary>Shared-memory error.</summary>
    public const int SharedMemoryError = -32005;
    /// <summary>Method not found.</summary>
    public const int MethodNotFound = -32601;
    /// <summary>Invalid parameters.</summary>
    public const int InvalidParams = -32602;
    /// <summary>Internal host error.</summary>
    public const int InternalError = -32603;
}

/// <summary>Base exception representing a structured JSON-RPC error returned to Python callers.</summary>
public class VivariumRpcException : Exception
{
    /// <summary>Creates a new RPC exception.</summary>
    /// <param name="rpcCode">Wire JSON-RPC 2.0 error code.</param>
    /// <param name="message">Human-readable error message.</param>
    /// <param name="dataJson">Optional UTF-8 JSON bytes for <c>error.data</c>.</param>
    public VivariumRpcException(int rpcCode, string message, byte[]? dataJson = null)
        : base(message)
    {
        RpcCode = rpcCode;
        DataJson = dataJson;
    }

    /// <summary>Wire JSON-RPC error code.</summary>
    public int RpcCode { get; }

    /// <summary>Optional UTF-8 JSON payload for <c>error.data</c>.</summary>
    public byte[]? DataJson { get; }
}

/// <summary>Typed exception corresponding to a <c>throws &lt;ErrorType&gt;</c> declaration in <c>.viv</c>.</summary>
/// <typeparam name="TError">Strongly typed domain error payload serialized into <c>error.data</c>.</typeparam>
public sealed class VivariumDomainException<TError> : VivariumRpcException
{
    /// <summary>Creates a new typed domain exception.</summary>
    /// <param name="message">Human-readable error message.</param>
    /// <param name="detail">Structured domain error value.</param>
    /// <param name="dataJson">Pre-serialized UTF-8 JSON representation of <paramref name="detail"/>.</param>
    public VivariumDomainException(string message, TError detail, byte[] dataJson)
        : base(VivariumErrorCodes.ValidationError, message, dataJson)
    {
        Detail = detail;
    }

    /// <summary>Structured error value serialized into <c>error.data</c>.</summary>
    public TError Detail { get; }
}

/// <summary>Wire descriptor for an arbitrary zero-copy shared-memory byte buffer.</summary>
/// <param name="LeaseId">Unique host lease identifier governing lifetime and ownership.</param>
/// <param name="MapKind">OS backing mechanism (<c>"win_named"</c> or <c>"file"</c>).</param>
/// <param name="MapPath">Named mapping identifier or filesystem path to map.</param>
/// <param name="OffsetBytes">Byte offset within the backing mapping where this blob begins.</param>
/// <param name="ByteLength">Logical size of the blob payload in bytes.</param>
/// <param name="ReadOnly">Whether guests are restricted to read-only access.</param>
/// <param name="SessionOwned">Whether the calling guest session owns and should auto-release this lease.</param>
public sealed record BlobRef(
    string LeaseId,
    string MapKind,
    string MapPath,
    long OffsetBytes,
    long ByteLength,
    bool ReadOnly,
    bool SessionOwned = false)
{
    /// <summary>Writes this descriptor as UTF-8 JSON without reflection.</summary>
    /// <param name="writer">Destination JSON writer.</param>
    public void WriteJson(Utf8JsonWriter writer)
    {
        writer.WriteStartObject();
        writer.WriteString("leaseId", LeaseId);
        writer.WriteString("mapKind", MapKind);
        writer.WriteString("mapPath", MapPath);
        writer.WriteNumber("offsetBytes", OffsetBytes);
        writer.WriteNumber("byteLength", ByteLength);
        writer.WriteBoolean("readOnly", ReadOnly);
        writer.WriteBoolean("sessionOwned", SessionOwned);
        writer.WriteEndObject();
    }

    /// <summary>Reads a <see cref="BlobRef"/> from a JSON reader without reflection.</summary>
    /// <param name="reader">UTF-8 JSON reader positioned at the opening object token.</param>
    /// <returns>The deserialized <see cref="BlobRef"/> instance.</returns>
    /// <exception cref="JsonException">Thrown if the token is not a JSON object.</exception>
    public static BlobRef ReadJson(ref Utf8JsonReader reader)
    {
        if (reader.TokenType != JsonTokenType.StartObject)
        {
            throw new JsonException("Expected object for BlobRef.");
        }
        string leaseId = string.Empty, mapKind = string.Empty, mapPath = string.Empty;
        long offset = 0, length = 0;
        bool readOnly = false, sessionOwned = false;
        while (reader.Read() && reader.TokenType != JsonTokenType.EndObject)
        {
            string? prop = reader.GetString();
            reader.Read();
            switch (prop)
            {
                case "leaseId": leaseId = reader.GetString() ?? string.Empty; break;
                case "mapKind": mapKind = reader.GetString() ?? string.Empty; break;
                case "mapPath": mapPath = reader.GetString() ?? string.Empty; break;
                case "offsetBytes": offset = reader.GetInt64(); break;
                case "byteLength": length = reader.GetInt64(); break;
                case "readOnly": readOnly = reader.GetBoolean(); break;
                case "sessionOwned": sessionOwned = reader.GetBoolean(); break;
                default: reader.Skip(); break;
            }
        }
        return new BlobRef(leaseId, mapKind, mapPath, offset, length, readOnly, sessionOwned);
    }
}

/// <summary>Wire descriptor for a DLPack-aligned N-dimensional shared-memory tensor.</summary>
/// <param name="Blob">Backing shared-memory buffer descriptor.</param>
/// <param name="Dtype">Canonical scalar element type name (for example <c>"f32"</c>).</param>
/// <param name="Shape">Tensor extents along each dimension.</param>
/// <param name="ByteStrides">Byte step between consecutive elements along each dimension.</param>
public sealed record TensorRef(
    BlobRef Blob,
    string Dtype,
    long[] Shape,
    long[] ByteStrides)
{
    /// <summary>Writes this descriptor as UTF-8 JSON without reflection.</summary>
    /// <param name="writer">Destination JSON writer.</param>
    public void WriteJson(Utf8JsonWriter writer)
    {
        writer.WriteStartObject();
        writer.WritePropertyName("blob");
        Blob.WriteJson(writer);
        writer.WriteString("dtype", Dtype);
        writer.WriteStartArray("shape");
        foreach (long d in Shape)
        {
            writer.WriteNumberValue(d);
        }
        writer.WriteEndArray();
        writer.WriteStartArray("byteStrides");
        foreach (long s in ByteStrides)
        {
            writer.WriteNumberValue(s);
        }
        writer.WriteEndArray();
        writer.WriteEndObject();
    }

    /// <summary>Reads a <see cref="TensorRef"/> from a JSON reader without reflection.</summary>
    /// <param name="reader">UTF-8 JSON reader positioned at the opening object token.</param>
    /// <returns>The deserialized <see cref="TensorRef"/> instance.</returns>
    /// <exception cref="JsonException">Thrown if the token is not a JSON object or <c>blob</c> is missing.</exception>
    public static TensorRef ReadJson(ref Utf8JsonReader reader)
    {
        if (reader.TokenType != JsonTokenType.StartObject)
        {
            throw new JsonException("Expected object for TensorRef.");
        }
        BlobRef? blob = null;
        string dtype = string.Empty;
        List<long> shape = [];
        List<long> strides = [];
        while (reader.Read() && reader.TokenType != JsonTokenType.EndObject)
        {
            string? prop = reader.GetString();
            reader.Read();
            switch (prop)
            {
                case "blob": blob = BlobRef.ReadJson(ref reader); break;
                case "dtype": dtype = reader.GetString() ?? string.Empty; break;
                case "shape":
                    while (reader.Read() && reader.TokenType != JsonTokenType.EndArray)
                    {
                        shape.Add(reader.GetInt64());
                    }
                    break;
                case "byteStrides":
                    while (reader.Read() && reader.TokenType != JsonTokenType.EndArray)
                    {
                        strides.Add(reader.GetInt64());
                    }
                    break;
                default: reader.Skip(); break;
            }
        }
        return new TensorRef(blob ?? throw new JsonException("Missing blob in TensorRef."), dtype, [.. shape], [.. strides]);
    }
}

/// <summary>Pinned zero-copy view over a shared-memory blob.</summary>
/// <remarks>The returned <see cref="Span{T}"/> stays valid only until <see cref="Dispose"/> is called.</remarks>
public sealed unsafe class SharedBlob : IDisposable
{
    private readonly VivariumShmPinHandle _pin;
    private readonly nint _ptr;
    private readonly int _length;

    internal SharedBlob(nint pinHandle, nint ptr, long length, bool readOnly, BlobRef? descriptor)
    {
        _pin = new VivariumShmPinHandle();
        Marshal.InitHandle(_pin, pinHandle);
        _ptr = ptr;
        _length = checked((int)length);
        ReadOnly = readOnly;
        Descriptor = descriptor;
    }

    /// <summary>Wire descriptor when newly allocated by the host.</summary>
    public BlobRef? Descriptor { get; }

    /// <summary>Whether clients treat this buffer as read-only.</summary>
    public bool ReadOnly { get; }

    /// <summary>Logical length in bytes.</summary>
    public int Length => _length;

    /// <summary>Returns a zero-copy mutable byte span over the pinned mapping.</summary>
    public Span<byte> AsSpan() => new((void*)_ptr, _length);

    /// <inheritdoc />
    public void Dispose() => _pin.Dispose();
}

/// <summary>Pinned zero-copy typed view over a shared-memory tensor.</summary>
/// <typeparam name="T">Unmanaged scalar element type matching <see cref="TensorRef.Dtype"/>.</typeparam>
/// <remarks>The returned <see cref="Span{T}"/> stays valid only until <see cref="Dispose"/> is called.</remarks>
public sealed unsafe class SharedTensor<T> : IDisposable where T : unmanaged
{
    private readonly VivariumShmPinHandle _pin;
    private readonly nint _ptr;
    private readonly int _byteLength;

    internal SharedTensor(nint pinHandle, nint ptr, long byteLength, TensorRef? descriptor)
    {
        _pin = new VivariumShmPinHandle();
        Marshal.InitHandle(_pin, pinHandle);
        _ptr = ptr;
        _byteLength = checked((int)byteLength);
        Descriptor = descriptor;
    }

    /// <summary>Wire descriptor when newly allocated by the host.</summary>
    public TensorRef? Descriptor { get; }

    /// <summary>Returns a zero-copy span of <typeparamref name="T"/> elements.</summary>
    public Span<T> AsSpan() => new((void*)_ptr, _byteLength / sizeof(T));

    /// <inheritdoc />
    public void Dispose() => _pin.Dispose();
}
