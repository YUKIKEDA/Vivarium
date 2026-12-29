using System.Collections.Concurrent;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Security.Cryptography;
using Vivarium.Abstractions;
using Vivarium.Runtime.Internal;

namespace Vivarium.Runtime.SharedMemory;

/// <summary>
/// Represents a pinned OS shared-memory buffer leased to Python clients via a <see cref="TensorRef"/>.
/// </summary>
public sealed unsafe class VivariumMemoryLease : IDisposable
{
    private readonly MemoryMappedFile _mmf;
    private readonly MemoryMappedViewAccessor _accessor;
    private readonly string? _backingFilePath;
    private byte* _basePtr;
    private int _refCount = 1;
    private int _disposed;

    internal VivariumMemoryLease(
        TensorRef descriptor,
        string? ownerSessionId,
        MemoryMappedFile mmf,
        MemoryMappedViewAccessor accessor,
        string? backingFilePath)
    {
        Descriptor = descriptor;
        OwnerSessionId = ownerSessionId;
        _mmf = mmf;
        _accessor = accessor;
        _backingFilePath = backingFilePath;

        if (descriptor.ByteLength > 0)
        {
            byte* raw = null;
            _accessor.SafeMemoryMappedViewHandle.AcquirePointer(ref raw);
            _basePtr = raw + _accessor.PointerOffset;
        }
    }

    /// <summary>Gets the wire <see cref="TensorRef"/> metadata sent to Python clients.</summary>
    public TensorRef Descriptor { get; }

    /// <summary>Gets the session identifier that owns this lease, or <see langword="null"/> if host-global.</summary>
    public string? OwnerSessionId { get; internal set; }

    /// <summary>
    /// Gets the native memory address of the buffer start for C++ interop.
    /// This property only checks that the lease is not disposed at call entry and does not retain a pin
    /// after returning; callers racing with <see cref="Dispose"/> or release must hold <see cref="Pin"/>.
    /// </summary>
    public nint NativePointer
    {
        get
        {
            ObjectDisposedException.ThrowIf(!TryAddRef(), this);
            try
            {
                return (nint)_basePtr;
            }
            finally
            {
                ReleaseRef();
            }
        }
    }

    /// <summary>
    /// Acquires a scoped reference pin preventing concurrent <see cref="Dispose"/> calls from unmapping
    /// the backing buffer while the caller reads or writes spans or native pointers.
    /// </summary>
    public LeasePin Pin()
    {
        ObjectDisposedException.ThrowIf(!TryAddRef(), this);
        return new LeasePin(this);
    }

    /// <summary>
    /// Returns a zero-copy byte span over the shared-memory region.
    /// This method only checks that the lease is not disposed at call entry and releases its internal
    /// ref before returning; callers racing with <see cref="Dispose"/> or release must hold <see cref="Pin"/>.
    /// </summary>
    public Span<byte> AsByteSpan()
    {
        ObjectDisposedException.ThrowIf(!TryAddRef(), this);
        try
        {
            return CreateByteSpanCore();
        }
        finally
        {
            ReleaseRef();
        }
    }

    /// <summary>
    /// Returns a zero-copy typed span over the shared-memory region.
    /// This method only checks that the lease is not disposed at call entry and releases its internal
    /// ref before returning; callers racing with <see cref="Dispose"/> or release must hold <see cref="Pin"/>.
    /// </summary>
    /// <typeparam name="T">Unmanaged element struct matching <see cref="TensorRef.Dtype"/>.</typeparam>
    public Span<T> AsSpan<T>() where T : unmanaged =>
        MemoryMarshal.Cast<byte, T>(AsByteSpan());

    /// <summary>
    /// Flushes modified shared-memory pages.
    /// </summary>
    public void Flush()
    {
        ObjectDisposedException.ThrowIf(!TryAddRef(), this);
        try
        {
            _accessor.Flush();
        }
        finally
        {
            ReleaseRef();
        }
    }

