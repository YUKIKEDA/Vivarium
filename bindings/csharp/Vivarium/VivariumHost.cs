using System.Collections.Concurrent;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;

namespace Vivarium;

/// <summary>Configuration options for <see cref="VivariumHost"/>.</summary>
public sealed class VivariumHostOptions
{
    /// <summary>Optional custom Named Pipe or Unix Domain Socket path.</summary>
    public string? CustomEndpoint { get; set; }
    /// <summary>Optional explicit authentication token (random 256-bit when omitted).</summary>
    public string? CustomAuthToken { get; set; }
    /// <summary>Window title published in session discovery metadata.</summary>
    public string? WindowTitle { get; set; }
    /// <summary>Enables live session discovery JSON registration.</summary>
    public bool EnableSessionDiscovery { get; set; }
    /// <summary>Optional scheduler used for commands and transaction scopes (e.g. WPF UI thread).</summary>
    public TaskScheduler? CommandScheduler { get; set; }
    /// <summary>Optional maximum shared-memory bytes per session.</summary>
    public ulong MaxShmBytesPerSession { get; set; }
    /// <summary>Optional maximum shared-memory bytes globally.</summary>
    public ulong MaxTotalShmBytes { get; set; }
    /// <summary>Optional idle timeout for interactive transactions (ms).</summary>
    public long InteractiveTxTimeoutMs { get; set; }
}

/// <summary>Per-request context supplied to generated C# host handler methods.</summary>
public sealed class VivariumRequestContext
{
    internal VivariumRequestContext(
        VivariumHost host,
        ulong reqId,
        ulong txId,
        ulong sessionId,
        CancellationToken cancellationToken)
    {
        Host = host;
        ReqId = reqId;
        TxId = txId;
        SessionId = sessionId;
        CancellationToken = cancellationToken;
    }

    /// <summary>Owning host instance.</summary>
    public VivariumHost Host { get; }
    /// <summary>Internal request token.</summary>
    public ulong ReqId { get; }
    /// <summary>Active transaction ID, or 0 outside a transaction.</summary>
    public ulong TxId { get; }
    /// <summary>Calling client session ID.</summary>
    public ulong SessionId { get; }
    /// <summary>Cancellation token triggered by <c>$/cancelRequest</c>.</summary>
    public CancellationToken CancellationToken { get; }

    /// <summary>Reports progress (<c>0.0..1.0</c>) to the caller via <c>$/progress</c>.</summary>
    public void ReportProgress(double progress, string? message = null) =>
        Host.ReportProgress(ReqId, progress, message);

    /// <summary>Allocates a zero-copy shared-memory blob owned by the calling session.</summary>
    public SharedBlob AllocBlob(int byteLength, bool clientReadOnly = false) =>
        Host.AllocBlob(byteLength, clientReadOnly, SessionId);

    /// <summary>Allocates a zero-copy shared-memory tensor owned by the calling session.</summary>
    public SharedTensor<T> AllocTensor<T>(string dtype, long[] shape, bool clientReadOnly = false)
        where T : unmanaged =>
        Host.AllocTensor<T>(dtype, shape, clientReadOnly, SessionId);

    /// <summary>Pins an existing shared-memory lease by ID.</summary>
    public unsafe SharedBlob PinLease(string leaseId) => Host.PinLease(leaseId);
}

/// <summary>Transaction scope callbacks invoked by <see cref="VivariumHost"/>.</summary>
public interface IVivariumTransactionHandler
{
    /// <summary>Starts a transaction scope.</summary>
    Task BeginAsync(ulong txId, string label, CancellationToken ct);
    /// <summary>Commits an active transaction scope.</summary>
    Task CommitAsync(ulong txId, CancellationToken ct);
    /// <summary>Rolls back an active transaction scope.</summary>
    Task RollbackAsync(ulong txId, CancellationToken ct);
}

/// <summary>Poll-based .NET host runtime wrapping <c>vivarium_ffi</c> with zero reverse callbacks.</summary>
public sealed class VivariumHost : IDisposable
{
    private readonly VivariumHostHandle _handle;
    private readonly Func<VivariumRequestContext, string, byte[], Task<byte[]>> _dispatcher;
    private readonly IVivariumTransactionHandler? _txHandler;
    private readonly TaskScheduler? _commandScheduler;
    private readonly ConcurrentDictionary<ulong, CancellationTokenSource> _cancels = new();
    private readonly CancellationTokenSource _stopCts = new();
    private Thread? _pumpThread;
    private bool _disposed;

