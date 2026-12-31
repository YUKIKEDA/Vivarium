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
    /// <summary>Optional override directory for session discovery JSON files.</summary>
    public string? SessionDiscoveryBaseDir { get; set; }
    /// <summary>Optional override directory for file-backed shared-memory mappings.</summary>
    public string? SharedMemoryDir { get; set; }
    /// <summary>Optional override for Unix <c>XDG_RUNTIME_DIR</c> socket placement.</summary>
    public string? XdgRuntimeDir { get; set; }
    /// <summary>Maximum LSP frame payload size in bytes (0 uses 64 MiB default).</summary>
    public nuint MaxFrameBytes { get; set; }
    /// <summary>Maximum simultaneous authenticated guest sessions (0 means unlimited).</summary>
    public nuint MaxConcurrentSessions { get; set; }
    /// <summary>Optional scheduler used for commands and transaction scopes (e.g. WPF UI thread).</summary>
    public TaskScheduler? CommandScheduler { get; set; }
    /// <summary>Optional scheduler used for read-only queries (defaults to the thread pool when null).</summary>
    public TaskScheduler? QueryScheduler { get; set; }
    /// <summary>Optional maximum shared-memory bytes per session (0 means unlimited).</summary>
    public ulong MaxShmBytesPerSession { get; set; }
    /// <summary>Optional maximum shared-memory bytes globally (0 means unlimited).</summary>
    public ulong MaxTotalShmBytes { get; set; }
    /// <summary>Optional idle timeout for interactive transactions (ms, 0 disables).</summary>
    public long InteractiveTxTimeoutMs { get; set; }
    /// <summary>Timeout before disconnecting unauthenticated sockets (ms, 0 disables).</summary>
    public long HandshakeTimeoutMs { get; set; } = 15_000;
    /// <summary>Optional callback invoked on the command lane when a guest session disconnects.</summary>
    public Action<ulong>? OnSessionClosed { get; set; }
}

/// <summary>Per-request context supplied to generated C# host handler methods.</summary>
public sealed class VivariumRequestContext
{
    /// <summary>Creates a request context bound to the active RPC call.</summary>
    /// <param name="host">Owning host instance.</param>
    /// <param name="reqId">Internal request correlation identifier.</param>
    /// <param name="txId">Active transaction identifier, or 0 outside a transaction.</param>
    /// <param name="sessionId">Calling client session identifier.</param>
    /// <param name="cancellationToken">Token triggered when <c>$/cancelRequest</c> arrives.</param>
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
public sealed class VivariumHost : IDisposable, IAsyncDisposable
{
    /// <summary>Tracks completion and output callback state for one supervised Python script.</summary>
    private sealed class ScriptWaiter
    {
        /// <summary>Completion source resolved on <c>ScriptExit</c> or host shutdown.</summary>
        public TaskCompletionSource<VivariumScriptResult> Completion { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);

        /// <summary>Optional streaming stdout/stderr line callback.</summary>
        public Action<VivariumScriptOutputLine>? OnOutput { get; init; }
    }

    /// <summary>Pre-encoded JSON <c>null</c> bytes reused for void transaction acknowledgements.</summary>
    private static readonly byte[] NullJson = "null"u8.ToArray();

    /// <summary>Owning SafeHandle preventing premature native host destruction.</summary>
    private readonly VivariumHostHandle _handle;
    /// <summary>Generated contract dispatcher invoked for each incoming RPC request.</summary>
    private readonly Func<VivariumRequestContext, string, byte[], Task<byte[]>> _dispatcher;
    /// <summary>Optional transaction lifecycle handler for batch and interactive scopes.</summary>
    private readonly IVivariumTransactionHandler? _txHandler;
    /// <summary>Optional scheduler pinning commands and transaction callbacks (e.g. WPF UI thread).</summary>
    private readonly TaskScheduler? _commandScheduler;
    /// <summary>Optional scheduler pinning read-only queries (defaults to the thread pool).</summary>
    private readonly TaskScheduler? _queryScheduler;
    /// <summary>Optional callback invoked on the command lane when a guest session disconnects.</summary>
    private readonly Action<ulong>? _onSessionClosed;
    /// <summary>Synchronizes disposal and cancellation of one request's <see cref="CancellationTokenSource"/> without invoking callbacks under lock.</summary>
    internal sealed class RequestCancelSlot : IDisposable
    {
        /// <summary>Guards state transitions between <see cref="TryCancel"/> and <see cref="Dispose"/>.</summary>
        private readonly object _gate = new();
        /// <summary>Underlying token source cancelled by <c>$/cancelRequest</c>.</summary>
        private readonly CancellationTokenSource _cts = new();
        /// <summary>Set once <see cref="TryCancel"/> has claimed cancellation.</summary>
        private bool _cancelRequested;
        /// <summary>True while <c>_cts.Cancel()</c> is executing outside <see cref="_gate"/>.</summary>
        private bool _cancelling;
        /// <summary>Set once <see cref="Dispose"/> has been requested.</summary>
        private bool _disposeRequested;

