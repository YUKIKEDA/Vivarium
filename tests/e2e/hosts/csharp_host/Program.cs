using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using E2eApp.Generated;
using Vivarium;

/// <summary>
/// Thread-safe, transactional in-memory scene state store for the C# E2E host.
/// </summary>
sealed class SceneState : IVivariumTransactionHandler
{
    /// <summary>Synchronizes reads, writes, and rollback snapshots across concurrent RPC threads.</summary>
    private readonly object _gate = new();

    /// <summary>Monotonic identifier counter for created entities.</summary>
    private int _nextId;

    /// <summary>Live list of scene entities.</summary>
    private List<SceneEntity> _entities = [];

    /// <summary>Snapshot captured on transaction begin for rollback support.</summary>
    private (int NextId, List<SceneEntity> Entities)? _snapshot;

    /// <summary>
    /// Validates and creates a new entity along with its pre-encoded broadcast event JSON.
    /// </summary>
    /// <param name="name">Non-empty entity name.</param>
    /// <param name="x">Initial X coordinate.</param>
    /// <param name="y">Initial Y coordinate.</param>
    /// <param name="kind">Entity kind enum value.</param>
    /// <param name="from">Caller identifier persisted under <c>meta.from</c>.</param>
    /// <returns>The created entity and UTF-8 JSON bytes for <c>SceneEntityCreated</c>.</returns>
    public (SceneEntity Entity, byte[] EventJson) Create(string name, double x, double y, EntityKind kind, string from)
    {
        if (string.IsNullOrWhiteSpace(name))
        {
            SceneError err = new SceneError.InvalidName("name must not be empty");
            throw new VivariumDomainException<SceneError>("domain error", err, E2eAppContract.EncodeJson(err, (w, v) => v.WriteJson(w)));
        }
        lock (_gate)
        {
            _nextId++;
            // Encode `from` via Utf8JsonWriter to stay NativeAOT-safe without reflection serialization.
            var meta = new Dictionary<string, JsonElement>
            {
                ["from"] = JsonDocument.Parse(Program.JsonEncoded(from)).RootElement.Clone(),
            };
            var entity = new SceneEntity(_nextId, name, kind, new Vec2(x, y, 0.0), ["created"], meta);
            _entities.Add(entity);
            var ev = new EntityCreated(entity);
            return (entity, E2eAppContract.EncodeJson(ev, (w, v) => v.WriteJson(w)));
        }
    }

    /// <summary>
    /// Translates an existing entity by <paramref name="dx"/> and <paramref name="dy"/>.
    /// </summary>
    /// <param name="id">Target entity identifier.</param>
    /// <param name="dx">Delta added to <c>Pos.X</c>.</param>
    /// <param name="dy">Delta added to <c>Pos.Y</c>.</param>
    /// <returns>The updated entity record.</returns>
    public SceneEntity Move(int id, double dx, double dy)
    {
        lock (_gate)
        {
            int idx = _entities.FindIndex(e => e.Id == id);
            if (idx < 0)
            {
                SceneError err = new SceneError.NotFound(id);
                throw new VivariumDomainException<SceneError>("domain error", err, E2eAppContract.EncodeJson(err, (w, v) => v.WriteJson(w)));
            }
            var old = _entities[idx];
            var moved = old with { Pos = old.Pos with { X = old.Pos.X + dx, Y = old.Pos.Y + dy } };
            _entities[idx] = moved;
            return moved;
        }
    }

    /// <summary>
    /// Returns a shallow copy of the current entity list.
    /// </summary>
    /// <returns>Copied list of live <see cref="SceneEntity"/> records.</returns>
    public List<SceneEntity> List()
    {
        lock (_gate)
        {
            return [.. _entities];
        }
    }

    /// <summary>
    /// Captures a rollback snapshot of entity state and the ID counter.
    /// </summary>
    /// <param name="txId">Unique transaction identifier assigned by the host runtime.</param>
    /// <param name="label">Human-readable transaction label.</param>
    /// <param name="ct">Cancellation token for transaction setup.</param>
    /// <returns>A completed task.</returns>
    public Task BeginAsync(ulong txId, string label, CancellationToken ct)
    {
        lock (_gate)
        {
            _snapshot = (_nextId, [.. _entities]);
        }
        return Task.CompletedTask;
    }

