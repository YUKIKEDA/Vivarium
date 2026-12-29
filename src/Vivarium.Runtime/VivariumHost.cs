using System.Buffers;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.IO.Pipes;
using System.Net.Sockets;
using System.Runtime.Versioning;
using System.Security.AccessControl;
using System.Security.Cryptography;
using System.Security.Principal;
using System.Text;
using System.Text.Json;
using System.Threading.Channels;
using Vivarium.Abstractions;
using Vivarium.Runtime.Discovery;
using Vivarium.Runtime.Internal;
using Vivarium.Runtime.Schema;
using Vivarium.Runtime.SharedMemory;
using Vivarium.Runtime.Transport;

namespace Vivarium.Runtime;

/// <summary>
/// Out-of-process JSON-RPC 2.0 + Shared-Memory host bridging Python plugins and external IDEs to an <see cref="IVivariumDispatcherBridge"/>.
/// </summary>
public sealed class VivariumHost : IAsyncDisposable
{
    /// <summary>Current Vivarium Wire Protocol version.</summary>
    public const string ProtocolVersion = "1.0";

    private const string ClosingTxOwnerSentinel = "<closing-tx>";

    private readonly VivariumHostOptions _options;
    private readonly ConcurrentDictionary<string, ClientSession> _sessions = new(StringComparer.Ordinal);
    private readonly ConcurrentDictionary<string, Task> _sessionTasks = new(StringComparer.Ordinal);
    private readonly AsyncReaderWriterGate _transactionGate = new();
    private readonly CancellationTokenSource _shutdownCts = new();
    private readonly object _lifecycleGate = new();
    private bool _isDisposing;
    private int _activeLifecycleRefs = 1;
    private int _authenticatedSessionCount;
    private string? _txOwnerSessionId;
    private Socket? _unixAcceptSocket;
    private string? _unixSocketFilePath;
    private string? _sessionFilePath;
    private Task? _acceptLoopTask;
    private int _started;
    private int _disposed;

    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumHost"/> class.
    /// </summary>
    /// <param name="router">Generated AOT router describing exposed commands, queries, and events.</param>
    /// <param name="bridge">Adapter connecting Vivarium calls to the application's CQRS dispatcher.</param>
    /// <param name="options">Optional host configuration.</param>
    public VivariumHost(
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
        InstanceId = Convert.ToHexString(RandomNumberGenerator.GetBytes(6)).ToLowerInvariant();
        AuthToken = string.IsNullOrWhiteSpace(_options.CustomAuthToken)
            ? Convert.ToHexString(RandomNumberGenerator.GetBytes(32)).ToLowerInvariant()
            : _options.CustomAuthToken;
        SharedMemory = new VivariumSharedMemoryArena(
            _options.SharedMemoryDirectory,
            preferWindowsNamedMappings: true,
            maxBytesPerSession: _options.MaxSharedMemoryBytesPerSession,
            maxTotalBytes: _options.MaxTotalSharedMemoryBytes,
            onQuotaExceeded: (msg, sid) => EmitDiagnostic(
                VivariumDiagnosticSeverity.Warning,
                VivariumDiagnosticCategory.Quota,
                msg,
                sid));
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
    public string? SessionFilePath => _sessionFilePath;

    /// <summary>
    /// Starts the local IPC listener (Named Pipe on Windows, Unix Domain Socket on Linux/macOS) and publishes session discovery metadata.
    /// </summary>
    public Task StartAsync(CancellationToken ct = default)
    {
        ObjectDisposedException.ThrowIf(_disposed != 0, this);
        if (Interlocked.Exchange(ref _started, 1) != 0)
        {
            throw new InvalidOperationException("VivariumHost is already started.");
        }

        ct.ThrowIfCancellationRequested();
        int pid = Environment.ProcessId;

        if (OperatingSystem.IsWindows())
        {
            string pipeName = ExtractWindowsPipeName(_options.CustomEndpoint)
                ?? $"vivarium_{Router.PackageName}_{pid}_{InstanceId}";
            Endpoint = $@"\\.\pipe\{pipeName}";
            _acceptLoopTask = StartWindowsNamedPipeAcceptTask(pipeName, _shutdownCts.Token);
        }
        else
        {
            bool isCustomEndpoint = !string.IsNullOrWhiteSpace(_options.CustomEndpoint);
            string socketPath = isCustomEndpoint
                ? _options.CustomEndpoint!
                : BuildDefaultUnixSocketPath(Router.PackageName, pid, InstanceId);
            string? parentDir = Path.GetDirectoryName(socketPath);
            if (!string.IsNullOrEmpty(parentDir))
            {
                if (isCustomEndpoint)
                {
                    if (!Directory.Exists(parentDir))
                    {
                        Directory.CreateDirectory(parentDir);
                    }
                }
                else
                {
                    UnixDirectorySecurity.EnsureSecureDirectory(parentDir);
                }
            }

            UnixDirectorySecurity.DeleteSocketOrBrokenSymlinkIfExists(socketPath);

            var socket = new Socket(AddressFamily.Unix, SocketType.Stream, ProtocolType.Unspecified);
            try
            {
                UnixDirectorySecurity.TryFchmodSocketBeforeBind(socket.SafeHandle.DangerousGetHandle());
                socket.Bind(new UnixDomainSocketEndPoint(socketPath));
                File.SetUnixFileMode(socketPath, UnixFileMode.UserRead | UnixFileMode.UserWrite);
                socket.Listen(16);
            }
            catch
            {
                socket.Dispose();
                throw;
            }

            _unixAcceptSocket = socket;
            _unixSocketFilePath = socketPath;
            Endpoint = socketPath;
            _acceptLoopTask = Task.Run(() => RunUnixSocketAcceptLoopAsync(socket, _shutdownCts.Token), CancellationToken.None);
        }

        if (_options.EnableSessionDiscovery)
        {
            var info = new VivariumSessionInfo(
                Pid: pid,
                InstanceId: InstanceId,
                PackageName: Router.PackageName,
                Transport: OperatingSystem.IsWindows() ? "named_pipe" : "unix_socket",
                Endpoint: Endpoint,
                Token: AuthToken,
                WindowTitle: _options.WindowTitle,
                StartedAtUtc: DateTimeOffset.UtcNow.ToString("O"));

            _sessionFilePath = VivariumSessionRegistry.RegisterSession(
                Router.AppFolderName,
                info,
                _options.SessionDiscoveryBaseDirectory);
        }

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

        CancellationTokenSource linked;
        ClientSession session;
        Task loopTask;
        lock (_lifecycleGate)
        {
            ObjectDisposedException.ThrowIf(_isDisposing || _disposed != 0, this);
            linked = CancellationTokenSource.CreateLinkedTokenSource(_shutdownCts.Token, ct);
            session = new ClientSession(
                Guid.NewGuid().ToString("N"),
                input,
                output,
                ownsStreams: false,
                isAuthenticated: !requireHandshake);

            Interlocked.Increment(ref _activeLifecycleRefs);
            if (!requireHandshake)
            {
                if (_options.MaxConcurrentSessions > 0 && _authenticatedSessionCount >= _options.MaxConcurrentSessions)
                {
                    ReleaseLifecycleRef();
                    linked.Dispose();
                    string msg = $"Maximum concurrent sessions limit ({_options.MaxConcurrentSessions}) reached.";
                    EmitDiagnostic(VivariumDiagnosticSeverity.Warning, VivariumDiagnosticCategory.Quota, msg, session.SessionId);
                    throw new VivariumRpcException(VivariumErrorCodes.Unauthorized, msg);
                }

                session.CountedAsAuthenticated = true;
                _authenticatedSessionCount++;
            }

            _sessions[session.SessionId] = session;
            loopTask = RunSessionLoopAsync(session, linked.Token);
            _sessionTasks[session.SessionId] = loopTask;
        }

        try
        {
            await loopTask.ConfigureAwait(false);
        }
        finally
        {
            _sessions.TryRemove(session.SessionId, out _);
            _sessionTasks.TryRemove(session.SessionId, out _);
            await CleanupSessionAsync(session).ConfigureAwait(false);
            linked.Dispose();
            ReleaseLifecycleRef();
        }
    }

    /// <summary>
    /// Broadcasts a host push event notification (<c>rpc.event</c>) to all authenticated client sessions.
    /// </summary>
    /// <typeparam name="TEvent">Event DTO type annotated with <see cref="VivariumEventAttribute"/>.</typeparam>
    /// <param name="topic">Dot-qualified event topic name.</param>
    /// <param name="payload">Event payload instance.</param>
    /// <param name="ct">Cancellation token.</param>
    public async ValueTask PublishEventAsync<TEvent>(
        string topic,
        TEvent payload,
        CancellationToken ct = default)
        where TEvent : notnull
    {
        ObjectDisposedException.ThrowIf(_disposed != 0, this);
        ArgumentException.ThrowIfNullOrWhiteSpace(topic);
        ArgumentNullException.ThrowIfNull(payload);

        byte[] payloadUtf8 = Router.SerializeEvent(topic, payload);
        byte[] frameJson = BuildEventNotificationJson(topic, payloadUtf8);

        foreach (KeyValuePair<string, ClientSession> kv in _sessions)
        {
            ClientSession session = kv.Value;
            if (!session.IsAuthenticated)
            {
                continue;
            }

            try
            {
                await session.SendFrameAsync(frameJson, ct).ConfigureAwait(false);
            }
            catch (Exception ex)
            {
                EmitDiagnostic(
                    VivariumDiagnosticSeverity.Warning,
                    VivariumDiagnosticCategory.EventDelivery,
                    $"Failed to deliver event '{topic}' to session '{session.SessionId}': {ex.Message}",
                    session.SessionId,
                    ex);
            }
        }
    }

    /// <inheritdoc />
    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0)
        {
            return;
        }

