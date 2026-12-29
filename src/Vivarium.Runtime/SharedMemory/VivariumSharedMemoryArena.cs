using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
using Vivarium.Abstractions;
using Vivarium.Runtime.Native;

namespace Vivarium.Runtime.SharedMemory;

/// <summary>
/// Represents a pinned OS shared-memory buffer leased to Python clients via a <see cref="TensorRef"/>.
/// </summary>
public sealed unsafe class VivariumMemoryLease : IDisposable
{
    private readonly LeaseSafeHandle _handle;
    private int _disposed;

    internal VivariumMemoryLease(nint nativeLeaseHandle)
    {
        _handle = new LeaseSafeHandle(nativeLeaseHandle);
        VivariumCoreNative.ThrowIfFailed(
            VivariumCoreNative.vivarium_shm_lease_get_info(nativeLeaseHandle, out VivariumCoreNative.ShmLeaseInfo info));
        try
        {
            string leaseId = VivariumCoreNative.PtrToUtf8String(info.LeaseId);
            string mapKind = VivariumCoreNative.PtrToUtf8String(info.MapKind);
            string mapPath = VivariumCoreNative.PtrToUtf8String(info.MapPath);
            string dtype = VivariumCoreNative.PtrToUtf8String(info.Dtype);
            int[] shape = info.ShapeRank > 0 && info.Shape != null
                ? new ReadOnlySpan<int>(info.Shape, checked((int)info.ShapeRank)).ToArray()
                : [];

            OwnerSessionId = VivariumCoreNative.PtrToNullableUtf8String(info.OwnerSessionId);
            Descriptor = new TensorRef(
                leaseId: leaseId,
                mapKind: mapKind,
                mapPath: mapPath,
                offsetBytes: info.OffsetBytes,
                byteLength: info.ByteLength,
                dtype: dtype,
                shape: shape,
                readOnly: info.ReadOnly != 0);
        }
        finally
        {
            VivariumCoreNative.vivarium_shm_lease_info_free(ref info);
        }
    }

    /// <summary>Gets the wire <see cref="TensorRef"/> metadata sent to Python clients.</summary>
    public TensorRef Descriptor { get; }

    /// <summary>Gets the session identifier that owns this lease, or <see langword="null"/> if host-global.</summary>
    public string? OwnerSessionId { get; }