    /// <summary>
    /// Discards the saved rollback snapshot once the transaction commits.
    /// </summary>
    /// <param name="txId">Identifier of the committed transaction.</param>
    /// <param name="ct">Cancellation token for commit completion.</param>
    /// <returns>A completed task.</returns>
    public Task CommitAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate)
        {
            _snapshot = null;
        }
        return Task.CompletedTask;
    }

    /// <summary>
    /// Restores entity state and the ID counter from the saved rollback snapshot.
    /// </summary>
    /// <param name="txId">Identifier of the aborted transaction.</param>
    /// <param name="ct">Cancellation token for rollback completion.</param>
    /// <returns>A completed task.</returns>
    public Task RollbackAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate)
        {
            if (_snapshot is { } snap)
            {
                _nextId = snap.NextId;
                _entities = snap.Entities;
                _snapshot = null;
            }
        }
        return Task.CompletedTask;
    }
}

/// <summary>
/// Generated <see cref="IE2eAppHandler"/> implementation exercised by the cross-language E2E suite.
/// </summary>
/// <param name="state">Shared transactional scene state backing RPC requests.</param>
sealed class E2eHandler(SceneState state) : IE2eAppHandler
{
    /// <summary>
    /// Creates a scene entity and broadcasts <c>SceneEntityCreated</c> to connected guests.
    /// </summary>
    /// <param name="ctx">Request context used to publish the event notification.</param>
    /// <param name="name">Non-empty entity name.</param>
    /// <param name="x">Initial X coordinate.</param>
    /// <param name="y">Initial Y coordinate.</param>
    /// <param name="kind">Entity kind enum value.</param>
    /// <param name="from">Caller identifier recorded in <c>meta.from</c>.</param>
    /// <returns>The created <see cref="SceneEntity"/>.</returns>
    public Task<SceneEntity> SceneCreateEntityAsync(VivariumRequestContext ctx, string name, double x, double y, EntityKind kind, string from)
    {
        var (ent, evJson) = state.Create(name, x, y, kind, from);
        ctx.Host.PublishEventJson(E2eAppContract.Events.SceneEntityCreated, evJson);
        return Task.FromResult(ent);
    }

    /// <summary>
    /// Translates an existing scene entity by <paramref name="dx"/> and <paramref name="dy"/>.
    /// </summary>
    /// <param name="ctx">Request context for the call.</param>
    /// <param name="id">Target entity identifier.</param>
    /// <param name="dx">Delta added to <c>Pos.X</c>.</param>
    /// <param name="dy">Delta added to <c>Pos.Y</c>.</param>
    /// <returns>The updated entity record.</returns>
    public Task<SceneEntity> SceneMoveEntityAsync(VivariumRequestContext ctx, int id, double dx, double dy) =>
        Task.FromResult(state.Move(id, dx, dy));

    /// <summary>
    /// Returns all scene entities currently stored in <see cref="SceneState"/>.
    /// </summary>
    /// <param name="ctx">Request context for the call.</param>
    /// <returns>List snapshot of current entities.</returns>
    public Task<List<SceneEntity>> SceneListEntitiesAsync(VivariumRequestContext ctx) =>
        Task.FromResult(state.List());

    /// <summary>
    /// Runs a multi-step cancellable delay loop while reporting incremental progress notifications.
    /// </summary>
    /// <param name="ctx">Request context providing cancellation and progress reporting.</param>
    /// <param name="steps">Number of steps to run (clamped to at least 1).</param>
    /// <param name="stepMs">Delay duration per step in milliseconds (clamped to at least 1).</param>
    /// <returns>Total number of completed steps.</returns>
    public async Task<int> SceneSlowTaskAsync(VivariumRequestContext ctx, int steps, int stepMs)
    {
        int total = Math.Max(steps, 1);
        for (int i = 0; i < total; i++)
        {
            // Check cancellation before sleeping and pass the token to Task.Delay so cancels abort promptly.
            ctx.CancellationToken.ThrowIfCancellationRequested();
            await Task.Delay(Math.Max(stepMs, 1), ctx.CancellationToken).ConfigureAwait(false);
            ctx.ReportProgress((double)(i + 1) / total, $"step {i + 1}");
        }
        return total;
    }

    /// <summary>
    /// Echoes raw bytes verbatim to verify binary wire round-tripping.
    /// </summary>
    /// <param name="ctx">Request context for the call.</param>
    /// <param name="data">Input byte payload.</param>
    /// <returns>The unmodified byte payload.</returns>
    public Task<byte[]> SceneEchoBytesAsync(VivariumRequestContext ctx, byte[] data) =>
        Task.FromResult(data);