        lock (_lifecycleGate)
        {
            _isDisposing = true;
        }

        await _shutdownCts.CancelAsync().ConfigureAwait(false);

        if (_sessionFilePath is not null)
        {
            try
            {
                if (File.Exists(_sessionFilePath))
                {
                    File.Delete(_sessionFilePath);
                }
            }
            catch (IOException)
            {
            }
        }

        if (_unixAcceptSocket is not null)
        {
            try
            {
                _unixAcceptSocket.Dispose();
            }
            catch (Exception)
            {
            }
        }

        if (_unixSocketFilePath is not null)
        {
            try
            {
                if (File.Exists(_unixSocketFilePath))
                {
                    File.Delete(_unixSocketFilePath);
                }
            }
            catch (IOException)
            {
            }
        }

        if (_acceptLoopTask is not null)
        {
            try
            {
                await _acceptLoopTask.ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
            }
            catch (Exception)
            {
            }
        }

        foreach (KeyValuePair<string, ClientSession> kv in _sessions)
        {
            await kv.Value.CloseOwnedStreamsAsync().ConfigureAwait(false);
        }

        if (!_sessionTasks.IsEmpty)
        {
            try
            {
                await Task.WhenAll(_sessionTasks.Values).WaitAsync(TimeSpan.FromSeconds(2)).ConfigureAwait(false);
            }
            catch (TimeoutException)
            {
            }
            catch (OperationCanceledException)
            {
            }
            catch (Exception)
            {
            }
        }

        foreach (KeyValuePair<string, ClientSession> kv in _sessions)
        {
            if (_sessions.TryRemove(kv.Key, out ClientSession? session))
            {
                await CleanupSessionAsync(session).ConfigureAwait(false);
            }
        }

