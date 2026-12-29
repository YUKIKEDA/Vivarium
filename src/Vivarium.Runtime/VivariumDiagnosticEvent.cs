namespace Vivarium.Runtime;

/// <summary>
/// Severity levels reported by <see cref="VivariumHostOptions.OnDiagnostic"/>.
/// </summary>
public enum VivariumDiagnosticSeverity
{
    /// <summary>Informational lifecycle or diagnostic notice.</summary>
    Information,

    /// <summary>Recoverable anomaly such as a rejected handshake or failed event delivery.</summary>
    Warning,

    /// <summary>Protocol violation, quota breach, or unhandled teardown failure.</summary>
    Error,
}

/// <summary>
/// Subsystem categories reported by <see cref="VivariumHostOptions.OnDiagnostic"/>.
/// </summary>
public enum VivariumDiagnosticCategory
{
    /// <summary>Authentication handshake failure or timeout.</summary>
    Handshake,

    /// <summary>LSP frame or JSON-RPC protocol error.</summary>
    Protocol,

    /// <summary>Push event broadcast delivery failure.</summary>
    EventDelivery,

    /// <summary>Transaction rollback or disposal failure.</summary>
    Transaction,

    /// <summary>Session count or shared-memory quota rejection.</summary>
    Quota,
}

/// <summary>
/// Zero-dependency diagnostic payload emitted by <see cref="VivariumHost"/>.
/// </summary>
/// <param name="Severity">Event severity level.</param>
/// <param name="Category">Originating host subsystem category.</param>
/// <param name="Message">Human-readable diagnostic description.</param>
/// <param name="SessionId">Associated session identifier, if known.</param>
/// <param name="Exception">Associated exception instance, if any.</param>
public sealed record VivariumDiagnosticEvent(
    VivariumDiagnosticSeverity Severity,
    VivariumDiagnosticCategory Category,
    string Message,
    string? SessionId = null,
    Exception? Exception = null);
