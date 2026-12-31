using System.Reflection;
using System.Runtime.InteropServices;

namespace Vivarium;

/// <summary>Numeric status codes returned by <c>vivarium_ffi</c> entry points.</summary>
internal static class VivariumStatus
{
    /// <summary>Indicates the native call succeeded.</summary>
    public const int Ok = 0;
    /// <summary>Indicates an argument was null, malformed, or out of range.</summary>
    public const int InvalidArgument = 1;
    /// <summary>Indicates the requested entity or active request was not found.</summary>
    public const int NotFound = 3;
}

/// <summary>Event discriminant values stored in <see cref="NativeEvent.Kind"/>.</summary>
internal static class VivariumEventKind
{
    /// <summary>No event arrived before the poll timeout expired.</summary>
    public const int None = 0;
    /// <summary>Incoming JSON-RPC command or query awaiting a reply.</summary>
    public const int Request = 1;
    /// <summary>Cooperative cancellation notification targeting <see cref="NativeEvent.ReqId"/>.</summary>
    public const int Cancel = 2;
    /// <summary>Start of a batch or interactive transaction scope.</summary>
    public const int TxBegin = 3;
    /// <summary>Commit request for an active transaction scope.</summary>
    public const int TxCommit = 4;
    /// <summary>Rollback request for an active transaction scope (including disconnect/timeout).</summary>
    public const int TxRollback = 5;
    /// <summary>Notification that a guest session disconnected and its leases were released.</summary>
    public const int SessionClosed = 6;
    /// <summary>Single line of stdout or stderr captured from a supervised Python script.</summary>
    public const int ScriptOutput = 7;
    /// <summary>Process termination notification for a supervised Python script.</summary>
    public const int ScriptExit = 8;
}

/// <summary>Blittable mirror of <c>vivarium_host_config_t</c> passed to <c>vivarium_host_create</c>.</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeHostConfig
{
    /// <summary>Required NUL-terminated UTF-8 normalized <c>SchemaIr</c> JSON string.</summary>
    public byte* SchemaJson;
    /// <summary>Optional custom Named Pipe or Unix Domain Socket path.</summary>
    public byte* CustomEndpoint;
    /// <summary>Optional explicit authentication token; null generates a 256-bit random token.</summary>
    public byte* CustomAuthToken;
    /// <summary>Optional window title published in session discovery files.</summary>
    public byte* WindowTitle;
    /// <summary>Non-zero to write session discovery metadata JSON files.</summary>
    public int EnableSessionDiscovery;
    /// <summary>Optional override directory for session discovery JSON files.</summary>
    public byte* SessionDiscoveryBaseDir;
    /// <summary>Optional override directory for file-backed shared-memory mappings.</summary>
    public byte* SharedMemoryDir;
    /// <summary>Optional override for Unix <c>XDG_RUNTIME_DIR</c> socket placement.</summary>
    public byte* XdgRuntimeDir;
    /// <summary>Maximum LSP frame payload size in bytes (0 uses runtime default).</summary>
    public nuint MaxFrameBytes;
    /// <summary>Maximum simultaneous authenticated guest sessions (0 means unlimited).</summary>
    public nuint MaxConcurrentSessions;
    /// <summary>Maximum shared-memory bytes allocated per session (0 uses runtime default).</summary>
    public nuint MaxShmBytesPerSession;
    /// <summary>Maximum total shared-memory bytes across the host (0 uses runtime default).</summary>
    public nuint MaxTotalShmBytes;
    /// <summary>Idle timeout in milliseconds before rolling back an interactive transaction.</summary>
    public long InteractiveTxTimeoutMs;
    /// <summary>Timeout in milliseconds before disconnecting an unauthenticated socket.</summary>
    public long HandshakeTimeoutMs;
}