    /// <summary>Creates a new Vivarium host from normalized schema JSON.</summary>
    public unsafe VivariumHost(
        string schemaJson,
        Func<VivariumRequestContext, string, byte[], Task<byte[]>> dispatcher,
        VivariumHostOptions? options = null,
        IVivariumTransactionHandler? transactionHandler = null)
    {
        _dispatcher = dispatcher;
        _txHandler = transactionHandler;
        _commandScheduler = options?.CommandScheduler;

        byte[] schemaBytes = ToUtf8Null(schemaJson);
        byte[]? epBytes = options?.CustomEndpoint is { Length: > 0 } ep ? ToUtf8Null(ep) : null;
        byte[]? tokBytes = options?.CustomAuthToken is { Length: > 0 } tok ? ToUtf8Null(tok) : null;
        byte[]? titleBytes = options?.WindowTitle is { Length: > 0 } wt ? ToUtf8Null(wt) : null;

        fixed (byte* pSchema = schemaBytes)
        fixed (byte* pEp = epBytes)
        fixed (byte* pTok = tokBytes)
        fixed (byte* pTitle = titleBytes)
        {
            var cfg = new NativeHostConfig
            {
                SchemaJson = pSchema,
                CustomEndpoint = pEp,
                CustomAuthToken = pTok,
                WindowTitle = pTitle,
                EnableSessionDiscovery = options?.EnableSessionDiscovery == true ? 1 : 0,
                MaxShmBytesPerSession = (nuint)(options?.MaxShmBytesPerSession ?? 0),
                MaxTotalShmBytes = (nuint)(options?.MaxTotalShmBytes ?? 0),
                InteractiveTxTimeoutMs = options?.InteractiveTxTimeoutMs ?? 0,
                HandshakeTimeoutMs = 15_000,
            };
            int status = NativeMethods.HostCreate(&cfg, out nint rawHost);
            NativeMethods.ThrowIfError(status, "vivarium_host_create");
            _handle = new VivariumHostHandle();
            Marshal.InitHandle(_handle, rawHost);
        }
    }

    /// <summary>Active IPC endpoint path after <see cref="Start"/>.</summary>
    public string Endpoint
    {
        get
        {
            unsafe
            {
                NativeMethods.ThrowIfError(
                    NativeMethods.HostGetEndpoint(_handle.DangerousGetHandle(), out byte* ptr),
                    "vivarium_host_get_endpoint");
                return NativeMethods.TakeOwnedUtf8(ptr);
            }
        }
    }

    /// <summary>Active 256-bit authentication token.</summary>
    public string AuthToken
    {
        get
        {
            unsafe
            {
                NativeMethods.ThrowIfError(
                    NativeMethods.HostGetAuthToken(_handle.DangerousGetHandle(), out byte* ptr),
                    "vivarium_host_get_auth_token");
                return NativeMethods.TakeOwnedUtf8(ptr);
            }
        }
    }

    /// <summary>OS-waitable wakeup handle (Win32 Event HANDLE or Unix read fd).</summary>
    public nuint WakeupHandle
    {
        get
        {
            NativeMethods.ThrowIfError(
                NativeMethods.HostGetWakeupHandle(_handle.DangerousGetHandle(), out nuint raw),
                "vivarium_host_get_wakeup_handle");
            return raw;
        }
    }

    /// <summary>Starts the IPC listener and background Poll event loop.</summary>
    public void Start()
    {
        NativeMethods.ThrowIfError(
            NativeMethods.HostStart(_handle.DangerousGetHandle()),
            "vivarium_host_start");
        _pumpThread = new Thread(PumpLoop) { IsBackground = true, Name = "VivariumPollPump" };
        _pumpThread.Start();
    }

    /// <summary>Stops the IPC listener and event pump idempotently.</summary>
    public void Stop()
    {
        if (_stopCts.IsCancellationRequested)
        {
            return;
        }
        _stopCts.Cancel();
        if (!_handle.IsInvalid)
        {
            NativeMethods.HostStop(_handle.DangerousGetHandle());
        }
        _pumpThread?.Join(TimeSpan.FromSeconds(5));
        _pumpThread = null;
    }

    /// <summary>Reports progress (<c>0.0..1.0</c>) for an in-flight request.</summary>
    public unsafe void ReportProgress(ulong reqId, double progress, string? message = null)
    {
        byte[]? msgBytes = message is not null ? ToUtf8Null(message) : null;
        fixed (byte* pMsg = msgBytes)
        {
            _ = NativeMethods.HostReportProgress(_handle.DangerousGetHandle(), reqId, progress, pMsg);
        }
    }

