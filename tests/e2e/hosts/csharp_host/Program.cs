using System.Buffers.Binary;
using System.Text;
using System.Text.Json;
using Vivarium;

/// <summary>Entity kind enum for the C# E2E host.</summary>
public enum EntityKind
{
    /// <summary>Mesh geometry.</summary>
    Mesh = 0,
    /// <summary>Sensor node.</summary>
    Sensor = 1,
}

/// <summary>2D point record with defaulted Z coordinate.</summary>
/// <param name="X">Horizontal coordinate.</param>
/// <param name="Y">Vertical coordinate.</param>
/// <param name="Z">Depth coordinate defaulting to <c>0.0</c>.</param>
public sealed record Vec2(double X, double Y, double Z = 0.0);

/// <summary>Scene entity DTO.</summary>
/// <param name="Id">Unique entity identifier.</param>
/// <param name="Name">Entity display name.</param>
/// <param name="Kind">Entity classification enum.</param>
/// <param name="Pos">Entity position.</param>
/// <param name="Meta">Arbitrary metadata JSON dictionary.</param>
/// <param name="Tags">Optional tags defaulting to an empty list.</param>
public sealed record SceneEntity(
    int Id,
    string Name,
    EntityKind Kind,
    Vec2 Pos,
    Dictionary<string, JsonElement> Meta,
    List<string> Tags = default!);

/// <summary>Tagged union domain error.</summary>
[VivariumUnion]
public abstract record SceneError
{
    /// <summary>Prevents external derivation outside this union hierarchy.</summary>
    private SceneError()
    {
    }

    /// <summary>Referenced entity ID does not exist.</summary>
    /// <param name="Id">Missing entity identifier.</param>
    public sealed record NotFound(int Id) : SceneError;

    /// <summary>Supplied entity name failed validation.</summary>
    /// <param name="Reason">Validation failure reason.</param>
    public sealed record InvalidName(string Reason) : SceneError;

    /// <summary>Scene is locked for mutations.</summary>
    public sealed record Locked : SceneError;
}

/// <summary>Event payload broadcast on scene changes.</summary>
/// <param name="Entity">Newly created entity snapshot.</param>
public sealed record EntityCreated(SceneEntity Entity);

/// <summary>Binary DTO exercising nested <c>bytes</c>, defaults, and <c>Option&lt;i32&gt; = 42</c>.</summary>
/// <param name="Payload">Raw binary payload.</param>
/// <param name="Label">Defaulted packet label.</param>
/// <param name="Chunks">Defaulted empty list of binary chunks.</param>
/// <param name="Extra">Optional binary trailer defaulting to null.</param>
/// <param name="TagNum">Optional integer tag defaulting to <c>42</c>.</param>
public sealed record BinaryPacket(
    byte[] Payload,
    string Label = "pkt",
    List<byte[]> Chunks = default!,
    byte[]? Extra = null,
    int? TagNum = 42);

/// <summary>Tagged union parameter exercising union deserialization and variant defaults.</summary>
[VivariumUnion]
public abstract record ShapeSpec
{
    /// <summary>Prevents external derivation outside this union hierarchy.</summary>
    private ShapeSpec()
    {
    }

    /// <summary>Circular shape variant.</summary>
    /// <param name="Radius">Circle radius.</param>
    public sealed record Circle(double Radius) : ShapeSpec;

    /// <summary>Rectangular shape variant with defaulted note.</summary>
    /// <param name="W">Box width.</param>
    /// <param name="H">Box height.</param>
    /// <param name="Note">Defaulted note label.</param>
    public sealed record Box(double W, double H, string Note = "box") : ShapeSpec;

    /// <summary>Fieldless empty variant.</summary>
    public sealed record Empty : ShapeSpec;
}

/// <summary>Struct (non-union) domain error exercising <c>Throws</c> and 64-bit precision.</summary>
/// <param name="Limit">Configured quota ceiling.</param>
/// <param name="Requested">Requested quota exceeding the ceiling.</param>
public sealed record QuotaError(long Limit, long Requested);

/// <summary>
/// Attribute-defined C# E2E host contract exercising JIT and NativeAOT execution against Python.
/// </summary>
[VivariumContract("e2e_app")]
[VivariumEvent("scene.entity_created", typeof(EntityCreated), Summary = "Fired when an entity is created.")]
public sealed partial class E2eAppContract : IVivariumTransactionHandler
{
    /// <summary>Synchronizes reads, writes, and rollback snapshots across concurrent RPC threads.</summary>
    private readonly object _gate = new();