    /// <inheritdoc />
    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }

        ReleaseRef();
    }

    private Span<byte> CreateByteSpanCore()
    {
        if (Descriptor.ByteLength == 0)
        {
            return Span<byte>.Empty;
        }

        if (Descriptor.ByteLength > int.MaxValue)
        {
            throw new InvalidOperationException("Buffer exceeds Span<byte> maximum length; use NativePointer.");
        }

        return new Span<byte>(_basePtr, (int)Descriptor.ByteLength);
    }

    private bool TryAddRef()
    {
        while (true)
        {
            if (Volatile.Read(ref _disposed) != 0)
            {
                return false;
            }

            int current = Volatile.Read(ref _refCount);
            if (current <= 0)
            {
                return false;
            }

            if (Interlocked.CompareExchange(ref _refCount, current + 1, current) == current)
            {
                if (Volatile.Read(ref _disposed) != 0)
                {
                    ReleaseRef();
                    return false;
                }

                return true;
            }
        }
    }

    private void ReleaseRef()
    {
        if (Interlocked.Decrement(ref _refCount) != 0)
        {
            return;
        }

        if (_basePtr != null)
        {
            _accessor.SafeMemoryMappedViewHandle.ReleasePointer();
            _basePtr = null;
        }

        _accessor.Dispose();
        _mmf.Dispose();

        if (_backingFilePath is not null)
        {
            try
            {
                if (File.Exists(_backingFilePath))
                {
                    File.Delete(_backingFilePath);
                }
            }
            catch (IOException)
            {
                // Best-effort unlink if a client process has not yet closed its descriptor.
            }
        }
    }

    /// <summary>
    /// Scoped reference pin that keeps a <see cref="VivariumMemoryLease"/> mapped until disposed.
    /// </summary>
    public struct LeasePin : IDisposable
    {
        private VivariumMemoryLease? _lease;

        internal LeasePin(VivariumMemoryLease lease)
        {
            _lease = lease;
        }

        /// <summary>Gets the native memory address of the pinned buffer.</summary>
        public nint NativePointer
        {
            get
            {
                VivariumMemoryLease lease = _lease ?? throw new ObjectDisposedException(nameof(LeasePin));
                return (nint)lease._basePtr;
            }
        }

        /// <summary>Returns a zero-copy byte span valid until this pin is disposed.</summary>
        public Span<byte> AsByteSpan()
        {
            VivariumMemoryLease lease = _lease ?? throw new ObjectDisposedException(nameof(LeasePin));
            return lease.CreateByteSpanCore();
        }

        /// <summary>Returns a zero-copy typed span valid until this pin is disposed.</summary>
        public Span<T> AsSpan<T>() where T : unmanaged =>
            MemoryMarshal.Cast<byte, T>(AsByteSpan());

        /// <summary>Releases this pin reference, unmapping the lease if it was the last active reference.</summary>
        public void Dispose()
        {
            Interlocked.Exchange(ref _lease, null)?.ReleaseRef();
        }
    }
}

/// <summary>
/// Manages OS shared-memory tensor allocations (<see cref="MemoryMappedFile"/> / <c>/dev/shm</c>) and deterministic lease cleanup.
/// </summary>
public sealed class VivariumSharedMemoryArena : IDisposable
{
    private readonly ConcurrentDictionary<string, VivariumMemoryLease> _leases = new(StringComparer.Ordinal);
    private readonly object _quotaLock = new();
    private readonly Dictionary<string, long> _sessionAllocatedBytes = new(StringComparer.Ordinal);
    private readonly AsyncLocal<string?> _ambientOwnerSessionId = new();
    private readonly string _backingDirectory;
    private readonly bool _preferWindowsNamedMappings;
    private readonly long _maxBytesPerSession;
    private readonly long _maxTotalBytes;
    private readonly Action<string, string?>? _onQuotaExceeded;
    private long _totalAllocatedBytes;
    private int _disposed;

    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumSharedMemoryArena"/> class.
    /// </summary>
    /// <param name="backingDirectory">Optional directory for file-backed shared memory on Unix/fallback.</param>
    /// <param name="preferWindowsNamedMappings">Whether to use non-file-backed <c>Local\</c> named mappings on Windows.</param>
    /// <param name="maxBytesPerSession">Maximum active shared-memory bytes allowed per session (0 or less disables).</param>
    /// <param name="maxTotalBytes">Maximum active shared-memory bytes allowed across the arena (0 or less disables).</param>
    /// <param name="onQuotaExceeded">Optional callback notified when an allocation exceeds a quota.</param>
    public VivariumSharedMemoryArena(
        string? backingDirectory = null,
        bool preferWindowsNamedMappings = true,
        long maxBytesPerSession = 512L * 1024 * 1024,
        long maxTotalBytes = 1024L * 1024 * 1024,
        Action<string, string?>? onQuotaExceeded = null)
    {
        _preferWindowsNamedMappings = preferWindowsNamedMappings;
        _maxBytesPerSession = maxBytesPerSession;
        _maxTotalBytes = maxTotalBytes;
        _onQuotaExceeded = onQuotaExceeded;
        _backingDirectory = ResolveBackingDirectory(backingDirectory);
        if (!OperatingSystem.IsWindows())
        {
            bool useExistingCustomDirectory =
                !string.IsNullOrWhiteSpace(backingDirectory) && Directory.Exists(_backingDirectory);
            if (!useExistingCustomDirectory)
            {
                UnixDirectorySecurity.EnsureSecureDirectory(_backingDirectory);
            }
        }
        else
        {
            Directory.CreateDirectory(_backingDirectory);
        }
    }

