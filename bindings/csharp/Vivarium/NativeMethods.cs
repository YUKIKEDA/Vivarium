using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Vivarium;

internal static class VivariumStatus
{
    public const int Ok = 0;
}

internal static class VivariumEventKind
{
    public const int None = 0;
    public const int Request = 1;
    public const int Cancel = 2;
    public const int TxBegin = 3;
    public const int TxCommit = 4;
    public const int TxRollback = 5;
    public const int SessionClosed = 6;
    public const int ScriptOutput = 7;
    public const int ScriptExit = 8;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeHostConfig
{
    public byte* SchemaJson;
    public byte* CustomEndpoint;
    public byte* CustomAuthToken;
    public byte* WindowTitle;
    public int EnableSessionDiscovery;
    public byte* SessionDiscoveryBaseDir;
    public byte* SharedMemoryDir;
    public byte* XdgRuntimeDir;
    public nuint MaxFrameBytes;
    public nuint MaxConcurrentSessions;
    public nuint MaxShmBytesPerSession;
    public nuint MaxTotalShmBytes;
    public long InteractiveTxTimeoutMs;
    public long HandshakeTimeoutMs;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeEvent
{
    public int Kind;
    public ulong ReqId;
    public ulong TxId;
    public ulong SessionId;
    public ulong ProcId;
    public byte IsQuery;
    public byte IsStderr;
    public byte TimedOut;
    public byte Cancelled;
    public int ExitCode;
    public byte* TextUtf8;
    public byte* PayloadPtr;
    public nuint PayloadLen;
}

internal sealed class VivariumHostHandle : SafeHandle
{
    public VivariumHostHandle() : base(nint.Zero, ownsHandle: true) { }

    public override bool IsInvalid => handle == nint.Zero;

    protected override bool ReleaseHandle()
    {
        NativeMethods.HostDestroy(handle);
        return true;
    }
}

internal sealed class VivariumShmPinHandle : SafeHandle
{
    public VivariumShmPinHandle() : base(nint.Zero, ownsHandle: true) { }

    public override bool IsInvalid => handle == nint.Zero;

    protected override bool ReleaseHandle()
    {
        NativeMethods.ShmPinDestroy(handle);
        return true;
    }
}

internal static unsafe partial class NativeMethods
{
    private const string LibName = "vivarium_ffi";

    [LibraryImport(LibName, EntryPoint = "vivarium_last_error_message")]
    internal static partial byte* LastErrorMessage();

    [LibraryImport(LibName, EntryPoint = "vivarium_string_free")]
    internal static partial void StringFree(byte* ptr);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_create")]
    internal static partial int HostCreate(NativeHostConfig* config, out nint outHost);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_start")]
    internal static partial int HostStart(nint host);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_stop")]
    internal static partial void HostStop(nint host);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_destroy")]
    internal static partial void HostDestroy(nint host);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_endpoint")]
    internal static partial int HostGetEndpoint(nint host, out byte* outStr);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_auth_token")]
    internal static partial int HostGetAuthToken(nint host, out byte* outStr);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_get_wakeup_handle")]
    internal static partial int HostGetWakeupHandle(nint host, out nuint outHandle);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_wait_event")]
    internal static partial int HostWaitEvent(nint host, long timeoutMs, NativeEvent* outEvent);

    [LibraryImport(LibName, EntryPoint = "vivarium_event_free")]
    internal static partial void EventFree(NativeEvent* ev);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_reply_ok")]
    internal static partial int HostReplyOk(nint host, ulong reqId, byte* jsonPtr, nuint jsonLen);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_reply_err")]
    internal static partial int HostReplyErr(
        nint host,
        ulong reqId,
        int rpcCode,
        byte* messageUtf8,
        byte* dataJsonPtr,
        nuint dataJsonLen);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_report_progress")]
    internal static partial int HostReportProgress(
        nint host,
        ulong reqId,
        double progress,
        byte* messageUtf8);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_publish_event")]
    internal static partial int HostPublishEvent(
        nint host,
        byte* topicUtf8,
        byte* jsonPtr,
        nuint jsonLen);

    [LibraryImport(LibName, EntryPoint = "vivarium_shm_alloc_blob")]
    internal static partial int ShmAllocBlob(
        nint host,
        nuint byteLength,
        int clientReadOnly,
        ulong ownerSessionId,
        out byte* outDescriptorJson,
        out nint outPin,
        out nint outPtr);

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

    [LibraryImport(LibName, EntryPoint = "vivarium_shm_pin_lease")]
    internal static partial int ShmPinLease(
        nint host,
        byte* leaseIdUtf8,
        out nint outPin,
        out nint outPtr,
        out nuint outByteLength,
        out int outReadOnly);

    [LibraryImport(LibName, EntryPoint = "vivarium_shm_release_lease")]
    internal static partial int ShmReleaseLease(nint host, byte* leaseIdUtf8);

    [LibraryImport(LibName, EntryPoint = "vivarium_shm_pin_destroy")]
    internal static partial void ShmPinDestroy(nint pin);

    [LibraryImport(LibName, EntryPoint = "vivarium_host_kill_script")]
    internal static partial int HostKillScript(nint host, ulong procId);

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
            StringFree(ptr);
        }
    }

    internal static string BorrowedUtf8(byte* ptr) =>
        ptr is null ? string.Empty : (Marshal.PtrToStringUTF8((nint)ptr) ?? string.Empty);

    internal static string GetLastErrorText() => BorrowedUtf8(LastErrorMessage());

    internal static void ThrowIfError(int status, string operation)
    {
        if (status != VivariumStatus.Ok)
        {
            throw new InvalidOperationException($"{operation} failed (status={status}): {GetLastErrorText()}");
        }
    }
}