    /// <summary>
    /// Gets the native memory address of the buffer start for C++ interop.
    /// This property only checks that the lease is not disposed at call entry and does not retain a pin
    /// after returning; callers racing with <see cref="Dispose"/> or release must hold <see cref="Pin"/>.
    /// </summary>
    public nint NativePointer
    {
        get
        {
            ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
            bool added = false;
            try
            {
                _handle.DangerousAddRef(ref added);
                int status = VivariumCoreNative.vivarium_shm_lease_get_base_ptr(_handle.DangerousGetHandle(), out nint ptr);
                VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumMemoryLease));
                return ptr;
            }
            finally
            {
                if (added)
                {
                    _handle.DangerousRelease();
                }
            }
        }
    }

    /// <summary>
    /// Acquires a scoped reference pin preventing concurrent <see cref="Dispose"/> calls from unmapping
    /// the backing buffer while the caller reads or writes spans or native pointers.
    /// </summary>
    public LeasePin Pin()
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        bool added = false;
        try
        {
            _handle.DangerousAddRef(ref added);
            int status = VivariumCoreNative.vivarium_shm_lease_pin(
                _handle.DangerousGetHandle(),
                out nint pinHandle,
                out nint ptr,
                out nuint byteLength);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumMemoryLease));
            return new LeasePin(pinHandle, ptr, (long)byteLength);
        }
        finally
        {
            if (added)
            {
                _handle.DangerousRelease();
            }
        }
    }

    /// <summary>
    /// Returns a zero-copy byte span over the shared-memory region.
    /// This method only checks that the lease is not disposed at call entry and releases its internal
    /// ref before returning; callers racing with <see cref="Dispose"/> or release must hold <see cref="Pin"/>.
    /// </summary>
    public Span<byte> AsByteSpan()
    {
        nint ptr = NativePointer;
        return CreateByteSpan(ptr, Descriptor.ByteLength);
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
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        bool added = false;
        try
        {
            _handle.DangerousAddRef(ref added);
            int status = VivariumCoreNative.vivarium_shm_lease_flush(_handle.DangerousGetHandle());
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumMemoryLease));
        }
        finally
        {
            if (added)
            {
                _handle.DangerousRelease();
            }
        }
    }

    /// <inheritdoc />
    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }

        bool added = false;
        try
        {
            if (!_handle.IsClosed && !_handle.IsInvalid)
            {
                _handle.DangerousAddRef(ref added);
                VivariumCoreNative.vivarium_shm_lease_dispose(_handle.DangerousGetHandle());
            }
        }
        catch (ObjectDisposedException)
        {
        }
        finally
        {
            if (added)
            {
                _handle.DangerousRelease();
            }

            _handle.Dispose();
        }
    }

    private static Span<byte> CreateByteSpan(nint ptr, long byteLength)
    {
        if (byteLength == 0)
        {
            return Span<byte>.Empty;
        }

        if (byteLength > int.MaxValue)
        {
            throw new InvalidOperationException("Buffer exceeds Span<byte> maximum length; use NativePointer.");
        }

        return new Span<byte>((void*)ptr, (int)byteLength);
    }

    private sealed class LeaseSafeHandle : SafeHandleZeroOrMinusOneIsInvalid
    {
        public LeaseSafeHandle(nint handle) : base(ownsHandle: true)
        {
            SetHandle(handle);
        }

        protected override bool ReleaseHandle()
        {
            // Destroy only the handle wrapper so temporary lookup handles never unmap active arena leases.
            VivariumCoreNative.vivarium_shm_lease_destroy_handle(handle);
            return true;
        }
    }

    /// <summary>
    /// Scoped reference pin that keeps a <see cref="VivariumMemoryLease"/> mapped until disposed.
    /// </summary>
    public struct LeasePin : IDisposable
    {
        private nint _pinHandle;
        private nint _basePtr;
        private long _byteLength;

        internal LeasePin(nint pinHandle, nint basePtr, long byteLength)
        {
            _pinHandle = pinHandle;
            _basePtr = basePtr;
            _byteLength = byteLength;
        }

        /// <summary>Gets the native memory address of the pinned buffer.</summary>
        public nint NativePointer
        {
            get
            {
                if (_pinHandle == nint.Zero)
                {
                    throw new ObjectDisposedException(nameof(LeasePin));
                }

                return _basePtr;
            }
        }

        /// <summary>Returns a zero-copy byte span valid until this pin is disposed.</summary>
        public Span<byte> AsByteSpan()
        {
            if (_pinHandle == nint.Zero)
            {
                throw new ObjectDisposedException(nameof(LeasePin));
            }

            return CreateByteSpan(_basePtr, _byteLength);
        }

        /// <summary>Returns a zero-copy typed span valid until this pin is disposed.</summary>
        public Span<T> AsSpan<T>() where T : unmanaged =>
            MemoryMarshal.Cast<byte, T>(AsByteSpan());

        /// <summary>Releases this pin reference, unmapping the lease if it was the last active reference.</summary>
        public void Dispose()
        {
            nint handle = Interlocked.Exchange(ref _pinHandle, nint.Zero);
            if (handle != nint.Zero)
            {
                _basePtr = nint.Zero;
                _byteLength = 0;
                VivariumCoreNative.vivarium_shm_pin_destroy(handle);
            }
        }
    }
}

/// <summary>
/// Manages OS shared-memory tensor allocations and deterministic lease cleanup via the shared <c>vivarium_core</c> arena.
/// </summary>
public sealed unsafe class VivariumSharedMemoryArena : IDisposable
{
    private readonly ArenaSafeHandle? _ownedArenaHandle;
    private readonly VivariumCoreNative.HostSafeHandle? _ownerHostHandle;
    private readonly nint _arenaPtr;
    private readonly AsyncLocal<string?> _ambientOwnerSessionId = new();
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
        GCHandle quotaCallbackHandle = default;
        delegate* unmanaged[Cdecl]<void*, byte*, byte*, void> quotaCb = null;
        void* userData = null;

        if (onQuotaExceeded is not null)
        {
            quotaCallbackHandle = GCHandle.Alloc(onQuotaExceeded);
            quotaCb = &OnQuotaExceededCallback;
            userData = (void*)GCHandle.ToIntPtr(quotaCallbackHandle);
        }