/// <summary>Blittable mirror of <c>vivarium_event_t</c> populated by <c>vivarium_host_wait_event</c>.</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeEvent
{
    /// <summary>Discriminant matching <see cref="VivariumEventKind"/>.</summary>
    public int Kind;
    /// <summary>Request token identifying the RPC call or transaction ack.</summary>
    public ulong ReqId;
    /// <summary>Active transaction identifier, or 0 outside a transaction.</summary>
    public ulong TxId;
    /// <summary>Originating guest session identifier.</summary>
    public ulong SessionId;
    /// <summary>Supervised Python process identifier for script events.</summary>
    public ulong ProcId;
    /// <summary>Non-zero when a request targets a read-only query method.</summary>
    public byte IsQuery;
    /// <summary>Non-zero when a script output line originated from stderr.</summary>
    public byte IsStderr;
    /// <summary>Non-zero when script exit occurred due to wall-clock timeout.</summary>
    public byte TimedOut;
    /// <summary>Non-zero when script exit occurred due to cancellation/kill.</summary>
    public byte Cancelled;
    /// <summary>Process exit code for script termination events.</summary>
    public int ExitCode;
    /// <summary>Owned UTF-8 text pointer freed by <see cref="NativeMethods.EventFree"/>.</summary>
    public byte* TextUtf8;
    /// <summary>Owned UTF-8 JSON payload bytes freed by <see cref="NativeMethods.EventFree"/>.</summary>
    public byte* PayloadPtr;
    /// <summary>Byte length of <see cref="PayloadPtr"/>.</summary>
    public nuint PayloadLen;
}

/// <summary>Blittable mirror of <c>vivarium_script_options_t</c> passed to <c>vivarium_host_spawn_script</c>.</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeScriptOptions
{
    /// <summary>Required NUL-terminated UTF-8 path to the Python script file.</summary>
    public byte* ScriptPath;
    /// <summary>Optional explicit CPython executable path.</summary>
    public byte* PythonExecutable;
    /// <summary>Optional application base directory searched for a bundled <c>python/</c> runtime.</summary>
    public byte* AppBaseDirectory;
    /// <summary>Optional generated Python SDK directory prepended to <c>PYTHONPATH</c>.</summary>
    public byte* SdkDirectory;
    /// <summary>Optional array of NUL-terminated UTF-8 CLI argument pointers.</summary>
    public byte** Args;
    /// <summary>Number of entries in <see cref="Args"/>.</summary>
    public nuint ArgCount;
    /// <summary>Optional array of NUL-terminated UTF-8 environment variable keys.</summary>
    public byte** EnvKeys;
    /// <summary>Optional array of NUL-terminated UTF-8 environment variable values parallel to <see cref="EnvKeys"/>.</summary>
    public byte** EnvValues;
    /// <summary>Number of entries in <see cref="EnvKeys"/> and <see cref="EnvValues"/>.</summary>
    public nuint EnvCount;
    /// <summary>Optional execution timeout in milliseconds (0 disables timeout).</summary>
    public long TimeoutMs;
    /// <summary>Optional limit on captured stdout/stderr bytes (0 uses runtime default).</summary>
    public nuint MaxCapturedOutputBytes;
}

/// <summary>Blittable mirror of <c>vivarium_python_bundle_options_t</c> passed to <c>vivarium_python_ensure_bundle</c>.</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativePythonBundleOptions
{
    /// <summary>Required destination directory receiving the bundled runtime subdirectory.</summary>
    public byte* OutputDir;
    /// <summary>Optional subdirectory name inside <see cref="OutputDir"/> (null uses <c>"python"</c>).</summary>
    public byte* OutputSubdir;
    /// <summary>Optional CPython version string (null uses the default version).</summary>
    public byte* Version;
    /// <summary>Optional distribution flavor (<c>"standalone"</c> or <c>"embed"</c>).</summary>
    public byte* Distribution;
    /// <summary>Optional target runtime identifier (null detects the host RID).</summary>
    public byte* Rid;
    /// <summary>Optional archive cache directory override.</summary>
    public byte* CacheDir;
    /// <summary>Optional local archive path extracted instead of downloading.</summary>
    public byte* ArchivePath;
    /// <summary>Optional custom download URL overriding the built-in manifest.</summary>
    public byte* ArchiveUrl;
    /// <summary>Optional expected SHA-256 hex digest verifying the archive.</summary>
    public byte* ArchiveSha256;
    /// <summary>Optional array of NUL-terminated UTF-8 pip requirement strings.</summary>
    public byte** Packages;
    /// <summary>Number of entries in <see cref="Packages"/>.</summary>
    public nuint PackageCount;
    /// <summary>Optional path to a <c>requirements.txt</c> file installed into the bundle.</summary>
    public byte* RequirementsPath;
    /// <summary>Optional local wheelhouse directory passed via <c>--find-links</c>.</summary>
    public byte* WheelhouseDir;
    /// <summary>Non-zero to disallow network access during provisioning and package install.</summary>
    public int Offline;
}