    /// <summary>Gets the count of currently active shared-memory leases.</summary>
    public int ActiveLeaseCount => _leases.Count;

    /// <summary>Gets the total active shared-memory payload bytes tracked by this arena.</summary>
    public long TotalAllocatedBytes
    {
        get
        {
            lock (_quotaLock)
            {
                return _totalAllocatedBytes;
            }
        }
    }

    /// <summary>
    /// Scopes allocations performed inside the current async execution flow to <paramref name="sessionId"/>.
    /// </summary>
    internal IDisposable BeginSessionScope(string sessionId)
    {
        string? previous = _ambientOwnerSessionId.Value;
        _ambientOwnerSessionId.Value = sessionId;
        return new SessionScope(_ambientOwnerSessionId, previous);
    }

    /// <summary>
    /// Allocates a new zero-initialized shared-memory tensor buffer and registers its lease.
    /// </summary>
    /// <param name="dtype">Canonical dtype (<c>f32</c>, <c>f64</c>, <c>i32</c>, <c>i64</c>, <c>u8</c>, <c>u16</c>).</param>
    /// <param name="shape">Tensor dimensions.</param>
    /// <param name="clientReadOnly">Whether Python clients must treat the buffer as read-only.</param>
    /// <param name="ownerSessionId">
    /// Optional owning session ID for automatic disconnect cleanup.
    /// When <see langword="null"/>, defaults to the active RPC session ID if called inside a host dispatch scope.
    /// </param>
    /// <returns>The pinned <see cref="VivariumMemoryLease"/>.</returns>
    public VivariumMemoryLease Allocate(
        string dtype,
        int[] shape,
        bool clientReadOnly = true,
        string? ownerSessionId = null)
    {
        ObjectDisposedException.ThrowIf(_disposed != 0, this);
        ArgumentNullException.ThrowIfNull(shape);

        long byteLength = TensorRef.ComputeByteLength(dtype, shape);
        long mapCapacity = Math.Max(byteLength, 64L);
        string? effectiveOwnerSessionId = ownerSessionId ?? _ambientOwnerSessionId.Value;
        ReserveQuota(byteLength, effectiveOwnerSessionId);
        bool quotaReserved = true;

        string leaseId = Convert.ToHexString(RandomNumberGenerator.GetBytes(12)).ToLowerInvariant();
        int pid = Environment.ProcessId;

        MemoryMappedFile? mmf = null;
        FileStream? fs = null;
        MemoryMappedViewAccessor? accessor = null;
        VivariumMemoryLease? lease = null;
        string mapKind;
        string mapPath;
        string? backingFile = null;

        try
        {
            if (OperatingSystem.IsWindows() && _preferWindowsNamedMappings)
            {
                mapKind = TensorRef.KindWindowsNamed;
                mapPath = $"Local\\vivarium_shm_{pid}_{leaseId}";
                mmf = CreateWindowsNamedMapping(mapPath, mapCapacity);
            }
            else
            {
                mapKind = TensorRef.KindFile;
                backingFile = Path.Combine(_backingDirectory, $"vivarium_shm_{pid}_{leaseId}.bin");
                mapPath = backingFile;

                var streamOptions = new FileStreamOptions
                {
                    Mode = FileMode.CreateNew,
                    Access = FileAccess.ReadWrite,
                    Share = FileShare.ReadWrite | FileShare.Delete,
                };
                if (!OperatingSystem.IsWindows())
                {
                    streamOptions.UnixCreateMode = UnixFileMode.UserRead | UnixFileMode.UserWrite;
                }

                fs = new FileStream(backingFile, streamOptions);

                fs.SetLength(mapCapacity);
                mmf = MemoryMappedFile.CreateFromFile(
                    fs,
                    mapName: null,
                    capacity: mapCapacity,
                    access: MemoryMappedFileAccess.ReadWrite,
                    inheritability: HandleInheritability.None,
                    leaveOpen: false);
                fs = null;
            }

            accessor = mmf.CreateViewAccessor(0, mapCapacity, MemoryMappedFileAccess.ReadWrite);
            var descriptor = new TensorRef(
                leaseId: leaseId,
                mapKind: mapKind,
                mapPath: mapPath,
                offsetBytes: 0,
                byteLength: byteLength,
                dtype: dtype,
                shape: (int[])shape.Clone(),
                readOnly: clientReadOnly);

            lease = new VivariumMemoryLease(descriptor, effectiveOwnerSessionId, mmf, accessor, backingFile);
            accessor = null;
            mmf = null;

            // Newly created paging-file mappings (MemoryMappedFile.CreateNew) and newly created
            // files extended via SetLength are guaranteed zero-initialized by the OS kernel without
            // eagerly faulting every page in user space.
            _leases[leaseId] = lease;
            quotaReserved = false;
            return lease;
        }
        catch
        {
            if (quotaReserved)
            {
                ReleaseQuota(byteLength, effectiveOwnerSessionId);
            }

            if (lease is not null)
            {
                lease.Dispose();
            }
            else
            {
                accessor?.Dispose();
                mmf?.Dispose();
                fs?.Dispose();
                if (backingFile is not null)
                {
                    try
                    {
                        if (File.Exists(backingFile))
                        {
                            File.Delete(backingFile);
                        }
                    }
                    catch (IOException)
                    {
                    }
                }
            }

            throw;
        }
    }