        /// <summary>Gets the cooperative cancellation token exposed to handlers.</summary>
        public CancellationToken Token => _cts.Token;

        /// <summary>Signals cancellation outside <see cref="_gate"/>, deferring disposal if racing <see cref="Dispose"/>.</summary>
        public void TryCancel()
        {
            lock (_gate)
            {
                if (_disposeRequested || _cancelRequested)
                {
                    return;
                }
                _cancelRequested = true;
                _cancelling = true;
            }
            // Invoke registered CancellationToken callbacks without holding _gate to avoid lock inversion deadlocks.
            try
            {
                _cts.Cancel();
            }
            finally
            {
                bool shouldDispose;
                lock (_gate)
                {
                    _cancelling = false;
                    shouldDispose = _disposeRequested;
                }
                if (shouldDispose)
                {
                    _cts.Dispose();
                }
            }
        }

        /// <summary>Disposes the underlying token source immediately unless cancellation is currently running.</summary>
        public void Dispose()
        {
            bool shouldDispose;
            lock (_gate)
            {
                if (_disposeRequested)
                {
                    return;
                }
                _disposeRequested = true;
                shouldDispose = !_cancelling;
            }
            if (shouldDispose)
            {
                _cts.Dispose();
            }
        }
    }

    /// <summary>Active cancellation slots keyed by in-flight request ID.</summary>
    private readonly ConcurrentDictionary<ulong, RequestCancelSlot> _cancels = new();
    /// <summary>Guards <see cref="_serialTail"/> for FIFO command/transaction dispatch when no scheduler is set.</summary>
    private readonly object _serialLock = new();
    /// <summary>Tail task serializing commands, in-transaction queries, and tx lifecycle events.</summary>
    private Task _serialTail = Task.CompletedTask;
    /// <summary>In-flight handler tasks awaited during <see cref="Stop"/> to avoid UAF.</summary>
    private readonly ConcurrentDictionary<long, Task> _inflight = new();
    /// <summary>Waiters for active supervised Python scripts keyed by native process ID.</summary>
    private readonly ConcurrentDictionary<ulong, ScriptWaiter> _scriptWaiters = new();
    /// <summary>Guarded by <see cref="_scriptWaiters"/> monitor lock; forbids late spawns after shutdown begins.</summary>
    private bool _scriptsStopped;
    /// <summary>Cancellation source signaling shutdown to the pump loop and handlers.</summary>
    private readonly CancellationTokenSource _stopCts = new();
    /// <summary>Monotonic key generator for <see cref="_inflight"/> entries.</summary>
    private long _nextTaskId;
    /// <summary>Dedicated background thread draining native poll events.</summary>
    private Thread? _pumpThread;
    /// <summary>Guards one-time initialization of <see cref="_stopTask"/>.</summary>
    private readonly object _stopLock = new();
    /// <summary>Shared asynchronous shutdown task created on first stop call.</summary>
    private Task<bool>? _stopTask;
    /// <summary>Atomic flag recording whether all background pump and handler tasks finished cleanly.</summary>
    private int _stoppedCleanly;
    /// <summary>Atomic guard ensuring <see cref="Stop"/> runs once.</summary>
    private int _stopping;
    /// <summary>Atomic guard ensuring <see cref="Dispose"/> runs once.</summary>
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
        _queryScheduler = options?.QueryScheduler;
        _onSessionClosed = options?.OnSessionClosed;