/// <summary>SafeHandle guarding ownership and ref-counted teardown of a native <c>vivarium_host_t*</c>.</summary>
internal sealed class VivariumHostHandle : SafeHandle
{
    /// <summary>Creates an uninitialized owning host handle.</summary>
    public VivariumHostHandle() : base(nint.Zero, ownsHandle: true) { }

    /// <summary>Returns whether the underlying native host pointer is null.</summary>
    public override bool IsInvalid => handle == nint.Zero;

    /// <summary>Frees the native host once all <c>DangerousAddRef</c> guards have exited.</summary>
    /// <returns><see langword="true"/> after calling <c>vivarium_host_destroy</c>.</returns>
    protected override bool ReleaseHandle()
    {
        NativeMethods.HostDestroy(handle);
        return true;
    }
}

/// <summary>SafeHandle guarding ownership of a native <c>vivarium_shm_pin_t*</c> mapping pin.</summary>
internal sealed class VivariumShmPinHandle : SafeHandle
{
    /// <summary>Creates an uninitialized owning shared-memory pin handle.</summary>
    public VivariumShmPinHandle() : base(nint.Zero, ownsHandle: true) { }

    /// <summary>Returns whether the underlying native pin pointer is null.</summary>
    public override bool IsInvalid => handle == nint.Zero;

    /// <summary>Drops the native pin reference keeping the OS mapping alive.</summary>
    /// <returns><see langword="true"/> after calling <c>vivarium_shm_pin_destroy</c>.</returns>
    protected override bool ReleaseHandle()
    {
        NativeMethods.ShmPinDestroy(handle);
        return true;
    }
}

/// <summary>Source-generated <see cref="LibraryImportAttribute"/> P/Invoke bindings to <c>vivarium_ffi</c>.</summary>
internal static unsafe partial class NativeMethods
{
    /// <summary>Logical shared library name resolved by the .NET native loader.</summary>
    private const string LibName = "vivarium_ffi";

    /// <summary>Guards one-time <see cref="NativeLibrary.SetDllImportResolver"/> registration.</summary>
    private static int _resolverRegistered;

    /// <summary>Registers the custom native library resolver before the first P/Invoke executes.</summary>
    static NativeMethods()
    {
        InitializeResolver();
    }

    /// <summary>Installs <see cref="ResolveNativeLibrary"/> once for the <c>Vivarium</c> assembly.</summary>
    internal static void InitializeResolver()
    {
        if (Interlocked.Exchange(ref _resolverRegistered, 1) != 0)
        {
            return;
        }
        try
        {
            NativeLibrary.SetDllImportResolver(typeof(NativeMethods).Assembly, ResolveNativeLibrary);
        }
        catch (InvalidOperationException)
        {
            // Ignore if a host process already installed a resolver for this assembly.
        }
    }

    /// <summary>Returns the platform-specific filename for <c>vivarium_ffi</c>.</summary>
    /// <returns>Shared library basename matching the current operating system.</returns>
    private static string GetLibraryFileName()
    {
        if (OperatingSystem.IsWindows())
        {
            return "vivarium_ffi.dll";
        }
        if (OperatingSystem.IsMacOS())
        {
            return "libvivarium_ffi.dylib";
        }
        return "libvivarium_ffi.so";
    }