    /// <summary>
    /// Zero-initializes a native buffer of arbitrary 64-bit length in <see cref="Span{T}"/>-sized chunks.
    /// </summary>
    internal static unsafe void ClearBuffer(byte* ptr, long byteLength, int maxChunkSize = 1024 * 1024 * 1024)
    {
        if (ptr == null || byteLength <= 0)
        {
            return;
        }

        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(maxChunkSize);
        long offset = 0;
        while (offset < byteLength)
        {
            int chunk = (int)Math.Min(byteLength - offset, maxChunkSize);
            new Span<byte>(ptr + offset, chunk).Clear();
            offset += chunk;
        }
    }

    /// <summary>
    /// Allocates a shared-memory tensor and copies <paramref name="source"/> elements into it.
    /// </summary>
    public VivariumMemoryLease CreateFromSpan<T>(
        ReadOnlySpan<T> source,
        string dtype,
        int[] shape,
        bool clientReadOnly = true,
        string? ownerSessionId = null)
        where T : unmanaged
    {
        VivariumMemoryLease lease = Allocate(dtype, shape, clientReadOnly, ownerSessionId);
        try
        {
            using VivariumMemoryLease.LeasePin pin = lease.Pin();
            Span<T> dest = pin.AsSpan<T>();
            if (source.Length != dest.Length)
            {
                throw new ArgumentException(
                    $"Source span length ({source.Length}) does not match tensor element count ({dest.Length}).",
                    nameof(source));
            }

            source.CopyTo(dest);
            lease.Flush();
            return lease;
        }
        catch
        {
            if (_leases.TryRemove(lease.Descriptor.LeaseId, out VivariumMemoryLease? removed))
            {
                ReleaseQuota(removed.Descriptor.ByteLength, removed.OwnerSessionId);
                removed.Dispose();
            }
            else
            {
                lease.Dispose();
            }

            throw;
        }
    }

    /// <summary>
    /// Looks up an active lease by its <paramref name="leaseId"/>.
    /// </summary>
    public bool TryGetLease(string leaseId, out VivariumMemoryLease? lease) =>
        _leases.TryGetValue(leaseId, out lease);

    /// <summary>
    /// Releases and disposes a shared-memory lease by ID.
    /// </summary>
    public bool Release(string leaseId)
    {
        if (_leases.TryRemove(leaseId, out VivariumMemoryLease? lease))
        {
            ReleaseQuota(lease.Descriptor.ByteLength, lease.OwnerSessionId);
            lease.Dispose();
            return true;
        }

        return false;
    }

    /// <summary>
    /// Releases a shared-memory lease on behalf of <paramref name="sessionId"/>.
    /// Leases bound to a different non-null <see cref="VivariumMemoryLease.OwnerSessionId"/> are rejected.
    /// </summary>
    public bool ReleaseForSession(string leaseId, string sessionId)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(leaseId);
        ArgumentException.ThrowIfNullOrWhiteSpace(sessionId);

        if (!_leases.TryGetValue(leaseId, out VivariumMemoryLease? lease))
        {
            return false;
        }

        if (lease.OwnerSessionId is not null &&
            !string.Equals(lease.OwnerSessionId, sessionId, StringComparison.Ordinal))
        {
            throw new VivariumSharedMemoryException(
                $"Shared-memory lease '{leaseId}' is owned by another session.");
        }

