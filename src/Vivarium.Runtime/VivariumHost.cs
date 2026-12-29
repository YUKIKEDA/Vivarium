using System.Collections.Concurrent;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Vivarium.Abstractions;
using Vivarium.Runtime.Native;
using Vivarium.Runtime.SharedMemory;

namespace Vivarium.Runtime;

/// <summary>
/// Out-of-process JSON-RPC 2.0 + Shared-Memory host bridging Python plugins and external IDEs to an
/// <see cref="IVivariumDispatcherBridge"/> through the shared native <c>vivarium_core</c> runtime.
/// </summary>
public sealed class VivariumHost : IAsyncDisposable
{
    /// <summary>Current Vivarium Wire Protocol version.</summary>
    public const string ProtocolVersion = "1.0";

    private readonly VivariumHostOptions _options;
    private readonly CancellationTokenSource _shutdownCts = new();
    private readonly object _streamRegLock = new();
    private readonly ConcurrentDictionary<Guid, Task> _streamSessionTasks = new();
    private readonly VivariumCoreNative.HostSafeHandle _hostHandle;
    private int _started;
    private int _disposed;

    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumHost"/> class.
    /// </summary>
    /// <param name="router">Generated AOT router describing exposed commands, queries, and events.</param>
    /// <param name="bridge">Adapter connecting Vivarium calls to the application's CQRS dispatcher.</param>
    /// <param name="options">Optional host configuration.</param>
    public unsafe VivariumHost(
        IVivariumRouter router,
        IVivariumDispatcherBridge bridge,
        VivariumHostOptions? options = null)
    {
        ArgumentNullException.ThrowIfNull(router);
        ArgumentNullException.ThrowIfNull(bridge);

        Router = router;
        Bridge = bridge;
        _options = options ?? new VivariumHostOptions();
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(_options.MaxPendingRequestsPerSession);
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(_options.MaxFrameBytes);

        var cbState = new HostCallbackState(this);
        GCHandle callbackStateHandle = GCHandle.Alloc(cbState);
        nint rawHost = nint.Zero;

        List<GCHandle> pinnedBuffers = [];
        try
        {
            byte* PinUtf8OrNull(string? value, bool nullIfWhitespace)
            {
                if (value is null || (nullIfWhitespace && string.IsNullOrWhiteSpace(value)))
                {
                    return null;
                }

                byte[] bytes = VivariumCoreNative.ToNullTerminatedUtf8(value);
                var h = GCHandle.Alloc(bytes, GCHandleType.Pinned);
                pinnedBuffers.Add(h);
                return (byte*)h.AddrOfPinnedObject();
            }

            var config = new VivariumCoreNative.HostConfig
            {
                PackageName = PinUtf8OrNull(router.PackageName, nullIfWhitespace: true),
                EnvPrefix = PinUtf8OrNull(router.EnvPrefix, nullIfWhitespace: true),
                AppFolderName = PinUtf8OrNull(router.AppFolderName, nullIfWhitespace: true),
                SchemaJson = PinUtf8OrNull(router.SchemaJson, nullIfWhitespace: true),
                CustomEndpoint = PinUtf8OrNull(_options.CustomEndpoint, nullIfWhitespace: true),
                CustomAuthToken = PinUtf8OrNull(_options.CustomAuthToken, nullIfWhitespace: true),
                WindowTitle = PinUtf8OrNull(_options.WindowTitle, nullIfWhitespace: true),
                EnableSessionDiscovery = _options.EnableSessionDiscovery ? 1 : 0,
                SessionDiscoveryBaseDirectory = PinUtf8OrNull(_options.SessionDiscoveryBaseDirectory, nullIfWhitespace: true),
                SharedMemoryDirectory = PinUtf8OrNull(_options.SharedMemoryDirectory, nullIfWhitespace: true),
                // Preserve empty string "" vs null on Unix so vivarium_core distinguishes unset managed XDG_RUNTIME_DIR.
                XdgRuntimeDir = PinUtf8OrNull(VivariumCoreNative.GetManagedUnixXdgRuntimeDir(), nullIfWhitespace: false),
                MaxFrameBytes = (nuint)_options.MaxFrameBytes,
                MaxPendingRequestsPerSession = (nuint)_options.MaxPendingRequestsPerSession,
                InteractiveTransactionTimeoutMs = TimeoutToMs(_options.InteractiveTransactionTimeout),
                MaxConcurrentSessions = _options.MaxConcurrentSessions > 0 ? (nuint)_options.MaxConcurrentSessions : 0,
                MaxSharedMemoryBytesPerSession = _options.MaxSharedMemoryBytesPerSession > 0 ? (nuint)_options.MaxSharedMemoryBytesPerSession : 0,
                MaxTotalSharedMemoryBytes = _options.MaxTotalSharedMemoryBytes > 0 ? (nuint)_options.MaxTotalSharedMemoryBytes : 0,
                HandshakeTimeoutMs = TimeoutToMs(_options.HandshakeTimeout),
            };

            var callbacks = new VivariumCoreNative.HostCallbacks
            {
                UserData = (void*)GCHandle.ToIntPtr(callbackStateHandle),
                OnIsQuery = &OnIsQueryCallback,
                OnDispatchAsync = &OnDispatchAsyncCallback,
                OnTxBeginAsync = &OnTxBeginAsyncCallback,
                OnTxCommitAsync = &OnTxCommitAsyncCallback,
                OnTxDisposeAsync = &OnTxDisposeAsyncCallback,
                OnDiagnostic = &OnDiagnosticCallback,
            };

            int status = VivariumCoreNative.vivarium_host_create(&config, &callbacks, out rawHost);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumHost));