    /// <summary>Returns the canonical .NET RID for the active OS and process architecture.</summary>
    /// <returns>RID string such as <c>win-x64</c>, <c>linux-x64</c>, or <c>osx-arm64</c>.</returns>
    private static string GetCanonicalHostRid()
    {
        string os = OperatingSystem.IsWindows()
            ? "win"
            : OperatingSystem.IsMacOS()
                ? "osx"
                : "linux";
        string arch = RuntimeInformation.ProcessArchitecture switch
        {
            Architecture.X64 => "x64",
            Architecture.Arm64 => "arm64",
            Architecture.X86 => "x86",
            Architecture.Arm => "arm",
            _ => RuntimeInformation.ProcessArchitecture.ToString().ToLowerInvariant(),
        };
        return $"{os}-{arch}";
    }

    /// <summary>Resolves <c>vivarium_ffi</c> from env overrides, app base directory, or packaged <c>runtimes/&lt;rid&gt;/native</c>.</summary>
    /// <param name="libraryName">Logical library name requested by <see cref="LibraryImportAttribute"/>.</param>
    /// <param name="assembly">Requesting assembly.</param>
    /// <param name="searchPath">Default search path hint from the runtime.</param>
    /// <returns>Loaded module handle, or <see cref="IntPtr.Zero"/> to fall back to default runtime probing.</returns>
    private static IntPtr ResolveNativeLibrary(string libraryName, Assembly assembly, DllImportSearchPath? searchPath)
    {
        if (!string.Equals(libraryName, LibName, StringComparison.Ordinal))
        {
            return IntPtr.Zero;
        }

        string? envLib = Environment.GetEnvironmentVariable("VIVARIUM_FFI_LIB");
        if (!string.IsNullOrEmpty(envLib) && NativeLibrary.TryLoad(envLib, out IntPtr envHandle))
        {
            return envHandle;
        }

        string fileName = GetLibraryFileName();
        string? envDir = Environment.GetEnvironmentVariable("VIVARIUM_FFI_LIB_DIR");
        if (!string.IsNullOrEmpty(envDir))
        {
            string dirCandidate = Path.Combine(envDir, fileName);
            if (NativeLibrary.TryLoad(dirCandidate, out IntPtr dirHandle))
            {
                return dirHandle;
            }
        }

        string baseDir = AppContext.BaseDirectory;
        string baseCandidate = Path.Combine(baseDir, fileName);
        if (NativeLibrary.TryLoad(baseCandidate, out IntPtr baseHandle))
        {
            return baseHandle;
        }

        string runtimeRid = RuntimeInformation.RuntimeIdentifier;
        if (!string.IsNullOrEmpty(runtimeRid))
        {
            string ridCandidate = Path.Combine(baseDir, "runtimes", runtimeRid, "native", fileName);
            if (NativeLibrary.TryLoad(ridCandidate, out IntPtr ridHandle))
            {
                return ridHandle;
            }
        }

        string canonicalRid = GetCanonicalHostRid();
        if (!string.Equals(canonicalRid, runtimeRid, StringComparison.Ordinal))
        {
            string canonCandidate = Path.Combine(baseDir, "runtimes", canonicalRid, "native", fileName);
            if (NativeLibrary.TryLoad(canonCandidate, out IntPtr canonHandle))
            {
                return canonHandle;
            }
        }

        return IntPtr.Zero;
    }

    /// <summary>Returns the thread-local diagnostic message from the last failed FFI call.</summary>
    /// <returns>Borrowed NUL-terminated UTF-8 pointer, or null when no error is set.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_last_error_message")]
    internal static partial byte* LastErrorMessage();

    /// <summary>Frees an owned UTF-8 string returned by <c>vivarium_ffi</c>.</summary>
    /// <param name="ptr">String pointer to release, or null.</param>
    [LibraryImport(LibName, EntryPoint = "vivarium_string_free")]
    internal static partial void StringFree(byte* ptr);

    /// <summary>Creates a new configured native host without starting its IPC listener.</summary>
    /// <param name="config">Pointer to the native host configuration struct.</param>
    /// <param name="outHost">Receives the newly created opaque host pointer.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_create")]
    internal static partial int HostCreate(NativeHostConfig* config, out nint outHost);