    /// <summary>Broadcasts a pre-serialized JSON event payload to all authenticated clients.</summary>
    public unsafe void PublishEventJson(string topic, ReadOnlySpan<byte> payloadJson)
    {
        byte[] topicBytes = ToUtf8Null(topic);
        fixed (byte* pTopic = topicBytes)
        fixed (byte* pJson = payloadJson)
        {
            NativeMethods.ThrowIfError(
                NativeMethods.HostPublishEvent(_handle.DangerousGetHandle(), pTopic, pJson, (nuint)payloadJson.Length),
                "vivarium_host_publish_event");
        }
    }

    /// <summary>Allocates a pinned zero-copy shared-memory blob.</summary>
    public unsafe SharedBlob AllocBlob(int byteLength, bool clientReadOnly = false, ulong ownerSessionId = 0)
    {
        NativeMethods.ThrowIfError(
            NativeMethods.ShmAllocBlob(
                _handle.DangerousGetHandle(),
                (nuint)byteLength,
                clientReadOnly ? 1 : 0,
                ownerSessionId,
                out byte* descPtr,
                out nint pinPtr,
                out nint dataPtr),
            "vivarium_shm_alloc_blob");
        string descJson = NativeMethods.TakeOwnedUtf8(descPtr);
        var reader = new Utf8JsonReader(Encoding.UTF8.GetBytes(descJson));
        reader.Read();
        var desc = BlobRef.ReadJson(ref reader);
        return new SharedBlob(pinPtr, dataPtr, byteLength, clientReadOnly, desc);
    }

    /// <summary>Allocates a pinned zero-copy shared-memory tensor.</summary>
    public unsafe SharedTensor<T> AllocTensor<T>(string dtype, long[] shape, bool clientReadOnly = false, ulong ownerSessionId = 0)
        where T : unmanaged
    {
        byte[] dtypeBytes = ToUtf8Null(dtype);
        fixed (byte* pDtype = dtypeBytes)
        fixed (long* pShape = shape)
        {
            NativeMethods.ThrowIfError(
                NativeMethods.ShmAllocTensor(
                    _handle.DangerousGetHandle(),
                    pDtype,
                    pShape,
                    (nuint)shape.Length,
                    clientReadOnly ? 1 : 0,
                    ownerSessionId,
                    out byte* descPtr,
                    out nint pinPtr,
                    out nint dataPtr,
                    out nuint byteLen),
                "vivarium_shm_alloc_tensor");
            string descJson = NativeMethods.TakeOwnedUtf8(descPtr);
            var reader = new Utf8JsonReader(Encoding.UTF8.GetBytes(descJson));
            reader.Read();
            var desc = TensorRef.ReadJson(ref reader);
            return new SharedTensor<T>(pinPtr, dataPtr, (long)byteLen, desc);
        }
    }

    /// <summary>Pins an existing shared-memory lease by ID.</summary>
    public unsafe SharedBlob PinLease(string leaseId)
    {
        byte[] idBytes = ToUtf8Null(leaseId);
        fixed (byte* pId = idBytes)
        {
            NativeMethods.ThrowIfError(
                NativeMethods.ShmPinLease(
                    _handle.DangerousGetHandle(),
                    pId,
                    out nint pinPtr,
                    out nint dataPtr,
                    out nuint byteLen,
                    out int ro),
                "vivarium_shm_pin_lease");
            return new SharedBlob(pinPtr, dataPtr, (long)byteLen, ro != 0, null);
        }
    }

    /// <summary>Releases a shared-memory lease by ID.</summary>
    public unsafe void ReleaseLease(string leaseId)
    {
        byte[] idBytes = ToUtf8Null(leaseId);
        fixed (byte* pId = idBytes)
        {
            _ = NativeMethods.ShmReleaseLease(_handle.DangerousGetHandle(), pId);
        }
    }

