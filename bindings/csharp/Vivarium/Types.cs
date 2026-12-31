using System.Runtime.InteropServices;
using System.Text;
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

/// <summary>Typed exception carrying a strongly typed domain error payload declared by the host contract.</summary>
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

/// <summary>Origin from which a CPython executable was resolved by <see cref="VivariumPython"/>.</summary>
public enum VivariumPythonSource
{
    /// <summary>Caller-supplied explicit executable path.</summary>
    Explicit = 0,
    /// <summary>Portable <c>python/</c> runtime colocated next to the host application.</summary>
    Bundled = 1,
    /// <summary>Active <c>VIRTUAL_ENV</c> virtual environment interpreter.</summary>
    Venv = 2,
    /// <summary>Interpreter discovered on <c>PATH</c> (skipping Windows Store stubs).</summary>
    Path = 3,
}

/// <summary>Resolved CPython executable path and its discovery origin.</summary>
/// <param name="ExecutablePath">Absolute path to the usable CPython executable.</param>
/// <param name="Source">Discovery stage that matched <paramref name="ExecutablePath"/>.</param>
public sealed record VivariumPythonResolution(string ExecutablePath, VivariumPythonSource Source);

/// <summary>Single captured stdout or stderr line emitted by a supervised Python script.</summary>
/// <param name="IsStderr"><see langword="true"/> when the line came from stderr; otherwise stdout.</param>
/// <param name="Line">Decoded UTF-8 line content without its trailing newline.</param>
public sealed record VivariumScriptOutputLine(bool IsStderr, string Line);

/// <summary>Launch configuration for executing a supervised Python script via <see cref="VivariumHost"/>.</summary>
public sealed class VivariumScriptOptions
{
    /// <summary>Required filesystem path to the Python script entry point.</summary>
    public required string ScriptPath { get; set; }
    /// <summary>Optional explicit CPython executable path; null uses automatic resolution.</summary>
    public string? PythonExecutable { get; set; }
    /// <summary>Optional host base directory searched for a bundled <c>python/</c> runtime.</summary>
    public string? AppBaseDirectory { get; set; }
    /// <summary>Optional generated Python SDK directory prepended to <c>PYTHONPATH</c>.</summary>
    public string? SdkDirectory { get; set; }
    /// <summary>Optional CLI arguments appended after the script path.</summary>
    public IReadOnlyList<string>? Args { get; set; }
    /// <summary>Optional environment variable overrides merged into the child environment.</summary>
    public IReadOnlyDictionary<string, string?>? Environment { get; set; }
    /// <summary>Optional wall-clock timeout in milliseconds (0 disables timeout enforcement).</summary>
    public long TimeoutMs { get; set; }
    /// <summary>Optional limit on captured stdout/stderr bytes (0 uses runtime default).</summary>
    public nuint MaxCapturedOutputBytes { get; set; }
    /// <summary>Optional callback invoked on the host poll thread for each captured output line.</summary>
    public Action<VivariumScriptOutputLine>? OnOutput { get; set; }
}

/// <summary>Completion outcome reported when a supervised Python script terminates.</summary>
/// <param name="ExitCode">Process exit code when terminated normally.</param>
/// <param name="TimedOut"><see langword="true"/> if killed due to <see cref="VivariumScriptOptions.TimeoutMs"/>.</param>
/// <param name="Cancelled"><see langword="true"/> if killed due to <c>KillScript</c>, cancellation token, or host stop.</param>
public sealed record VivariumScriptResult(int ExitCode, bool TimedOut, bool Cancelled);

/// <summary>Configuration passed to <see cref="VivariumPython.EnsureBundle"/>.</summary>
public sealed class VivariumPythonBundleOptions
{
    /// <summary>Required destination directory where the bundle subdirectory is created.</summary>
    public required string OutputDirectory { get; set; }
    /// <summary>Optional subdirectory name inside <see cref="OutputDirectory"/> (default <c>"python"</c>).</summary>
    public string? OutputSubdirectory { get; set; }
    /// <summary>Optional CPython version string (for example <c>"3.14.11"</c>).</summary>
    public string? Version { get; set; }
    /// <summary>Optional distribution flavor (<c>"standalone"</c> or <c>"embed"</c>).</summary>
    public string? Distribution { get; set; }
    /// <summary>Optional target runtime identifier (for example <c>"win-x64"</c>).</summary>
    public string? RuntimeIdentifier { get; set; }
    /// <summary>Optional archive cache directory override.</summary>
    public string? CacheDirectory { get; set; }
    /// <summary>Optional local archive path extracted instead of downloading.</summary>
    public string? ArchivePath { get; set; }
    /// <summary>Optional custom download URL overriding the built-in manifest.</summary>
    public string? ArchiveUrl { get; set; }
    /// <summary>Optional expected SHA-256 hex digest verifying the downloaded or local archive.</summary>
    public string? ArchiveSha256 { get; set; }
    /// <summary>Optional pip requirement specifications installed into the bundle.</summary>
    public IReadOnlyList<string>? Packages { get; set; }
    /// <summary>Optional path to a <c>requirements.txt</c> file installed into the bundle.</summary>
    public string? RequirementsPath { get; set; }
    /// <summary>Optional local wheelhouse directory passed via <c>--find-links</c>.</summary>
    public string? WheelhouseDirectory { get; set; }
    /// <summary>When <see langword="true"/>, disallows network access during provisioning and install.</summary>
    public bool Offline { get; set; }
}

