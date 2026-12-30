using System.Diagnostics;
using System.Runtime.InteropServices;
using Studio.Generated;
using Vivarium;

// Host a sample Studio contract over Vivarium IPC and run demo.py against it.
var handler = new SampleHandler();
using var host = new VivariumHost(
    StudioContract.SchemaJson,
    (ctx, method, payload) => StudioContract.DispatchAsync(handler, ctx, method, payload),
    new VivariumHostOptions { WindowTitle = "Vivarium C# Sample" },
    handler);
host.Start();

// Pass the live pipe endpoint, auth token, and generated Python SDK path to the guest process.
string py = Environment.GetEnvironmentVariable("PYTHON") ?? "python";
string samplesRoot = Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "..", "..", "..", ".."));
var psi = new ProcessStartInfo(py)
{
    UseShellExecute = false,
};
psi.ArgumentList.Add(Path.Combine(samplesRoot, "plugins", "demo.py"));
psi.Environment[$"{StudioContract.EnvPrefix}_PIPE"] = host.Endpoint;
psi.Environment[$"{StudioContract.EnvPrefix}_TOKEN"] = host.AuthToken;
psi.Environment["PYTHONPATH"] = Path.Combine(samplesRoot, "generated", "python");

using var proc = Process.Start(psi) ?? throw new InvalidOperationException("Failed to start python");
proc.WaitForExit();
host.Stop();
Environment.ExitCode = proc.ExitCode;

/// <summary>
/// In-memory Studio contract handler and transactional state store for the C# sample host.
/// </summary>
sealed class SampleHandler : IStudioHandler, IVivariumTransactionHandler
{
    /// <summary>Synchronizes access to note state and transaction snapshots across host worker threads.</summary>
    private readonly object _gate = new();

    /// <summary>Monotonic identifier counter for newly added notes.</summary>
    private int _nextId;

    /// <summary>Current collection of stored notes.</summary>
    private List<Note> _notes = [];

    /// <summary>Rollback snapshot captured when a transaction starts, or <see langword="null"/> outside a transaction.</summary>
    private (int NextId, List<Note> Notes)? _snapshot;

    /// <summary>
    /// Validates and appends a note, then publishes a <c>NoteAdded</c> event to connected guests.
    /// </summary>
    /// <param name="ctx">Request context used to broadcast the event notification.</param>
    /// <param name="text">Non-empty note text supplied by the caller.</param>
    /// <returns>The newly created <see cref="Note"/> record.</returns>
    public Task<Note> NoteAddAsync(VivariumRequestContext ctx, string text)
    {
        if (string.IsNullOrWhiteSpace(text))
        {
            StudioError err = new StudioError.InvalidText("text must not be empty");
            throw new VivariumDomainException<StudioError>("invalid text", err, StudioContract.EncodeJson(err, (w, v) => v.WriteJson(w)));
        }
        Note note;
        lock (_gate)
        {
            _nextId++;
            note = new Note(_nextId, text);
            _notes.Add(note);
        }
        // Publish outside the lock so IPC broadcast never blocks concurrent state operations.
        ctx.Host.PublishEventJson(StudioContract.Events.NoteAdded, StudioContract.EncodeJson(note, (w, v) => v.WriteJson(w)));
        return Task.FromResult(note);
    }

    /// <summary>
    /// Returns a snapshot copy of all stored notes.
    /// </summary>
    /// <param name="ctx">Request context for the call.</param>
    /// <returns>A copied list of current <see cref="Note"/> records.</returns>
    public Task<List<Note>> NoteListAsync(VivariumRequestContext ctx)
    {
        lock (_gate) return Task.FromResult<List<Note>>([.. _notes]);
    }

    /// <summary>
    /// Allocates a 1D <c>f32</c> shared-memory tensor owned by the calling session and fills it.
    /// </summary>
    /// <param name="ctx">Request context owning the allocated tensor lease.</param>
    /// <param name="count">Number of <see langword="float"/> elements to allocate.</param>
    /// <param name="fill">Initial value written to every element.</param>
    /// <returns>Wire descriptor referencing the allocated tensor.</returns>
    public Task<TensorRef> TensorAllocF32Async(VivariumRequestContext ctx, long count, float fill)
    {
        // Disposing the handle releases only the host pin; the guest session retains the lease.
        using var tensor = ctx.AllocTensor<float>("f32", [count]);
        tensor.AsSpan().Fill(fill);
        return Task.FromResult(tensor.Descriptor!);
    }

    /// <summary>
    /// Pins a shared-memory <c>f32</c> tensor lease, validates offset/length bounds, and sums its elements.
    /// </summary>
    /// <param name="ctx">Request context used to pin the lease.</param>
    /// <param name="tensor">Wire descriptor identifying the tensor lease to sum.</param>
    /// <returns>Double-precision sum of all tensor elements.</returns>
    public Task<double> TensorSumF32Async(VivariumRequestContext ctx, TensorRef tensor)
    {
        using var pin = ctx.PinLease(tensor.Blob.LeaseId);
        // Validate offset_bytes and byte_length overflow-safely against the pinned lease.
        long offset = tensor.Blob.OffsetBytes;
        long byteLen = tensor.Blob.ByteLength;
        if (offset < 0 || byteLen < 0 || offset > pin.Length - byteLen || (byteLen & 3) != 0)
        {
            throw new VivariumRpcException(
                VivariumErrorCodes.SharedMemoryError,
                "tensor ref offset_bytes/byte_length exceeds pinned lease bounds");
        }
        ReadOnlySpan<byte> slice = pin.AsSpan().Slice(checked((int)offset), checked((int)byteLen));
        double sum = 0.0;
        // Read element-by-element via ReadSingleLittleEndian so unaligned offsets stay safe.
        for (int i = 0; i < slice.Length; i += sizeof(float))
        {
            sum += System.Buffers.Binary.BinaryPrimitives.ReadSingleLittleEndian(slice.Slice(i, sizeof(float)));
        }
        return Task.FromResult(sum);
    }

    /// <summary>
    /// Captures a rollback snapshot of notes and the ID counter at transaction start.
    /// </summary>
    /// <param name="txId">Unique transaction identifier assigned by the host runtime.</param>
    /// <param name="label">Human-readable transaction label.</param>
    /// <param name="ct">Cancellation token for transaction setup.</param>
    /// <returns>A completed task.</returns>
    public Task BeginAsync(ulong txId, string label, CancellationToken ct)
    {
        lock (_gate) _snapshot = (_nextId, [.. _notes]);
        return Task.CompletedTask;
    }

    /// <summary>
    /// Discards the saved rollback snapshot after the transaction commits.
    /// </summary>
    /// <param name="txId">Identifier of the committed transaction.</param>
    /// <param name="ct">Cancellation token for commit completion.</param>
    /// <returns>A completed task.</returns>
    public Task CommitAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate) _snapshot = null;
        return Task.CompletedTask;
    }

    /// <summary>
    /// Restores note state and the ID counter from the saved rollback snapshot.
    /// </summary>
    /// <param name="txId">Identifier of the aborted transaction.</param>
    /// <param name="ct">Cancellation token for rollback completion.</param>
    /// <returns>A completed task.</returns>
    public Task RollbackAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate)
        {
            if (_snapshot is { } s) { _nextId = s.NextId; _notes = s.Notes; _snapshot = null; }
        }
        return Task.CompletedTask;
    }
}
