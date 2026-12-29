using System.Text.Json;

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
/// Base exception carrying a structured Vivarium JSON-RPC error code and optional JSON <c>error.data</c>.
/// </summary>
public class VivariumRpcException : Exception
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumRpcException"/> class.
    /// </summary>
    /// <param name="errorCode">Wire error code.</param>
    /// <param name="message">Human-readable error description.</param>
    /// <param name="innerException">Optional inner cause.</param>
    /// <param name="errorData">Optional structured JSON payload transmitted in <c>error.data</c>.</param>
    public VivariumRpcException(
        int errorCode,
        string message,
        Exception? innerException = null,
        JsonElement? errorData = null)
        : base(message, innerException)
    {
        ErrorCode = errorCode;
        ErrorData = CloneIfDefined(errorData);
    }

    /// <summary>Gets the JSON-RPC error code.</summary>
    public int ErrorCode { get; }

    /// <summary>Gets the optional structured JSON payload serialized as <c>error.data</c>.</summary>
    public JsonElement? ErrorData { get; }

    private static JsonElement? CloneIfDefined(JsonElement? data)
    {
        if (!data.HasValue || data.Value.ValueKind == JsonValueKind.Undefined)
        {
            return null;
        }

        return data.Value.Clone();
    }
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
    /// <param name="errorData">Optional structured JSON validation details.</param>
    public VivariumValidationException(string message, JsonElement? errorData = null)
        : base(VivariumErrorCodes.ValidationError, message, errorData: errorData)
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
    /// <param name="errorData">Optional structured JSON error details.</param>
    public VivariumSharedMemoryException(string message, JsonElement? errorData = null)
        : base(VivariumErrorCodes.SharedMemoryError, message, errorData: errorData)
    {
    }
}