/// <summary>Result returned by <see cref="VivariumPython.EnsureBundle"/>.</summary>
/// <param name="ExecutablePath">Path to the provisioned bundled Python executable.</param>
/// <param name="CacheHit"><see langword="true"/> when an existing stamped bundle was reused.</param>
public sealed record VivariumPythonBundleResult(string ExecutablePath, bool CacheHit);

/// <summary>Helpers for locating CPython runtimes and provisioning portable Python bundles.</summary>
public static unsafe class VivariumPython
{
    /// <summary>Resolves a usable CPython interpreter or throws if none can be found.</summary>
    /// <param name="preferredPath">Optional explicit interpreter executable path.</param>
    /// <param name="appBaseDirectory">Optional directory checked for a bundled <c>python/</c> runtime.</param>
    /// <returns>Resolved interpreter path and discovery source.</returns>
    public static VivariumPythonResolution Resolve(string? preferredPath = null, string? appBaseDirectory = null)
    {
        byte[]? prefBytes = preferredPath is { Length: > 0 } ? ToUtf8Null(preferredPath) : null;
        byte[]? baseBytes = appBaseDirectory is { Length: > 0 } ? ToUtf8Null(appBaseDirectory) : null;
        fixed (byte* pPref = prefBytes)
        fixed (byte* pBase = baseBytes)
        {
            int status = NativeMethods.PythonResolve(pPref, pBase, out byte* exePtr, out int source);
            NativeMethods.ThrowIfError(status, "vivarium_python_resolve");
            string path = NativeMethods.TakeOwnedUtf8(exePtr);
            return new VivariumPythonResolution(path, (VivariumPythonSource)source);
        }
    }

    /// <summary>Attempts to resolve a usable CPython interpreter without throwing when missing.</summary>
    /// <param name="resolution">Receives the resolved interpreter metadata on success.</param>
    /// <param name="preferredPath">Optional explicit interpreter executable path.</param>
    /// <param name="appBaseDirectory">Optional directory checked for a bundled <c>python/</c> runtime.</param>
    /// <returns><see langword="true"/> if an interpreter was located; otherwise <see langword="false"/>.</returns>
    public static bool TryResolve(
        out VivariumPythonResolution? resolution,
        string? preferredPath = null,
        string? appBaseDirectory = null)
    {
        byte[]? prefBytes = preferredPath is { Length: > 0 } ? ToUtf8Null(preferredPath) : null;
        byte[]? baseBytes = appBaseDirectory is { Length: > 0 } ? ToUtf8Null(appBaseDirectory) : null;
        fixed (byte* pPref = prefBytes)
        fixed (byte* pBase = baseBytes)
        {
            int status = NativeMethods.PythonResolve(pPref, pBase, out byte* exePtr, out int source);
            if (status != VivariumStatus.Ok)
            {
                resolution = null;
                return false;
            }
            resolution = new VivariumPythonResolution(
                NativeMethods.TakeOwnedUtf8(exePtr),
                (VivariumPythonSource)source);
            return true;
        }
    }