    /// <summary>Monotonic identifier counter for created entities.</summary>
    private int _nextId;

    /// <summary>Live list of scene entities.</summary>
    private List<SceneEntity> _entities = [];

    /// <summary>Snapshot captured on transaction begin for rollback support.</summary>
    private (int NextId, List<SceneEntity> Entities)? _snapshot;

    /// <summary>Creates a scene entity and broadcasts <c>scene.entity_created</c>.</summary>
    /// <param name="ctx">Request context used to publish the event notification.</param>
    /// <param name="name">Non-empty entity name.</param>
    /// <param name="x">Initial X coordinate.</param>
    /// <param name="y">Initial Y coordinate.</param>
    /// <param name="kind">Entity kind enum value.</param>
    /// <param name="from">Caller identifier recorded in <c>meta.from</c>.</param>
    /// <returns>The created <see cref="SceneEntity"/>.</returns>
    [VivariumCommand("scene.create_entity", Throws = typeof(SceneError))]
    public SceneEntity SceneCreateEntity(
        VivariumRequestContext ctx,
        string name,
        double x,
        double y,
        EntityKind kind = EntityKind.Mesh,
        string from = "default")
    {
        if (string.IsNullOrWhiteSpace(name))
        {
            throw Fault(new SceneError.InvalidName("name must not be empty"), "domain error");
        }
        SceneEntity entity;
        lock (_gate)
        {
            _nextId++;
            // Encode `from` via Utf8JsonWriter to stay NativeAOT-safe without reflection serialization.
            var meta = new Dictionary<string, JsonElement>
            {
                ["from"] = JsonDocument.Parse(Program.JsonEncoded(from)).RootElement.Clone(),
            };
            entity = new SceneEntity(_nextId, name, kind, new Vec2(x, y, 0.0), meta, ["created"]);
            _entities.Add(entity);
        }
        PublishSceneEntityCreated(ctx.Host, new EntityCreated(entity));
        return entity;
    }

    /// <summary>Translates an existing scene entity by <paramref name="dx"/> and <paramref name="dy"/>.</summary>
    /// <param name="id">Target entity identifier.</param>
    /// <param name="dx">Delta added to <c>Pos.X</c>.</param>
    /// <param name="dy">Delta added to <c>Pos.Y</c>.</param>
    /// <returns>The updated entity record.</returns>
    [VivariumCommand("scene.move_entity", Throws = typeof(SceneError))]
    public SceneEntity SceneMoveEntity(int id, double dx, double dy)
    {
        lock (_gate)
        {
            int idx = _entities.FindIndex(e => e.Id == id);
            if (idx < 0)
            {
                throw Fault(new SceneError.NotFound(id), "domain error");
            }
            SceneEntity old = _entities[idx];
            SceneEntity moved = old with { Pos = old.Pos with { X = old.Pos.X + dx, Y = old.Pos.Y + dy } };
            _entities[idx] = moved;
            return moved;
        }
    }

    /// <summary>Returns all scene entities currently stored in host state.</summary>
    /// <returns>List snapshot of current entities.</returns>
    [VivariumQuery("scene.list_entities")]
    public List<SceneEntity> SceneListEntities()
    {
        lock (_gate)
        {
            return [.. _entities];
        }
    }

    /// <summary>Runs a multi-step cancellable delay loop while reporting incremental progress notifications.</summary>
    /// <param name="ctx">Request context providing cancellation and progress reporting.</param>
    /// <param name="steps">Number of steps to run (clamped to at least 1).</param>
    /// <param name="stepMs">Delay duration per step in milliseconds (clamped to at least 1).</param>
    /// <returns>Total number of completed steps.</returns>
    [VivariumCommand("scene.slow_task")]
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

    /// <summary>Echoes raw bytes verbatim to verify binary wire round-tripping.</summary>
    /// <param name="data">Input byte payload.</param>
    /// <returns>The unmodified byte payload.</returns>
    [VivariumQuery("scene.echo_bytes")]
    public byte[] SceneEchoBytes(byte[] data) => data;

