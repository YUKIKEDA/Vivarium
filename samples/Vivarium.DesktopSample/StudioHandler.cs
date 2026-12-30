using System.Runtime.InteropServices;

namespace Vivarium.DesktopSample;

/// <summary>
/// Defines the <c>vivarium_studio</c> RPC contract via <see cref="VivariumContractAttribute"/> and
/// implements transaction callbacks against <see cref="StudioDocument"/> on the WPF UI thread.
/// </summary>
[VivariumContract("vivarium_studio", EnvPrefix = "VIVARIUM_STUDIO", AppFolder = "VivariumStudio")]
[VivariumEvent("canvas.selection_changed", typeof(SelectionChangedPayload), Summary = "Fired whenever the selected canvas item changes in the WPF UI.")]
public sealed partial class StudioHandler : IVivariumTransactionHandler
{
    /// <summary>Active transaction snapshot captured on <see cref="BeginAsync"/>.</summary>
    private sealed record ActiveTransaction(ulong TxId, string Label, StudioDocument.Snapshot Before);

    /// <summary>UI-thread-affined document mutated by incoming RPC commands.</summary>
    private readonly StudioDocument _document;
    /// <summary>Currently open batch or interactive transaction, or null when idle.</summary>
    private ActiveTransaction? _activeTx;

    /// <summary>Creates a handler targeting the supplied studio document.</summary>
    /// <param name="document">Document instance owned by the WPF UI thread.</param>
    public StudioHandler(StudioDocument document)
    {
        ArgumentNullException.ThrowIfNull(document);
        _document = document;
    }

    /// <summary>Attached host runtime used to allocate and pin shared-memory tensors.</summary>
    public VivariumHost? Host { get; set; }

    /// <summary>Adds a new visual item to the canvas.</summary>
    /// <param name="ctx">Per-request RPC context.</param>
    /// <param name="name">Display label for the new item.</param>
    /// <param name="kind">Shape primitive type.</param>
    /// <param name="x">Horizontal coordinate in DIP.</param>
    /// <param name="y">Vertical coordinate in DIP.</param>
    /// <param name="size">Diameter or edge length in DIP.</param>
    /// <param name="colorHex">Fill color encoded as hex RGB.</param>
    /// <returns>Created canvas item snapshot.</returns>
    [VivariumCommand("canvas.add_item", Throws = typeof(StudioError))]
    public CanvasItemDto CanvasAddItem(
        VivariumRequestContext ctx,
        string name,
        ShapeKind kind = ShapeKind.Circle,
        double x = 100.0,
        double y = 100.0,
        double size = 36.0,
        string colorHex = "#38BDF8")
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (string.IsNullOrWhiteSpace(name))
        {
            throw CreateDomainError(new StudioError.ValidationFailed("Canvas item name must not be empty."));
        }

