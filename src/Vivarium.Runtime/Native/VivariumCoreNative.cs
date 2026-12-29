using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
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

    internal static void ThrowIfFailed(int status, string? objectName = null)
    {
        if (status == Ok)
        {
            return;
        }

        string msg = GetLastErrorMessage();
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
                throw new VivariumPythonNotFoundException(string.IsNullOrEmpty(msg) ? "No usable Python interpreter found." : msg);
            case ErrRpc:
            {
                int code = vivarium_c_last_rpc_error_code();
                throw code switch
                {
                    VivariumErrorCodes.SharedMemoryError => new VivariumSharedMemoryException(msg),
                    VivariumErrorCodes.ValidationError => new VivariumValidationException(msg),
                    VivariumErrorCodes.MethodNotFound => new VivariumMethodNotFoundException(msg),
                    _ => new VivariumRpcException(code, msg),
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
        public byte* SdkDirectory;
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
        public delegate* unmanaged[Cdecl]<void*, byte*, nint, delegate* unmanaged[Cdecl]<void*, int, void*, int, byte*, void>, void*, void> OnTxBeginAsync;
        public delegate* unmanaged[Cdecl]<void*, void*, nint, delegate* unmanaged[Cdecl]<void*, int, int, byte*, void>, void*, void> OnTxCommitAsync;
        public delegate* unmanaged[Cdecl]<void*, void*, delegate* unmanaged[Cdecl]<void*, int, int, byte*, void>, void*, void> OnTxDisposeAsync;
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
        out byte* outDir);

    [LibraryImport(LibraryName, StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int vivarium_session_register(
        string appFolderName,
        string sessionInfoJson,
        string? overrideBaseDir,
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
        string? pythonExecutable,
        out byte* outPackageDir);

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
}