    /// <summary>Echoes a <see cref="BinaryPacket"/> after appending a tag derived from <paramref name="shape"/>.</summary>
    /// <param name="packet">Packet carrying binary payloads and defaulted fields.</param>
    /// <param name="shape">Discriminated union describing the shape variant tag.</param>
    /// <returns>Copy of <paramref name="packet"/> with the variant tag appended to its label.</returns>
    [VivariumQuery("scene.echo_packet")]
    public BinaryPacket SceneEchoPacket(BinaryPacket packet, ShapeSpec shape)
    {
        string tag = shape switch
        {
            ShapeSpec.Circle => "circle",
            ShapeSpec.Box b => $"box:{b.Note}",
            ShapeSpec.Empty => "empty",
            _ => "unknown",
        };
        return packet with { Label = $"{packet.Label}:{tag}" };
    }

    /// <summary>Validates <paramref name="requested"/> against a 64-bit limit above <c>2^53</c>.</summary>
    /// <param name="requested">Requested quota value.</param>
    /// <param name="tags">Optional tag list whose count is added to the accepted quota.</param>
    /// <returns>Sum of <paramref name="requested"/> and <paramref name="tags"/> count.</returns>
    [VivariumQuery("scene.check_quota", Throws = typeof(QuotaError))]
    public long SceneCheckQuota(long requested, List<string> tags = default!)
    {
        // Uses (1L << 53) + 1 to verify lossless 64-bit integer round-tripping beyond IEEE-754 float precision.
        const long Limit = 9_007_199_254_740_993L;
        if (requested > Limit)
        {
            throw Fault(new QuotaError(Limit, requested), "domain error");
        }
        return requested + tags.Count;
    }

    /// <summary>Allocates a writable session-owned 2D <c>f32</c> tensor filled with <paramref name="fillValue"/>.</summary>
    /// <param name="ctx">Request context owning the allocation.</param>
    /// <param name="rows">Row count.</param>
    /// <param name="cols">Column count.</param>
    /// <param name="fillValue">Constant value written to every element.</param>
    /// <returns>Wire descriptor for the allocated tensor.</returns>
    [VivariumCommand("shm.alloc_matrix")]
    public TensorRef ShmAllocMatrix(VivariumRequestContext ctx, long rows, long cols, float fillValue)
    {
        using SharedTensor<float> tensor = ctx.AllocTensor<float>("f32", [rows, cols]);
        tensor.AsSpan().Fill(fillValue);
        return tensor.Descriptor!;
    }

    /// <summary>Allocates a guest-read-only session-owned 2D <c>f32</c> tensor filled with <paramref name="fillValue"/>.</summary>
    /// <param name="ctx">Request context owning the allocation.</param>
    /// <param name="rows">Row count.</param>
    /// <param name="cols">Column count.</param>
    /// <param name="fillValue">Constant value written to every element.</param>
    /// <returns>Wire descriptor marked read-only for guests.</returns>
    [VivariumCommand("shm.alloc_readonly_matrix")]
    public TensorRef ShmAllocReadonlyMatrix(VivariumRequestContext ctx, long rows, long cols, float fillValue)
    {
        using SharedTensor<float> tensor = ctx.AllocTensor<float>("f32", [rows, cols], clientReadOnly: true);
        tensor.AsSpan().Fill(fillValue);
        return tensor.Descriptor!;
    }