        SharedMemory.Dispose();
        ReleaseLifecycleRef();
    }

    private void ReleaseLifecycleRef()
    {
        if (Interlocked.Decrement(ref _activeLifecycleRefs) == 0)
        {
            _shutdownCts.Dispose();
        }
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

    private bool TryRegisterAcceptedSession(
        ClientSession session,
        ConcurrentDictionary<string, Task> activeTasks,
        CancellationToken ct)
    {
        lock (_lifecycleGate)
        {
            if (_isDisposing || _disposed != 0 || ct.IsCancellationRequested)
            {
                return false;
            }

            Interlocked.Increment(ref _activeLifecycleRefs);
            _sessions[session.SessionId] = session;

            Task sessionTask = Task.Run(async () =>
            {
                try
                {
                    await RunSessionLoopAsync(session, ct).ConfigureAwait(false);
                }
                finally
                {
                    _sessions.TryRemove(session.SessionId, out _);
                    _sessionTasks.TryRemove(session.SessionId, out _);
                    activeTasks.TryRemove(session.SessionId, out _);
                    await CleanupSessionAsync(session).ConfigureAwait(false);
                    ReleaseLifecycleRef();
                }
            }, CancellationToken.None);

            activeTasks[session.SessionId] = sessionTask;
            _sessionTasks[session.SessionId] = sessionTask;
            return true;
        }
    }

    [SupportedOSPlatform("windows")]
    private Task StartWindowsNamedPipeAcceptTask(string pipeName, CancellationToken ct)
    {
        NamedPipeServerStream initialPipe = CreateCurrentUserRestrictedPipe(pipeName);
        return Task.Run(() => RunWindowsNamedPipeAcceptLoopAsync(pipeName, initialPipe, ct), CancellationToken.None);
    }

    [SupportedOSPlatform("windows")]
    private async Task RunWindowsNamedPipeAcceptLoopAsync(
        string pipeName,
        NamedPipeServerStream initialPipe,
        CancellationToken ct)
    {
        var activeTasks = new ConcurrentDictionary<string, Task>(StringComparer.Ordinal);
        NamedPipeServerStream? pendingPipe = initialPipe;

        try
        {
            while (!ct.IsCancellationRequested)
            {
                NamedPipeServerStream serverPipe;
                if (pendingPipe is not null)
                {
                    serverPipe = pendingPipe;
                    pendingPipe = null;
                }
                else
                {
                    try
                    {
                        serverPipe = CreateCurrentUserRestrictedPipe(pipeName);
                    }
                    catch (Exception) when (ct.IsCancellationRequested)
                    {
                        break;
                    }
                }

                try
                {
                    await serverPipe.WaitForConnectionAsync(ct).ConfigureAwait(false);
                }
                catch (OperationCanceledException)
                {
                    await serverPipe.DisposeAsync().ConfigureAwait(false);
                    break;
                }
                catch (Exception)
                {
                    await serverPipe.DisposeAsync().ConfigureAwait(false);
                    continue;
                }

                if (!ct.IsCancellationRequested)
                {
                    try
                    {
                        pendingPipe = CreateCurrentUserRestrictedPipe(pipeName);
                    }
                    catch (IOException)
                    {
                    }
                    catch (Exception) when (ct.IsCancellationRequested)
                    {
                    }
                }

                var session = new ClientSession(
                    Guid.NewGuid().ToString("N"),
                    serverPipe,
                    serverPipe,
                    ownsStreams: true,
                    isAuthenticated: false);
                if (!TryRegisterAcceptedSession(session, activeTasks, ct))
                {
                    await serverPipe.DisposeAsync().ConfigureAwait(false);
                    break;
                }
            }
        }
        finally
        {
            if (pendingPipe is not null)
            {
                await pendingPipe.DisposeAsync().ConfigureAwait(false);
            }
        }

        await Task.WhenAll(activeTasks.Values).ConfigureAwait(false);
    }

    [SupportedOSPlatform("windows")]
    private static NamedPipeServerStream CreateCurrentUserRestrictedPipe(string pipeName)
    {
        var pipeSecurity = new PipeSecurity();
        using WindowsIdentity currentIdentity = WindowsIdentity.GetCurrent();
        SecurityIdentifier? userSid = currentIdentity.User;
        if (userSid is not null)
        {
            pipeSecurity.AddAccessRule(new PipeAccessRule(
                userSid,
                PipeAccessRights.FullControl,
                AccessControlType.Allow));
        }

        return NamedPipeServerStreamAcl.Create(
            pipeName,
            PipeDirection.InOut,
            NamedPipeServerStream.MaxAllowedServerInstances,
            PipeTransmissionMode.Byte,
            PipeOptions.Asynchronous,
            inBufferSize: 65536,
            outBufferSize: 65536,
            pipeSecurity);
    }

    private async Task RunUnixSocketAcceptLoopAsync(Socket listener, CancellationToken ct)
    {
        var activeTasks = new ConcurrentDictionary<string, Task>(StringComparer.Ordinal);

        while (!ct.IsCancellationRequested)
        {
            Socket clientSocket;
            try
            {
                clientSocket = await listener.AcceptAsync(ct).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                break;
            }
            catch (ObjectDisposedException)
            {
                break;
            }
            catch (SocketException) when (ct.IsCancellationRequested)
            {
                break;
            }

            var netStream = new NetworkStream(clientSocket, ownsSocket: true);
            var session = new ClientSession(
                Guid.NewGuid().ToString("N"),
                netStream,
                netStream,
                ownsStreams: true,
                isAuthenticated: false);
            if (!TryRegisterAcceptedSession(session, activeTasks, ct))
            {
                await netStream.DisposeAsync().ConfigureAwait(false);
                break;
            }
        }

        await Task.WhenAll(activeTasks.Values).ConfigureAwait(false);
    }

    private async Task RunSessionLoopAsync(ClientSession session, CancellationToken ct)
    {
        var workQueue = Channel.CreateBounded<JsonDocument>(
            new BoundedChannelOptions(_options.MaxPendingRequestsPerSession)
            {
                SingleReader = true,
                SingleWriter = true,
                FullMode = BoundedChannelFullMode.Wait,
            });

        Task workerTask = Task.Run(async () =>
        {
            await foreach (JsonDocument doc in workQueue.Reader.ReadAllAsync(ct).ConfigureAwait(false))
            {
                using (doc)
                {
                    await ProcessQueuedRequestAsync(session, doc.RootElement, ct).ConfigureAwait(false);
                }
            }
        }, CancellationToken.None);

        using var frameReader = new LspFrameReader();
        try
        {
            while (!ct.IsCancellationRequested)
            {
                byte[]? frame;
                if (!session.IsAuthenticated &&
                    _options.HandshakeTimeout is { } hsTimeout &&
                    hsTimeout > TimeSpan.Zero &&
                    hsTimeout != Timeout.InfiniteTimeSpan)
                {
                    using var hsCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                    hsCts.CancelAfter(hsTimeout);
                    try
                    {
                        frame = await frameReader.ReadFrameAsync(
                            session.Input,
                            hsCts.Token,
                            _options.MaxFrameBytes).ConfigureAwait(false);
                    }
                    catch (OperationCanceledException) when (!ct.IsCancellationRequested)
                    {
                        EmitDiagnostic(
                            VivariumDiagnosticSeverity.Warning,
                            VivariumDiagnosticCategory.Handshake,
                            $"Handshake timed out after {hsTimeout.TotalMilliseconds:0} ms.",
                            session.SessionId);
                        break;
                    }
                }
                else
                {
                    frame = await frameReader.ReadFrameAsync(
                        session.Input,
                        ct,
                        _options.MaxFrameBytes).ConfigureAwait(false);
                }

                if (frame is null)
                {
                    break;
                }

                JsonDocument doc;
                try
                {
                    doc = JsonDocument.Parse(frame);
                }
                catch (JsonException ex)
                {
                    EmitDiagnostic(
                        VivariumDiagnosticSeverity.Warning,
                        VivariumDiagnosticCategory.Protocol,
                        $"JSON parse error: {ex.Message}",
                        session.SessionId,
                        ex);
                    byte[] parseErr = BuildErrorResponseJson(null, -32700, $"Parse error: {ex.Message}");
                    await session.SendFrameAsync(parseErr, ct).ConfigureAwait(false);
                    continue;
                }

                JsonElement root = doc.RootElement;
                if (root.ValueKind != JsonValueKind.Object ||
                    !root.TryGetProperty("method", out JsonElement methodProp) ||
                    methodProp.ValueKind != JsonValueKind.String)
                {
                    JsonElement? badId = root.ValueKind == JsonValueKind.Object && root.TryGetProperty("id", out JsonElement idEl)
                        ? idEl
                        : null;
                    EmitDiagnostic(
                        VivariumDiagnosticSeverity.Warning,
                        VivariumDiagnosticCategory.Protocol,
                        "Received invalid JSON-RPC 2.0 request object.",
                        session.SessionId);
                    byte[] reqErr = BuildErrorResponseJson(badId, VivariumErrorCodes.InvalidRequest, "Invalid JSON-RPC 2.0 request object.");
                    doc.Dispose();
                    await session.SendFrameAsync(reqErr, ct).ConfigureAwait(false);
                    continue;
                }

                string method = methodProp.GetString()!;

                // Fast-path per-request cancellation notification right on the reader loop!
                if (string.Equals(method, "$/cancelRequest", StringComparison.Ordinal) ||
                    string.Equals(method, "rpc.cancel", StringComparison.Ordinal))
                {
                    if (root.TryGetProperty("params", out JsonElement cancelParamsEl))
                    {
                        CancelRequestParams? cancelParams = cancelParamsEl.Deserialize(
                            VivariumRuntimeJsonContext.Default.CancelRequestParams);
                        if (cancelParams is not null)
                        {
                            string cancelKey = FormatRequestIdKey(cancelParams.Id);
                            if (session.ActiveRequests.TryGetValue(cancelKey, out CancellationTokenSource? reqCts))
                            {
                                try
                                {
                                    await reqCts.CancelAsync().ConfigureAwait(false);
                                }
                                catch (ObjectDisposedException)
                                {
                                }
                            }
                        }
                    }

                    doc.Dispose();
                    continue;
                }

                // Enforce mandatory rpc.handshake before queuing any other request.
                if (!session.IsAuthenticated)
                {
                    using (doc)
                    {
                        bool authOk = await HandleHandshakeAsync(session, method, root, ct).ConfigureAwait(false);
                        if (!authOk)
                        {
                            break;
                        }
                    }

                    continue;
                }

                try
                {
                    await workQueue.Writer.WriteAsync(doc, ct).ConfigureAwait(false);
                }
                catch
                {
                    doc.Dispose();
                    throw;
                }
            }
        }
        catch (OperationCanceledException)
        {
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
        }
        catch (InvalidDataException ex)
        {
            EmitDiagnostic(
                VivariumDiagnosticSeverity.Error,
                VivariumDiagnosticCategory.Protocol,
                $"Invalid RPC frame: {ex.Message}",
                session.SessionId,
                ex);
            try
            {
                byte[] frameErr = BuildErrorResponseJson(null, VivariumErrorCodes.InvalidRequest, ex.Message);
                await session.SendFrameAsync(frameErr, CancellationToken.None).ConfigureAwait(false);
            }
            catch (Exception)
            {
            }
        }
        finally
        {
            workQueue.Writer.TryComplete();
            try
            {
                await workerTask.ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
            }

            while (workQueue.Reader.TryRead(out JsonDocument? leftover))
            {
                leftover.Dispose();
            }
        }
    }

    private async Task<bool> HandleHandshakeAsync(
        ClientSession session,
        string method,
        JsonElement root,
        CancellationToken ct)
    {
        bool hasId = root.TryGetProperty("id", out JsonElement idEl);
        if (!string.Equals(method, "rpc.handshake", StringComparison.Ordinal))
        {
            EmitDiagnostic(
                VivariumDiagnosticSeverity.Warning,
                VivariumDiagnosticCategory.Handshake,
                $"Unauthenticated call to '{method}' rejected.",
                session.SessionId);
            if (hasId)
            {
                byte[] err = BuildErrorResponseJson(
                    idEl,
                    VivariumErrorCodes.Unauthorized,
                    "Session is not authenticated. Call 'rpc.handshake' first.");
                await session.SendFrameAsync(err, ct).ConfigureAwait(false);
            }

            return false;
        }

        HandshakeParams? hs = null;
        if (root.TryGetProperty("params", out JsonElement paramsEl) && paramsEl.ValueKind == JsonValueKind.Object)
        {
            hs = paramsEl.Deserialize(VivariumRuntimeJsonContext.Default.HandshakeParams);
        }

        if (hs is null || !ConstantTimeTokenEquals(AuthToken, hs.Token))
        {
            EmitDiagnostic(
                VivariumDiagnosticSeverity.Warning,
                VivariumDiagnosticCategory.Handshake,
                "Invalid authentication token during rpc.handshake.",
                session.SessionId);
            if (hasId)
            {
                byte[] err = BuildErrorResponseJson(
                    idEl,
                    VivariumErrorCodes.Unauthorized,
                    "Invalid authentication token.");
                await session.SendFrameAsync(err, ct).ConfigureAwait(false);
            }

            return false;
        }

        bool quotaExceeded = false;
        lock (_lifecycleGate)
        {
            if (_options.MaxConcurrentSessions > 0 && _authenticatedSessionCount >= _options.MaxConcurrentSessions)
            {
                quotaExceeded = true;
            }
            else
            {
                session.CountedAsAuthenticated = true;
                _authenticatedSessionCount++;
                session.IsAuthenticated = true;
            }
        }

        if (quotaExceeded)
        {
            string msg = $"Maximum concurrent sessions limit ({_options.MaxConcurrentSessions}) reached.";
            EmitDiagnostic(
                VivariumDiagnosticSeverity.Warning,
                VivariumDiagnosticCategory.Quota,
                msg,
                session.SessionId);
            if (hasId)
            {
                byte[] err = BuildErrorResponseJson(idEl, VivariumErrorCodes.Unauthorized, msg);
                await session.SendFrameAsync(err, ct).ConfigureAwait(false);
            }

            return false;
        }
        if (hasId)
        {
            var result = new HandshakeResult(
                ProtocolVersion: ProtocolVersion,
                PackageName: Router.PackageName,
                HostPid: Environment.ProcessId,
                WindowTitle: _options.WindowTitle);
            byte[] resBytes = JsonSerializer.SerializeToUtf8Bytes(
                result,
                VivariumRuntimeJsonContext.Default.HandshakeResult);
            byte[] response = BuildSuccessResponseJson(idEl, resBytes);
            await session.SendFrameAsync(response, ct).ConfigureAwait(false);
        }

        return true;
    }

    private async Task ProcessQueuedRequestAsync(ClientSession session, JsonElement root, CancellationToken sessionCt)
    {
        string method = root.GetProperty("method").GetString()!;
        bool hasId = root.TryGetProperty("id", out JsonElement idEl);
        JsonElement? paramsEl = root.TryGetProperty("params", out JsonElement p) && p.ValueKind != JsonValueKind.Null
            ? p
            : null;

        using var reqCts = CancellationTokenSource.CreateLinkedTokenSource(sessionCt);
        string? reqKey = hasId ? FormatRequestIdKey(idEl) : null;
        if (reqKey is not null)
        {
            session.ActiveRequests[reqKey] = reqCts;
        }

        try
        {
            using IDisposable shmSessionScope = SharedMemory.BeginSessionScope(session.SessionId);
            byte[]? resultBytes = await ExecuteRpcMethodAsync(session, method, paramsEl, reqCts.Token).ConfigureAwait(false);
            if (hasId)
            {
                byte[] okFrame = BuildSuccessResponseJson(idEl, resultBytes);
                await session.SendFrameAsync(okFrame, sessionCt).ConfigureAwait(false);
            }
        }
        catch (OperationCanceledException) when (!sessionCt.IsCancellationRequested)
        {
            if (hasId)
            {
                byte[] cancelErr = BuildErrorResponseJson(
                    idEl,
                    VivariumErrorCodes.OperationCancelled,
                    $"Request '{method}' was cancelled.");
                await session.SendFrameAsync(cancelErr, sessionCt).ConfigureAwait(false);
            }
        }
        catch (VivariumRpcException rpcEx)
        {
            if (hasId)
            {
                byte[] domainErr = BuildErrorResponseJson(idEl, rpcEx.ErrorCode, rpcEx.Message, rpcEx.ErrorData);
                await session.SendFrameAsync(domainErr, sessionCt).ConfigureAwait(false);
            }
        }
        catch (JsonException jsonEx)
        {
            if (hasId)
            {
                byte[] paramErr = BuildErrorResponseJson(
                    idEl,
                    VivariumErrorCodes.InvalidParams,
                    $"Invalid parameters for '{method}': {jsonEx.Message}");
                await session.SendFrameAsync(paramErr, sessionCt).ConfigureAwait(false);
            }
        }
        catch (Exception ex) when (!sessionCt.IsCancellationRequested)
        {
            if (hasId)
            {
                byte[] internalErr = BuildErrorResponseJson(
                    idEl,
                    VivariumErrorCodes.InternalError,
                    ex.Message);
                await session.SendFrameAsync(internalErr, sessionCt).ConfigureAwait(false);
            }
        }
        finally
        {
            if (reqKey is not null)
            {
                session.ActiveRequests.TryRemove(reqKey, out _);
            }
        }
    }

    private async ValueTask<byte[]?> ExecuteRpcMethodAsync(
        ClientSession session,
        string method,
        JsonElement? paramsEl,
        CancellationToken ct)
    {
        switch (method)
        {
            case "rpc.ping":
            {
                var info = new HandshakeResult(
                    ProtocolVersion,
                    Router.PackageName,
                    Environment.ProcessId,
                    _options.WindowTitle);
                return JsonSerializer.SerializeToUtf8Bytes(info, VivariumRuntimeJsonContext.Default.HandshakeResult);
            }

            case "rpc.schema":
            {
                return Encoding.UTF8.GetBytes(Router.SchemaJson);
            }

            case "rpc.shm.release":
            {
                ShmReleaseParams p = paramsEl?.Deserialize(VivariumRuntimeJsonContext.Default.ShmReleaseParams)
                    ?? throw new JsonException("Missing leaseId.");
                bool released = SharedMemory.ReleaseForSession(p.LeaseId, session.SessionId);
                return JsonSerializer.SerializeToUtf8Bytes(
                    new ShmReleaseResult(released),
                    VivariumRuntimeJsonContext.Default.ShmReleaseResult);
            }

            case "rpc.batch_transaction":
            {
                BatchTransactionParams batch = paramsEl?.Deserialize(VivariumRuntimeJsonContext.Default.BatchTransactionParams)
                    ?? throw new JsonException("Missing batch_transaction parameters.");
                return await ExecuteWithTransactionGateAsync(
                    session,
                    isReadOnlyQuery: false,
                    () => RunOnDispatcherAsync(() => ExecuteBatchTransactionCoreAsync(batch, ct), ct),
                    ct).ConfigureAwait(false);
            }

            case "rpc.tx.begin":
            {
                if (string.Equals(Volatile.Read(ref _txOwnerSessionId), session.SessionId, StringComparison.Ordinal))
                {
                    throw new VivariumRpcException(
                        VivariumErrorCodes.TransactionAborted,
                        "An interactive transaction is already active for this session.");
                }

                TxBeginParams begin = paramsEl?.Deserialize(VivariumRuntimeJsonContext.Default.TxBeginParams)
                    ?? new TxBeginParams("Interactive Transaction");
                await _transactionGate.AcquireWriteAsync(ct).ConfigureAwait(false);
                bool transferred = false;
                string txId = Guid.NewGuid().ToString("N");
                IVivariumTransactionScope? acquiredScope = null;
                try
                {
                    byte[] responseBytes = JsonSerializer.SerializeToUtf8Bytes(
                        new TxBeginResult(txId),
                        VivariumRuntimeJsonContext.Default.TxBeginResult);

                    await RunOnDispatcherAsync(async () =>
                    {
                        IVivariumTransactionScope scope = await Bridge.BeginTransactionAsync(begin.Label, ct).ConfigureAwait(false);
                        acquiredScope = scope;
                        session.TimedOutTxId = null;
                        session.ActiveTransactions[txId] = scope;
                        Volatile.Write(ref _txOwnerSessionId, session.SessionId);
                        transferred = true;
                        session.StartTxWatchdog(txId, _options.InteractiveTransactionTimeout, () => HandleInteractiveTransactionTimeoutAsync(session, txId));
                        return (byte[]?)null;
                    }, ct).ConfigureAwait(false);

                    ct.ThrowIfCancellationRequested();
                    return responseBytes;
                }
                catch
                {
                    await session.StopTxWatchdogAsync(txId).ConfigureAwait(false);
                    if (session.ActiveTransactions.TryRemove(txId, out IVivariumTransactionScope? removedScope))
                    {
                        await DisposeTransactionScopeSafelyAsync(removedScope).ConfigureAwait(false);
                    }
                    else if (acquiredScope is not null)
                    {
                        await DisposeTransactionScopeSafelyAsync(acquiredScope).ConfigureAwait(false);
                    }

                    if (transferred)
                    {
                        bool detached = TryBeginClosingTransactionGate(session);
                        CompleteClosingTransactionGate(detached);
                        transferred = false;
                    }

                    throw;
                }
                finally
                {
                    if (!transferred)
                    {
                        _transactionGate.ReleaseWrite();
                    }
                }
            }

            case "rpc.tx.commit":
            {
                TxEndParams end = paramsEl?.Deserialize(VivariumRuntimeJsonContext.Default.TxEndParams)
                    ?? throw new JsonException("Missing txId.");
                if (string.Equals(session.TimedOutTxId, end.TxId, StringComparison.Ordinal))
                {
                    session.TimedOutTxId = null;
                    throw new VivariumRpcException(
                        VivariumErrorCodes.TransactionAborted,
                        $"Transaction '{end.TxId}' timed out while idle and was rolled back.");
                }

                if (!session.ActiveTransactions.TryRemove(end.TxId, out IVivariumTransactionScope? scope))
                {
                    if (string.Equals(session.TimedOutTxId, end.TxId, StringComparison.Ordinal))
                    {
                        session.TimedOutTxId = null;
                        throw new VivariumRpcException(
                            VivariumErrorCodes.TransactionAborted,
                            $"Transaction '{end.TxId}' timed out while idle and was rolled back.");
                    }

                    throw new VivariumRpcException(VivariumErrorCodes.TransactionAborted, $"Unknown transaction '{end.TxId}'.");
                }

                await session.StopTxWatchdogAsync(end.TxId).ConfigureAwait(false);
                bool detachedOwner = TryBeginClosingTransactionGate(session);
                try
                {
                    return await RunOnDispatcherAsync(async () =>
                    {
                        await using (scope.ConfigureAwait(false))
                        {
                            await scope.CommitAsync(ct).ConfigureAwait(false);
                        }

                        return (byte[]?)JsonSerializer.SerializeToUtf8Bytes(
                            new TxEndResult(true),
                            VivariumRuntimeJsonContext.Default.TxEndResult);
                    }, ct).ConfigureAwait(false);
                }
                finally
                {
                    CompleteClosingTransactionGate(detachedOwner);
                }
            }

            case "rpc.tx.rollback":
            {
                TxEndParams end = paramsEl?.Deserialize(VivariumRuntimeJsonContext.Default.TxEndParams)
                    ?? throw new JsonException("Missing txId.");
                if (string.Equals(session.TimedOutTxId, end.TxId, StringComparison.Ordinal))
                {
                    session.TimedOutTxId = null;
                    return JsonSerializer.SerializeToUtf8Bytes(
                        new TxEndResult(true),
                        VivariumRuntimeJsonContext.Default.TxEndResult);
                }

                if (session.ActiveTransactions.TryRemove(end.TxId, out IVivariumTransactionScope? scope))
                {
                    await session.StopTxWatchdogAsync(end.TxId).ConfigureAwait(false);
                    bool detachedOwner = TryBeginClosingTransactionGate(session);
                    try
                    {
                        await RunOnDispatcherAsync(async () =>
                        {
                            await scope.DisposeAsync().ConfigureAwait(false);
                            return (byte[]?)null;
                        }, ct).ConfigureAwait(false);
                    }
                    finally
                    {
                        CompleteClosingTransactionGate(detachedOwner);
                    }
                }
                else if (string.Equals(session.TimedOutTxId, end.TxId, StringComparison.Ordinal))
                {
                    session.TimedOutTxId = null;
                }

                return JsonSerializer.SerializeToUtf8Bytes(
                    new TxEndResult(true),
                    VivariumRuntimeJsonContext.Default.TxEndResult);
            }

            default:
            {
                // Clone JsonElement if marshaling across threads because the parent JsonDocument remains alive until request completes.
                bool isQuery = Router.IsQuery(method);
                return await ExecuteWithTransactionGateAsync(
                    session,
                    isReadOnlyQuery: isQuery,
                    () => RunOnDispatcherAsync(
                        () => Router.DispatchAsync(method, paramsEl, Bridge, ct).AsTask(),
                        ct),
                    ct).ConfigureAwait(false);
            }
        }
    }

    private async Task<byte[]?> ExecuteBatchTransactionCoreAsync(BatchTransactionParams batch, CancellationToken ct)
    {
        IVivariumTransactionScope scope = await Bridge.BeginTransactionAsync(batch.Label, ct).ConfigureAwait(false);
        await using (scope.ConfigureAwait(false))
        {
            for (int i = 0; i < batch.Commands.Length; i++)
            {
                ct.ThrowIfCancellationRequested();
                BatchCommandItem item = batch.Commands[i];
                try
                {
                    await Router.DispatchAsync(item.Method, item.Params, Bridge, ct).ConfigureAwait(false);
                }
                catch (OperationCanceledException)
                {
                    throw;
                }
                catch (Exception ex)
                {
                    throw new VivariumRpcException(
                        VivariumErrorCodes.TransactionAborted,
                        $"Transaction '{batch.Label}' failed at command #{i} ('{item.Method}'): {ex.Message}",
                        ex);
                }
            }

            await scope.CommitAsync(ct).ConfigureAwait(false);
        }

        return JsonSerializer.SerializeToUtf8Bytes(
            new BatchTransactionResult(batch.Commands.Length),
            VivariumRuntimeJsonContext.Default.BatchTransactionResult);
    }

    private Task<byte[]?> RunOnDispatcherAsync(Func<Task<byte[]?>> action, CancellationToken ct)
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

    private async Task<byte[]?> ExecuteWithTransactionGateAsync(
        ClientSession session,
        bool isReadOnlyQuery,
        Func<Task<byte[]?>> action,
        CancellationToken ct)
    {
        if (session.TimedOutTxId is not null)
        {
            throw new VivariumRpcException(
                VivariumErrorCodes.TransactionAborted,
                $"Interactive transaction '{session.TimedOutTxId}' timed out while idle and was rolled back.");
        }

        if (string.Equals(Volatile.Read(ref _txOwnerSessionId), session.SessionId, StringComparison.Ordinal))
        {
            session.EnterTxActivity();
            try
            {
                if (string.Equals(Volatile.Read(ref _txOwnerSessionId), session.SessionId, StringComparison.Ordinal) &&
                    session.TimedOutTxId is null)
                {
                    return await action().ConfigureAwait(false);
                }
            }
            finally
            {
                session.ExitTxActivity();
            }
        }

        if (isReadOnlyQuery)
        {
            await _transactionGate.AcquireReadAsync(ct).ConfigureAwait(false);
        }
        else
        {
            await _transactionGate.AcquireWriteAsync(ct).ConfigureAwait(false);
        }

        try
        {
            if (session.TimedOutTxId is not null)
            {
                throw new VivariumRpcException(
                    VivariumErrorCodes.TransactionAborted,
                    $"Interactive transaction '{session.TimedOutTxId}' timed out while idle and was rolled back.");
            }

            return await action().ConfigureAwait(false);
        }
        finally
        {
            if (isReadOnlyQuery)
            {
                _transactionGate.ReleaseRead();
            }
            else
            {
                _transactionGate.ReleaseWrite();
            }
        }
    }

    private async Task HandleInteractiveTransactionTimeoutAsync(ClientSession session, string txId)
    {
        if (!session.ActiveTransactions.TryRemove(txId, out IVivariumTransactionScope? scope))
        {
            return;
        }

        // Detach owner before async rollback so neither in-flight nor post-commit calls bypass _transactionGate.
        bool detachedOwner = TryBeginClosingTransactionGate(session);
        session.TimedOutTxId = txId;
        try
        {
            await DisposeTransactionScopeSafelyAsync(scope).ConfigureAwait(false);
        }
        finally
        {
            CompleteClosingTransactionGate(detachedOwner);
        }
    }

    private bool TryBeginClosingTransactionGate(ClientSession session) =>
        session.ActiveTransactions.IsEmpty &&
        Interlocked.CompareExchange(ref _txOwnerSessionId, ClosingTxOwnerSentinel, session.SessionId) == session.SessionId;

    private void CompleteClosingTransactionGate(bool detachedOwner)
    {
        if (detachedOwner &&
            Interlocked.CompareExchange(ref _txOwnerSessionId, null, ClosingTxOwnerSentinel) == ClosingTxOwnerSentinel)
        {
            _transactionGate.ReleaseWrite();
        }
    }

    private async Task CleanupSessionAsync(ClientSession session)
    {
        if (!session.TryBeginCleanup())
        {
            return;
        }

        lock (_lifecycleGate)
        {
            if (session.CountedAsAuthenticated)
            {
                session.CountedAsAuthenticated = false;
                _authenticatedSessionCount = Math.Max(0, _authenticatedSessionCount - 1);
            }
        }

        await session.StopAllTxWatchdogsAsync().ConfigureAwait(false);

        foreach (KeyValuePair<string, CancellationTokenSource> kv in session.ActiveRequests)
        {
            if (session.ActiveRequests.TryRemove(kv.Key, out CancellationTokenSource? cts))
            {
                try
                {
                    await cts.CancelAsync().ConfigureAwait(false);
                }
                catch (ObjectDisposedException)
                {
                }
            }
        }

        bool detachedOwner =
            Interlocked.CompareExchange(ref _txOwnerSessionId, ClosingTxOwnerSentinel, session.SessionId) == session.SessionId;
        try
        {
            foreach (KeyValuePair<string, IVivariumTransactionScope> kv in session.ActiveTransactions)
            {
                if (session.ActiveTransactions.TryRemove(kv.Key, out IVivariumTransactionScope? scope))
                {
                    await DisposeTransactionScopeSafelyAsync(scope).ConfigureAwait(false);
                }
            }
        }
        finally
        {
            CompleteClosingTransactionGate(detachedOwner);
        }

        SharedMemory.ReleaseSessionLeases(session.SessionId);
        await session.DisposeAsync().ConfigureAwait(false);
    }

    private async Task DisposeTransactionScopeSafelyAsync(IVivariumTransactionScope scope)
    {
        if (_options.DispatcherScheduler is not null && Volatile.Read(ref _disposed) == 0)
        {
            try
            {
                Task<byte[]?> disposeTask = RunOnDispatcherAsync(async () =>
                {
                    await scope.DisposeAsync().ConfigureAwait(false);
                    return (byte[]?)null;
                }, CancellationToken.None);

                await disposeTask.WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
                return;
            }
            catch (Exception ex)
            {
                EmitDiagnostic(
                    VivariumDiagnosticSeverity.Warning,
                    VivariumDiagnosticCategory.Transaction,
                    $"Dispatcher transaction disposal failed; falling back to direct disposal: {ex.Message}",
                    exception: ex);
            }
        }

        try
        {
            await scope.DisposeAsync().ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            EmitDiagnostic(
                VivariumDiagnosticSeverity.Error,
                VivariumDiagnosticCategory.Transaction,
                $"Transaction scope disposal failed: {ex.Message}",
                exception: ex);
        }
    }

    private static bool ConstantTimeTokenEquals(string expected, string actual)
    {
        if (string.IsNullOrEmpty(actual))
        {
            return false;
        }

        byte[] expectedBytes = Encoding.UTF8.GetBytes(expected);
        byte[] actualBytes = Encoding.UTF8.GetBytes(actual);
        return CryptographicOperations.FixedTimeEquals(expectedBytes, actualBytes);
    }

    private static string FormatRequestIdKey(JsonElement idEl) => idEl.ValueKind switch
    {
        JsonValueKind.Number => $"n:{idEl.GetRawText()}",
        JsonValueKind.String => $"s:{idEl.GetString()}",
        _ => idEl.GetRawText(),
    };

    private static byte[] BuildSuccessResponseJson(JsonElement idEl, byte[]? rawResultJson)
    {
        using VivariumWireJson.PooledUtf8JsonWriter rented = VivariumWireJson.RentWriter();
        Utf8JsonWriter writer = rented.Writer;
        writer.WriteStartObject();
        writer.WriteString("jsonrpc", "2.0");
        writer.WritePropertyName("id");
        idEl.WriteTo(writer);
        writer.WritePropertyName("result");
        if (rawResultJson is null || rawResultJson.Length == 0)
        {
            writer.WriteNullValue();
        }
        else
        {
            writer.WriteRawValue(rawResultJson, skipInputValidation: true);
        }

        writer.WriteEndObject();
        return rented.ToUtf8Bytes();
    }

    private static byte[] BuildErrorResponseJson(
        JsonElement? idEl,
        int code,
        string message,
        JsonElement? errorData = null)
    {
        using VivariumWireJson.PooledUtf8JsonWriter rented = VivariumWireJson.RentWriter();
        Utf8JsonWriter writer = rented.Writer;
        writer.WriteStartObject();
        writer.WriteString("jsonrpc", "2.0");
        writer.WritePropertyName("id");
        if (idEl.HasValue)
        {
            idEl.Value.WriteTo(writer);
        }
        else
        {
            writer.WriteNullValue();
        }

        writer.WriteStartObject("error");
        writer.WriteNumber("code", code);
        writer.WriteString("message", message);
        if (errorData is { ValueKind: not JsonValueKind.Undefined } dataEl)
        {
            writer.WritePropertyName("data");
            VivariumWireJson.WriteJsonElement(writer, dataEl);
        }

        writer.WriteEndObject();
        writer.WriteEndObject();
        return rented.ToUtf8Bytes();
    }

    private static byte[] BuildEventNotificationJson(string topic, byte[] rawPayloadJson)
    {
        using VivariumWireJson.PooledUtf8JsonWriter rented = VivariumWireJson.RentWriter();
        Utf8JsonWriter writer = rented.Writer;
        writer.WriteStartObject();
        writer.WriteString("jsonrpc", "2.0");
        writer.WriteString("method", "rpc.event");
        writer.WriteStartObject("params");
        writer.WriteString("topic", topic);
        writer.WritePropertyName("payload");
        writer.WriteRawValue(rawPayloadJson, skipInputValidation: true);
        writer.WriteEndObject();
        writer.WriteEndObject();
        return rented.ToUtf8Bytes();
    }

    private static string? ExtractWindowsPipeName(string? customEndpoint)
    {
        if (string.IsNullOrWhiteSpace(customEndpoint))
        {
            return null;
        }

        const string prefix = @"\\.\pipe\";
        return customEndpoint.StartsWith(prefix, StringComparison.OrdinalIgnoreCase)
            ? customEndpoint[prefix.Length..]
            : customEndpoint;
    }

    private static string BuildDefaultUnixSocketPath(string packageName, int pid, string instanceId)
    {
        string? xdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        string baseDir = !string.IsNullOrWhiteSpace(xdg) && Directory.Exists(xdg)
            ? Path.Combine(xdg, "vivarium")
            : Path.Combine("/tmp", $"viv-{Environment.UserName}");

        // Keep Unix domain socket path well under the 104/108-byte sun_path kernel limit.
        string shortPkg = packageName.Length > 12 ? packageName[..12] : packageName;
        return Path.Combine(baseDir, $"v_{shortPkg}_{pid}_{instanceId}.sock");
    }

    private sealed class ClientSession : IAsyncDisposable
    {
        private readonly SemaphoreSlim _writeLock = new(1, 1);
        private readonly bool _ownsStreams;
        private int _cleanedUp;
        private int _streamsClosed;
        private int _disposed;
        private int _activeWriters = 1;
        private InteractiveTxWatchdog? _txWatchdog;
        private string? _timedOutTxId;

        public ClientSession(
            string sessionId,
            Stream input,
            Stream output,
            bool ownsStreams,
            bool isAuthenticated)
        {
            SessionId = sessionId;
            Input = input;
            Output = output;
            _ownsStreams = ownsStreams;
            IsAuthenticated = isAuthenticated;
        }

        public string SessionId { get; }

        public Stream Input { get; }

        public Stream Output { get; }

        public bool IsAuthenticated { get; set; }

        public bool CountedAsAuthenticated { get; set; }

        public string? TimedOutTxId
        {
            get => Volatile.Read(ref _timedOutTxId);
            set => Volatile.Write(ref _timedOutTxId, value);
        }

        public ConcurrentDictionary<string, CancellationTokenSource> ActiveRequests { get; } = new(StringComparer.Ordinal);

        public ConcurrentDictionary<string, IVivariumTransactionScope> ActiveTransactions { get; } = new(StringComparer.Ordinal);

        public bool TryBeginCleanup() => Interlocked.Exchange(ref _cleanedUp, 1) == 0;

        public void StartTxWatchdog(string txId, TimeSpan? idleTimeout, Func<Task> onTimeout)
        {
            if (!idleTimeout.HasValue || idleTimeout.Value <= TimeSpan.Zero || idleTimeout.Value == Timeout.InfiniteTimeSpan)
            {
                return;
            }

            var watchdog = new InteractiveTxWatchdog(txId, idleTimeout.Value, onTimeout);
            InteractiveTxWatchdog? previous = Interlocked.Exchange(ref _txWatchdog, watchdog);
            previous?.Cancel();
            watchdog.Start();
        }

        public void EnterTxActivity() => Volatile.Read(ref _txWatchdog)?.EnterActivity();

        public void ExitTxActivity() => Volatile.Read(ref _txWatchdog)?.ExitActivity();

        public async Task StopTxWatchdogAsync(string txId)
        {
            InteractiveTxWatchdog? current = Volatile.Read(ref _txWatchdog);
            if (current is not null && string.Equals(current.TxId, txId, StringComparison.Ordinal))
            {
                if (Interlocked.CompareExchange(ref _txWatchdog, null, current) == current)
                {
                    await current.StopAsync().ConfigureAwait(false);
                }
            }
        }

        public async Task StopAllTxWatchdogsAsync()
        {
            InteractiveTxWatchdog? current = Interlocked.Exchange(ref _txWatchdog, null);
            if (current is not null)
            {
                await current.StopAsync().ConfigureAwait(false);
            }
        }

        public async ValueTask SendFrameAsync(ReadOnlyMemory<byte> utf8Json, CancellationToken ct)
        {
            if (!TryAcquireWriter())
            {
                return;
            }

            try
            {
                await _writeLock.WaitAsync(ct).ConfigureAwait(false);
                try
                {
                    if (Volatile.Read(ref _disposed) != 0)
                    {
                        return;
                    }

                    await LspFrameCodec.WriteFrameAsync(Output, utf8Json, ct).ConfigureAwait(false);
                }
                finally
                {
                    _writeLock.Release();
                }
            }
            catch (ObjectDisposedException)
            {
            }
            finally
            {
                ReleaseWriter();
            }
        }

        public async ValueTask CloseOwnedStreamsAsync()
        {
            if (!_ownsStreams || Interlocked.Exchange(ref _streamsClosed, 1) != 0)
            {
                return;
            }

            try
            {
                await Input.DisposeAsync().ConfigureAwait(false);
            }
            catch (Exception)
            {
            }

            if (!ReferenceEquals(Input, Output))
            {
                try
                {
                    await Output.DisposeAsync().ConfigureAwait(false);
                }
                catch (Exception)
                {
                }
            }
        }

        public async ValueTask DisposeAsync()
        {
            if (Interlocked.Exchange(ref _disposed, 1) != 0)
            {
                return;
            }

            await StopAllTxWatchdogsAsync().ConfigureAwait(false);
            await CloseOwnedStreamsAsync().ConfigureAwait(false);
            ReleaseWriter();
        }

        private bool TryAcquireWriter()
        {
            while (true)
            {
                int current = Volatile.Read(ref _activeWriters);
                if (current <= 0 || Volatile.Read(ref _disposed) != 0)
                {
                    return false;
                }

                if (Interlocked.CompareExchange(ref _activeWriters, current + 1, current) == current)
                {
                    return true;
                }
            }
        }

        private void ReleaseWriter()
        {
            if (Interlocked.Decrement(ref _activeWriters) == 0)
            {
                _writeLock.Dispose();
            }
        }
    }

    private sealed class InteractiveTxWatchdog(string txId, TimeSpan idleTimeout, Func<Task> onTimeout) : IAsyncDisposable
    {
        private readonly CancellationTokenSource _cts = new();
        private long _lastActivityTicks = Stopwatch.GetTimestamp();
        private int _inFlightCount;
        private int _stopped;
        private int _disposed;
        private Task _task = Task.CompletedTask;

        public string TxId { get; } = txId;

        public void Start()
        {
            _task = Task.Run(RunAsync, CancellationToken.None);
        }

        public void EnterActivity()
        {
            Interlocked.Increment(ref _inFlightCount);
            Volatile.Write(ref _lastActivityTicks, Stopwatch.GetTimestamp());
        }

        public void ExitActivity()
        {
            Volatile.Write(ref _lastActivityTicks, Stopwatch.GetTimestamp());
            Interlocked.Decrement(ref _inFlightCount);
        }

        public void Cancel()
        {
            if (Interlocked.Exchange(ref _stopped, 1) == 0)
            {
                try
                {
                    _cts.Cancel();
                }
                catch (ObjectDisposedException)
                {
                }
            }
        }

        public async Task StopAsync()
        {
            Cancel();
            try
            {
                await _task.ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
            }
            finally
            {
                if (Interlocked.Exchange(ref _disposed, 1) == 0)
                {
                    _cts.Dispose();
                }
            }
        }

        public ValueTask DisposeAsync() => new(StopAsync());

        private async Task RunAsync()
        {
            TimeSpan pollInterval = TimeSpan.FromMilliseconds(Math.Clamp(idleTimeout.TotalMilliseconds / 4.0, 15.0, 500.0));
            try
            {
                while (!_cts.Token.IsCancellationRequested)
                {
                    await Task.Delay(pollInterval, _cts.Token).ConfigureAwait(false);
                    if (Volatile.Read(ref _inFlightCount) > 0)
                    {
                        Volatile.Write(ref _lastActivityTicks, Stopwatch.GetTimestamp());
                        continue;
                    }

                    long lastTicks = Volatile.Read(ref _lastActivityTicks);
                    if (Stopwatch.GetElapsedTime(lastTicks) >= idleTimeout)
                    {
                        await onTimeout().ConfigureAwait(false);
                        return;
                    }
                }
            }
            catch (OperationCanceledException)
            {
            }
        }
    }

    /// <summary>
    /// Cross-thread-safe, writer-preferring async reader/writer gate.
    /// Unlike <see cref="ReaderWriterLockSlim"/>, leases may be released on any thread
    /// (for example, when an interactive transaction commits, rolls back, or times out).
    /// </summary>
    private sealed class AsyncReaderWriterGate
    {
        private readonly object _sync = new();
        private readonly Queue<Waiter> _writerWaiters = new();
        private readonly Queue<Waiter> _readerWaiters = new();
        private bool _writerHeld;
        private int _activeReaders;

        public Task AcquireReadAsync(CancellationToken ct)
        {
            if (ct.IsCancellationRequested)
            {
                return Task.FromCanceled(ct);
            }

            Waiter waiter;
            lock (_sync)
            {
                if (!_writerHeld && _writerWaiters.Count == 0)
                {
                    _activeReaders++;
                    return Task.CompletedTask;
                }

                waiter = new Waiter(ct);
                _readerWaiters.Enqueue(waiter);
            }

            waiter.AttachCancellation(_sync);
            return waiter.Tcs.Task;
        }

        public void ReleaseRead()
        {
            List<Waiter>? toWake = null;
            lock (_sync)
            {
                if (_activeReaders <= 0)
                {
                    throw new InvalidOperationException("ReleaseRead called without an active reader lease.");
                }

                _activeReaders--;
                if (_activeReaders == 0)
                {
                    toWake = PromoteWaitersLocked();
                }
            }

            CompleteWaiters(toWake);
        }

        public Task AcquireWriteAsync(CancellationToken ct)
        {
            if (ct.IsCancellationRequested)
            {
                return Task.FromCanceled(ct);
            }

            Waiter waiter;
            lock (_sync)
            {
                if (!_writerHeld && _activeReaders == 0)
                {
                    _writerHeld = true;
                    return Task.CompletedTask;
                }

                waiter = new Waiter(ct);
                _writerWaiters.Enqueue(waiter);
            }

            waiter.AttachCancellation(_sync);
            return waiter.Tcs.Task;
        }

        public void ReleaseWrite()
        {
            List<Waiter>? toWake = null;
            lock (_sync)
            {
                if (!_writerHeld)
                {
                    throw new InvalidOperationException("ReleaseWrite called without an active writer lease.");
                }

                _writerHeld = false;
                toWake = PromoteWaitersLocked();
            }

            CompleteWaiters(toWake);
        }

        private List<Waiter>? PromoteWaitersLocked()
        {
            if (_writerHeld)
            {
                return null;
            }

            if (_activeReaders == 0)
            {
                while (_writerWaiters.Count > 0)
                {
                    Waiter nextWriter = _writerWaiters.Dequeue();
                    if (nextWriter.TryClaimGrant())
                    {
                        _writerHeld = true;
                        return [nextWriter];
                    }
                }
            }

            List<Waiter>? grantedReaders = null;
            while (_readerWaiters.Count > 0)
            {
                Waiter nextReader = _readerWaiters.Dequeue();
                if (nextReader.TryClaimGrant())
                {
                    _activeReaders++;
                    grantedReaders ??= [];
                    grantedReaders.Add(nextReader);
                }
            }

            return grantedReaders;
        }

        private static void CompleteWaiters(List<Waiter>? waiters)
        {
            if (waiters is null)
            {
                return;
            }

            foreach (Waiter w in waiters)
            {
                w.DisposeRegistration();
                w.Tcs.TrySetResult();
            }
        }

        private sealed class Waiter
        {
            private readonly CancellationToken _ct;
            private CancellationTokenRegistration _reg;
            private int _state; // 0 = pending, 1 = granted, 2 = cancelled

            public Waiter(CancellationToken ct)
            {
                _ct = ct;
                Tcs = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
            }

            public TaskCompletionSource Tcs { get; }

            public bool TryClaimGrant() => Interlocked.CompareExchange(ref _state, 1, 0) == 0;

            public void AttachCancellation(object sync)
            {
                if (!_ct.CanBeCanceled)
                {
                    return;
                }

                _reg = _ct.Register(static state =>
                {
                    var self = (Waiter)state!;
                    if (Interlocked.CompareExchange(ref self._state, 2, 0) == 0)
                    {
                        self.Tcs.TrySetCanceled(self._ct);
                    }
                }, this);

                if (Volatile.Read(ref _state) == 1)
                {
                    _reg.Dispose();
                }

                _ = sync;
            }

            public void DisposeRegistration() => _reg.Dispose();
        }
    }
}
