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
    /// <param name="progress">Completion fraction clamped to <c>[0.0, 1.0]</c>.</param>
    /// <param name="message">Optional status message forwarded to the caller.</param>
    public void ReportProgress(double progress, string? message = null) =>
        Host.ReportProgress(ReqId, progress, message);

    /// <summary>Allocates a zero-copy shared-memory blob owned by the calling session.</summary>
    /// <param name="byteLength">Requested buffer size in bytes.</param>
    /// <param name="clientReadOnly">When <see langword="true"/>, restricts guest views to read-only.</param>
    /// <returns>Pinned <see cref="SharedBlob"/> guard that must be disposed when finished.</returns>
    public SharedBlob AllocBlob(int byteLength, bool clientReadOnly = false) =>
        Host.AllocBlob(byteLength, clientReadOnly, SessionId);

    /// <summary>Allocates a zero-copy shared-memory tensor owned by the calling session.</summary>
    /// <typeparam name="T">Unmanaged scalar element type matching <paramref name="dtype"/>.</typeparam>
    /// <param name="dtype">Canonical dtype name (for example <c>"f32"</c>).</param>
    /// <param name="shape">Dimension extents of the tensor.</param>
    /// <param name="clientReadOnly">When <see langword="true"/>, restricts guest views to read-only.</param>
    /// <returns>Pinned <see cref="SharedTensor{T}"/> guard that must be disposed when finished.</returns>
    public SharedTensor<T> AllocTensor<T>(string dtype, long[] shape, bool clientReadOnly = false)
        where T : unmanaged =>
        Host.AllocTensor<T>(dtype, shape, clientReadOnly, SessionId);

    /// <summary>Pins an existing shared-memory lease by ID.</summary>
    /// <param name="leaseId">Lease identifier received from a <see cref="BlobRef"/> or <see cref="TensorRef"/>.</param>
    /// <returns>Pinned <see cref="SharedBlob"/> guard keeping the mapping alive.</returns>
    public SharedBlob PinLease(string leaseId) => Host.PinLease(leaseId);
}

/// <summary>Transaction scope callbacks invoked by <see cref="VivariumHost"/>.</summary>
public interface IVivariumTransactionHandler
{
    /// <summary>Starts a transaction scope.</summary>
    /// <param name="txId">Host transaction identifier.</param>
    /// <param name="label">Human-readable transaction label.</param>
    /// <param name="ct">Cancellation token signaled when the host stops.</param>
    /// <returns>Task completing when the transaction scope is open.</returns>
    Task BeginAsync(ulong txId, string label, CancellationToken ct);
    /// <summary>Commits an active transaction scope.</summary>
    /// <param name="txId">Host transaction identifier.</param>
    /// <param name="ct">Cancellation token signaled when the host stops.</param>
    /// <returns>Task completing when the transaction has committed.</returns>
    Task CommitAsync(ulong txId, CancellationToken ct);
    /// <summary>Rolls back an active transaction scope.</summary>
    /// <param name="txId">Host transaction identifier.</param>
    /// <param name="ct">Cancellation token signaled when the host stops.</param>
    /// <returns>Task completing when the transaction has rolled back.</returns>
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
    private readonly ConcurrentDictionary<long, Task> _inflight = new();
    private readonly CancellationTokenSource _stopCts = new();
    private long _nextTaskId;
    private Thread? _pumpThread;
    private int _stopping;
    private int _disposed;

    /// <summary>Creates a new Vivarium host from normalized schema JSON.</summary>
    /// <param name="schemaJson">Normalized <c>SchemaIr</c> JSON string describing the contract.</param>
    /// <param name="dispatcher">Callback invoked with <c>(ctx, method, payloadJson)</c> for each RPC request.</param>
    /// <param name="options">Optional listener, discovery, scheduler, and quota configuration.</param>
    /// <param name="transactionHandler">Optional callback handler for batch and interactive transactions.</param>
    /// <remarks>The native handle is protected with <c>SafeHandle.DangerousAddRef</c> and awaited on <see cref="Dispose"/>.</remarks>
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

    private T WithHandle<T>(Func<nint, T> action)
    {
        bool added = false;
        try
        {
            _handle.DangerousAddRef(ref added);
            return action(_handle.DangerousGetHandle());
        }
        finally
        {
            if (added)
            {
                _handle.DangerousRelease();
            }
        }
    }

    private void WithHandle(Action<nint> action)
    {
        bool added = false;
        try
        {
            _handle.DangerousAddRef(ref added);
            action(_handle.DangerousGetHandle());
        }
        finally
        {
            if (added)
            {
                _handle.DangerousRelease();
            }
        }
    }

    private void TryWithHandle(Action<nint> action)
    {
        if (Volatile.Read(ref _disposed) != 0)
        {
            return;
        }
        bool added = false;
        try
        {
            _handle.DangerousAddRef(ref added);
            action(_handle.DangerousGetHandle());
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
        }
    }