    /// <summary>Ensures a portable isolated CPython bundle exists at the configured destination.</summary>
    /// <param name="options">Bundle layout, version, archive source, and package options.</param>
    /// <returns>Path to the bundled Python executable and whether the cache stamp matched.</returns>
    public static VivariumPythonBundleResult EnsureBundle(VivariumPythonBundleOptions options)
    {
        ArgumentNullException.ThrowIfNull(options);
        ArgumentException.ThrowIfNullOrWhiteSpace(options.OutputDirectory);

        List<GCHandle> pins = [];
        try
        {
            // Pin each optional UTF-8 buffer for the duration of the synchronous FFI call.
            byte* PinOpt(string? value)
            {
                if (string.IsNullOrEmpty(value))
                {
                    return null;
                }
                byte[] bytes = ToUtf8Null(value);
                var h = GCHandle.Alloc(bytes, GCHandleType.Pinned);
                pins.Add(h);
                return (byte*)h.AddrOfPinnedObject();
            }

            byte** packagesPtr = null;
            nuint packageCount = 0;
            if (options.Packages is { Count: > 0 } pkgs)
            {
                var ptrs = new nint[pkgs.Count];
                for (int i = 0; i < pkgs.Count; i++)
                {
                    ptrs[i] = (nint)PinOpt(pkgs[i]);
                }
                var arrHandle = GCHandle.Alloc(ptrs, GCHandleType.Pinned);
                pins.Add(arrHandle);
                packagesPtr = (byte**)arrHandle.AddrOfPinnedObject();
                packageCount = (nuint)pkgs.Count;
            }

            var native = new NativePythonBundleOptions
            {
                OutputDir = PinOpt(options.OutputDirectory),
                OutputSubdir = PinOpt(options.OutputSubdirectory),
                Version = PinOpt(options.Version),
                Distribution = PinOpt(options.Distribution),
                Rid = PinOpt(options.RuntimeIdentifier),
                CacheDir = PinOpt(options.CacheDirectory),
                ArchivePath = PinOpt(options.ArchivePath),
                ArchiveUrl = PinOpt(options.ArchiveUrl),
                ArchiveSha256 = PinOpt(options.ArchiveSha256),
                Packages = packagesPtr,
                PackageCount = packageCount,
                RequirementsPath = PinOpt(options.RequirementsPath),
                WheelhouseDir = PinOpt(options.WheelhouseDirectory),
                Offline = options.Offline ? 1 : 0,
            };

            int status = NativeMethods.PythonEnsureBundle(&native, out byte* exePtr, out int cacheHit);
            NativeMethods.ThrowIfError(status, "vivarium_python_ensure_bundle");
            return new VivariumPythonBundleResult(NativeMethods.TakeOwnedUtf8(exePtr), cacheHit != 0);
        }
        finally
        {
            for (int i = 0; i < pins.Count; i++)
            {
                pins[i].Free();
            }
        }
    }