    private unsafe void PumpLoop()
    {
        nint rawHost = _handle.DangerousGetHandle();
        while (!_stopCts.IsCancellationRequested)
        {
            NativeEvent ev = default;
            int status = NativeMethods.HostWaitEvent(rawHost, 200, &ev);
            if (status != VivariumStatus.Ok)
            {
                break;
            }
            if (ev.Kind == VivariumEventKind.None)
            {
                continue;
            }
            try
            {
                switch (ev.Kind)
                {
                    case VivariumEventKind.Request:
                        {
                            ulong reqId = ev.ReqId;
                            ulong txId = ev.TxId;
                            ulong sessionId = ev.SessionId;
                            bool isQuery = ev.IsQuery != 0;
                            string method = NativeMethods.BorrowedUtf8(ev.TextUtf8);
                            byte[] payload = ev.PayloadPtr is not null && ev.PayloadLen > 0
                                ? new ReadOnlySpan<byte>(ev.PayloadPtr, (int)ev.PayloadLen).ToArray()
                                : [];
                            var cts = new CancellationTokenSource();
                            _cancels[reqId] = cts;
                            var ctx = new VivariumRequestContext(this, reqId, txId, sessionId, cts.Token);
                            _ = ScheduleAsync(isQuery, () => HandleRequestAsync(ctx, method, payload, cts));
                            break;
                        }
                    case VivariumEventKind.Cancel:
                        if (_cancels.TryGetValue(ev.ReqId, out var cancelCts))
                        {
                            cancelCts.Cancel();
                        }
                        break;
                    case VivariumEventKind.TxBegin:
                        {
                            ulong reqId = ev.ReqId;
                            ulong txId = ev.TxId;
                            string label = NativeMethods.BorrowedUtf8(ev.TextUtf8);
                            _ = ScheduleAsync(false, () => HandleTxAsync(reqId, () =>
                                _txHandler is not null ? _txHandler.BeginAsync(txId, label, _stopCts.Token) : Task.CompletedTask));
                            break;
                        }
                    case VivariumEventKind.TxCommit:
                        {
                            ulong reqId = ev.ReqId;
                            ulong txId = ev.TxId;
                            _ = ScheduleAsync(false, () => HandleTxAsync(reqId, () =>
                                _txHandler is not null ? _txHandler.CommitAsync(txId, _stopCts.Token) : Task.CompletedTask));
                            break;
                        }
                    case VivariumEventKind.TxRollback:
                        {
                            ulong reqId = ev.ReqId;
                            ulong txId = ev.TxId;
                            _ = ScheduleAsync(false, () => HandleTxAsync(reqId, () =>
                                _txHandler is not null ? _txHandler.RollbackAsync(txId, _stopCts.Token) : Task.CompletedTask));
                            break;
                        }
                }
            }
            finally
            {
                NativeMethods.EventFree(&ev);
            }
        }
    }

    private Task ScheduleAsync(bool isQuery, Func<Task> work)
    {
        if (!isQuery && _commandScheduler is not null)
        {
            return Task.Factory.StartNew(work, CancellationToken.None, TaskCreationOptions.None, _commandScheduler).Unwrap();
        }
        return Task.Run(work);
    }

    private async Task HandleRequestAsync(
        VivariumRequestContext ctx,
        string method,
        byte[] payload,
        CancellationTokenSource cts)
    {
        try
        {
            byte[] result = await _dispatcher(ctx, method, payload).ConfigureAwait(false);
            ReplyOk(ctx.ReqId, result);
        }
        catch (OperationCanceledException)
        {
            ReplyErr(ctx.ReqId, VivariumErrorCodes.OperationCancelled, "operation cancelled", null);
        }
        catch (VivariumRpcException rex)
        {
            ReplyErr(ctx.ReqId, rex.RpcCode, rex.Message, rex.DataJson);
        }
        catch (Exception ex)
        {
            ReplyErr(ctx.ReqId, VivariumErrorCodes.InternalError, ex.Message, null);
        }
        finally
        {
            _cancels.TryRemove(ctx.ReqId, out _);
            cts.Dispose();
        }
    }

    private async Task HandleTxAsync(ulong reqId, Func<Task> action)
    {
        try
        {
            await action().ConfigureAwait(false);
            ReplyOk(reqId, NullJson);
        }
        catch (Exception ex)
        {
            ReplyErr(reqId, VivariumErrorCodes.TransactionAborted, ex.Message, null);
        }
    }

    private static readonly byte[] NullJson = "null"u8.ToArray();

    private unsafe void ReplyOk(ulong reqId, byte[] json)
    {
        if (_stopCts.IsCancellationRequested || _handle.IsInvalid)
        {
            return;
        }
        fixed (byte* p = json)
        {
            _ = NativeMethods.HostReplyOk(_handle.DangerousGetHandle(), reqId, p, (nuint)json.Length);
        }
    }

    private unsafe void ReplyErr(ulong reqId, int code, string message, byte[]? dataJson)
    {
        if (_stopCts.IsCancellationRequested || _handle.IsInvalid)
        {
            return;
        }
        byte[] msgBytes = ToUtf8Null(message);
        fixed (byte* pMsg = msgBytes)
        fixed (byte* pData = dataJson)
        {
            _ = NativeMethods.HostReplyErr(
                _handle.DangerousGetHandle(),
                reqId,
                code,
                pMsg,
                pData,
                (nuint)(dataJson?.Length ?? 0));
        }
    }

    private static byte[] ToUtf8Null(string value)
    {
        int len = Encoding.UTF8.GetByteCount(value);
        byte[] buf = new byte[len + 1];
        Encoding.UTF8.GetBytes(value, buf);
        buf[len] = 0;
        return buf;
    }

    /// <inheritdoc />
    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        _disposed = true;
        Stop();
        _handle.Dispose();
        _stopCts.Dispose();
    }
}