    /// <summary>Starts the IPC listener and background watcher threads.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_start")]
    internal static partial int HostStart(nint host);

    /// <summary>Stops accepting connections and signals pollers and running scripts to exit.</summary>
    /// <param name="host">Opaque host pointer.</param>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_stop")]
    internal static partial void HostStop(nint host);

    /// <summary>Frees the native host handle.</summary>
    /// <param name="host">Opaque host pointer.</param>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_destroy")]
    internal static partial void HostDestroy(nint host);

    /// <summary>Copies the active IPC endpoint string.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="outStr">Receives an owned UTF-8 string freed with <see cref="StringFree"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_endpoint")]
    internal static partial int HostGetEndpoint(nint host, out byte* outStr);

    /// <summary>Copies the active 256-bit authentication token string.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="outStr">Receives an owned UTF-8 string freed with <see cref="StringFree"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_auth_token")]
    internal static partial int HostGetAuthToken(nint host, out byte* outStr);

    /// <summary>Copies the unique host instance identifier.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="outStr">Receives an owned UTF-8 string freed with <see cref="StringFree"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_instance_id")]
    internal static partial int HostGetInstanceId(nint host, out byte* outStr);

    /// <summary>Copies the registered session discovery JSON file path, or empty when disabled.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="outStr">Receives an owned UTF-8 string freed with <see cref="StringFree"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_session_file_path")]
    internal static partial int HostGetSessionFilePath(nint host, out byte* outStr);

    /// <summary>Returns the OS-waitable wakeup handle signaled when poll events arrive.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="outHandle">Receives a Win32 Event HANDLE or Unix pipe fd.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_wakeup_handle")]
    internal static partial int HostGetWakeupHandle(nint host, out nuint outHandle);

    /// <summary>Blocks up to <paramref name="timeoutMs"/> waiting for the next poll event.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="timeoutMs">Maximum wait time in milliseconds.</param>
    /// <param name="outEvent">Destination struct populated with owned event buffers.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_wait_event")]
    internal static partial int HostWaitEvent(nint host, long timeoutMs, NativeEvent* outEvent);

    /// <summary>Releases owned buffers inside a <see cref="NativeEvent"/>.</summary>
    /// <param name="ev">Event struct whose text and payload buffers should be freed.</param>
    [LibraryImport(LibName, EntryPoint = "vivarium_event_free")]
    internal static partial void EventFree(NativeEvent* ev);

    /// <summary>Queues a successful JSON-RPC response for an in-flight request.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="reqId">Target request identifier.</param>
    /// <param name="jsonPtr">UTF-8 JSON result bytes.</param>
    /// <param name="jsonLen">Length in bytes of <paramref name="jsonPtr"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_reply_ok")]
    internal static partial int HostReplyOk(nint host, ulong reqId, byte* jsonPtr, nuint jsonLen);

    /// <summary>Queues a structured JSON-RPC error response for an in-flight request.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="reqId">Target request identifier.</param>
    /// <param name="rpcCode">Wire JSON-RPC error code.</param>
    /// <param name="messageUtf8">NUL-terminated UTF-8 error message.</param>
    /// <param name="dataJsonPtr">Optional UTF-8 JSON bytes for <c>error.data</c>.</param>
    /// <param name="dataJsonLen">Length in bytes of <paramref name="dataJsonPtr"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_reply_err")]
    internal static partial int HostReplyErr(
        nint host,
        ulong reqId,
        int rpcCode,
        byte* messageUtf8,
        byte* dataJsonPtr,
        nuint dataJsonLen);

    /// <summary>Emits a <c>$/progress</c> notification for an active request.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="reqId">Target request identifier.</param>
    /// <param name="progress">Completion fraction clamped to <c>[0.0, 1.0]</c>.</param>
    /// <param name="messageUtf8">Optional NUL-terminated UTF-8 status message.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_report_progress")]
    internal static partial int HostReportProgress(
        nint host,
        ulong reqId,
        double progress,
        byte* messageUtf8);