    /// <summary>Exports a Python guest SDK package generated from normalized <c>SchemaIr</c> JSON.</summary>
    /// <param name="schemaJson">UTF-8 <c>SchemaIr</c> JSON string (<c>schemaVersion: "0.1"</c>).</param>
    /// <param name="outputDirectory">Destination directory under which the package folder is created.</param>
    /// <exception cref="ArgumentException">Thrown when either argument is null, empty, or whitespace.</exception>
    /// <exception cref="InvalidOperationException">Thrown when schema validation, codegen, or file output fails.</exception>
    public static void ExportSdk(string schemaJson, string outputDirectory)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(schemaJson);
        ArgumentException.ThrowIfNullOrWhiteSpace(outputDirectory);
        byte[] schemaBytes = ToUtf8Null(schemaJson);
        byte[] outBytes = ToUtf8Null(outputDirectory);
        fixed (byte* pSchema = schemaBytes)
        fixed (byte* pOut = outBytes)
        {
            int status = NativeMethods.PythonExportSdk(pSchema, pOut);
            NativeMethods.ThrowIfError(status, "vivarium_python_export_sdk");
        }
    }

    /// <summary>Encodes a managed string as a NUL-terminated UTF-8 byte array, rejecting embedded NUL bytes.</summary>
    /// <param name="value">Source string.</param>
    /// <returns>NUL-terminated UTF-8 bytes suitable for C string parameters.</returns>
    /// <exception cref="ArgumentException">Thrown when <paramref name="value"/> contains a NUL character.</exception>
    internal static byte[] ToUtf8Null(string value)
    {
        if (value.Contains('\0', StringComparison.Ordinal))
        {
            throw new ArgumentException("String argument must not contain embedded NUL characters.", nameof(value));
        }
        int len = Encoding.UTF8.GetByteCount(value);
        byte[] buf = new byte[len + 1];
        Encoding.UTF8.GetBytes(value, buf);
        buf[len] = 0;
        return buf;
    }

    /// <summary>Encodes a diagnostic message as NUL-terminated UTF-8, replacing embedded NULs with spaces.</summary>
    /// <param name="value">Human-readable message string.</param>
    /// <returns>NUL-terminated UTF-8 bytes safe to pass to native diagnostic APIs.</returns>
    internal static byte[] ToUtf8NullSanitized(string value)
    {
        string clean = value.Contains('\0', StringComparison.Ordinal) ? value.Replace('\0', ' ') : value;
        int len = Encoding.UTF8.GetByteCount(clean);
        byte[] buf = new byte[len + 1];
        Encoding.UTF8.GetBytes(clean, buf);
        buf[len] = 0;
        return buf;
    }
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
    /// <summary>SafeHandle keeping the OS shared-memory mapping pinned until disposal.</summary>
    private readonly VivariumShmPinHandle _pin;
    /// <summary>Base address of the mapped payload region.</summary>
    private readonly nint _ptr;
    /// <summary>Logical byte length of the mapped region.</summary>
    private readonly int _length;

    /// <summary>Wraps a newly pinned native blob handle in a managed disposable view.</summary>
    /// <param name="pinHandle">Raw native pin handle returned by <c>vivarium_ffi</c>.</param>
    /// <param name="ptr">Base payload pointer kept alive by <paramref name="pinHandle"/>.</param>
    /// <param name="length">Logical region size in bytes.</param>
    /// <param name="readOnly">Whether clients treat this buffer as read-only.</param>
    /// <param name="descriptor">Wire descriptor for newly allocated blobs, or null for pinned lookups.</param>
    internal SharedBlob(nint pinHandle, nint ptr, long length, bool readOnly, BlobRef? descriptor)
    {
        _pin = new VivariumShmPinHandle();
        Marshal.InitHandle(_pin, pinHandle);
        _ptr = ptr;
        _length = checked((int)length);
        ReadOnly = readOnly;
        Descriptor = descriptor;
    }

    /// <summary>Wraps a pre-constructed SafeHandle pin in a managed disposable view.</summary>
    /// <param name="pin">Initialized pin handle whose ownership transfers to this instance.</param>
    /// <param name="ptr">Base payload pointer kept alive by <paramref name="pin"/>.</param>
    /// <param name="length">Logical region size in bytes.</param>
    /// <param name="readOnly">Whether clients treat this buffer as read-only.</param>
    /// <param name="descriptor">Wire descriptor for newly allocated blobs, or null for pinned lookups.</param>
    internal SharedBlob(VivariumShmPinHandle pin, nint ptr, long length, bool readOnly, BlobRef? descriptor)
    {
        _pin = pin;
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
    /// <returns>Span aliasing the pinned shared-memory bytes.</returns>
    /// <exception cref="ObjectDisposedException">Thrown if the blob has already been disposed.</exception>
    public Span<byte> AsSpan()
    {
        ObjectDisposedException.ThrowIf(_pin.IsClosed, this);
        return new((void*)_ptr, _length);
    }

    /// <inheritdoc />
    public void Dispose() => _pin.Dispose();
}

/// <summary>Pinned zero-copy typed view over a shared-memory tensor.</summary>
/// <typeparam name="T">Unmanaged scalar element type matching <see cref="TensorRef.Dtype"/>.</typeparam>
/// <remarks>The returned <see cref="Span{T}"/> stays valid only until <see cref="Dispose"/> is called.</remarks>
public sealed unsafe class SharedTensor<T> : IDisposable where T : unmanaged
{
    /// <summary>SafeHandle keeping the OS shared-memory mapping pinned until disposal.</summary>
    private readonly VivariumShmPinHandle _pin;
    /// <summary>Base address of the mapped tensor payload.</summary>
    private readonly nint _ptr;
    /// <summary>Logical payload byte length of the tensor.</summary>
    private readonly int _byteLength;

    /// <summary>Wraps a newly pinned native tensor handle in a typed managed view.</summary>
    /// <param name="pinHandle">Raw native pin handle returned by <c>vivarium_ffi</c>.</param>
    /// <param name="ptr">Base payload pointer kept alive by <paramref name="pinHandle"/>.</param>
    /// <param name="byteLength">Logical tensor payload size in bytes.</param>
    /// <param name="descriptor">Wire descriptor for the allocated tensor, or null.</param>
    internal SharedTensor(nint pinHandle, nint ptr, long byteLength, TensorRef? descriptor)
    {
        _pin = new VivariumShmPinHandle();
        Marshal.InitHandle(_pin, pinHandle);
        _ptr = ptr;
        _byteLength = checked((int)byteLength);
        Descriptor = descriptor;
    }

