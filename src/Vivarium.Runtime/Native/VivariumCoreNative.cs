using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Microsoft.Win32.SafeHandles;
using Vivarium.Abstractions;
using Vivarium.Runtime.Supervision;

namespace Vivarium.Runtime.Native;

/// <summary>
/// P/Invoke bindings over the shared <c>vivarium_core</c> C11 ABI library.
/// </summary>
internal static unsafe partial class VivariumCoreNative
{
    internal const string LibraryName = "vivarium_core";

    internal const int Ok = 0;
    internal const int ErrInvalidArgument = 1;
    internal const int ErrObjectDisposed = 2;
    internal const int ErrInvalidOperation = 3;
    internal const int ErrUnauthorizedAccess = 4;
    internal const int ErrPythonNotFound = 5;
    internal const int ErrRpc = 6;
    internal const int ErrInternal = 7;

    internal const int OutcomeOkValue = 0;
    internal const int OutcomeOkVoid = 1;
    internal const int OutcomeCancelled = 2;
    internal const int OutcomeRpcError = 3;
    internal const int OutcomeInternalError = 4;

    private static int _resolverRegistered;

    static VivariumCoreNative()
    {
        if (Interlocked.Exchange(ref _resolverRegistered, 1) != 0)
        {
            return;
        }

        NativeLibrary.SetDllImportResolver(typeof(VivariumCoreNative).Assembly, ResolveLibrary);
    }

    private static nint ResolveLibrary(string libraryName, System.Reflection.Assembly assembly, DllImportSearchPath? searchPath)
    {
        if (!string.Equals(libraryName, LibraryName, StringComparison.Ordinal))
        {
            return nint.Zero;
        }

        string fileName = OperatingSystem.IsWindows()
            ? "vivarium_core.dll"
            : OperatingSystem.IsMacOS()
                ? "libvivarium_core.dylib"
                : "libvivarium_core.so";

        string baseDir = AppContext.BaseDirectory;
        string directPath = Path.Combine(baseDir, fileName);
        if (File.Exists(directPath) && NativeLibrary.TryLoad(directPath, out nint directHandle))
        {
            return directHandle;
        }

        string rid = RuntimeInformation.RuntimeIdentifier;
        string[] candidateRids =
        [
            rid,
            OperatingSystem.IsWindows()
                ? (RuntimeInformation.ProcessArchitecture == Architecture.Arm64 ? "win-arm64" : "win-x64")
                : OperatingSystem.IsMacOS()
                    ? (RuntimeInformation.ProcessArchitecture == Architecture.Arm64 ? "osx-arm64" : "osx-x64")
                    : (RuntimeInformation.ProcessArchitecture == Architecture.Arm64 ? "linux-arm64" : "linux-x64"),
        ];

        foreach (string candidateRid in candidateRids.Distinct(StringComparer.Ordinal))
        {
            string ridPath = Path.Combine(baseDir, "runtimes", candidateRid, "native", fileName);
            if (File.Exists(ridPath) && NativeLibrary.TryLoad(ridPath, out nint ridHandle))
            {
                return ridHandle;
            }
        }

        // Fall back to CLR/NuGet deps.json runtime asset probing when not laid out beside AppContext.BaseDirectory.
        if (NativeLibrary.TryLoad(LibraryName, assembly, searchPath, out nint libraryHandle))
        {
            return libraryHandle;
        }

        if (NativeLibrary.TryLoad(fileName, assembly, searchPath, out nint fallbackHandle))
        {
            return fallbackHandle;
        }

        return nint.Zero;
    }

    internal static string PtrToUtf8String(byte* ptr)
    {
        if (ptr == null)
        {
            return string.Empty;
        }

        return Marshal.PtrToStringUTF8((nint)ptr) ?? string.Empty;
    }

    internal static string? PtrToNullableUtf8String(byte* ptr) =>
        ptr == null ? null : Marshal.PtrToStringUTF8((nint)ptr);

    internal static string ConsumeNativeString(byte* ptr)
    {
        if (ptr == null)
        {
            return string.Empty;
        }

        try
        {
            return Marshal.PtrToStringUTF8((nint)ptr) ?? string.Empty;
        }
        finally
        {
            vivarium_c_string_free(ptr);
        }
    }