    /// <summary>
    /// Echoes a <see cref="BinaryPacket"/> after appending a tag derived from <paramref name="shape"/>.
    /// </summary>
    /// <param name="ctx">Request context for the call.</param>
    /// <param name="packet">Packet carrying binary payloads and defaulted fields.</param>
    /// <param name="shape">Discriminated union describing the shape variant tag.</param>
    /// <returns>Copy of <paramref name="packet"/> with the variant tag appended to its label.</returns>
    public Task<BinaryPacket> SceneEchoPacketAsync(VivariumRequestContext ctx, BinaryPacket packet, ShapeSpec shape)
    {
        string tag = shape switch
        {
            ShapeSpec.Circle => "circle",
            ShapeSpec.Box b => $"box:{b.Note}",
            ShapeSpec.Empty => "empty",
            _ => "unknown",
        };
        return Task.FromResult(packet with { Label = $"{packet.Label}:{tag}" });
    }

    /// <summary>
    /// Validates <paramref name="requested"/> against a 64-bit limit above <c>2^53</c>.
    /// </summary>
    /// <param name="ctx">Request context for the call.</param>
    /// <param name="requested">Requested quota value.</param>
    /// <param name="tags">Optional tag list whose count is added to the accepted quota.</param>
    /// <returns>Sum of <paramref name="requested"/> and <paramref name="tags"/> count.</returns>
    public Task<long> SceneCheckQuotaAsync(VivariumRequestContext ctx, long requested, List<string> tags)
    {
        // Uses (1L << 53) + 1 to verify lossless 64-bit integer round-tripping beyond IEEE-754 float precision.
        const long Limit = 9_007_199_254_740_993L; // (1L << 53) + 1
        if (requested > Limit)
        {
            var err = new QuotaError(Limit, requested);
            throw new VivariumDomainException<QuotaError>("domain error", err, E2eAppContract.EncodeJson(err, (w, v) => v.WriteJson(w)));
        }
        return Task.FromResult(requested + tags.Count);
    }

    /// <summary>
    /// Allocates a writable session-owned 2D <c>f32</c> tensor filled with <paramref name="fillValue"/>.
    /// </summary>
    /// <param name="ctx">Request context owning the allocation.</param>
    /// <param name="rows">Row count.</param>
    /// <param name="cols">Column count.</param>
    /// <param name="fillValue">Constant value written to every element.</param>
    /// <returns>Wire descriptor for the allocated tensor.</returns>
    public Task<TensorRef> ShmAllocMatrixAsync(VivariumRequestContext ctx, long rows, long cols, float fillValue)
    {
        using var tensor = ctx.AllocTensor<float>("f32", [rows, cols]);
        tensor.AsSpan().Fill(fillValue);
        return Task.FromResult(tensor.Descriptor!);
    }

    /// <summary>
    /// Allocates a guest-read-only session-owned 2D <c>f32</c> tensor filled with <paramref name="fillValue"/>.
    /// </summary>
    /// <param name="ctx">Request context owning the allocation.</param>
    /// <param name="rows">Row count.</param>
    /// <param name="cols">Column count.</param>
    /// <param name="fillValue">Constant value written to every element.</param>
    /// <returns>Wire descriptor marked read-only for guests.</returns>
    public Task<TensorRef> ShmAllocReadonlyMatrixAsync(VivariumRequestContext ctx, long rows, long cols, float fillValue)
    {
        using var tensor = ctx.AllocTensor<float>("f32", [rows, cols], clientReadOnly: true);
        tensor.AsSpan().Fill(fillValue);
        return Task.FromResult(tensor.Descriptor!);
    }

