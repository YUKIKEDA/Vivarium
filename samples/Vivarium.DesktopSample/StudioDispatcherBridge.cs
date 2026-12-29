using Vivarium.Abstractions;
using Vivarium.Runtime;
using Vivarium.Runtime.SharedMemory;

namespace Vivarium.DesktopSample;

/// <summary>
/// Adapts Vivarium RPC commands and queries to <see cref="StudioDocument"/> on the WPF UI thread.
/// </summary>
public sealed class StudioDispatcherBridge : IVivariumDispatcherBridge
{
    private readonly StudioDocument _document;
    private StudioTransactionScope? _activeTx;

    public StudioDispatcherBridge(StudioDocument document)
    {
        ArgumentNullException.ThrowIfNull(document);
        _document = document;
    }

    public VivariumHost? Host { get; set; }

    public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct)
        where TCommand : notnull
    {
        ct.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        switch (command)
        {
            case MoveCanvasItemCommand move:
                RunMutating($"Move #{move.Id}", () => _document.MoveItemCore(move.Id, move.Dx, move.Dy));
                return ValueTask.CompletedTask;

            case ClearCanvasCommand:
                RunMutating("Clear Canvas", _document.ClearCore);
                return ValueTask.CompletedTask;

            case CommitHeatmapCommand commit:
                CommitHeatmap(commit.LeaseId);
                return ValueTask.CompletedTask;

            default:
                throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        }
    }

    public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct)
        where TCommand : notnull
    {
        ct.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        switch (command)
        {
            case AddCanvasItemCommand add:
                if (string.IsNullOrWhiteSpace(add.Name))
                {
                    throw new VivariumValidationException("Canvas item name must not be empty.");
                }

                CanvasItemDto created = RunMutating($"Add '{add.Name.Trim()}'", () => _document.AddItemCore(add));
                return ValueTask.FromResult((TResult)(object)created);

            case UndoCanvasCommand:
                bool undone = _document.Undo();
                return ValueTask.FromResult((TResult)(object)undone);

            case RedoCanvasCommand:
                bool redone = _document.Redo();
                return ValueTask.FromResult((TResult)(object)redone);

            case AllocateHeatmapCommand alloc:
                TensorRef refObj = AllocateHeatmap(alloc.Width, alloc.Height);
                return ValueTask.FromResult((TResult)(object)refObj);

            default:
                throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        }
    }

    public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct)
        where TQuery : notnull
    {
        ct.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (query is ListCanvasItemsQuery listQuery)
        {
            CanvasItemDto[] items = _document.ListItems(listQuery.FilterKind);
            return ValueTask.FromResult((TResult)(object)items);
        }

        throw new VivariumMethodNotFoundException(typeof(TQuery).Name);
    }

    public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (_activeTx is not null)
        {
            throw new VivariumRpcException(VivariumErrorCodes.TransactionAborted, "Nested transactions are not supported.");
        }

        var scope = new StudioTransactionScope(this, label, _document.CaptureSnapshot());
        _activeTx = scope;
        return ValueTask.FromResult<IVivariumTransactionScope>(scope);
    }

    private TensorRef AllocateHeatmap(int width, int height)
    {
        if (width is < 4 or > 2048 || height is < 4 or > 2048)
        {
            throw new VivariumValidationException("Heatmap dimensions must be between 4 and 2048.");
        }

        VivariumHost host = Host ?? throw new VivariumSharedMemoryException("VivariumHost is not attached.");
        VivariumMemoryLease lease = host.SharedMemory.Allocate(
            dtype: "f32",
            shape: [height, width],
            clientReadOnly: false);
        return lease.Descriptor;
    }

    private void CommitHeatmap(string leaseId)
    {
        VivariumHost host = Host ?? throw new VivariumSharedMemoryException("VivariumHost is not attached.");
        if (!host.SharedMemory.TryGetLease(leaseId, out VivariumMemoryLease? lease) || lease is null)
        {
            throw new VivariumSharedMemoryException($"Shared-memory lease '{leaseId}' not found.");
        }

        if (lease.Descriptor.Shape.Length != 2)
        {
            throw new VivariumSharedMemoryException("Expected a 2D [height, width] heatmap tensor.");
        }

        int height = lease.Descriptor.Shape[0];
        int width = lease.Descriptor.Shape[1];
        using VivariumMemoryLease.LeasePin pin = lease.Pin();
        _document.ApplyHeatmap(width, height, pin.AsSpan<float>());
    }

    private void RunMutating(string label, Action action)
    {
        if (_activeTx is not null)
        {
            action();
            return;
        }

        StudioDocument.Snapshot before = _document.CaptureSnapshot();
        action();
        _document.PushUndoEntry(label, before);
        _document.NotifyVisualChanged();
    }

    private T RunMutating<T>(string label, Func<T> func)
    {
        if (_activeTx is not null)
        {
            return func();
        }

        StudioDocument.Snapshot before = _document.CaptureSnapshot();
        T result = func();
        _document.PushUndoEntry(label, before);
        _document.NotifyVisualChanged();
        return result;
    }

    private sealed class StudioTransactionScope : IVivariumTransactionScope
    {
        private readonly StudioDispatcherBridge _owner;
        private readonly string _label;
        private readonly StudioDocument.Snapshot _before;
        private bool _committed;
        private bool _disposed;

        public StudioTransactionScope(
            StudioDispatcherBridge owner,
            string label,
            StudioDocument.Snapshot before)
        {
            _owner = owner;
            _label = string.IsNullOrWhiteSpace(label) ? "Python Transaction" : label;
            _before = before;
        }

        public ValueTask CommitAsync(CancellationToken ct)
        {
            ct.ThrowIfCancellationRequested();
            _owner._document.EnsureUiThread();
            _committed = true;
            _owner._document.PushUndoEntry(_label, _before);
            _owner._document.NotifyVisualChanged();
            return ValueTask.CompletedTask;
        }

        public ValueTask DisposeAsync()
        {
            if (_disposed)
            {
                return ValueTask.CompletedTask;
            }

            _disposed = true;
            _owner._activeTx = null;
            if (!_committed)
            {
                _owner._document.RestoreSnapshot(_before);
            }

            return ValueTask.CompletedTask;
        }
    }
}
