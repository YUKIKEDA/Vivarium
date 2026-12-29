using System.Text.Json.Serialization;

namespace Vivarium.Abstractions;

/// <summary>
/// Wire descriptor referencing an OS shared-memory tensor/array buffer without serializing bulk payload bytes over JSON-RPC.
/// </summary>
public sealed record TensorRef
{
    /// <summary>Shared-memory backing kind: file-backed POSIX/tmpfs mapping.</summary>
    public const string KindFile = "file";

    /// <summary>Shared-memory backing kind: Windows named pagefile mapping.</summary>
    public const string KindWindowsNamed = "win_named";

    /// <summary>Canonical dtype code for 1-byte boolean values.</summary>
    public const string DtypeBool = "bool";

    /// <summary>Canonical dtype code for signed 8-bit integers.</summary>
    public const string DtypeInt8 = "i8";

    /// <summary>Canonical dtype code for unsigned 8-bit integers.</summary>
    public const string DtypeUInt8 = "u8";

    /// <summary>Canonical dtype code for signed 16-bit integers.</summary>
    public const string DtypeInt16 = "i16";

    /// <summary>Canonical dtype code for unsigned 16-bit integers.</summary>
    public const string DtypeUInt16 = "u16";

    /// <summary>Canonical dtype code for IEEE 754 binary16 floating-point values.</summary>
    public const string DtypeFloat16 = "f16";

    /// <summary>Canonical dtype code for signed 32-bit integers.</summary>
    public const string DtypeInt32 = "i32";

    /// <summary>Canonical dtype code for unsigned 32-bit integers.</summary>
    public const string DtypeUInt32 = "u32";

    /// <summary>Canonical dtype code for IEEE 754 binary32 floating-point values.</summary>
    public const string DtypeFloat32 = "f32";

    /// <summary>Canonical dtype code for signed 64-bit integers.</summary>
    public const string DtypeInt64 = "i64";

    /// <summary>Canonical dtype code for unsigned 64-bit integers.</summary>
    public const string DtypeUInt64 = "u64";

    /// <summary>Canonical dtype code for IEEE 754 binary64 floating-point values.</summary>
    public const string DtypeFloat64 = "f64";

    /// <summary>
    /// Initializes a new instance of the <see cref="TensorRef"/> record.
    /// </summary>
    /// <param name="leaseId">Unique arena lease identifier used to release pinned memory.</param>
    /// <param name="mapKind">Mapping kind (<see cref="KindFile"/> or <see cref="KindWindowsNamed"/>).</param>
    /// <param name="mapPath">File path for <see cref="KindFile"/> or Windows map name for <see cref="KindWindowsNamed"/>.</param>
    /// <param name="offsetBytes">Byte offset from the start of the shared memory region.</param>
    /// <param name="byteLength">Total byte length of the tensor payload.</param>
    /// <param name="dtype">Canonical element data type (<c>bool</c>, <c>i8</c>, <c>u8</c>, <c>i16</c>, <c>u16</c>, <c>f16</c>, <c>i32</c>, <c>u32</c>, <c>f32</c>, <c>i64</c>, <c>u64</c>, <c>f64</c>).</param>
    /// <param name="shape">Dimensions of the multi-dimensional array in row-major (C-contiguous) order.</param>
    /// <param name="readOnly">Whether Python clients must treat the mapping as read-only.</param>
    [JsonConstructor]
    public TensorRef(
        string leaseId,
        string mapKind,
        string mapPath,
        long offsetBytes,
        long byteLength,
        string dtype,
        int[] shape,
        bool readOnly = true)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(leaseId);
        ArgumentException.ThrowIfNullOrWhiteSpace(mapKind);
        ArgumentException.ThrowIfNullOrWhiteSpace(mapPath);
        ArgumentOutOfRangeException.ThrowIfNegative(offsetBytes);
        ArgumentOutOfRangeException.ThrowIfNegative(byteLength);
        ArgumentNullException.ThrowIfNull(shape);

        int elemSize = GetElementByteSize(dtype);
        long expected = ComputeByteLength(elemSize, shape);
        if (expected != byteLength)
        {
            throw new ArgumentException(
                $"TensorRef byteLength ({byteLength}) does not match dtype '{dtype}' and shape [{string.Join(", ", shape)}] (expected {expected}).",
                nameof(byteLength));
        }

        LeaseId = leaseId;
        MapKind = mapKind;
        MapPath = mapPath;
        OffsetBytes = offsetBytes;
        ByteLength = byteLength;
        Dtype = dtype;
        Shape = shape;
        ReadOnly = readOnly;
    }

    /// <summary>Gets the unique lease identifier tracked by the host shared-memory arena.</summary>
    public string LeaseId { get; }

    /// <summary>Gets the mapping mechanism (<c>file</c> or <c>win_named</c>).</summary>
    public string MapKind { get; }

    /// <summary>Gets the file path or OS shared-memory object name.</summary>
    public string MapPath { get; }

    /// <summary>Gets the byte offset within the mapped region.</summary>
    public long OffsetBytes { get; }

    /// <summary>Gets the byte length of the tensor buffer.</summary>
    public long ByteLength { get; }

    /// <summary>Gets the canonical element dtype code.</summary>
    public string Dtype { get; }

    /// <summary>Gets the row-major tensor dimensions.</summary>
    public int[] Shape { get; }

    /// <summary>Gets a value indicating whether the buffer is read-only for clients.</summary>
    public bool ReadOnly { get; }

    /// <summary>
    /// Returns the byte width of a supported canonical dtype code.
    /// </summary>
    /// <param name="dtype">Canonical dtype string.</param>
    /// <returns>Element byte size.</returns>
    public static int GetElementByteSize(string dtype) => dtype switch
    {
        DtypeBool or DtypeInt8 or DtypeUInt8 => 1,
        DtypeInt16 or DtypeUInt16 or DtypeFloat16 => 2,
        DtypeFloat32 or DtypeInt32 or DtypeUInt32 => 4,
        DtypeFloat64 or DtypeInt64 or DtypeUInt64 => 8,
        _ => throw new ArgumentOutOfRangeException(nameof(dtype), dtype, "Unsupported TensorRef dtype.")
    };

    /// <summary>
    /// Computes the total byte length for a canonical dtype and shape.
    /// </summary>
    /// <param name="dtype">Canonical dtype string.</param>
    /// <param name="shape">Tensor dimensions.</param>
    /// <returns>Total byte count.</returns>
    public static long ComputeByteLength(string dtype, ReadOnlySpan<int> shape) =>
        ComputeByteLength(GetElementByteSize(dtype), shape);

    private static long ComputeByteLength(int elemSize, ReadOnlySpan<int> shape)
    {
        if (shape.IsEmpty)
        {
            return 0;
        }

        long count = 1;
        foreach (int dim in shape)
        {
            ArgumentOutOfRangeException.ThrowIfNegative(dim);
            checked
            {
                count *= dim;
            }
        }

        checked
        {
            return count * elemSize;
        }
    }
}