    /// <summary>
    /// Pins a tensor lease, validates offset/length bounds, and sums its <c>f32</c> elements.
    /// </summary>
    /// <param name="ctx">Request context used to pin the lease.</param>
    /// <param name="tensor">Tensor descriptor referencing the lease to sum.</param>
    /// <returns>Double-precision sum of all tensor elements.</returns>
    public Task<double> ShmSumTensorAsync(VivariumRequestContext ctx, TensorRef tensor)
    {
        using var blob = ctx.PinLease(tensor.Blob.LeaseId);
        // Guard overflow-safely against wire descriptors exceeding the pinned lease bounds.
        long offset = tensor.Blob.OffsetBytes;
        long byteLen = tensor.Blob.ByteLength;
        if (offset < 0 || byteLen < 0 || offset > blob.Length - byteLen || (byteLen & 3) != 0)
        {
            throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "tensor ref exceeds pinned lease bounds");
        }
        ReadOnlySpan<byte> slice = blob.AsSpan().Slice(checked((int)offset), checked((int)byteLen));
        double sum = 0.0;
        for (int i = 0; i < slice.Length; i += sizeof(float))
        {
            sum += System.Buffers.Binary.BinaryPrimitives.ReadSingleLittleEndian(slice.Slice(i, sizeof(float)));
        }
        return Task.FromResult(sum);
    }

    /// <summary>
    /// Allocates a session-owned UTF-8 text blob in shared memory.
    /// </summary>
    /// <param name="ctx">Request context owning the allocation.</param>
    /// <param name="text">UTF-8 text written to the blob.</param>
    /// <returns>Wire descriptor for the allocated blob.</returns>
    public Task<BlobRef> ShmAllocTextBlobAsync(VivariumRequestContext ctx, string text)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        using var blob = ctx.AllocBlob(bytes.Length);
        bytes.CopyTo(blob.AsSpan());
        return Task.FromResult(blob.Descriptor!);
    }

    /// <summary>
    /// Allocates a host-owned writable UTF-8 text blob that outlives guest unmaps.
    /// </summary>
    /// <param name="ctx">Request context exposing the owning host runtime.</param>
    /// <param name="text">UTF-8 text written to the blob.</param>
    /// <returns>Wire descriptor with <c>SessionOwned</c> set to <see langword="false"/>.</returns>
    public Task<BlobRef> ShmAllocHostOwnedBlobAsync(VivariumRequestContext ctx, string text)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        // ownerSessionId=0 marks the lease as host-owned so closing the guest view does not release it.
        using var blob = ctx.Host.AllocBlob(bytes.Length, clientReadOnly: false, ownerSessionId: 0);
        bytes.CopyTo(blob.AsSpan());
        return Task.FromResult(blob.Descriptor!);
    }

    /// <summary>
    /// Pins a blob lease, bounds-checks its declared length, and decodes its UTF-8 text.
    /// </summary>
    /// <param name="ctx">Request context used to pin the lease.</param>
    /// <param name="blob">Blob descriptor referencing the lease to read.</param>
    /// <returns>Decoded UTF-8 payload string.</returns>
    public Task<string> ShmReadTextBlobAsync(VivariumRequestContext ctx, BlobRef blob)
    {
        using var pinned = ctx.PinLease(blob.LeaseId);
        long offset = blob.OffsetBytes;
        long byteLen = blob.ByteLength;
        if (offset < 0 || byteLen < 0 || offset > pinned.Length - byteLen)
        {
            throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "blob ref exceeds pinned lease bounds");
        }
        return Task.FromResult(Encoding.UTF8.GetString(pinned.AsSpan().Slice(checked((int)offset), checked((int)byteLen))));
    }
}

/// <summary>
/// Entry point for the NativeAOT-compatible C# E2E host executable.
/// </summary>
static class Program
{
    /// <summary>
    /// Either emits the embedded Python SDK (<c>--emit-sdk &lt;dir&gt;</c>) or runs the E2E host until stdin closes.
    /// </summary>
    /// <param name="args">Command-line arguments passed by the test harness.</param>
    static void Main(string[] args)
    {
        if (args.Length >= 2 && args[0] == "--emit-sdk")
        {
            E2eAppContract.ExportPythonSdk(args[1]);
            return;
        }

        var state = new SceneState();
        var handler = new E2eHandler(state);
        using var host = new VivariumHost(
            E2eAppContract.SchemaJson,
            (ctx, method, payload) => E2eAppContract.DispatchAsync(handler, ctx, method, payload),
            new VivariumHostOptions { WindowTitle = "E2E C# Host" },
            state);
        host.Start();

        // Announce endpoint and auth token as a single JSON line for pytest's RunningHost fixture.
        Console.WriteLine($"{{\"endpoint\":{JsonEncoded(host.Endpoint)},\"token\":{JsonEncoded(host.AuthToken)}}}");
        Console.Out.Flush();
        _ = Console.ReadLine();
        host.Stop();
    }

    /// <summary>
    /// Encodes a string as a JSON string literal using <see cref="Utf8JsonWriter"/> for NativeAOT compatibility.
    /// </summary>
    /// <param name="s">Raw string value to escape and quote.</param>
    /// <returns>Quoted JSON string literal.</returns>
    internal static string JsonEncoded(string s)
    {
        using var ms = new MemoryStream();
        using (var w = new Utf8JsonWriter(ms))
        {
            w.WriteStringValue(s);
        }
        return Encoding.UTF8.GetString(ms.ToArray());
    }
}