    /// <summary>Active IPC endpoint path after <see cref="Start"/>.</summary>
    public string Endpoint => WithHandle(raw =>
    {
        unsafe
        {
            NativeMethods.ThrowIfError(
                NativeMethods.HostGetEndpoint(raw, out byte* ptr),
                "vivarium_host_get_endpoint");
            return NativeMethods.TakeOwnedUtf8(ptr);
        }
    });

    /// <summary>Active 256-bit authentication token.</summary>
    public string AuthToken => WithHandle(raw =>
    {
        unsafe
        {
            NativeMethods.ThrowIfError(
                NativeMethods.HostGetAuthToken(raw, out byte* ptr),
                "vivarium_host_get_auth_token");
            return NativeMethods.TakeOwnedUtf8(ptr);
        }
    });

    /// <summary>OS-waitable wakeup handle (Win32 Event HANDLE or Unix read fd).</summary>
    public nuint WakeupHandle => WithHandle(raw =>
    {
        NativeMethods.ThrowIfError(
            NativeMethods.HostGetWakeupHandle(raw, out nuint wakeup),
            "vivarium_host_get_wakeup_handle");
        return wakeup;
    });

    /// <summary>Starts the IPC listener and background Poll event loop.</summary>
    public void Start()
    {
        WithHandle(raw =>
            NativeMethods.ThrowIfError(
                NativeMethods.HostStart(raw),
                "vivarium_host_start"));
        _pumpThread = new Thread(PumpLoop) { IsBackground = true, Name = "VivariumPollPump" };
        _pumpThread.Start();
    }

    /// <summary>Stops the IPC listener, joins the event pump, and waits for in-flight handlers.</summary>
    public void Stop()
    {
        if (Interlocked.Exchange(ref _stopping, 1) != 0)
        {
            return;
        }
        _stopCts.Cancel();
        TryWithHandle(raw => NativeMethods.HostStop(raw));
        _pumpThread?.Join(TimeSpan.FromSeconds(5));
        _pumpThread = null;
        Task[] pending = [.. _inflight.Values];
        if (pending.Length > 0)
        {
            try
            {
                Task.WhenAll(pending).Wait(TimeSpan.FromSeconds(5));
            }
            catch (AggregateException)
            {
            }
        }
    }

    /// <summary>Reports progress (<c>0.0..1.0</c>) for an in-flight request.</summary>
    /// <param name="reqId">Request token identifying the active call.</param>
    /// <param name="progress">Completion fraction clamped to <c>[0.0, 1.0]</c>.</param>
    /// <param name="message">Optional status message forwarded to the caller.</param>
    public void ReportProgress(ulong reqId, double progress, string? message = null)
    {
        byte[]? msgBytes = message is not null ? ToUtf8Null(message) : null;
        TryWithHandle(raw =>
        {
            unsafe
            {
                fixed (byte* pMsg = msgBytes)
                {
                    _ = NativeMethods.HostReportProgress(raw, reqId, progress, pMsg);
                }
            }
        });
    }

    /// <summary>Broadcasts a pre-serialized JSON event payload to all authenticated clients.</summary>
    /// <param name="topic">Event topic name matching the schema.</param>
    /// <param name="payloadJson">UTF-8 JSON payload bytes.</param>
    public void PublishEventJson(string topic, ReadOnlySpan<byte> payloadJson)
    {
        byte[] topicBytes = ToUtf8Null(topic);
        byte[] payloadCopy = payloadJson.ToArray();
        WithHandle(raw =>
        {
            unsafe
            {
                fixed (byte* pTopic = topicBytes)
                fixed (byte* pJson = payloadCopy)
                {
                    NativeMethods.ThrowIfError(
                        NativeMethods.HostPublishEvent(raw, pTopic, pJson, (nuint)payloadCopy.Length),
                        "vivarium_host_publish_event");
                }
            }
        });
    }