        var pair = new KeyValuePair<string, VivariumMemoryLease>(leaseId, lease);
        if (((ICollection<KeyValuePair<string, VivariumMemoryLease>>)_leases).Remove(pair))
        {
            ReleaseQuota(lease.Descriptor.ByteLength, lease.OwnerSessionId);
            lease.Dispose();
            return true;
        }

        return false;
    }

    /// <summary>
    /// Releases all leases associated with a disconnected client session.
    /// </summary>
    public int ReleaseSessionLeases(string sessionId)
    {
        int count = 0;
        foreach (KeyValuePair<string, VivariumMemoryLease> kv in _leases)
        {
            if (string.Equals(kv.Value.OwnerSessionId, sessionId, StringComparison.Ordinal) &&
                _leases.TryRemove(kv.Key, out VivariumMemoryLease? removed))
            {
                ReleaseQuota(removed.Descriptor.ByteLength, removed.OwnerSessionId);
                removed.Dispose();
                count++;
            }
        }

        return count;
    }

    /// <inheritdoc />
    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }

        foreach (KeyValuePair<string, VivariumMemoryLease> kv in _leases)
        {
            if (_leases.TryRemove(kv.Key, out VivariumMemoryLease? lease))
            {
                ReleaseQuota(lease.Descriptor.ByteLength, lease.OwnerSessionId);
                lease.Dispose();
            }
        }
    }

    private void ReserveQuota(long byteLength, string? ownerSessionId)
    {
        if (byteLength <= 0)
        {
            return;
        }

        lock (_quotaLock)
        {
            if (_maxTotalBytes > 0 && _totalAllocatedBytes + byteLength > _maxTotalBytes)
            {
                string msg =
                    $"Shared-memory allocation of {byteLength} bytes would exceed host quota " +
                    $"({_totalAllocatedBytes}/{_maxTotalBytes} bytes used).";
                _onQuotaExceeded?.Invoke(msg, ownerSessionId);
                throw new VivariumSharedMemoryException(msg);
            }

            long sessionUsed = 0;
            if (ownerSessionId is not null)
            {
                _sessionAllocatedBytes.TryGetValue(ownerSessionId, out sessionUsed);
                if (_maxBytesPerSession > 0 && sessionUsed + byteLength > _maxBytesPerSession)
                {
                    string msg =
                        $"Shared-memory allocation of {byteLength} bytes would exceed per-session quota " +
                        $"({sessionUsed}/{_maxBytesPerSession} bytes used for session '{ownerSessionId}').";
                    _onQuotaExceeded?.Invoke(msg, ownerSessionId);
                    throw new VivariumSharedMemoryException(msg);
                }
            }

            _totalAllocatedBytes += byteLength;
            if (ownerSessionId is not null)
            {
                _sessionAllocatedBytes[ownerSessionId] = sessionUsed + byteLength;
            }
        }
    }

    private void ReleaseQuota(long byteLength, string? ownerSessionId)
    {
        if (byteLength <= 0)
        {
            return;
        }

        lock (_quotaLock)
        {
            _totalAllocatedBytes = Math.Max(0, _totalAllocatedBytes - byteLength);
            if (ownerSessionId is not null && _sessionAllocatedBytes.TryGetValue(ownerSessionId, out long used))
            {
                long next = used - byteLength;
                if (next <= 0)
                {
                    _sessionAllocatedBytes.Remove(ownerSessionId);
                }
                else
                {
                    _sessionAllocatedBytes[ownerSessionId] = next;
                }
            }
        }
    }

    [SupportedOSPlatform("windows")]
    private static MemoryMappedFile CreateWindowsNamedMapping(string mapName, long capacity) =>
        MemoryMappedFile.CreateNew(mapName, capacity, MemoryMappedFileAccess.ReadWrite);

    private static string ResolveBackingDirectory(string? customDir)
    {
        if (!string.IsNullOrWhiteSpace(customDir))
        {
            return customDir;
        }

        if (OperatingSystem.IsLinux() && Directory.Exists("/dev/shm"))
        {
            string uid = Environment.UserName;
            return Path.Combine("/dev/shm", $"vivarium-{uid}");
        }

        string? xdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        if (!string.IsNullOrWhiteSpace(xdg) && Directory.Exists(xdg))
        {
            return Path.Combine(xdg, "vivarium-shm");
        }

        return Path.Combine(Path.GetTempPath(), $"vivarium-shm-{Environment.UserName}");
    }

    private sealed class SessionScope(AsyncLocal<string?> slot, string? previous) : IDisposable
    {
        private int _disposed;

        public void Dispose()
        {
            if (Interlocked.Exchange(ref _disposed, 1) == 0)
            {
                slot.Value = previous;
            }
        }
    }
}