        byte[] schemaBytes = VivariumPython.ToUtf8Null(schemaJson);
        byte[]? epBytes = options?.CustomEndpoint is { Length: > 0 } ep ? VivariumPython.ToUtf8Null(ep) : null;
        byte[]? tokBytes = options?.CustomAuthToken is { Length: > 0 } tok ? VivariumPython.ToUtf8Null(tok) : null;
        byte[]? titleBytes = options?.WindowTitle is { Length: > 0 } wt ? VivariumPython.ToUtf8Null(wt) : null;
        byte[]? sessionDirBytes = options?.SessionDiscoveryBaseDir is { Length: > 0 } sd ? VivariumPython.ToUtf8Null(sd) : null;
        byte[]? shmDirBytes = options?.SharedMemoryDir is { Length: > 0 } sm ? VivariumPython.ToUtf8Null(sm) : null;
        byte[]? xdgDirBytes = options?.XdgRuntimeDir is { Length: > 0 } xd ? VivariumPython.ToUtf8Null(xd) : null;

        // Pin all UTF-8 config strings until vivarium_host_create finishes copying them.
        fixed (byte* pSchema = schemaBytes)
        fixed (byte* pEp = epBytes)
        fixed (byte* pTok = tokBytes)
        fixed (byte* pTitle = titleBytes)
        fixed (byte* pSessionDir = sessionDirBytes)
        fixed (byte* pShmDir = shmDirBytes)
        fixed (byte* pXdgDir = xdgDirBytes)
        {
            var cfg = new NativeHostConfig
            {
                SchemaJson = pSchema,
                CustomEndpoint = pEp,
                CustomAuthToken = pTok,
                WindowTitle = pTitle,
                EnableSessionDiscovery = options?.EnableSessionDiscovery == true ? 1 : 0,
                SessionDiscoveryBaseDir = pSessionDir,
                SharedMemoryDir = pShmDir,
                XdgRuntimeDir = pXdgDir,
                MaxFrameBytes = options?.MaxFrameBytes ?? 0,
                MaxConcurrentSessions = options?.MaxConcurrentSessions ?? 0,
                MaxShmBytesPerSession = (nuint)(options?.MaxShmBytesPerSession ?? 0),
                MaxTotalShmBytes = (nuint)(options?.MaxTotalShmBytes ?? 0),
                InteractiveTxTimeoutMs = options?.InteractiveTxTimeoutMs ?? 0,
                HandshakeTimeoutMs = options?.HandshakeTimeoutMs ?? 15_000,
            };
            int status = NativeMethods.HostCreate(&cfg, out nint rawHost);
            NativeMethods.ThrowIfError(status, "vivarium_host_create");
            _handle = new VivariumHostHandle();
            Marshal.InitHandle(_handle, rawHost);
        }
    }

