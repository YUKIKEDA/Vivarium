namespace Vivarium.Runtime;

/// <summary>
/// Configuration options for <see cref="VivariumHost"/>.
/// </summary>
public sealed class VivariumHostOptions
{
    /// <summary>
    /// Gets or sets an optional custom endpoint path or Windows Named Pipe name.
    /// When <see langword="null"/>, an isolated per-process endpoint is generated automatically.
    /// </summary>
    public string? CustomEndpoint { get; set; }

    /// <summary>
    /// Gets or sets an optional explicit authentication token.
    /// When <see langword="null"/>, a 256-bit cryptographic random token is generated on start.
    /// </summary>
    public string? CustomAuthToken { get; set; }

    /// <summary>
    /// Gets or sets an optional human-readable window or document title written to the session discovery file.
    /// </summary>
    public string? WindowTitle { get; set; }

    /// <summary>
    /// Gets or sets a value indicating whether to publish a session JSON file for external IDE / Jupyter auto-discovery.
    /// Defaults to <see langword="true"/>.
    /// </summary>
    public bool EnableSessionDiscovery { get; set; } = true;

    /// <summary>
    /// Gets or sets an optional override base directory for session discovery files (useful for isolated tests).
    /// </summary>
    public string? SessionDiscoveryBaseDirectory { get; set; }

    /// <summary>
    /// Gets or sets an optional override directory for file-backed shared-memory buffers.
    /// </summary>
    public string? SharedMemoryDirectory { get; set; }

    /// <summary>
    /// Gets or sets an optional <see cref="TaskScheduler"/> (such as a UI main-thread scheduler from
    /// <see cref="TaskScheduler.FromCurrentSynchronizationContext"/>) on which all CQRS bridge calls will execute.
    /// </summary>
    public TaskScheduler? DispatcherScheduler { get; set; }

    /// <summary>
    /// Gets or sets the maximum allowed JSON-RPC frame size in bytes. Defaults to 64 MiB.
    /// </summary>
    public int MaxFrameBytes { get; set; } = Transport.LspFrameCodec.DefaultMaxFrameBytes;

    /// <summary>
    /// Gets or sets the maximum number of queued pending RPC requests per client session.
    /// When the queue is full, the session frame reader applies backpressure until queued work drains.
    /// Defaults to 128.
    /// </summary>
    public int MaxPendingRequestsPerSession { get; set; } = 128;

    /// <summary>
    /// Gets or sets the sliding idle timeout for interactive transactions (<c>rpc.tx.begin</c>).
    /// When a session leaves an interactive transaction idle longer than this duration without active RPC execution,
    /// the host automatically rolls back the transaction and releases the exclusive transaction gate.
    /// Set to <see langword="null"/> or <see cref="Timeout.InfiniteTimeSpan"/> to disable automatic timeout.
    /// Defaults to 30 seconds.
    /// </summary>
    public TimeSpan? InteractiveTransactionTimeout { get; set; } = TimeSpan.FromSeconds(30);

    /// <summary>
    /// Gets or sets the maximum number of concurrent client sessions accepted by the host.
    /// Defaults to 64.
    /// </summary>
    public int MaxConcurrentSessions { get; set; } = 64;

    /// <summary>
    /// Gets or sets the maximum total active shared-memory bytes allocated to a single client session.
    /// Defaults to 512 MiB.
    /// </summary>
    public long MaxSharedMemoryBytesPerSession { get; set; } = 512L * 1024 * 1024;

    /// <summary>
    /// Gets or sets the maximum total active shared-memory bytes allocated across the entire host arena.
    /// Defaults to 1 GiB.
    /// </summary>
    public long MaxTotalSharedMemoryBytes { get; set; } = 1024L * 1024 * 1024;

    /// <summary>
    /// Gets or sets the timeout enforced for completing the initial <c>rpc.handshake</c> authentication.
    /// Set to <see langword="null"/> or <see cref="Timeout.InfiniteTimeSpan"/> to disable the handshake timeout.
    /// Defaults to 10 seconds.
    /// </summary>
    public TimeSpan? HandshakeTimeout { get; set; } = TimeSpan.FromSeconds(10);

    /// <summary>
    /// Gets or sets an optional zero-dependency diagnostic callback invoked for handshake failures,
    /// protocol errors, event delivery failures, transaction disposal errors, and quota rejections.
    /// Exceptions thrown by the callback are swallowed by the host.
    /// </summary>
    public Action<VivariumDiagnosticEvent>? OnDiagnostic { get; set; }
}