        return RunMutating(
            $"Add '{name.Trim()}'",
            () => _document.AddItemCore(name, kind, x, y, size, colorHex));
    }

    /// <summary>Moves an existing canvas item by a relative offset.</summary>
    /// <param name="ctx">Per-request RPC context.</param>
    /// <param name="id">Target item identifier.</param>
    /// <param name="dx">Horizontal displacement in DIP.</param>
    /// <param name="dy">Vertical displacement in DIP.</param>
    [VivariumCommand("canvas.move_item", Throws = typeof(StudioError))]
    public void CanvasMoveItem(VivariumRequestContext ctx, int id, double dx, double dy)
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        bool moved = RunMutating($"Move #{id}", () => _document.MoveItemCore(id, dx, dy));
        if (!moved)
        {
            throw CreateDomainError(new StudioError.ItemNotFound(id));
        }
    }

    /// <summary>Removes all canvas items and clears the heatmap overlay.</summary>
    /// <param name="ctx">Per-request RPC context.</param>
    [VivariumCommand("canvas.clear")]
    public void CanvasClear(VivariumRequestContext ctx)
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();
        RunMutating("Clear Canvas", _document.ClearCore);
    }

    /// <summary>Returns canvas items, optionally filtered by primitive kind.</summary>
    /// <param name="ctx">Per-request RPC context.</param>
    /// <param name="filterKind">Optional shape filter.</param>
    /// <returns>Snapshot list of matching canvas items.</returns>
    [VivariumQuery("canvas.list_items")]
    public List<CanvasItemDto> CanvasListItems(VivariumRequestContext ctx, ShapeKind? filterKind = null)
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();
        return _document.ListItems(filterKind);
    }

    /// <summary>Undoes the most recent canvas transaction.</summary>
    /// <param name="ctx">Per-request RPC context.</param>
    /// <returns><see langword="true"/> when a step was undone; otherwise <see langword="false"/>.</returns>
    [VivariumCommand("canvas.undo")]
    public bool CanvasUndo(VivariumRequestContext ctx)
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();
        return _document.Undo();
    }

    /// <summary>Redoes the most recently undone canvas transaction.</summary>
    /// <param name="ctx">Per-request RPC context.</param>
    /// <returns><see langword="true"/> when a step was redone; otherwise <see langword="false"/>.</returns>
    [VivariumCommand("canvas.redo")]
    public bool CanvasRedo(VivariumRequestContext ctx)
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();
        return _document.Redo();
    }

    /// <summary>Allocates a writable shared-memory float32 heatmap tensor.</summary>
    /// <param name="ctx">Per-request RPC context owning the allocated lease.</param>
    /// <param name="width">Heatmap width in pixels.</param>
    /// <param name="height">Heatmap height in pixels.</param>
    /// <returns>Zero-copy <see cref="TensorRef"/> describing the allocated <c>[height, width]</c> buffer.</returns>
    [VivariumCommand("heatmap.allocate", Throws = typeof(StudioError))]
    public TensorRef HeatmapAllocate(VivariumRequestContext ctx, int width = 128, int height = 128)
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (width is < 4 or > 2048 || height is < 4 or > 2048)
        {
            throw CreateDomainError(new StudioError.ValidationFailed("Heatmap dimensions must be between 4 and 2048."));
        }

        // Allocate via RequestContext so the calling guest session owns and auto-releases the lease.
        using SharedTensor<float> tensor = ctx.AllocTensor<float>("f32", [height, width], clientReadOnly: false);
        return tensor.Descriptor
            ?? throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "Missing TensorRef descriptor.");
    }

    /// <summary>Commits a populated 2D float32 heatmap tensor to the canvas bitmap layer.</summary>
    /// <param name="ctx">Per-request RPC context.</param>
    /// <param name="tensor">Descriptor pointing to the shared-memory tensor written by Python.</param>
    [VivariumCommand("heatmap.commit", Throws = typeof(StudioError))]
    public void HeatmapCommit(VivariumRequestContext ctx, TensorRef tensor)
    {
        ctx.CancellationToken.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (tensor.Shape.Length != 2)
        {
            throw CreateDomainError(new StudioError.ValidationFailed("Expected a 2D [height, width] heatmap tensor."));
        }

        long heightLong = tensor.Shape[0];
        long widthLong = tensor.Shape[1];
        if (heightLong is < 4 or > 2048 || widthLong is < 4 or > 2048)
        {
            throw CreateDomainError(new StudioError.ValidationFailed("Heatmap dimensions must be between 4 and 2048."));
        }

        int height = checked((int)heightLong);
        int width = checked((int)widthLong);
        long expectedBytes = (long)width * height * sizeof(float);

        using SharedBlob pin = ctx.PinLease(tensor.Blob.LeaseId);
        // Validate offset_bytes and byte_length overflow-safely against the host-authoritative pinned length.
        long offset = tensor.Blob.OffsetBytes;
        long byteLen = tensor.Blob.ByteLength;
        if (offset < 0 || byteLen != expectedBytes || offset > pin.Length - byteLen)
        {
            throw new VivariumRpcException(
                VivariumErrorCodes.SharedMemoryError,
                "Heatmap TensorRef offset_bytes/byte_length exceeds pinned lease bounds.");
        }

        ReadOnlySpan<byte> slice = pin.AsSpan().Slice(checked((int)offset), checked((int)byteLen));
        if ((offset & 3) == 0)
        {
            ReadOnlySpan<float> values = MemoryMarshal.Cast<byte, float>(slice);
            _document.ApplyHeatmap(width, height, values);
        }
        else
        {
            // Copy unaligned sub-slice into a properly aligned float buffer before rendering.
            float[] aligned = new float[width * height];
            slice.CopyTo(MemoryMarshal.AsBytes(aligned.AsSpan()));
            _document.ApplyHeatmap(width, height, aligned);
        }
    }

    /// <summary>Opens a transaction scope by capturing a snapshot before any mutations occur.</summary>
    /// <param name="txId">Native transaction identifier.</param>
    /// <param name="label">Human-readable label for the Undo history entry.</param>
    /// <param name="ct">Host shutdown cancellation token.</param>
    /// <returns>Completed task once the snapshot is recorded.</returns>
    public Task BeginAsync(ulong txId, string label, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (_activeTx is not null)
        {
            throw new VivariumRpcException(VivariumErrorCodes.TransactionAborted, "Nested transactions are not supported.");
        }

        string normalizedLabel = string.IsNullOrWhiteSpace(label) ? "Python Transaction" : label;
        _activeTx = new ActiveTransaction(txId, normalizedLabel, _document.CaptureSnapshot());
        return Task.CompletedTask;
    }

    /// <summary>Commits the active transaction as a single Undo history entry and redraws the canvas.</summary>
    /// <param name="txId">Native transaction identifier.</param>
    /// <param name="ct">Host shutdown cancellation token.</param>
    /// <returns>Completed task once committed.</returns>
    public Task CommitAsync(ulong txId, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (_activeTx is { } tx && tx.TxId == txId)
        {
            _activeTx = null;
            _document.PushUndoEntry(tx.Label, tx.Before);
            _document.NotifyVisualChanged();
        }

        return Task.CompletedTask;
    }

    /// <summary>Rolls back the active transaction by restoring its pre-transaction snapshot.</summary>
    /// <param name="txId">Native transaction identifier.</param>
    /// <param name="ct">Host shutdown cancellation token.</param>
    /// <returns>Completed task once rolled back.</returns>
    public Task RollbackAsync(ulong txId, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        _document.EnsureUiThread();

        if (_activeTx is { } tx && tx.TxId == txId)
        {
            _activeTx = null;
            _document.RestoreSnapshot(tx.Before);
        }

        return Task.CompletedTask;
    }

    /// <summary>Executes a void mutation, folding it into the open transaction or recording its own Undo step.</summary>
    /// <param name="label">Undo label used when no transaction is active.</param>
    /// <param name="action">Mutation callback to invoke on the UI thread.</param>
    private void RunMutating(string label, Action action)
    {
        if (_activeTx is not null)
        {
            // Defer Undo registration and visual refresh until CommitAsync so multi-step edits stay atomic.
            action();
            return;
        }

        StudioDocument.Snapshot before = _document.CaptureSnapshot();
        action();
        _document.PushUndoEntry(label, before);
        _document.NotifyVisualChanged();
    }

    /// <summary>Executes a value-returning mutation with automatic single-step Undo recording.</summary>
    /// <typeparam name="T">Result type returned by <paramref name="func"/>.</typeparam>
    /// <param name="label">Undo label used when no transaction is active.</param>
    /// <param name="func">Mutation callback to invoke on the UI thread.</param>
    /// <returns>Value produced by <paramref name="func"/>.</returns>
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

    /// <summary>Wraps a typed <see cref="StudioError"/> into a wire-encoded <see cref="VivariumDomainException{TError}"/>.</summary>
    /// <param name="error">Typed domain error variant.</param>
    /// <returns>Exception carrying UTF-8 JSON <c>error.data</c> matching the schema.</returns>
    private static VivariumDomainException<StudioError> CreateDomainError(StudioError error)
    {
        string message = error switch
        {
            StudioError.ValidationFailed v => v.Reason,
            StudioError.ItemNotFound nf => $"Canvas item {nf.Id} not found.",
            _ => "Studio domain error.",
        };
        return Fault(error, message);
    }
}