    /// <summary>Executes a delegate returning a value while holding a SafeHandle ref-count guard.</summary>
    /// <typeparam name="T">Return type of the delegate.</typeparam>
    /// <param name="action">Callback receiving the validated raw native host handle.</param>
    /// <returns>Value returned by <paramref name="action"/>.</returns>
    private T WithHandle<T>(Func<nint, T> action)
    {
        bool added = false;
        try
        {
            // Prevent concurrent Dispose() from freeing native memory mid-call.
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

    /// <summary>Executes a void delegate while holding a SafeHandle ref-count guard.</summary>
    /// <param name="action">Callback receiving the validated raw native host handle.</param>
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

    /// <summary>Best-effort handle access that quietly skips work if the host is already disposed.</summary>
    /// <param name="action">Callback receiving the validated raw native host handle.</param>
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
            // SafeHandle transitioned to closed between the volatile read and DangerousAddRef.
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

    /// <summary>Unique instance identifier published in session discovery files.</summary>
    public string InstanceId => WithHandle(raw =>
    {
        unsafe
        {
            NativeMethods.ThrowIfError(
                NativeMethods.HostGetInstanceId(raw, out byte* ptr),
                "vivarium_host_get_instance_id");
            return NativeMethods.TakeOwnedUtf8(ptr);
        }
    });

    /// <summary>Path to the registered session discovery JSON file, or empty when disabled.</summary>
    public string SessionFilePath => WithHandle(raw =>
    {
        unsafe
        {
            NativeMethods.ThrowIfError(
                NativeMethods.HostGetSessionFilePath(raw, out byte* ptr),
                "vivarium_host_get_session_file_path");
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
    public void Stop() => StopAsync(TimeSpan.FromSeconds(5)).GetAwaiter().GetResult();

    /// <summary>Asynchronously stops the IPC listener and waits up to 5 seconds for active work.</summary>
    /// <returns>Task completing when shutdown finishes or the default timeout elapses.</returns>
    public Task StopAsync() => StopAsync(TimeSpan.FromSeconds(5));

    /// <summary>Asynchronously stops the IPC listener and waits up to <paramref name="timeout"/> without blocking the caller thread.</summary>
    /// <param name="timeout">Maximum duration to wait for the pump thread and in-flight handler tasks.</param>
    /// <returns>Task completing when shutdown finishes or <paramref name="timeout"/> elapses.</returns>
    public async Task StopAsync(TimeSpan timeout)
    {
        Task<bool> shared;
        lock (_stopLock)
        {
            _stopTask ??= StopCoreAsync(timeout);
            shared = _stopTask;
        }
        await shared.ConfigureAwait(false);
    }

    /// <summary>Performs the single-shot asynchronous host shutdown sequence.</summary>
    /// <param name="timeout">Maximum duration to wait for pump exit and in-flight tasks.</param>
    /// <returns><see langword="true"/> if both the pump thread and all in-flight tasks completed before timeout.</returns>
    private async Task<bool> StopCoreAsync(TimeSpan timeout)
    {
        Thread? pump = null;
        if (Interlocked.Exchange(ref _stopping, 1) == 0)
        {
            _stopCts.Cancel();
            TryWithHandle(raw => NativeMethods.HostStop(raw));
            pump = Interlocked.Exchange(ref _pumpThread, null);
        }

        // Atomically close script admission and snapshot active waiters so Stop never races RunScriptAsync.
        List<ScriptWaiter> toCancel = [];
        lock (_scriptWaiters)
        {
            _scriptsStopped = true;
            foreach (KeyValuePair<ulong, ScriptWaiter> entry in _scriptWaiters)
            {
                toCancel.Add(entry.Value);
            }
            _scriptWaiters.Clear();
        }
        foreach (ScriptWaiter waiter in toCancel)
        {
            waiter.Completion.TrySetResult(new VivariumScriptResult(-1, TimedOut: false, Cancelled: true));
        }

        bool pumpJoined = true;
        if (pump is not null)
        {
            // Join the blocking native poll thread on the thread pool so UI threads never deadlock.
            pumpJoined = await Task.Run(() => pump.Join(timeout)).ConfigureAwait(false);
        }

        Task[] pending = [.. _inflight.Values];
        bool pendingCompleted = true;
        if (pending.Length > 0)
        {
            Task allTask = Task.WhenAll(pending);
            Task finished = await Task.WhenAny(allTask, Task.Delay(timeout)).ConfigureAwait(false);
            pendingCompleted = ReferenceEquals(finished, allTask);
            if (pendingCompleted)
            {
                try
                {
                    await allTask.ConfigureAwait(false);
                }
                catch (Exception)
                {
                    // Individual handler failures are already mapped to JSON-RPC error replies.
                }
            }
            else if (pumpJoined)
            {
                // Defer _stopCts disposal until timed-out tasks actually drain to prevent ObjectDisposedException.
                // Skip scheduling disposal if the pump thread also failed to exit so it never observes a disposed CTS.
                _ = allTask.ContinueWith(
                    _ => _stopCts.Dispose(),
                    CancellationToken.None,
                    TaskContinuationOptions.ExecuteSynchronously,
                    TaskScheduler.Default);
            }
        }

        bool clean = pumpJoined && pendingCompleted;
        if (clean)
        {
            Interlocked.Exchange(ref _stoppedCleanly, 1);
        }
        return clean;
    }

    /// <summary>Spawns a supervised Python script asynchronously and returns its process ID.</summary>
    /// <param name="options">Launch configuration for the script subprocess.</param>
    /// <returns>Process ID used with <see cref="KillScript"/> and script lifecycle events.</returns>
    public ulong SpawnScript(VivariumScriptOptions options)
    {
        ArgumentNullException.ThrowIfNull(options);
        ArgumentException.ThrowIfNullOrWhiteSpace(options.ScriptPath);

        var waiter = new ScriptWaiter { OnOutput = options.OnOutput };
        return SpawnScriptCore(options, waiter);
    }

    /// <summary>Terminates a running supervised Python script and its child process tree.</summary>
    /// <param name="procId">Process identifier returned by <see cref="SpawnScript"/>.</param>
    public void KillScript(ulong procId) =>
        TryWithHandle(raw =>
        {
            int status = NativeMethods.HostKillScript(raw, procId);
            if (status != VivariumStatus.Ok && status != VivariumStatus.NotFound)
            {
                NativeMethods.ThrowIfError(status, "vivarium_host_kill_script");
            }
        });

    /// <summary>Spawns a supervised Python script and asynchronously awaits its exit result.</summary>
    /// <param name="options">Launch configuration for the script subprocess.</param>
    /// <param name="cancellationToken">Optional token terminating the script process tree when triggered.</param>
    /// <returns>Exit code and timeout/cancellation flags reported on termination.</returns>
    public async Task<VivariumScriptResult> RunScriptAsync(
        VivariumScriptOptions options,
        CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(options);
        ArgumentException.ThrowIfNullOrWhiteSpace(options.ScriptPath);

        var waiter = new ScriptWaiter { OnOutput = options.OnOutput };
        ulong procId = SpawnScriptCore(options, waiter);
        // Cancel before registering or after spawn immediately terminates the subprocess tree.
        using CancellationTokenRegistration reg = cancellationToken.Register(() => KillScript(procId));
        return await waiter.Completion.Task.ConfigureAwait(false);
    }

    /// <summary>Marshals script options across FFI and registers the waiter atomically before exit events.</summary>
    /// <param name="options">Managed script launch options.</param>
    /// <param name="waiter">Waiter receiving streamed output and exit completion.</param>
    /// <returns>Native supervised process identifier.</returns>
    private ulong SpawnScriptCore(VivariumScriptOptions options, ScriptWaiter waiter) =>
        WithHandle(raw =>
        {
            unsafe
            {
                List<GCHandle> pins = [];
                try
                {
                    byte* PinOpt(string? value)
                    {
                        if (string.IsNullOrEmpty(value))
                        {
                            return null;
                        }
                        byte[] bytes = VivariumPython.ToUtf8Null(value);
                        var h = GCHandle.Alloc(bytes, GCHandleType.Pinned);
                        pins.Add(h);
                        return (byte*)h.AddrOfPinnedObject();
                    }

                    byte** argsPtr = null;
                    nuint argCount = 0;
                    if (options.Args is { Count: > 0 } args)
                    {
                        var ptrs = new nint[args.Count];
                        for (int i = 0; i < args.Count; i++)
                        {
                            ptrs[i] = (nint)PinOpt(args[i]);
                        }
                        var arrHandle = GCHandle.Alloc(ptrs, GCHandleType.Pinned);
                        pins.Add(arrHandle);
                        argsPtr = (byte**)arrHandle.AddrOfPinnedObject();
                        argCount = (nuint)args.Count;
                    }

                    byte** envKeysPtr = null;
                    byte** envValsPtr = null;
                    nuint envCount = 0;
                    if (options.Environment is { Count: > 0 } env)
                    {
                        var keyPtrs = new nint[env.Count];
                        var valPtrs = new nint[env.Count];
                        int idx = 0;
                        foreach (KeyValuePair<string, string?> kv in env)
                        {
                            keyPtrs[idx] = (nint)PinOpt(kv.Key);
                            valPtrs[idx] = kv.Value is null ? nint.Zero : (nint)PinOpt(kv.Value);
                            idx++;
                        }
                        var kHandle = GCHandle.Alloc(keyPtrs, GCHandleType.Pinned);
                        var vHandle = GCHandle.Alloc(valPtrs, GCHandleType.Pinned);
                        pins.Add(kHandle);
                        pins.Add(vHandle);
                        envKeysPtr = (byte**)kHandle.AddrOfPinnedObject();
                        envValsPtr = (byte**)vHandle.AddrOfPinnedObject();
                        envCount = (nuint)env.Count;
                    }

                    var nativeOpts = new NativeScriptOptions
                    {
                        ScriptPath = PinOpt(options.ScriptPath),
                        PythonExecutable = PinOpt(options.PythonExecutable),
                        AppBaseDirectory = PinOpt(options.AppBaseDirectory),
                        SdkDirectory = PinOpt(options.SdkDirectory),
                        Args = argsPtr,
                        ArgCount = argCount,
                        EnvKeys = envKeysPtr,
                        EnvValues = envValsPtr,
                        EnvCount = envCount,
                        TimeoutMs = options.TimeoutMs,
                        MaxCapturedOutputBytes = options.MaxCapturedOutputBytes,
                    };

                    // Hold _scriptWaiters lock or register immediately? Since ScriptOutput/ScriptExit
                    // events arrive on _pumpThread, synchronizing spawn+insert with pump lookup via
                    // lock(_scriptWaiters) guarantees fast-exiting scripts never miss their waiter.
                    ulong procId;
                    lock (_scriptWaiters)
                    {
                        if (_scriptsStopped || Volatile.Read(ref _stopping) != 0)
                        {
                            throw new ObjectDisposedException(nameof(VivariumHost), "Cannot spawn scripts after host stop has begun.");
                        }
                        int status = NativeMethods.HostSpawnScript(raw, &nativeOpts, out procId);
                        NativeMethods.ThrowIfError(status, "vivarium_host_spawn_script");
                        _scriptWaiters[procId] = waiter;
                    }
                    return procId;
                }
                finally
                {
                    for (int i = 0; i < pins.Count; i++)
                    {
                        pins[i].Free();
                    }
                }
            }
        });

    /// <summary>Reports progress (<c>0.0..1.0</c>) for an in-flight request.</summary>
    /// <param name="reqId">Request token identifying the active call.</param>
    /// <param name="progress">Completion fraction clamped to <c>[0.0, 1.0]</c>.</param>
    /// <param name="message">Optional status message forwarded to the caller.</param>
    public void ReportProgress(ulong reqId, double progress, string? message = null)
    {
        byte[]? msgBytes = message is not null ? VivariumPython.ToUtf8NullSanitized(message) : null;
        TryWithHandle(raw =>
        {
            unsafe
            {
                fixed (byte* pMsg = msgBytes)
                {
                    int status = NativeMethods.HostReportProgress(raw, reqId, progress, pMsg);
                    if (status != VivariumStatus.Ok && status != VivariumStatus.NotFound)
                    {
                        NativeMethods.ThrowIfError(status, "vivarium_host_report_progress");
                    }
                }
            }
        });
    }

    /// <summary>Broadcasts a pre-serialized JSON event payload to all authenticated clients.</summary>
    /// <param name="topic">Event topic name matching the schema.</param>
    /// <param name="payloadJson">UTF-8 JSON payload bytes.</param>
    public void PublishEventJson(string topic, ReadOnlySpan<byte> payloadJson)
    {
        byte[] topicBytes = VivariumPython.ToUtf8Null(topic);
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
    public SharedBlob AllocBlob(int byteLength, bool clientReadOnly = false, ulong ownerSessionId = 0)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(byteLength);
        return WithHandle(raw =>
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
                var pin = new VivariumShmPinHandle();
                Marshal.InitHandle(pin, pinPtr);
                try
                {
                    string descJson = NativeMethods.TakeOwnedUtf8(descPtr);
                    var reader = new Utf8JsonReader(Encoding.UTF8.GetBytes(descJson));
                    reader.Read();
                    var desc = BlobRef.ReadJson(ref reader);
                    return new SharedBlob(pin, dataPtr, byteLength, clientReadOnly, desc);
                }
                catch
                {
                    pin.Dispose();
                    throw;
                }
            }
        });
    }

    /// <summary>Allocates a pinned zero-copy shared-memory tensor.</summary>
    /// <typeparam name="T">Unmanaged scalar element type matching <paramref name="dtype"/>.</typeparam>
    /// <param name="dtype">Canonical dtype name (for example <c>"f32"</c>).</param>
    /// <param name="shape">Dimension extents of the tensor.</param>
    /// <param name="clientReadOnly">When <see langword="true"/>, marks the guest descriptor read-only.</param>
    /// <param name="ownerSessionId">Owning session ID, or <c>0</c> for host-owned allocations.</param>
    /// <returns>Pinned <see cref="SharedTensor{T}"/> guard that must be disposed when finished.</returns>
    public SharedTensor<T> AllocTensor<T>(string dtype, long[] shape, bool clientReadOnly = false, ulong ownerSessionId = 0)
        where T : unmanaged
    {
        ArgumentNullException.ThrowIfNull(dtype);
        ArgumentNullException.ThrowIfNull(shape);
        return WithHandle(raw =>
        {
            unsafe
            {
                byte[] dtypeBytes = VivariumPython.ToUtf8Null(dtype);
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
                    var pin = new VivariumShmPinHandle();
                    Marshal.InitHandle(pin, pinPtr);
                    try
                    {
                        string descJson = NativeMethods.TakeOwnedUtf8(descPtr);
                        var reader = new Utf8JsonReader(Encoding.UTF8.GetBytes(descJson));
                        reader.Read();
                        var desc = TensorRef.ReadJson(ref reader);
                        return new SharedTensor<T>(pin, dataPtr, (long)byteLen, desc);
                    }
                    catch
                    {
                        pin.Dispose();
                        throw;
                    }
                }
            }
        });
    }

    /// <summary>Pins an existing shared-memory lease by ID.</summary>
    /// <param name="leaseId">Lease identifier received from a <see cref="BlobRef"/> or <see cref="TensorRef"/>.</param>
    /// <returns>Pinned <see cref="SharedBlob"/> guard keeping the mapping alive.</returns>
    public SharedBlob PinLease(string leaseId)
    {
        ArgumentNullException.ThrowIfNull(leaseId);
        return WithHandle(raw =>
        {
            unsafe
            {
                byte[] idBytes = VivariumPython.ToUtf8Null(leaseId);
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
                    var pin = new VivariumShmPinHandle();
                    Marshal.InitHandle(pin, pinPtr);
                    try
                    {
                        return new SharedBlob(pin, dataPtr, (long)byteLen, ro != 0, null);
                    }
                    catch
                    {
                        pin.Dispose();
                        throw;
                    }
                }
            }
        });
    }

    /// <summary>Releases a shared-memory lease by ID.</summary>
    /// <param name="leaseId">Lease identifier to release.</param>
    public void ReleaseLease(string leaseId)
    {
        byte[] idBytes = VivariumPython.ToUtf8Null(leaseId);
        TryWithHandle(raw =>
        {
            unsafe
            {
                fixed (byte* pId = idBytes)
                {
                    int status = NativeMethods.ShmReleaseLease(raw, pId);
                    if (status != VivariumStatus.Ok && status != VivariumStatus.NotFound)
                    {
                        NativeMethods.ThrowIfError(status, "vivarium_shm_release_lease");
                    }
                }
            }
        });
    }

    /// <summary>Dedicated loop draining events from the native Poll queue until shutdown.</summary>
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
                int status = NativeMethods.HostWaitEvent(rawHost, -1, &ev);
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
                                // Copy native payload bytes before EventFree releases them in finally.
                                byte[] payload = ev.PayloadPtr is not null && ev.PayloadLen > 0
                                    ? new ReadOnlySpan<byte>(ev.PayloadPtr, (int)ev.PayloadLen).ToArray()
                                    : [];
                                var cancelSlot = new RequestCancelSlot();
                                _cancels[reqId] = cancelSlot;
                                var ctx = new VivariumRequestContext(this, reqId, txId, sessionId, cancelSlot.Token);
                                // Keep interactive transaction queries on the serial lane alongside commands and tx boundaries.
                                bool isQueryLane = isQuery && txId == 0;
                                TrackTask(isQueryLane, () => HandleRequestAsync(ctx, method, payload, cancelSlot));
                                break;
                            }
                        case VivariumEventKind.Cancel:
                            if (_cancels.TryGetValue(ev.ReqId, out var cancelSlotToCancel))
                            {
                                cancelSlotToCancel.TryCancel();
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
                        case VivariumEventKind.SessionClosed:
                            {
                                if (_onSessionClosed is { } onClosed)
                                {
                                    ulong closedSessionId = ev.SessionId;
                                    TrackTask(false, () =>
                                    {
                                        try
                                        {
                                            onClosed(closedSessionId);
                                        }
                                        catch (Exception)
                                        {
                                            // Keep host pump alive if user disconnect hook throws.
                                        }
                                        return Task.CompletedTask;
                                    });
                                }
                                break;
                            }
                        case VivariumEventKind.ScriptOutput:
                            {
                                ScriptWaiter? waiter;
                                lock (_scriptWaiters)
                                {
                                    _scriptWaiters.TryGetValue(ev.ProcId, out waiter);
                                }
                                if (waiter?.OnOutput is { } onOutput)
                                {
                                    string line = NativeMethods.BorrowedUtf8(ev.TextUtf8);
                                    try
                                    {
                                        onOutput(new VivariumScriptOutputLine(ev.IsStderr != 0, line));
                                    }
                                    catch (Exception)
                                    {
                                        // Keep pump loop alive if a user output callback throws.
                                    }
                                }
                                break;
                            }
                        case VivariumEventKind.ScriptExit:
                            {
                                ScriptWaiter? waiter;
                                lock (_scriptWaiters)
                                {
                                    _scriptWaiters.TryRemove(ev.ProcId, out waiter);
                                }
                                waiter?.Completion.TrySetResult(
                                    new VivariumScriptResult(ev.ExitCode, ev.TimedOut != 0, ev.Cancelled != 0));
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

    /// <summary>Schedules a handler task on the configured scheduler and tracks it for clean shutdown.</summary>
    /// <param name="isQuery"><see langword="true"/> for read-only queries; <see langword="false"/> for commands and transactions.</param>
    /// <param name="work">Async work delegate to run.</param>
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

        // Commands/transactions honor CommandScheduler; queries honor QueryScheduler when supplied
        // (for example, UI-thread-affined WPF ObservableCollection reads). When no CommandScheduler is
        // configured, chain serial-lane work through a FIFO tail so arrival order is strictly preserved.
        Task task;
        if (!isQuery && _commandScheduler is null)
        {
            lock (_serialLock)
            {
                Task prev = _serialTail;
                task = prev.ContinueWith(
                    _ => RunTracked(),
                    CancellationToken.None,
                    TaskContinuationOptions.None,
                    TaskScheduler.Default).Unwrap();
                _serialTail = task;
            }
        }
        else
        {
            TaskScheduler? targetScheduler = isQuery ? _queryScheduler : _commandScheduler;
            task = targetScheduler is not null
                ? Task.Factory.StartNew(RunTracked, CancellationToken.None, TaskCreationOptions.None, targetScheduler).Unwrap()
                : Task.Run(RunTracked);
        }
        _inflight[id] = task;
    }

    /// <summary>Dispatches one RPC request and translates outcomes into JSON-RPC reply frames.</summary>
    /// <param name="ctx">Per-request context carrying cancellation and SHM helpers.</param>
    /// <param name="method">Wire method name.</param>
    /// <param name="payload">Copied UTF-8 JSON parameter object.</param>
    /// <param name="cancelSlot">Synchronized cancellation slot disposed once the request completes.</param>
    private async Task HandleRequestAsync(
        VivariumRequestContext ctx,
        string method,
        byte[] payload,
        RequestCancelSlot cancelSlot)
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
            cancelSlot.Dispose();
        }
    }

    /// <summary>Runs one transaction lifecycle callback and sends its ack or abort error reply.</summary>
    /// <param name="reqId">Correlation token expected by the native runtime.</param>
    /// <param name="action">Transaction begin, commit, or rollback callback.</param>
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

    /// <summary>Sends a successful JSON-RPC result payload unless shutdown has already begun.</summary>
    /// <param name="reqId">Target request identifier.</param>
    /// <param name="json">Pre-serialized UTF-8 JSON result bytes.</param>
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
                    int status = NativeMethods.HostReplyOk(raw, reqId, p, (nuint)json.Length);
                    if (status != VivariumStatus.Ok && status != VivariumStatus.NotFound)
                    {
                        byte[] errBytes = VivariumPython.ToUtf8NullSanitized($"reply_ok failed with status {status}");
                        fixed (byte* pErr = errBytes)
                        {
                            _ = NativeMethods.HostReplyErr(raw, reqId, VivariumErrorCodes.InternalError, pErr, null, 0);
                        }
                    }
                }
            }
        });
    }

    /// <summary>Sends a structured JSON-RPC error payload unless shutdown has already begun.</summary>
    /// <param name="reqId">Target request identifier.</param>
    /// <param name="code">Wire JSON-RPC error code.</param>
    /// <param name="message">Human-readable error message.</param>
    /// <param name="dataJson">Optional UTF-8 JSON bytes for <c>error.data</c>.</param>
    private void ReplyErr(ulong reqId, int code, string message, byte[]? dataJson)
    {
        if (_stopCts.IsCancellationRequested)
        {
            return;
        }
        byte[] msgBytes = VivariumPython.ToUtf8NullSanitized(message);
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

    /// <inheritdoc />
    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }
        Stop();
        _handle.Dispose();
        if (Volatile.Read(ref _stoppedCleanly) != 0)
        {
            _stopCts.Dispose();
        }
    }

    /// <inheritdoc />
    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }
        await StopAsync().ConfigureAwait(false);
        _handle.Dispose();
        if (Volatile.Read(ref _stoppedCleanly) != 0)
        {
            _stopCts.Dispose();
        }
    }
}