    internal static string GetLastErrorMessage() => PtrToUtf8String(vivarium_c_last_error_message());

    internal static string? GetLastRpcErrorDataJson() => PtrToNullableUtf8String(vivarium_c_last_rpc_error_data_json());

    /// <summary>
    /// Returns the managed Unix <c>XDG_RUNTIME_DIR</c> value so <c>vivarium_core</c> respects
    /// <see cref="Environment.SetEnvironmentVariable(string, string?)"/> overrides without bypassing
    /// POSIX <c>/tmp/vivarium-&lt;user&gt;</c> security checks.
    /// </summary>
    /// <returns><see langword="null"/> on Windows, empty string when unset on Unix, or the managed path string.</returns>
    internal static string? GetManagedUnixXdgRuntimeDir()
    {
        if (OperatingSystem.IsWindows())
        {
            return null;
        }

        string? xdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        return string.IsNullOrWhiteSpace(xdg) ? string.Empty : xdg;
    }

    internal static string[] ParseSearchedLocationsJson(string? json)
    {
        if (string.IsNullOrWhiteSpace(json))
        {
            return [];
        }

        try
        {
            using JsonDocument doc = JsonDocument.Parse(json);
            if (doc.RootElement.ValueKind != JsonValueKind.Array)
            {
                return [];
            }

            List<string> list = [];
            foreach (JsonElement item in doc.RootElement.EnumerateArray())
            {
                if (item.ValueKind == JsonValueKind.String && item.GetString() is { } s)
                {
                    list.Add(s);
                }
            }

            return [.. list];
        }
        catch (JsonException)
        {
            return [];
        }
    }

    private static JsonElement? ParseErrorDataJson(string? json)
    {
        if (string.IsNullOrWhiteSpace(json))
        {
            return null;
        }

        try
        {
            using JsonDocument doc = JsonDocument.Parse(json);
            return doc.RootElement.Clone();
        }
        catch (JsonException)
        {
            return null;
        }
    }

    private static string UnwrapMethodNotFoundMessage(string message)
    {
        const string prefix = "Unknown Vivarium RPC method '";
        const string suffix = "'.";
        if (message.StartsWith(prefix, StringComparison.Ordinal) && message.EndsWith(suffix, StringComparison.Ordinal)
            && message.Length >= prefix.Length + suffix.Length)
        {
            return message[prefix.Length..^suffix.Length];
        }

        return message;
    }

    internal static void ThrowIfFailed(int status, string? objectName = null)
    {
        if (status == Ok)
        {
            return;
        }

        string msg = GetLastErrorMessage();
        string? rawData = GetLastRpcErrorDataJson();
        switch (status)
        {
            case ErrInvalidArgument:
                throw new ArgumentException(string.IsNullOrEmpty(msg) ? "Invalid argument passed to vivarium_core." : msg);
            case ErrObjectDisposed:
                throw new ObjectDisposedException(objectName ?? "VivariumCore", string.IsNullOrEmpty(msg) ? "Object is already disposed." : msg);
            case ErrInvalidOperation:
                throw new InvalidOperationException(string.IsNullOrEmpty(msg) ? "Invalid operation." : msg);
            case ErrUnauthorizedAccess:
                throw new UnauthorizedAccessException(string.IsNullOrEmpty(msg) ? "Access denied." : msg);
            case ErrPythonNotFound:
                throw new VivariumPythonNotFoundException(
                    string.IsNullOrEmpty(msg) ? "No usable Python interpreter found." : msg,
                    ParseSearchedLocationsJson(rawData));
            case ErrRpc:
            {
                int code = vivarium_c_last_rpc_error_code();
                JsonElement? errorData = ParseErrorDataJson(rawData);
                throw code switch
                {
                    VivariumErrorCodes.SharedMemoryError => new VivariumSharedMemoryException(msg, errorData),
                    VivariumErrorCodes.ValidationError => new VivariumValidationException(msg, errorData),
                    VivariumErrorCodes.MethodNotFound => new VivariumMethodNotFoundException(UnwrapMethodNotFoundMessage(msg)),
                    _ => new VivariumRpcException(code, msg, errorData: errorData),
                };
            }
            default:
                throw new InvalidOperationException(string.IsNullOrEmpty(msg) ? $"vivarium_core failed with status {status}." : msg);
        }
    }