            _hostHandle = new VivariumCoreNative.HostSafeHandle(rawHost, callbackStateHandle);
            SharedMemory = new VivariumSharedMemoryArena(
                _hostHandle,
                VivariumCoreNative.vivarium_host_get_shm_arena(rawHost));
            InstanceId = ReadHostString(VivariumCoreNative.vivarium_host_get_instance_id);
            AuthToken = ReadHostString(VivariumCoreNative.vivarium_host_get_auth_token);
        }
        catch
        {
            if (_hostHandle is not null)
            {
                _hostHandle.Dispose();
            }
            else
            {
                if (rawHost != nint.Zero)
                {
                    VivariumCoreNative.vivarium_host_destroy(rawHost);
                }

                if (callbackStateHandle.IsAllocated)
                {
                    callbackStateHandle.Free();
                }
            }

            _shutdownCts.Dispose();
            throw;
        }
        finally
        {
            foreach (GCHandle h in pinnedBuffers)
            {
                if (h.IsAllocated)
                {
                    h.Free();
                }
            }
        }
    }

    /// <summary>Gets the static AOT router associated with this host.</summary>
    public IVivariumRouter Router { get; }

    /// <summary>Gets the application CQRS dispatcher bridge.</summary>
    public IVivariumDispatcherBridge Bridge { get; }

    /// <summary>Gets the shared-memory tensor arena managed by this host.</summary>
    public VivariumSharedMemoryArena SharedMemory { get; }

    /// <summary>Gets the unique short instance identifier for this host instance.</summary>
    public string InstanceId { get; }

    /// <summary>Gets the authentication token required during <c>rpc.handshake</c>.</summary>
    public string AuthToken { get; }

    /// <summary>
    /// Gets the active client-facing endpoint path (<c>\\.\pipe\...</c> on Windows, Unix domain socket path on Linux/macOS),
    /// or <see langword="null"/> before <see cref="StartAsync"/> is called.
    /// </summary>
    public string? Endpoint { get; private set; }

    /// <summary>Gets the path to the published session discovery JSON file, if enabled.</summary>
    public string? SessionFilePath { get; private set; }

    /// <summary>
    /// Starts the local IPC listener (Named Pipe on Windows, Unix Domain Socket on Linux/macOS) and publishes session discovery metadata.
    /// </summary>
    /// <param name="ct">Cancellation token.</param>
    public unsafe Task StartAsync(CancellationToken ct = default)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        if (Interlocked.Exchange(ref _started, 1) != 0)
        {
            throw new InvalidOperationException("VivariumHost is already started.");
        }

        ct.ThrowIfCancellationRequested();
        WithHostRef(hostPtr =>
        {
            int status = VivariumCoreNative.vivarium_host_start(hostPtr);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumHost));
        });

        string ep = ReadHostString(VivariumCoreNative.vivarium_host_get_endpoint);
        Endpoint = string.IsNullOrEmpty(ep) ? null : ep;
        string sf = ReadHostString(VivariumCoreNative.vivarium_host_get_session_file_path);
        SessionFilePath = string.IsNullOrEmpty(sf) ? null : sf;
        return Task.CompletedTask;
    }

    /// <summary>
    /// Runs a single RPC session over an arbitrary duplex stream pair (such as <c>stdio</c> pipes or in-memory test streams).
    /// </summary>
    /// <param name="input">Readable stream receiving client frames.</param>
    /// <param name="output">Writable stream sending host frames.</param>
    /// <param name="requireHandshake">Whether <c>rpc.handshake</c> token validation is enforced.</param>
    /// <param name="ct">Cancellation token.</param>
    public async Task RunStreamSessionAsync(
        Stream input,
        Stream output,
        bool requireHandshake = true,
        CancellationToken ct = default)
    {
        ArgumentNullException.ThrowIfNull(input);
        ArgumentNullException.ThrowIfNull(output);

        Guid key = Guid.NewGuid();
        var streamState = new StreamSessionState(input, output, _shutdownCts.Token, ct);
        GCHandle stateHandle = default;
        bool refAdded = false;
        Task sessionTask;

        lock (_streamRegLock)
        {
            if (Volatile.Read(ref _disposed) != 0)
            {
                streamState.Dispose();
                throw new ObjectDisposedException(nameof(VivariumHost));
            }

            // Retain a SafeHandle reference before scheduling Task.Run so DisposeAsync cannot free native memory early.
            _hostHandle.DangerousAddRef(ref refAdded);
            stateHandle = GCHandle.Alloc(streamState);
            var tcs = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
            sessionTask = tcs.Task;
            _streamSessionTasks[key] = sessionTask;
            _ = Task.Run(
                () =>
                {
                    try
                    {
                        StartStreamSessionCore(streamState, stateHandle, requireHandshake);
                        tcs.TrySetResult();
                    }
                    catch (Exception ex)
                    {
                        tcs.TrySetException(ex);
                    }
                    finally
                    {
                        _streamSessionTasks.TryRemove(key, out _);
                        if (refAdded)
                        {
                            _hostHandle.DangerousRelease();
                        }
                    }
                },
                CancellationToken.None);
        }

        await sessionTask.ConfigureAwait(false);
    }

    /// <summary>
    /// Broadcasts a host push event notification (<c>rpc.event</c>) to all authenticated client sessions.
    /// </summary>
    /// <typeparam name="TEvent">Event DTO type annotated with <see cref="VivariumEventAttribute"/>.</typeparam>
    /// <param name="topic">Dot-qualified event topic name.</param>
    /// <param name="payload">Event payload instance.</param>
    /// <param name="ct">Cancellation token.</param>
    public ValueTask PublishEventAsync<TEvent>(
        string topic,
        TEvent payload,
        CancellationToken ct = default)
        where TEvent : notnull
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        ArgumentException.ThrowIfNullOrWhiteSpace(topic);
        ArgumentNullException.ThrowIfNull(payload);
        ct.ThrowIfCancellationRequested();

        byte[] payloadUtf8 = Router.SerializeEvent(topic, payload);
        PublishEventUtf8(topic, payloadUtf8);
        return ValueTask.CompletedTask;
    }

    private unsafe void PublishEventUtf8(string topic, byte[] payloadUtf8)
    {
        WithHostRef(hostPtr =>
        {
            fixed (byte* ptr = payloadUtf8)
            {
                int status = VivariumCoreNative.vivarium_host_publish_event_json(
                    hostPtr,
                    topic,
                    ptr,
                    (nuint)payloadUtf8.Length);
                VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumHost));
            }
        });
    }

    /// <inheritdoc />
    public async ValueTask DisposeAsync()
    {
        Task[] pendingStreams;
        lock (_streamRegLock)
        {
            if (Interlocked.Exchange(ref _disposed, 1) != 0)
            {
                return;
            }

            pendingStreams = [.. _streamSessionTasks.Values];
        }

        await _shutdownCts.CancelAsync().ConfigureAwait(false);

        // Stop on a thread-pool thread so calling DisposeAsync from a UI thread never deadlocks rollback dispatch.
        await Task.Run(() =>
        {
            bool added = false;
            try
            {
                if (!_hostHandle.IsClosed && !_hostHandle.IsInvalid)
                {
                    _hostHandle.DangerousAddRef(ref added);
                    VivariumCoreNative.vivarium_host_stop(_hostHandle.DangerousGetHandle());
                }
            }
            catch (ObjectDisposedException)
            {
            }
            finally
            {
                if (added)
                {
                    _hostHandle.DangerousRelease();
                }
            }
        }).ConfigureAwait(false);

        if (pendingStreams.Length > 0)
        {
            try
            {
                await Task.WhenAll(pendingStreams).ConfigureAwait(false);
            }
            catch (Exception)
            {
            }
        }

        SharedMemory.Dispose();
        _hostHandle.Dispose();
        _shutdownCts.Dispose();
    }

    private void WithHostRef(Action<nint> action)
    {
        bool added = false;
        try
        {
            _hostHandle.DangerousAddRef(ref added);
            action(_hostHandle.DangerousGetHandle());
        }
        finally
        {
            if (added)
            {
                _hostHandle.DangerousRelease();
            }
        }
    }

    private unsafe void StartStreamSessionCore(
        StreamSessionState streamState,
        GCHandle stateHandle,
        bool requireHandshake)
    {
        VivariumCoreNative.ThrowIfFailed(VivariumCoreNative.vivarium_cancel_source_create(out nint cancelSource));
        nint cancelToken = VivariumCoreNative.vivarium_cancel_source_token(cancelSource);
        using CancellationTokenRegistration reg = streamState.LinkedCts.Token.CanBeCanceled
            ? streamState.LinkedCts.Token.Register(
                static state => VivariumCoreNative.vivarium_cancel_source_cancel((nint)state!),
                cancelSource)
            : default;

        try
        {
            int status = VivariumCoreNative.vivarium_host_run_stream_session(
                _hostHandle.DangerousGetHandle(),
                (void*)GCHandle.ToIntPtr(stateHandle),
                &OnStreamReadCallback,
                &OnStreamWriteCallback,
                &OnStreamCloseCallback,
                requireHandshake ? 1 : 0,
                cancelToken);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumHost));
        }
        finally
        {
            reg.Dispose();
            VivariumCoreNative.vivarium_cancel_source_destroy(cancelSource);
            if (stateHandle.IsAllocated)
            {
                stateHandle.Free();
            }

            streamState.Dispose();
        }
    }

    private unsafe delegate int NativeGetStringFn(nint host, out byte* outStr);

    private unsafe string ReadHostString(NativeGetStringFn getter)
    {
        bool added = false;
        try
        {
            _hostHandle.DangerousAddRef(ref added);
            int status = getter(_hostHandle.DangerousGetHandle(), out byte* ptr);
            VivariumCoreNative.ThrowIfFailed(status, nameof(VivariumHost));
            return VivariumCoreNative.ConsumeNativeString(ptr);
        }
        finally
        {
            if (added)
            {
                _hostHandle.DangerousRelease();
            }
        }
    }

    private static long TimeoutToMs(TimeSpan? timeout)
    {
        if (!timeout.HasValue || timeout.Value <= TimeSpan.Zero || timeout.Value == Timeout.InfiniteTimeSpan)
        {
            return 0;
        }

        return Math.Max(1L, (long)timeout.Value.TotalMilliseconds);
    }

    private void EmitDiagnostic(
        VivariumDiagnosticSeverity severity,
        VivariumDiagnosticCategory category,
        string message,
        string? sessionId = null,
        Exception? exception = null)
    {
        Action<VivariumDiagnosticEvent>? cb = _options.OnDiagnostic;
        if (cb is null)
        {
            return;
        }

        try
        {
            cb(new VivariumDiagnosticEvent(severity, category, message, sessionId, exception));
        }
        catch (Exception)
        {
            // Host diagnostics must never disrupt RPC processing or teardown.
        }
    }

    private Task RunOnDispatcherAsync(Func<Task> action, CancellationToken ct)
    {
        TaskScheduler? scheduler = _options.DispatcherScheduler;
        if (scheduler is null)
        {
            return action();
        }

        return Task.Factory.StartNew(
            action,
            ct,
            TaskCreationOptions.DenyChildAttach,
            scheduler).Unwrap();
    }

    private sealed class HostCallbackState(VivariumHost host)
    {
        public VivariumHost Host { get; } = host;
    }

    private sealed class TxScopeHolder(IVivariumTransactionScope scope)
    {
        private int _disposed;
        public IVivariumTransactionScope Scope { get; } = scope;
        public bool TryClaimDispose() => Interlocked.Exchange(ref _disposed, 1) == 0;
    }

    private sealed unsafe class CancelBridge : IDisposable
    {
        private readonly nint _nativeToken;
        private readonly ulong _regId;
        private GCHandle _ctsHandle;
        private int _disposed;
        public CancellationTokenSource Cts { get; } = new();

        public CancelBridge(nint nativeToken)
        {
            _nativeToken = nativeToken;
            if (nativeToken == nint.Zero)
            {
                return;
            }

            _ctsHandle = GCHandle.Alloc(Cts);
            int status = VivariumCoreNative.vivarium_cancel_token_register(
                nativeToken,
                &OnNativeCancelled,
                (void*)GCHandle.ToIntPtr(_ctsHandle),
                out _regId);
            if (status != VivariumCoreNative.Ok)
            {
                _ctsHandle.Free();
            }
        }

        public void Dispose()
        {
            if (Interlocked.Exchange(ref _disposed, 1) != 0)
            {
                return;
            }

            // Native unregister blocks until any in-flight callback finishes before freeing _ctsHandle.
            if (_nativeToken != nint.Zero && _regId != 0)
            {
                VivariumCoreNative.vivarium_cancel_token_unregister(_nativeToken, _regId);
            }

            if (_ctsHandle.IsAllocated)
            {
                _ctsHandle.Free();
            }

            Cts.Dispose();
        }

        [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
        private static void OnNativeCancelled(void* userData)
        {
            if (userData == null)
            {
                return;
            }

            try
            {
                var handle = GCHandle.FromIntPtr((nint)userData);
                if (handle.Target is CancellationTokenSource cts)
                {
                    cts.Cancel();
                }
            }
            catch
            {
            }
        }
    }

    private sealed class StreamSessionState : IDisposable
    {
        public Stream Input { get; }
        public Stream Output { get; }
        public CancellationTokenSource LinkedCts { get; }

        public StreamSessionState(Stream input, Stream output, CancellationToken shutdownToken, CancellationToken callerToken)
        {
            Input = input;
            Output = output;
            LinkedCts = CancellationTokenSource.CreateLinkedTokenSource(shutdownToken, callerToken);
        }

        public void Cancel()
        {
            try
            {
                LinkedCts.Cancel();
            }
            catch (ObjectDisposedException)
            {
            }
        }

        public void Dispose() => LinkedCts.Dispose();
    }

    private static byte[]? ExtractErrorDataBytes(VivariumRpcException rpcEx)
    {
        if (rpcEx.ErrorData is { ValueKind: not JsonValueKind.Undefined } dataEl)
        {
            return Encoding.UTF8.GetBytes(dataEl.GetRawText());
        }

        return null;
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe int OnIsQueryCallback(void* userData, byte* method)
    {
        try
        {
            var state = (HostCallbackState)GCHandle.FromIntPtr((nint)userData).Target!;
            return state.Host.Router.IsQuery(VivariumCoreNative.PtrToUtf8String(method)) ? 1 : 0;
        }
        catch
        {
            return 0;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnDispatchAsyncCallback(
        void* userData,
        byte* sessionIdPtr,
        byte* methodPtr,
        byte* paramsPtr,
        nuint paramsLen,
        nint cancelTokenPtr,
        delegate* unmanaged[Cdecl]<void*, int, byte*, nuint, int, byte*, byte*, nuint, void> complete,
        void* completeCtx)
    {
        CancelBridge? cancelBridge = null;
        try
        {
            var state = (HostCallbackState)GCHandle.FromIntPtr((nint)userData).Target!;
            VivariumHost host = state.Host;
            string? sessionId = VivariumCoreNative.PtrToNullableUtf8String(sessionIdPtr);
            string method = VivariumCoreNative.PtrToUtf8String(methodPtr);
            byte[]? paramsCopy = paramsPtr != null && paramsLen > 0
                ? new ReadOnlySpan<byte>(paramsPtr, checked((int)paramsLen)).ToArray()
                : null;
            cancelBridge = new CancelBridge(cancelTokenPtr);
            ScheduleDispatch(host, sessionId, method, paramsCopy, cancelBridge, (nint)complete, (nint)completeCtx);
        }
        catch (Exception ex)
        {
            CompleteDispatch(
                (nint)complete,
                (nint)completeCtx,
                cancelBridge,
                VivariumCoreNative.OutcomeInternalError,
                null,
                0,
                ex.Message,
                null);
        }
    }

    private static void ScheduleDispatch(
        VivariumHost host,
        string? sessionId,
        string method,
        byte[]? paramsCopy,
        CancelBridge cancelBridge,
        nint completeFn,
        nint completeCtxVal)
    {
        _ = Task.Run(async () =>
        {
            int outcome = VivariumCoreNative.OutcomeInternalError;
            byte[]? resultBytes = null;
            int rpcCode = 0;
            string? errMsg = null;
            byte[]? errDataBytes = null;

            try
            {
                await host.RunOnDispatcherAsync(async () =>
                {
                    using IDisposable? shmScope = sessionId is not null ? host.SharedMemory.BeginSessionScope(sessionId) : null;
                    JsonDocument? doc = null;
                    JsonElement? paramsEl = null;
                    try
                    {
                        if (paramsCopy is not null)
                        {
                            doc = JsonDocument.Parse(paramsCopy);
                            paramsEl = doc.RootElement;
                        }

                        resultBytes = await host.Router.DispatchAsync(method, paramsEl, host.Bridge, cancelBridge.Cts.Token)
                            .ConfigureAwait(false);
                        outcome = resultBytes is null || resultBytes.Length == 0
                            ? VivariumCoreNative.OutcomeOkVoid
                            : VivariumCoreNative.OutcomeOkValue;
                    }
                    finally
                    {
                        doc?.Dispose();
                    }
                }, cancelBridge.Cts.Token).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                outcome = VivariumCoreNative.OutcomeCancelled;
                errMsg = $"Request '{method}' was cancelled.";
            }
            catch (VivariumRpcException rpcEx)
            {
                outcome = VivariumCoreNative.OutcomeRpcError;
                rpcCode = rpcEx.ErrorCode;
                errMsg = rpcEx.Message;
                errDataBytes = ExtractErrorDataBytes(rpcEx);
            }
            catch (JsonException jsonEx)
            {
                outcome = VivariumCoreNative.OutcomeRpcError;
                rpcCode = VivariumErrorCodes.InvalidParams;
                errMsg = $"Invalid parameters for '{method}': {jsonEx.Message}";
            }
            catch (Exception ex)
            {
                outcome = VivariumCoreNative.OutcomeInternalError;
                errMsg = ex.Message;
            }
            finally
            {
                CompleteDispatch(completeFn, completeCtxVal, cancelBridge, outcome, resultBytes, rpcCode, errMsg, errDataBytes);
            }
        }, CancellationToken.None);
    }

    private static unsafe void CompleteDispatch(
        nint completeFn,
        nint completeCtx,
        CancelBridge? cancelBridge,
        int outcome,
        byte[]? resultBytes,
        int rpcCode,
        string? errMsg,
        byte[]? errDataBytes)
    {
        var complete = (delegate* unmanaged[Cdecl]<void*, int, byte*, nuint, int, byte*, byte*, nuint, void>)completeFn;
        cancelBridge?.Dispose();
        byte[] msgUtf8 = VivariumCoreNative.ToNullTerminatedUtf8(errMsg);
        fixed (byte* resPtr = resultBytes)
        fixed (byte* msgPtr = msgUtf8)
        fixed (byte* errDataPtr = errDataBytes)
        {
            complete(
                (void*)completeCtx,
                outcome,
                resultBytes is { Length: > 0 } ? resPtr : null,
                resultBytes is { Length: > 0 } ? (nuint)resultBytes.Length : 0,
                rpcCode,
                errMsg is not null ? msgPtr : null,
                errDataBytes is { Length: > 0 } ? errDataPtr : null,
                errDataBytes is { Length: > 0 } ? (nuint)errDataBytes.Length : 0);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnTxBeginAsyncCallback(
        void* userData,
        byte* labelPtr,
        nint cancelTokenPtr,
        delegate* unmanaged[Cdecl]<void*, int, void*, int, byte*, byte*, nuint, void> complete,
        void* completeCtx)
    {
        CancelBridge? cancelBridge = null;
        try
        {
            var state = (HostCallbackState)GCHandle.FromIntPtr((nint)userData).Target!;
            VivariumHost host = state.Host;
            string label = VivariumCoreNative.PtrToUtf8String(labelPtr);
            cancelBridge = new CancelBridge(cancelTokenPtr);
            ScheduleTxBegin(host, label, cancelBridge, (nint)complete, (nint)completeCtx);
        }
        catch (Exception ex)
        {
            CompleteTxBegin(
                (nint)complete,
                (nint)completeCtx,
                cancelBridge,
                VivariumCoreNative.OutcomeInternalError,
                nint.Zero,
                0,
                ex.Message,
                null);
        }
    }

    private static void ScheduleTxBegin(
        VivariumHost host,
        string label,
        CancelBridge cancelBridge,
        nint completeFn,
        nint completeCtxVal)
    {
        _ = Task.Run(async () =>
        {
            int outcome = VivariumCoreNative.OutcomeInternalError;
            nint txHandle = nint.Zero;
            int rpcCode = 0;
            string? errMsg = null;
            byte[]? errDataBytes = null;

            try
            {
                await host.RunOnDispatcherAsync(async () =>
                {
                    IVivariumTransactionScope scope = await host.Bridge.BeginTransactionAsync(label, cancelBridge.Cts.Token)
                        .ConfigureAwait(false);
                    if (scope is null)
                    {
                        throw new InvalidOperationException("BeginTransactionAsync returned null.");
                    }

                    var gch = GCHandle.Alloc(new TxScopeHolder(scope));
                    txHandle = GCHandle.ToIntPtr(gch);
                    outcome = VivariumCoreNative.OutcomeOkVoid;
                }, cancelBridge.Cts.Token).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                outcome = VivariumCoreNative.OutcomeCancelled;
                errMsg = "Transaction begin was cancelled.";
            }
            catch (VivariumRpcException rpcEx)
            {
                outcome = VivariumCoreNative.OutcomeRpcError;
                rpcCode = rpcEx.ErrorCode;
                errMsg = rpcEx.Message;
                errDataBytes = ExtractErrorDataBytes(rpcEx);
            }
            catch (Exception ex)
            {
                outcome = VivariumCoreNative.OutcomeInternalError;
                errMsg = ex.Message;
            }
            finally
            {
                CompleteTxBegin(completeFn, completeCtxVal, cancelBridge, outcome, txHandle, rpcCode, errMsg, errDataBytes);
            }
        }, CancellationToken.None);
    }

    private static unsafe void CompleteTxBegin(
        nint completeFn,
        nint completeCtx,
        CancelBridge? cancelBridge,
        int outcome,
        nint txHandle,
        int rpcCode,
        string? errMsg,
        byte[]? errDataBytes)
    {
        var complete = (delegate* unmanaged[Cdecl]<void*, int, void*, int, byte*, byte*, nuint, void>)completeFn;
        cancelBridge?.Dispose();
        byte[] msgUtf8 = VivariumCoreNative.ToNullTerminatedUtf8(errMsg);
        fixed (byte* msgPtr = msgUtf8)
        fixed (byte* errDataPtr = errDataBytes)
        {
            complete(
                (void*)completeCtx,
                outcome,
                (void*)txHandle,
                rpcCode,
                errMsg is not null ? msgPtr : null,
                errDataBytes is { Length: > 0 } ? errDataPtr : null,
                errDataBytes is { Length: > 0 } ? (nuint)errDataBytes.Length : 0);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnTxCommitAsyncCallback(
        void* userData,
        void* txHandle,
        nint cancelTokenPtr,
        delegate* unmanaged[Cdecl]<void*, int, int, byte*, byte*, nuint, void> complete,
        void* completeCtx)
    {
        CancelBridge? cancelBridge = null;
        try
        {
            var state = (HostCallbackState)GCHandle.FromIntPtr((nint)userData).Target!;
            VivariumHost host = state.Host;
            var holder = (TxScopeHolder)GCHandle.FromIntPtr((nint)txHandle).Target!;
            cancelBridge = new CancelBridge(cancelTokenPtr);
            ScheduleTxCommit(host, holder, cancelBridge, (nint)complete, (nint)completeCtx);
        }
        catch (Exception ex)
        {
            CompleteTxEnd(
                (nint)complete,
                (nint)completeCtx,
                cancelBridge,
                VivariumCoreNative.OutcomeInternalError,
                0,
                ex.Message,
                null);
        }
    }

    private static void ScheduleTxCommit(
        VivariumHost host,
        TxScopeHolder holder,
        CancelBridge cancelBridge,
        nint completeFn,
        nint completeCtxVal)
    {
        _ = Task.Run(async () =>
        {
            int outcome = VivariumCoreNative.OutcomeInternalError;
            int rpcCode = 0;
            string? errMsg = null;
            byte[]? errDataBytes = null;

            try
            {
                await host.RunOnDispatcherAsync(
                    () => holder.Scope.CommitAsync(cancelBridge.Cts.Token).AsTask(),
                    cancelBridge.Cts.Token).ConfigureAwait(false);
                outcome = VivariumCoreNative.OutcomeOkVoid;
            }
            catch (OperationCanceledException)
            {
                outcome = VivariumCoreNative.OutcomeCancelled;
                errMsg = "Transaction commit was cancelled.";
            }
            catch (VivariumRpcException rpcEx)
            {
                outcome = VivariumCoreNative.OutcomeRpcError;
                rpcCode = rpcEx.ErrorCode;
                errMsg = rpcEx.Message;
                errDataBytes = ExtractErrorDataBytes(rpcEx);
            }
            catch (Exception ex)
            {
                outcome = VivariumCoreNative.OutcomeInternalError;
                errMsg = ex.Message;
            }
            finally
            {
                CompleteTxEnd(completeFn, completeCtxVal, cancelBridge, outcome, rpcCode, errMsg, errDataBytes);
            }
        }, CancellationToken.None);
    }

    private static unsafe void CompleteTxEnd(
        nint completeFn,
        nint completeCtx,
        CancelBridge? cancelBridge,
        int outcome,
        int rpcCode,
        string? errMsg,
        byte[]? errDataBytes)
    {
        var complete = (delegate* unmanaged[Cdecl]<void*, int, int, byte*, byte*, nuint, void>)completeFn;
        cancelBridge?.Dispose();
        byte[] msgUtf8 = VivariumCoreNative.ToNullTerminatedUtf8(errMsg);
        fixed (byte* msgPtr = msgUtf8)
        fixed (byte* errDataPtr = errDataBytes)
        {
            complete(
                (void*)completeCtx,
                outcome,
                rpcCode,
                errMsg is not null ? msgPtr : null,
                errDataBytes is { Length: > 0 } ? errDataPtr : null,
                errDataBytes is { Length: > 0 } ? (nuint)errDataBytes.Length : 0);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnTxDisposeAsyncCallback(
        void* userData,
        void* txHandle,
        delegate* unmanaged[Cdecl]<void*, int, int, byte*, byte*, nuint, void> complete,
        void* completeCtx)
    {
        try
        {
            var state = (HostCallbackState)GCHandle.FromIntPtr((nint)userData).Target!;
            VivariumHost host = state.Host;
            var gch = GCHandle.FromIntPtr((nint)txHandle);
            var holder = (TxScopeHolder?)gch.Target;
            gch.Free();
            ScheduleTxDispose(host, holder, (nint)complete, (nint)completeCtx);
        }
        catch (Exception ex)
        {
            CompleteTxEnd(
                (nint)complete,
                (nint)completeCtx,
                cancelBridge: null,
                VivariumCoreNative.OutcomeInternalError,
                0,
                ex.Message,
                null);
        }
    }

    private static void ScheduleTxDispose(
        VivariumHost host,
        TxScopeHolder? holder,
        nint completeFn,
        nint completeCtxVal)
    {
        _ = Task.Run(async () =>
        {
            try
            {
                if (holder is null)
                {
                    return;
                }

                if (host._options.DispatcherScheduler is not null && Volatile.Read(ref host._disposed) == 0)
                {
                    // Normal path: wait for dispatcher-bound disposal without racing a concurrent thread-pool dispose.
                    try
                    {
                        await host.RunOnDispatcherAsync(async () =>
                        {
                            if (holder.TryClaimDispose())
                            {
                                await holder.Scope.DisposeAsync().ConfigureAwait(false);
                            }
                        }, CancellationToken.None).ConfigureAwait(false);
                        return;
                    }
                    catch (Exception ex)
                    {
                        host.EmitDiagnostic(
                            VivariumDiagnosticSeverity.Warning,
                            VivariumDiagnosticCategory.Transaction,
                            $"Dispatcher transaction disposal failed: {ex.Message}",
                            exception: ex);
                    }
                }

                if (holder.TryClaimDispose())
                {
                    try
                    {
                        await holder.Scope.DisposeAsync().ConfigureAwait(false);
                    }
                    catch (Exception ex)
                    {
                        host.EmitDiagnostic(
                            VivariumDiagnosticSeverity.Error,
                            VivariumDiagnosticCategory.Transaction,
                            $"Transaction scope disposal failed: {ex.Message}",
                            exception: ex);
                    }
                }
            }
            finally
            {
                CompleteTxEnd(completeFn, completeCtxVal, cancelBridge: null, VivariumCoreNative.OutcomeOkVoid, 0, null, null);
            }
        }, CancellationToken.None);
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnDiagnosticCallback(
        void* userData,
        int severity,
        int category,
        byte* messagePtr,
        byte* sessionIdPtr)
    {
        if (userData == null)
        {
            return;
        }

        try
        {
            var state = (HostCallbackState)GCHandle.FromIntPtr((nint)userData).Target!;
            state.Host.EmitDiagnostic(
                (VivariumDiagnosticSeverity)severity,
                (VivariumDiagnosticCategory)category,
                VivariumCoreNative.PtrToUtf8String(messagePtr),
                VivariumCoreNative.PtrToNullableUtf8String(sessionIdPtr));
        }
        catch
        {
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe nuint OnStreamReadCallback(void* streamUserData, byte* buffer, nuint maxBytes)
    {
        if (streamUserData == null || buffer == null || maxBytes == 0)
        {
            return 0;
        }

        var state = (StreamSessionState)GCHandle.FromIntPtr((nint)streamUserData).Target!;
        int chunkSize = (int)Math.Min(maxBytes, 65536u);
        byte[] temp = new byte[chunkSize];
        try
        {
            // WaitAsync ensures non-cancellable synchronous pipes unblock promptly on cancellation or shutdown.
            // Because temp is a GC-managed array, an abandoned ReadAsync never writes to the native buffer.
            int read = state.Input.ReadAsync(temp.AsMemory(0, chunkSize), state.LinkedCts.Token)
                .AsTask()
                .WaitAsync(state.LinkedCts.Token)
                .GetAwaiter()
                .GetResult();
            if (read <= 0)
            {
                return 0;
            }

            temp.AsSpan(0, read).CopyTo(new Span<byte>(buffer, read));
            return (nuint)read;
        }
        catch (Exception ex) when (ex is OperationCanceledException or IOException or ObjectDisposedException or UnauthorizedAccessException)
        {
            return 0;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe int OnStreamWriteCallback(void* streamUserData, byte* buffer, nuint length)
    {
        if (streamUserData == null || (length > 0 && buffer == null))
        {
            return 1;
        }

        if (length == 0)
        {
            return 0;
        }

        var state = (StreamSessionState)GCHandle.FromIntPtr((nint)streamUserData).Target!;
        try
        {
            byte[] copy = new ReadOnlySpan<byte>(buffer, checked((int)length)).ToArray();
            state.Output.WriteAsync(copy, state.LinkedCts.Token)
                .AsTask()
                .WaitAsync(state.LinkedCts.Token)
                .GetAwaiter()
                .GetResult();
            state.Output.FlushAsync(state.LinkedCts.Token)
                .WaitAsync(state.LinkedCts.Token)
                .GetAwaiter()
                .GetResult();
            return 0;
        }
        catch
        {
            return 1;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnStreamCloseCallback(void* streamUserData)
    {
        if (streamUserData == null)
        {
            return;
        }

        try
        {
            var state = (StreamSessionState)GCHandle.FromIntPtr((nint)streamUserData).Target!;
            state.Cancel();
        }
        catch
        {
        }
    }
}