        try
        {
            nuint perSession = maxBytesPerSession > 0 ? (nuint)maxBytesPerSession : 0;
            nuint total = maxTotalBytes > 0 ? (nuint)maxTotalBytes : 0;
            string? effectiveBackingDir = string.IsNullOrWhiteSpace(backingDirectory) ? null : backingDirectory;
            int status = VivariumCoreNative.vivarium_shm_arena_create(
                effectiveBackingDir,
                VivariumCoreNative.GetManagedUnixXdgRuntimeDir(),
                preferWindowsNamedMappings ? 1 : 0,
                perSession,
                total,
                quotaCb,
                userData,
                out nint rawArena);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumSharedMemoryArena));
            _ownedArenaHandle = new ArenaSafeHandle(rawArena, quotaCallbackHandle);
            _arenaPtr = rawArena;
        }
        catch
        {
            if (quotaCallbackHandle.IsAllocated)
            {
                quotaCallbackHandle.Free();
            }

            throw;
        }
    }

    internal VivariumSharedMemoryArena(VivariumCoreNative.HostSafeHandle ownerHostHandle, nint borrowedArenaHandle)
    {
        _ownerHostHandle = ownerHostHandle;
        _arenaPtr = borrowedArenaHandle;
    }

    /// <summary>Gets the count of currently active shared-memory leases.</summary>
    public int ActiveLeaseCount
    {
        get
        {
            if (Volatile.Read(ref _disposed) != 0 || _arenaPtr == nint.Zero)
            {
                return 0;
            }

            return WithLifetimeGuard(arena =>
            {
                int status = VivariumCoreNative.vivarium_shm_arena_active_lease_count(arena, out nuint count);
                return status == VivariumCoreNative.Ok ? checked((int)count) : 0;
            }, disposedFallback: 0);
        }
    }

    /// <summary>Gets the total active shared-memory payload bytes tracked by this arena.</summary>
    public long TotalAllocatedBytes
    {
        get
        {
            if (Volatile.Read(ref _disposed) != 0 || _arenaPtr == nint.Zero)
            {
                return 0;
            }

            return WithLifetimeGuard(arena =>
            {
                int status = VivariumCoreNative.vivarium_shm_arena_total_allocated_bytes(arena, out nuint bytes);
                return status == VivariumCoreNative.Ok ? checked((long)bytes) : 0;
            }, disposedFallback: 0L);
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
    /// When <see langword="null"/> or whitespace, defaults to the active RPC session ID if called inside a host dispatch scope.
    /// </param>
    /// <returns>The pinned <see cref="VivariumMemoryLease"/>.</returns>
    public VivariumMemoryLease Allocate(
        string dtype,
        int[] shape,
        bool clientReadOnly = true,
        string? ownerSessionId = null)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        ArgumentNullException.ThrowIfNull(shape);
        _ = TensorRef.ComputeByteLength(dtype, shape);

        string? effectiveOwnerSessionId = string.IsNullOrWhiteSpace(ownerSessionId)
            ? _ambientOwnerSessionId.Value
            : ownerSessionId;
        return WithLifetimeGuard(arena =>
        {
            fixed (int* shapePtr = shape)
            {
                int status = VivariumCoreNative.vivarium_shm_arena_allocate(
                    arena,
                    dtype,
                    shape.Length > 0 ? shapePtr : null,
                    (nuint)shape.Length,
                    clientReadOnly ? 1 : 0,
                    effectiveOwnerSessionId,
                    out nint leaseHandle);
                VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumSharedMemoryArena));
                return new VivariumMemoryLease(leaseHandle);
            }
        });
    }

    /// <summary>
    /// Zero-initializes a native buffer of arbitrary 64-bit length in <see cref="Span{T}"/>-sized chunks.
    /// </summary>
    internal static void ClearBuffer(byte* ptr, long byteLength, int maxChunkSize = 1024 * 1024 * 1024)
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
            Release(lease.Descriptor.LeaseId);
            lease.Dispose();
            throw;
        }
    }

    /// <summary>
    /// Looks up an active lease by its <paramref name="leaseId"/>.
    /// </summary>
    public bool TryGetLease(string leaseId, out VivariumMemoryLease? lease)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        ArgumentException.ThrowIfNullOrEmpty(leaseId);
        nint handle = WithLifetimeGuard(arena =>
        {
            int status = VivariumCoreNative.vivarium_shm_arena_try_get_lease(arena, leaseId, out nint found);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumSharedMemoryArena));
            return found;
        });
        if (handle == nint.Zero)
        {
            lease = null;
            return false;
        }

        lease = new VivariumMemoryLease(handle);
        return true;
    }

    /// <summary>
    /// Releases and disposes a shared-memory lease by ID.
    /// </summary>
    public bool Release(string leaseId)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        ArgumentNullException.ThrowIfNull(leaseId);
        return WithLifetimeGuard(arena =>
        {
            int status = VivariumCoreNative.vivarium_shm_arena_release(arena, leaseId, out int released);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumSharedMemoryArena));
            return released != 0;
        });
    }

    /// <summary>
    /// Releases a shared-memory lease on behalf of <paramref name="sessionId"/>.
    /// Leases bound to a different non-null <see cref="VivariumMemoryLease.OwnerSessionId"/> are rejected.
    /// </summary>
    public bool ReleaseForSession(string leaseId, string sessionId)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        ArgumentException.ThrowIfNullOrWhiteSpace(leaseId);
        ArgumentException.ThrowIfNullOrWhiteSpace(sessionId);
        return WithLifetimeGuard(arena =>
        {
            int status = VivariumCoreNative.vivarium_shm_arena_release_for_session(arena, leaseId, sessionId, out int released);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumSharedMemoryArena));
            return released != 0;
        });
    }

    /// <summary>
    /// Releases all leases associated with a disconnected client session.
    /// </summary>
    public int ReleaseSessionLeases(string sessionId)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        ArgumentNullException.ThrowIfNull(sessionId);
        return WithLifetimeGuard(arena =>
        {
            int status = VivariumCoreNative.vivarium_shm_arena_release_session_leases(arena, sessionId, out nuint count);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumSharedMemoryArena));
            return checked((int)count);
        });
    }

    /// <inheritdoc />
    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }

        if (_ownedArenaHandle is not null)
        {
            bool added = false;
            try
            {
                if (!_ownedArenaHandle.IsClosed && !_ownedArenaHandle.IsInvalid)
                {
                    _ownedArenaHandle.DangerousAddRef(ref added);
                    VivariumCoreNative.vivarium_shm_arena_dispose(_ownedArenaHandle.DangerousGetHandle());
                }
            }
            catch (ObjectDisposedException)
            {
            }
            finally
            {
                if (added)
                {
                    _ownedArenaHandle.DangerousRelease();
                }

                _ownedArenaHandle.Dispose();
            }
        }
    }

    private T WithLifetimeGuard<T>(Func<nint, T> action)
    {
        SafeHandle? guard = (SafeHandle?)_ownedArenaHandle ?? _ownerHostHandle;
        ObjectDisposedException.ThrowIf(guard is null || guard.IsClosed || guard.IsInvalid, this);

        bool added = false;
        try
        {
            guard.DangerousAddRef(ref added);
            ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);

            return action(_arenaPtr);
        }
        finally
        {
            if (added)
            {
                guard.DangerousRelease();
            }
        }
    }

    private T WithLifetimeGuard<T>(Func<nint, T> action, T disposedFallback)
    {
        try
        {
            return WithLifetimeGuard(action);
        }
        catch (ObjectDisposedException)
        {
            return disposedFallback;
        }
    }

    private sealed class ArenaSafeHandle : SafeHandleZeroOrMinusOneIsInvalid
    {
        private GCHandle _quotaCallbackHandle;

        public ArenaSafeHandle(nint arenaHandle, GCHandle quotaCallbackHandle)
            : base(ownsHandle: true)
        {
            SetHandle(arenaHandle);
            _quotaCallbackHandle = quotaCallbackHandle;
        }

        protected override bool ReleaseHandle()
        {
            VivariumCoreNative.vivarium_shm_arena_dispose(handle);
            VivariumCoreNative.vivarium_shm_arena_destroy(handle);
            if (_quotaCallbackHandle.IsAllocated)
            {
                _quotaCallbackHandle.Free();
            }

            return true;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnQuotaExceededCallback(void* userData, byte* message, byte* ownerSessionId)
    {
        if (userData == null)
        {
            return;
        }

        try
        {
            var handle = GCHandle.FromIntPtr((nint)userData);
            if (handle.Target is Action<string, string?> callback)
            {
                callback(
                    VivariumCoreNative.PtrToUtf8String(message),
                    VivariumCoreNative.PtrToNullableUtf8String(ownerSessionId));
            }
        }
        catch
        {
            // Native diagnostic callback must never propagate managed exceptions across C ABI.
        }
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
