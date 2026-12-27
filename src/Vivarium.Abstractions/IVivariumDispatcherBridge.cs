namespace Vivarium.Abstractions;

/// <summary>
/// Non-intrusive adapter interface connecting Vivarium RPC dispatch to an application's existing CQRS command/query dispatcher.
/// </summary>
public interface IVivariumDispatcherBridge
{
    /// <summary>
    /// Executes a command that produces no return value.
    /// </summary>
    /// <typeparam name="TCommand">The command DTO type.</typeparam>
    /// <param name="command">The deserialized command payload.</param>
    /// <param name="ct">Cancellation token bound to the RPC request or host shutdown.</param>
    ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct)
        where TCommand : notnull;

    /// <summary>
    /// Executes a command that produces a typed return value.
    /// </summary>
    /// <typeparam name="TCommand">The command DTO type.</typeparam>
    /// <typeparam name="TResult">The result DTO type.</typeparam>
    /// <param name="command">The deserialized command payload.</param>
    /// <param name="ct">Cancellation token bound to the RPC request or host shutdown.</param>
    /// <returns>The command execution result.</returns>
    ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct)
        where TCommand : notnull;

    /// <summary>
    /// Executes a read-only query and returns its typed response.
    /// </summary>
    /// <typeparam name="TQuery">The query DTO type.</typeparam>
    /// <typeparam name="TResult">The query response type.</typeparam>
    /// <param name="query">The deserialized query payload.</param>
    /// <param name="ct">Cancellation token bound to the RPC request or host shutdown.</param>
    /// <returns>The query result.</returns>
    ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct)
        where TQuery : notnull;

    /// <summary>
    /// Opens a logical transaction scope grouping multiple commands into a single Undo/Redo step and UI refresh batch.
    /// </summary>
    /// <param name="label">Human-readable transaction label supplied by the Python script.</param>
    /// <param name="ct">Cancellation token.</param>
    /// <returns>An active transaction scope that rolls back on disposal unless <see cref="IVivariumTransactionScope.CommitAsync"/> is called.</returns>
    ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct);
}

/// <summary>
/// Represents an active host-side command transaction (e.g., an Undo/Redo group and UI redraw suspension scope).
/// </summary>
public interface IVivariumTransactionScope : IAsyncDisposable
{
    /// <summary>
    /// Commits all commands executed within this transaction scope.
    /// If not called prior to <see cref="IAsyncDisposable.DisposeAsync"/>, the host should roll back pending changes.
    /// </summary>
    /// <param name="ct">Cancellation token.</param>
    ValueTask CommitAsync(CancellationToken ct);
}

/// <summary>
/// A default no-op transaction scope for hosts that do not maintain transactional Undo/Redo state.
/// </summary>
public sealed class NoOpVivariumTransactionScope : IVivariumTransactionScope
{
    /// <summary>Gets the shared singleton instance.</summary>
    public static NoOpVivariumTransactionScope Instance { get; } = new();

    private NoOpVivariumTransactionScope()
    {
    }

    /// <inheritdoc />
    public ValueTask CommitAsync(CancellationToken ct) => ValueTask.CompletedTask;

    /// <inheritdoc />
    public ValueTask DisposeAsync() => ValueTask.CompletedTask;
}
