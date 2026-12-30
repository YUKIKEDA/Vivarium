using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using E2eApp.Generated;
using Vivarium;

sealed class SceneState : IVivariumTransactionHandler
{
    private readonly object _gate = new();
    private int _nextId;
    private List<SceneEntity> _entities = [];
    private (int NextId, List<SceneEntity> Entities)? _snapshot;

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

    public List<SceneEntity> List()
    {
        lock (_gate)
        {
            return [.. _entities];
        }
    }

    public Task BeginAsync(ulong txId, string label, CancellationToken ct)
    {
        lock (_gate)
        {
            _snapshot = (_nextId, [.. _entities]);
        }
        return Task.CompletedTask;
    }

    public Task CommitAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate)
        {
            _snapshot = null;
        }
        return Task.CompletedTask;
    }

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

sealed class E2eHandler(SceneState state) : IE2eAppHandler
{
    public Task<SceneEntity> SceneCreateEntityAsync(VivariumRequestContext ctx, string name, double x, double y, EntityKind kind, string from)
    {
        var (ent, evJson) = state.Create(name, x, y, kind, from);
        ctx.Host.PublishEventJson(E2eAppContract.Events.SceneEntityCreated, evJson);
        return Task.FromResult(ent);
    }

    public Task<SceneEntity> SceneMoveEntityAsync(VivariumRequestContext ctx, int id, double dx, double dy) =>
        Task.FromResult(state.Move(id, dx, dy));

    public Task<List<SceneEntity>> SceneListEntitiesAsync(VivariumRequestContext ctx) =>
        Task.FromResult(state.List());

    public async Task<int> SceneSlowTaskAsync(VivariumRequestContext ctx, int steps, int stepMs)
    {
        int total = Math.Max(steps, 1);
        for (int i = 0; i < total; i++)
        {
            ctx.CancellationToken.ThrowIfCancellationRequested();
            await Task.Delay(Math.Max(stepMs, 1), ctx.CancellationToken).ConfigureAwait(false);
            ctx.ReportProgress((double)(i + 1) / total, $"step {i + 1}");
        }
        return total;
    }

    public Task<byte[]> SceneEchoBytesAsync(VivariumRequestContext ctx, byte[] data) =>
        Task.FromResult(data);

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

    public Task<long> SceneCheckQuotaAsync(VivariumRequestContext ctx, long requested, List<string> tags)
    {
        const long Limit = 9_007_199_254_740_993L; // (1L << 53) + 1
        if (requested > Limit)
        {
            var err = new QuotaError(Limit, requested);
            throw new VivariumDomainException<QuotaError>("domain error", err, E2eAppContract.EncodeJson(err, (w, v) => v.WriteJson(w)));
        }
        return Task.FromResult(requested + tags.Count);
    }

    public Task<TensorRef> ShmAllocMatrixAsync(VivariumRequestContext ctx, long rows, long cols, float fillValue)
    {
        using var tensor = ctx.AllocTensor<float>("f32", [rows, cols]);
        tensor.AsSpan().Fill(fillValue);
        return Task.FromResult(tensor.Descriptor!);
    }

    public Task<TensorRef> ShmAllocReadonlyMatrixAsync(VivariumRequestContext ctx, long rows, long cols, float fillValue)
    {
        using var tensor = ctx.AllocTensor<float>("f32", [rows, cols], clientReadOnly: true);
        tensor.AsSpan().Fill(fillValue);
        return Task.FromResult(tensor.Descriptor!);
    }

    public Task<double> ShmSumTensorAsync(VivariumRequestContext ctx, TensorRef tensor)
    {
        using var blob = ctx.PinLease(tensor.Blob.LeaseId);
        if (tensor.Blob.ByteLength < 0 || tensor.Blob.ByteLength > blob.Length)
        {
            throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "tensor ref exceeds pinned lease bounds");
        }
        var floats = MemoryMarshal.Cast<byte, float>(blob.AsSpan()[..(int)tensor.Blob.ByteLength]);
        double sum = 0.0;
        foreach (float f in floats)
        {
            sum += f;
        }
        return Task.FromResult(sum);
    }

    public Task<BlobRef> ShmAllocTextBlobAsync(VivariumRequestContext ctx, string text)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        using var blob = ctx.AllocBlob(bytes.Length);
        bytes.CopyTo(blob.AsSpan());
        return Task.FromResult(blob.Descriptor!);
    }

    public Task<BlobRef> ShmAllocHostOwnedBlobAsync(VivariumRequestContext ctx, string text)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        using var blob = ctx.Host.AllocBlob(bytes.Length, clientReadOnly: false, ownerSessionId: 0);
        bytes.CopyTo(blob.AsSpan());
        return Task.FromResult(blob.Descriptor!);
    }

    public Task<string> ShmReadTextBlobAsync(VivariumRequestContext ctx, BlobRef blob)
    {
        using var pinned = ctx.PinLease(blob.LeaseId);
        if (blob.ByteLength < 0 || blob.ByteLength > pinned.Length)
        {
            throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "blob ref exceeds pinned lease bounds");
        }
        return Task.FromResult(Encoding.UTF8.GetString(pinned.AsSpan()[..(int)blob.ByteLength]));
    }
}

static class Program
{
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

        Console.WriteLine($"{{\"endpoint\":{JsonEncoded(host.Endpoint)},\"token\":{JsonEncoded(host.AuthToken)}}}");
        Console.Out.Flush();
        _ = Console.ReadLine();
        host.Stop();
    }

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