    /// <summary>Pins a tensor lease, validates offset/length bounds, and sums its <c>f32</c> elements.</summary>
    /// <param name="ctx">Request context used to pin the lease.</param>
    /// <param name="tensor">Tensor descriptor referencing the lease to sum.</param>
    /// <returns>Double-precision sum of all tensor elements.</returns>
    [VivariumQuery("shm.sum_tensor")]
    public double ShmSumTensor(VivariumRequestContext ctx, TensorRef tensor)
    {
        if (tensor.Dtype != "f32" || tensor.Shape.Length != tensor.ByteStrides.Length)
        {
            throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "expected contiguous f32 tensor");
        }
        long expectedStride = sizeof(float);
        long expectedCount = 1;
        for (int i = tensor.Shape.Length - 1; i >= 0; i--)
        {
            long dim = tensor.Shape[i];
            if (dim < 0 || (dim > 1 && tensor.ByteStrides[i] != expectedStride))
            {
                throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "expected contiguous f32 tensor layout");
            }
            if (dim == 0)
            {
                expectedCount = 0;
                break;
            }
            expectedCount = checked(expectedCount * dim);
            expectedStride = checked(expectedStride * dim);
        }
        if (tensor.Blob.ByteLength != checked(expectedCount * sizeof(float)))
        {
            throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "tensor byteLength does not match shape");
        }
        using SharedBlob blob = ctx.PinLease(tensor.Blob.LeaseId);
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
            sum += BinaryPrimitives.ReadSingleLittleEndian(slice.Slice(i, sizeof(float)));
        }
        return sum;
    }

    /// <summary>Allocates a session-owned UTF-8 text blob in shared memory.</summary>
    /// <param name="ctx">Request context owning the allocation.</param>
    /// <param name="text">UTF-8 text written to the blob.</param>
    /// <returns>Wire descriptor for the allocated blob.</returns>
    [VivariumCommand("shm.alloc_text_blob")]
    public BlobRef ShmAllocTextBlob(VivariumRequestContext ctx, string text)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        using SharedBlob blob = ctx.AllocBlob(bytes.Length);
        bytes.CopyTo(blob.AsSpan());
        return blob.Descriptor!;
    }

    /// <summary>Allocates a host-owned writable UTF-8 text blob that outlives guest unmaps.</summary>
    /// <param name="ctx">Request context exposing the owning host runtime.</param>
    /// <param name="text">UTF-8 text written to the blob.</param>
    /// <returns>Wire descriptor with <c>SessionOwned</c> set to <see langword="false"/>.</returns>
    [VivariumCommand("shm.alloc_host_owned_blob")]
    public BlobRef ShmAllocHostOwnedBlob(VivariumRequestContext ctx, string text)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        // ownerSessionId=0 marks the lease as host-owned so closing the guest view does not release it.
        using SharedBlob blob = ctx.Host.AllocBlob(bytes.Length, clientReadOnly: false, ownerSessionId: 0);
        bytes.CopyTo(blob.AsSpan());
        return blob.Descriptor!;
    }

    /// <summary>Pins a blob lease, bounds-checks its declared length, and decodes its UTF-8 text.</summary>
    /// <param name="ctx">Request context used to pin the lease.</param>
    /// <param name="blob">Blob descriptor referencing the lease to read.</param>
    /// <returns>Decoded UTF-8 payload string.</returns>
    [VivariumQuery("shm.read_text_blob")]
    public string ShmReadTextBlob(VivariumRequestContext ctx, BlobRef blob)
    {
        using SharedBlob pinned = ctx.PinLease(blob.LeaseId);
        long offset = blob.OffsetBytes;
        long byteLen = blob.ByteLength;
        if (offset < 0 || byteLen < 0 || offset > pinned.Length - byteLen)
        {
            throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "blob ref exceeds pinned lease bounds");
        }
        return Encoding.UTF8.GetString(pinned.AsSpan().Slice(checked((int)offset), checked((int)byteLen)));
    }

    /// <summary>Captures a rollback snapshot of entity state and the ID counter.</summary>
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

    /// <summary>Discards the saved rollback snapshot once the transaction commits.</summary>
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

    /// <summary>Restores entity state and the ID counter from the saved rollback snapshot.</summary>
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

/// <summary>Entry point for the NativeAOT-compatible C# E2E host executable.</summary>
static class Program
{
    /// <summary>Either emits the Python SDK (<c>--emit-sdk &lt;dir&gt;</c>) or runs the E2E host until stdin closes.</summary>
    /// <param name="args">Command-line arguments passed by the test harness.</param>
    static void Main(string[] args)
    {
        if (args.Length >= 2 && args[0] == "--emit-sdk")
        {
            E2eAppContract.ExportPythonSdk(args[1]);
            return;
        }

        var handler = new E2eAppContract();
        using VivariumHost host = handler.CreateHost(
            new VivariumHostOptions { WindowTitle = "E2E C# Host" },
            handler);
        host.Start();

        // Announce endpoint and auth token as a single JSON line for pytest's RunningHost fixture.
        Console.WriteLine($"{{\"endpoint\":{JsonEncoded(host.Endpoint)},\"token\":{JsonEncoded(host.AuthToken)}}}");
        Console.Out.Flush();
        _ = Console.ReadLine();
        host.Stop();
    }

    /// <summary>Encodes a string as a JSON string literal using <see cref="Utf8JsonWriter"/> for NativeAOT compatibility.</summary>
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