    /// <summary>Allocates a pinned zero-copy shared-memory blob.</summary>
    /// <param name="byteLength">Requested buffer size in bytes.</param>
    /// <param name="clientReadOnly">When <see langword="true"/>, marks the guest descriptor read-only.</param>
    /// <param name="ownerSessionId">Owning session ID, or <c>0</c> for host-owned allocations.</param>
    /// <returns>Pinned <see cref="SharedBlob"/> guard that must be disposed when finished.</returns>
    public SharedBlob AllocBlob(int byteLength, bool clientReadOnly = false, ulong ownerSessionId = 0) =>
        WithHandle(raw =>
        {
            unsafe
            {
                NativeMethods.ThrowIfError(
                    NativeMethods.ShmAllocBlob(
                        raw,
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
        });

    /// <summary>Allocates a pinned zero-copy shared-memory tensor.</summary>
    /// <typeparam name="T">Unmanaged scalar element type matching <paramref name="dtype"/>.</typeparam>
    /// <param name="dtype">Canonical dtype name (for example <c>"f32"</c>).</param>
    /// <param name="shape">Dimension extents of the tensor.</param>
    /// <param name="clientReadOnly">When <see langword="true"/>, marks the guest descriptor read-only.</param>
    /// <param name="ownerSessionId">Owning session ID, or <c>0</c> for host-owned allocations.</param>
    /// <returns>Pinned <see cref="SharedTensor{T}"/> guard that must be disposed when finished.</returns>
    public SharedTensor<T> AllocTensor<T>(string dtype, long[] shape, bool clientReadOnly = false, ulong ownerSessionId = 0)
        where T : unmanaged =>
        WithHandle(raw =>
        {
            unsafe
            {
                byte[] dtypeBytes = ToUtf8Null(dtype);
                fixed (byte* pDtype = dtypeBytes)
                fixed (long* pShape = shape)
                {
                    NativeMethods.ThrowIfError(
                        NativeMethods.ShmAllocTensor(
                            raw,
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
        });

    /// <summary>Pins an existing shared-memory lease by ID.</summary>
    /// <param name="leaseId">Lease identifier received from a <see cref="BlobRef"/> or <see cref="TensorRef"/>.</param>
    /// <returns>Pinned <see cref="SharedBlob"/> guard keeping the mapping alive.</returns>
    public SharedBlob PinLease(string leaseId) =>
        WithHandle(raw =>
        {
            unsafe
            {
                byte[] idBytes = ToUtf8Null(leaseId);
                fixed (byte* pId = idBytes)
                {
                    NativeMethods.ThrowIfError(
                        NativeMethods.ShmPinLease(
                            raw,
                            pId,
                            out nint pinPtr,
                            out nint dataPtr,
                            out nuint byteLen,
                            out int ro),
                        "vivarium_shm_pin_lease");
                    return new SharedBlob(pinPtr, dataPtr, (long)byteLen, ro != 0, null);
                }
            }
        });

    /// <summary>Releases a shared-memory lease by ID.</summary>
    /// <param name="leaseId">Lease identifier to release.</param>
    public void ReleaseLease(string leaseId)
    {
        byte[] idBytes = ToUtf8Null(leaseId);
        TryWithHandle(raw =>
        {
            unsafe
            {
                fixed (byte* pId = idBytes)
                {
                    _ = NativeMethods.ShmReleaseLease(raw, pId);
                }
            }
        });
    }

    private unsafe void PumpLoop()
    {
        bool added = false;
        try
        {
            _handle.DangerousAddRef(ref added);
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
                                TrackTask(isQuery, () => HandleRequestAsync(ctx, method, payload, cts));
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
                                TrackTask(false, () => HandleTxAsync(reqId, () =>
                                    _txHandler is not null ? _txHandler.BeginAsync(txId, label, _stopCts.Token) : Task.CompletedTask));
                                break;
                            }
                        case VivariumEventKind.TxCommit:
                            {
                                ulong reqId = ev.ReqId;
                                ulong txId = ev.TxId;
                                TrackTask(false, () => HandleTxAsync(reqId, () =>
                                    _txHandler is not null ? _txHandler.CommitAsync(txId, _stopCts.Token) : Task.CompletedTask));
                                break;
                            }
                        case VivariumEventKind.TxRollback:
                            {
                                ulong reqId = ev.ReqId;
                                ulong txId = ev.TxId;
                                TrackTask(false, () => HandleTxAsync(reqId, () =>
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
        finally
        {
            if (added)
            {
                _handle.DangerousRelease();
            }
        }
    }

    private void TrackTask(bool isQuery, Func<Task> work)
    {
        long id = Interlocked.Increment(ref _nextTaskId);
        async Task RunTracked()
        {
            try
            {
                await work().ConfigureAwait(false);
            }
            finally
            {
                _inflight.TryRemove(id, out _);
            }
        }

        Task task = !isQuery && _commandScheduler is not null
            ? Task.Factory.StartNew(RunTracked, CancellationToken.None, TaskCreationOptions.None, _commandScheduler).Unwrap()
            : Task.Run(RunTracked);
        _inflight[id] = task;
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

    private void ReplyOk(ulong reqId, byte[] json)
    {
        if (_stopCts.IsCancellationRequested)
        {
            return;
        }
        TryWithHandle(raw =>
        {
            unsafe
            {
                fixed (byte* p = json)
                {
                    _ = NativeMethods.HostReplyOk(raw, reqId, p, (nuint)json.Length);
                }
            }
        });
    }

    private void ReplyErr(ulong reqId, int code, string message, byte[]? dataJson)
    {
        if (_stopCts.IsCancellationRequested)
        {
            return;
        }
        byte[] msgBytes = ToUtf8Null(message);
        TryWithHandle(raw =>
        {
            unsafe
            {
                fixed (byte* pMsg = msgBytes)
                fixed (byte* pData = dataJson)
                {
                    _ = NativeMethods.HostReplyErr(
                        raw,
                        reqId,
                        code,
                        pMsg,
                        pData,
                        (nuint)(dataJson?.Length ?? 0));
                }
            }
        });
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
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }
        Stop();
        _handle.Dispose();
        _stopCts.Dispose();
    }
}
