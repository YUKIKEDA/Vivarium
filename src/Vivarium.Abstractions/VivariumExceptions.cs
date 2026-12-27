namespace Vivarium.Abstractions;

/// <summary>
/// Standard JSON-RPC 2.0 and Vivarium domain error codes transmitted on the wire.
/// </summary>
public static class VivariumErrorCodes
{
    /// <summary>Missing or invalid handshake authentication token.</summary>
    public const int Unauthorized = -32001;

    /// <summary>Domain or CQRS command/query validation failure.</summary>
    public const int ValidationError = -32002;

    /// <summary>Request cancelled via cancellation token or timeout.</summary>
    public const int OperationCancelled = -32003;

    /// <summary>Batch or interactive transaction failed and rolled back.</summary>
    public const int TransactionAborted = -32004;

    /// <summary>Shared-memory lease lookup or allocation error.</summary>
    public const int SharedMemoryError = -32005;

    /// <summary>JSON-RPC invalid request object.</summary>
    public const int InvalidRequest = -32600;

    /// <summary>Unknown or unexposed RPC method name.</summary>
    public const int MethodNotFound = -32601;

    /// <summary>Malformed or incompatible method parameters.</summary>
    public const int InvalidParams = -32602;

    /// <summary>Unhandled host exception.</summary>
    public const int InternalError = -32603;
}

/// <summary>
/// Base exception carrying a structured Vivarium JSON-RPC error code.
/// </summary>
public class VivariumRpcException : Exception
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumRpcException"/> class.
    /// </summary>
    /// <param name="errorCode">Wire error code.</param>
    /// <param name="message">Human-readable error description.</param>
    /// <param name="innerException">Optional inner cause.</param>
    public VivariumRpcException(int errorCode, string message, Exception? innerException = null)
        : base(message, innerException)
    {
        ErrorCode = errorCode;
    }

    /// <summary>Gets the JSON-RPC error code.</summary>
    public int ErrorCode { get; }
}

/// <summary>
/// Exception thrown by CQRS handlers when a command or query violates domain validation rules.
/// Maps to <see cref="VivariumErrorCodes.ValidationError"/> (<c>-32002</c>).
/// </summary>
public sealed class VivariumValidationException : VivariumRpcException
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumValidationException"/> class.
    /// </summary>
    /// <param name="message">Validation failure details.</param>
    public VivariumValidationException(string message)
        : base(VivariumErrorCodes.ValidationError, message)
    {
    }
}

/// <summary>
/// Exception thrown when an unknown RPC method is requested.
/// Maps to <see cref="VivariumErrorCodes.MethodNotFound"/> (<c>-32601</c>).
/// </summary>
public sealed class VivariumMethodNotFoundException : VivariumRpcException
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumMethodNotFoundException"/> class.
    /// </summary>
    /// <param name="method">The unknown method identifier.</param>
    public VivariumMethodNotFoundException(string method)
        : base(VivariumErrorCodes.MethodNotFound, $"Unknown Vivarium RPC method '{method}'.")
    {
        MethodName = method;
    }

    /// <summary>Gets the requested method identifier.</summary>
    public string MethodName { get; }
}

/// <summary>
/// Exception thrown when a shared-memory lease operation fails.
/// Maps to <see cref="VivariumErrorCodes.SharedMemoryError"/> (<c>-32005</c>).
/// </summary>
public sealed class VivariumSharedMemoryException : VivariumRpcException
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumSharedMemoryException"/> class.
    /// </summary>
    /// <param name="message">Error message.</param>
    public VivariumSharedMemoryException(string message)
        : base(VivariumErrorCodes.SharedMemoryError, message)
    {
    }
}