    /// <summary>Broadcasts a JSON-RPC event notification to all authenticated guest sessions.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="topicUtf8">NUL-terminated UTF-8 event topic name.</param>
    /// <param name="jsonPtr">UTF-8 JSON payload bytes.</param>
    /// <param name="jsonLen">Length in bytes of <paramref name="jsonPtr"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_publish_event")]
    internal static partial int HostPublishEvent(
        nint host,
        byte* topicUtf8,
        byte* jsonPtr,
        nuint jsonLen);

    /// <summary>Allocates and pins a zero-copy shared-memory byte buffer.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="byteLength">Requested payload size in bytes.</param>
    /// <param name="clientReadOnly">Non-zero to restrict guest mappings to read-only.</param>
    /// <param name="ownerSessionId">Owning session ID, or 0 for host-owned allocations.</param>
    /// <param name="outDescriptorJson">Receives owned <c>BlobRef</c> JSON freed with <see cref="StringFree"/>.</param>
    /// <param name="outPin">Receives the owning native pin handle.</param>
    /// <param name="outPtr">Receives the writable host pointer valid until the pin is destroyed.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_shm_alloc_blob")]
    internal static partial int ShmAllocBlob(
        nint host,
        nuint byteLength,
        int clientReadOnly,
        ulong ownerSessionId,
        out byte* outDescriptorJson,
        out nint outPin,
        out nint outPtr);

    /// <summary>Allocates and pins a DLPack-aligned N-dimensional shared-memory tensor.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="dtypeUtf8">NUL-terminated canonical dtype name.</param>
    /// <param name="shapePtr">Array of <paramref name="rank"/> non-negative dimension extents.</param>
    /// <param name="rank">Number of tensor dimensions.</param>
    /// <param name="clientReadOnly">Non-zero to restrict guest mappings to read-only.</param>
    /// <param name="ownerSessionId">Owning session ID, or 0 for host-owned allocations.</param>
    /// <param name="outDescriptorJson">Receives owned <c>TensorRef</c> JSON freed with <see cref="StringFree"/>.</param>
    /// <param name="outPin">Receives the owning native pin handle.</param>
    /// <param name="outPtr">Receives the writable host pointer valid until the pin is destroyed.</param>
    /// <param name="outByteLength">Receives the logical payload size in bytes.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_shm_alloc_tensor")]
    internal static partial int ShmAllocTensor(
        nint host,
        byte* dtypeUtf8,
        long* shapePtr,
        nuint rank,
        int clientReadOnly,
        ulong ownerSessionId,
        out byte* outDescriptorJson,
        out nint outPin,
        out nint outPtr,
        out nuint outByteLength);

    /// <summary>Pins an existing shared-memory lease so it stays mapped while accessed.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="leaseIdUtf8">NUL-terminated UTF-8 lease identifier.</param>
    /// <param name="outPin">Receives the owning native pin handle.</param>
    /// <param name="outPtr">Receives the base pointer valid until the pin is destroyed.</param>
    /// <param name="outByteLength">Receives the mapped byte length.</param>
    /// <param name="outReadOnly">Receives non-zero when flagged read-only for clients.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_shm_pin_lease")]
    internal static partial int ShmPinLease(
        nint host,
        byte* leaseIdUtf8,
        out nint outPin,
        out nint outPtr,
        out nuint outByteLength,
        out int outReadOnly);

    /// <summary>Releases a shared-memory lease on behalf of the host.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="leaseIdUtf8">NUL-terminated UTF-8 lease identifier.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_shm_release_lease")]
    internal static partial int ShmReleaseLease(nint host, byte* leaseIdUtf8);

    /// <summary>Drops a native shared-memory pin reference.</summary>
    /// <param name="pin">Opaque pin handle.</param>
    [LibraryImport(LibName, EntryPoint = "vivarium_shm_pin_destroy")]
    internal static partial void ShmPinDestroy(nint pin);