    internal static byte[] ToNullTerminatedUtf8(string? value)
    {
        if (string.IsNullOrEmpty(value))
        {
            return [0];
        }

        int len = Encoding.UTF8.GetByteCount(value);
        byte[] buf = new byte[len + 1];
        Encoding.UTF8.GetBytes(value, buf);
        buf[len] = 0;
        return buf;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ShmLeaseInfo
    {
        public byte* LeaseId;
        public byte* MapKind;
        public byte* MapPath;
        public byte* Dtype;
        public byte* OwnerSessionId;
        public long OffsetBytes;
        public long ByteLength;
        public int* Shape;
        public nuint ShapeRank;
        public int ReadOnly;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ScriptOptions
    {
        public byte* EnvPrefix;
        public byte* Endpoint;
        public byte* AuthToken;
        public byte* ScriptPath;
        public byte* PythonExecutable;
        public byte* AppBaseDirectory;
        public byte* SdkDirectory;
        public byte** EnvKeys;
        public byte** EnvValues;
        public nuint EnvCount;
        public byte** Arguments;
        public nuint ArgumentCount;
        public long TimeoutMs;
        public nuint MaxCapturedOutputChars;
        public long PostKillWaitTimeoutMs;
        public delegate* unmanaged[Cdecl]<void*, int, byte*, void> OnOutput;
        public void* OnOutputUserData;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ProcessResult
    {
        public int ExitCode;
        public int TimedOut;
        public int WasCancelled;
        public byte* StdoutText;
        public byte* StderrText;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct HostConfig
    {
        public byte* PackageName;
        public byte* EnvPrefix;
        public byte* AppFolderName;
        public byte* SchemaJson;
        public byte* CustomEndpoint;
        public byte* CustomAuthToken;
        public byte* WindowTitle;
        public int EnableSessionDiscovery;
        public byte* SessionDiscoveryBaseDirectory;
        public byte* SharedMemoryDirectory;
        public byte* XdgRuntimeDir;
        public nuint MaxFrameBytes;
        public nuint MaxPendingRequestsPerSession;
        public long InteractiveTransactionTimeoutMs;
        public nuint MaxConcurrentSessions;
        public nuint MaxSharedMemoryBytesPerSession;
        public nuint MaxTotalSharedMemoryBytes;
        public long HandshakeTimeoutMs;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct HostCallbacks
    {
        public void* UserData;
        public delegate* unmanaged[Cdecl]<void*, byte*, int> OnIsQuery;
        public delegate* unmanaged[Cdecl]<void*, byte*, byte*, byte*, nuint, nint, delegate* unmanaged[Cdecl]<void*, int, byte*, nuint, int, byte*, byte*, nuint, void>, void*, void> OnDispatchAsync;
        public delegate* unmanaged[Cdecl]<void*, byte*, nint, delegate* unmanaged[Cdecl]<void*, int, void*, int, byte*, byte*, nuint, void>, void*, void> OnTxBeginAsync;
        public delegate* unmanaged[Cdecl]<void*, void*, nint, delegate* unmanaged[Cdecl]<void*, int, int, byte*, byte*, nuint, void>, void*, void> OnTxCommitAsync;
        public delegate* unmanaged[Cdecl]<void*, void*, delegate* unmanaged[Cdecl]<void*, int, int, byte*, byte*, nuint, void>, void*, void> OnTxDisposeAsync;
        public delegate* unmanaged[Cdecl]<void*, int, int, byte*, byte*, void> OnDiagnostic;
    }

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial byte* vivarium_c_last_error_message();

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_c_last_rpc_error_code();

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial byte* vivarium_c_last_rpc_error_data_json();

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_c_string_free(byte* str);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_cancel_source_create(out nint outSource);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_cancel_source_cancel(nint source);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial nint vivarium_cancel_source_token(nint source);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_cancel_source_destroy(nint source);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_cancel_token_is_cancelled(nint token);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_cancel_token_register(
        nint token,
        delegate* unmanaged[Cdecl]<void*, void> callback,
        void* userData,
        out ulong outRegId);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_cancel_token_unregister(nint token, ulong regId);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_create(
        string? backingDirectory,
        string? xdgRuntimeDir,
        int preferWindowsNamedMappings,
        nuint maxBytesPerSession,
        nuint maxTotalBytes,
        delegate* unmanaged[Cdecl]<void*, byte*, byte*, void> onQuotaExceeded,
        void* userData,
        out nint outArena);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_shm_arena_dispose(nint arena);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_shm_arena_destroy(nint arena);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_active_lease_count(nint arena, out nuint outCount);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_total_allocated_bytes(nint arena, out nuint outBytes);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_allocate(
        nint arena,
        string dtype,
        int* shapePtr,
        nuint shapeRank,
        int clientReadOnly,
        string? ownerSessionId,
        out nint outLease);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_try_get_lease(
        nint arena,
        string leaseId,
        out nint outLease);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_release(
        nint arena,
        string leaseId,
        out int outReleased);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_release_for_session(
        nint arena,
        string leaseId,
        string sessionId,
        out int outReleased);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_arena_release_session_leases(
        nint arena,
        string sessionId,
        out nuint outCount);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_lease_get_info(nint lease, out ShmLeaseInfo outInfo);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_shm_lease_info_free(ref ShmLeaseInfo info);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_lease_get_base_ptr(nint lease, out nint outPtr);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_lease_is_disposed(nint lease);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_lease_pin(
        nint lease,
        out nint outPin,
        out nint outPtr,
        out nuint outByteLength);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_shm_pin_destroy(nint pin);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_shm_lease_flush(nint lease);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_shm_lease_dispose(nint lease);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_shm_lease_destroy_handle(nint lease);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_session_get_directory(
        string appFolderName,
        string? overrideBaseDir,
        string? xdgRuntimeDir,
        out byte* outDir);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_session_register(
        string appFolderName,
        string sessionInfoJson,
        string? overrideBaseDir,
        string? xdgRuntimeDir,
        out byte* outFilePath);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_session_purge_stale(
        string sessionDirectory,
        out nuint outRemovedCount);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_session_is_process_alive(int pid);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_export_python_sdk_json(
        string schemaJson,
        string outputDirectory,
        out byte* outPackageDir);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_python_resolve(
        string? preferredPath,
        string? appBaseDir,
        string? virtualEnvOverride,
        string? pathOverride,
        out byte* outExecutablePath,
        out int outSource);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_python_is_bundled_path(
        string candidatePath,
        string? appBaseDir);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_run_script(
        ScriptOptions* options,
        nint cancelToken,
        out ProcessResult outResult);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_process_result_free(ref ProcessResult result);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_create(
        HostConfig* config,
        HostCallbacks* callbacks,
        out nint outHost);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_start(nint host);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_host_stop(nint host);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void vivarium_host_destroy(nint host);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial nint vivarium_host_get_shm_arena(nint host);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_get_instance_id(nint host, out byte* outStr);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_get_auth_token(nint host, out byte* outStr);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_get_endpoint(nint host, out byte* outStr);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_get_session_file_path(nint host, out byte* outStr);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_publish_event_json(
        nint host,
        string topic,
        byte* payloadUtf8,
        nuint payloadLen);

    [LibraryImport(LibraryName)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_host_run_stream_session(
        nint host,
        void* streamUserData,
        delegate* unmanaged[Cdecl]<void*, byte*, nuint, nuint> readFn,
        delegate* unmanaged[Cdecl]<void*, byte*, nuint, int> writeFn,
        delegate* unmanaged[Cdecl]<void*, void> closeFn,
        int requireHandshake,
        nint cancelToken);

    /// <summary>
    /// Ref-counted <see cref="SafeHandle"/> guaranteeing <c>vivarium_host_destroy</c> and callback
    /// <see cref="GCHandle"/> release occur only after every in-flight native call exits.
    /// </summary>
    internal sealed class HostSafeHandle : SafeHandleZeroOrMinusOneIsInvalid
    {
        private GCHandle _callbackStateHandle;

        public HostSafeHandle(nint hostHandle, GCHandle callbackStateHandle)
            : base(ownsHandle: true)
        {
            SetHandle(hostHandle);
            _callbackStateHandle = callbackStateHandle;
        }

        protected override bool ReleaseHandle()
        {
            vivarium_host_destroy(handle);
            if (_callbackStateHandle.IsAllocated)
            {
                _callbackStateHandle.Free();
            }

            return true;
        }
    }
}
