using System.Text.Json;
using Vivarium.Abstractions;

namespace Vivarium.Runtime;

/// <summary>
/// Static, reflection-free router contract implemented by Vivarium's Roslyn Source Generator.
/// </summary>
public interface IVivariumRouter
{
    /// <summary>Gets the generated Python SDK package import name.</summary>
    string PackageName { get; }

    /// <summary>Gets the environment variable prefix used for pipe/token handoff.</summary>
    string EnvPrefix { get; }

    /// <summary>Gets the session folder name used for external IDE/Jupyter discovery.</summary>
    string AppFolderName { get; }

    /// <summary>Gets the language-neutral intermediate schema JSON (<c>vivarium.schema.json</c>).</summary>
    string SchemaJson { get; }

    /// <summary>
    /// Returns <see langword="true"/> if <paramref name="method"/> is a read-only CQRS query safe for
    /// concurrent execution under the host's shared reader gate.
    /// </summary>
    /// <param name="method">The dot-qualified RPC method name.</param>
    /// <returns><see langword="true"/> for queries; <see langword="false"/> for commands or unknown methods.</returns>
    bool IsQuery(string method) => false;

    /// <summary>
    /// Dispatches an incoming JSON-RPC method invocation to the host <see cref="IVivariumDispatcherBridge"/>.
    /// </summary>
    /// <param name="method">The dot-qualified RPC method name.</param>
    /// <param name="parameters">Optional JSON object containing camelCase parameters.</param>
    /// <param name="bridge">The application's CQRS dispatcher bridge.</param>
    /// <param name="ct">Request cancellation token.</param>
    /// <returns>UTF-8 serialized JSON result bytes, or <see langword="null"/> for void commands.</returns>
    ValueTask<byte[]?> DispatchAsync(
        string method,
        JsonElement? parameters,
        IVivariumDispatcherBridge bridge,
        CancellationToken ct);

    /// <summary>
    /// Serializes a host event payload using AOT-safe generated metadata.
    /// </summary>
    /// <typeparam name="TEvent">The event payload DTO type.</typeparam>
    /// <param name="topic">The event topic name.</param>
    /// <param name="payload">The event payload instance.</param>
    /// <returns>UTF-8 JSON bytes representing the payload.</returns>
    byte[] SerializeEvent<TEvent>(string topic, TEvent payload)
        where TEvent : notnull;
}