    /// <summary>Resolves a usable CPython interpreter executable path.</summary>
    /// <param name="preferredPath">Optional explicit interpreter path.</param>
    /// <param name="appBaseDir">Optional host directory checked for a bundled <c>python/</c> runtime.</param>
    /// <param name="outExecutablePath">Receives an owned UTF-8 path freed with <see cref="StringFree"/>.</param>
    /// <param name="outSource">Receives a <see cref="VivariumPythonSource"/> integer code.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_python_resolve")]
    internal static partial int PythonResolve(
        byte* preferredPath,
        byte* appBaseDir,
        out byte* outExecutablePath,
        out int outSource);

    /// <summary>Spawns a supervised Python script asynchronously.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="options">Pointer to native script launch options.</param>
    /// <param name="outProcId">Receives the unique process identifier for script events.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_spawn_script")]
    internal static partial int HostSpawnScript(
        nint host,
        NativeScriptOptions* options,
        out ulong outProcId);

    /// <summary>Terminates a running supervised Python script and its child process tree.</summary>
    /// <param name="host">Opaque host pointer.</param>
    /// <param name="procId">Process identifier returned by <see cref="HostSpawnScript"/>.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_host_kill_script")]
    internal static partial int HostKillScript(nint host, ulong procId);

    /// <summary>Provisions or reuses an isolated portable CPython bundle.</summary>
    /// <param name="options">Pointer to native bundle provisioning options.</param>
    /// <param name="outExecutablePath">Receives an owned UTF-8 path freed with <see cref="StringFree"/>.</param>
    /// <param name="outCacheHit">Optional pointer receiving 1 on cache hit or 0 when freshly provisioned.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_python_ensure_bundle")]
    internal static partial int PythonEnsureBundle(
        NativePythonBundleOptions* options,
        out byte* outExecutablePath,
        out int outCacheHit);

    /// <summary>Exports a Python guest SDK package directly from normalized <c>SchemaIr</c> JSON.</summary>
    /// <param name="schemaJson">NUL-terminated UTF-8 <c>SchemaIr</c> JSON string.</param>
    /// <param name="outDir">NUL-terminated UTF-8 output directory path.</param>
    /// <returns>Status code from <c>vivarium_status_t</c>.</returns>
    [LibraryImport(LibName, EntryPoint = "vivarium_python_export_sdk")]
    internal static partial int PythonExportSdk(byte* schemaJson, byte* outDir);

    /// <summary>Copies an owned UTF-8 C string into managed memory and immediately frees it.</summary>
    /// <param name="ptr">Owned pointer returned by <c>vivarium_ffi</c>, or null.</param>
    /// <returns>Decoded managed string, or empty when <paramref name="ptr"/> is null.</returns>
    internal static string TakeOwnedUtf8(byte* ptr)
    {
        if (ptr is null)
        {
            return string.Empty;
        }
        try
        {
            return Marshal.PtrToStringUTF8((nint)ptr) ?? string.Empty;
        }
        finally
        {
            // Always free the Rust-allocated buffer even if UTF-8 decoding throws.
            StringFree(ptr);
        }
    }

    /// <summary>Copies a borrowed UTF-8 C string into managed memory without freeing it.</summary>
    /// <param name="ptr">Borrowed pointer valid for the duration of the call, or null.</param>
    /// <returns>Decoded managed string, or empty when <paramref name="ptr"/> is null.</returns>
    internal static string BorrowedUtf8(byte* ptr) =>
        ptr is null ? string.Empty : (Marshal.PtrToStringUTF8((nint)ptr) ?? string.Empty);

    /// <summary>Reads the thread-local error diagnostic message from the last failed FFI call.</summary>
    /// <returns>Error text string, or empty when none is recorded.</returns>
    internal static string GetLastErrorText() => BorrowedUtf8(LastErrorMessage());

    /// <summary>Throws <see cref="InvalidOperationException"/> when a native call returns a non-OK status.</summary>
    /// <param name="status">Return code from a <c>vivarium_ffi</c> function.</param>
    /// <param name="operation">Symbolic name of the native entry point for diagnostics.</param>
    internal static void ThrowIfError(int status, string operation)
    {
        if (status != VivariumStatus.Ok)
        {
            throw new InvalidOperationException($"{operation} failed (status={status}): {GetLastErrorText()}");
        }
    }
}