    /// <summary>Wraps a pre-constructed SafeHandle pin in a typed managed view.</summary>
    /// <param name="pin">Initialized pin handle whose ownership transfers to this instance.</param>
    /// <param name="ptr">Base payload pointer kept alive by <paramref name="pin"/>.</param>
    /// <param name="byteLength">Logical tensor payload size in bytes.</param>
    /// <param name="descriptor">Wire descriptor for the allocated tensor, or null.</param>
    internal SharedTensor(VivariumShmPinHandle pin, nint ptr, long byteLength, TensorRef? descriptor)
    {
        _pin = pin;
        _ptr = ptr;
        _byteLength = checked((int)byteLength);
        Descriptor = descriptor;
    }

    /// <summary>Wire descriptor when newly allocated by the host.</summary>
    public TensorRef? Descriptor { get; }

    /// <summary>Maps unmanaged CLR scalar type <typeparamref name="T"/> to its canonical Vivarium dtype name.</summary>
    /// <returns>Canonical dtype string such as <c>"f32"</c>.</returns>
    /// <exception cref="InvalidOperationException">Thrown when <typeparamref name="T"/> is unsupported.</exception>
    private static string ExpectedDtype()
    {
        if (typeof(T) == typeof(bool)) return "bool";
        if (typeof(T) == typeof(sbyte)) return "i8";
        if (typeof(T) == typeof(byte)) return "u8";
        if (typeof(T) == typeof(short)) return "i16";
        if (typeof(T) == typeof(ushort)) return "u16";
        if (typeof(T) == typeof(int)) return "i32";
        if (typeof(T) == typeof(uint)) return "u32";
        if (typeof(T) == typeof(long)) return "i64";
        if (typeof(T) == typeof(ulong)) return "u64";
        if (typeof(T) == typeof(Half)) return "f16";
        if (typeof(T) == typeof(float)) return "f32";
        if (typeof(T) == typeof(double)) return "f64";
        throw new InvalidOperationException($"Unsupported tensor element type '{typeof(T).Name}'.");
    }

    /// <summary>Validates disposal state, dtype, pointer alignment, and C-contiguous bounds, then returns a zero-copy span.</summary>
    /// <returns>Typed span aliasing the pinned shared-memory tensor payload.</returns>
    /// <exception cref="ObjectDisposedException">Thrown if the tensor has already been disposed.</exception>
    /// <exception cref="InvalidOperationException">Thrown on dtype mismatch, misalignment, or non-contiguous layout.</exception>
    public Span<T> AsSpan()
    {
        ObjectDisposedException.ThrowIf(_pin.IsClosed, this);
        int elemSize = sizeof(T);
        if (((nuint)_ptr % (nuint)elemSize) != 0)
        {
            throw new InvalidOperationException($"Tensor pointer is not aligned to {elemSize} bytes for '{typeof(T).Name}'.");
        }
        int elemCount = _byteLength / elemSize;
        if (Descriptor is { } desc)
        {
            string expected = ExpectedDtype();
            if (!string.Equals(desc.Dtype, expected, StringComparison.Ordinal))
            {
                throw new InvalidOperationException($"Tensor dtype '{desc.Dtype}' does not match '{typeof(T).Name}' ('{expected}').");
            }
            if (desc.Shape.Length != desc.ByteStrides.Length)
            {
                throw new InvalidOperationException("Tensor shape and byteStrides lengths differ.");
            }
            for (int i = 0; i < desc.Shape.Length; i++)
            {
                if (desc.Shape[i] < 0)
                {
                    throw new InvalidOperationException($"Tensor dimension {i} is negative ({desc.Shape[i]}).");
                }
            }
            long count = 1;
            long stride = elemSize;
            for (int i = desc.Shape.Length - 1; i >= 0; i--)
            {
                long dim = desc.Shape[i];
                if (dim < 0)
                {
                    throw new InvalidOperationException($"Tensor dimension {i} is negative ({dim}).");
                }
                if (dim > 1 && desc.ByteStrides[i] != stride)
                {
                    throw new InvalidOperationException("Tensor backing buffer is not C-contiguous.");
                }
                if (dim == 0)
                {
                    count = 0;
                    break;
                }
                checked
                {
                    count *= dim;
                    stride *= dim;
                }
            }
            long neededBytes = checked(count * elemSize);
            if (neededBytes > _byteLength)
            {
                throw new InvalidOperationException("Tensor element count exceeds backing byte length.");
            }
            elemCount = checked((int)count);
        }
        return new((void*)_ptr, elemCount);
    }

    /// <inheritdoc />
    public void Dispose() => _pin.Dispose();
}
