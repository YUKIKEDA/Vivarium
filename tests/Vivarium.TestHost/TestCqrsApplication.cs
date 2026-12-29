using System.Text.Json;
using Vivarium.Abstractions;
using Vivarium.Runtime;
using Vivarium.Runtime.SharedMemory;

namespace Vivarium.TestHost;

/// <summary>
/// Sample CQRS domain engine and <see cref="IVivariumDispatcherBridge"/> with transactional Undo stack and shared-memory fields.
/// </summary>
public sealed class TestCqrsApplication : IVivariumDispatcherBridge
{
    private readonly List<SceneObjectDto> _objects = [];
    private readonly Stack<(string Label, List<SceneObjectDto> Snapshot, int NextId)> _undoStack = new();
    private readonly int? _expectedThreadId;
    private int _nextObjectId = 1;
    private ActiveTxState? _activeTx;

    /// <summary>
    /// Initializes a new instance of the <see cref="TestCqrsApplication"/> class.
    /// </summary>
    /// <param name="expectedDispatcherThreadId">Optional thread ID used to assert main-thread marshaling.</param>
    public TestCqrsApplication(int? expectedDispatcherThreadId = null)
    {
        _expectedThreadId = expectedDispatcherThreadId;
    }

    /// <summary>Gets or sets the attached <see cref="VivariumHost"/> for shared-memory and event publishing.</summary>
    public VivariumHost? Host { get; set; }

    /// <inheritdoc />
    public async ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct)
        where TCommand : notnull
    {
        VerifyThreadAffinity();
        ct.ThrowIfCancellationRequested();

        switch (command)
        {
            case MoveObjectCommand move:
                ExecuteMove(move);
                break;

            case RenameObjectCommand rename:
                ExecuteRename(rename);
                break;

            case ApplyFieldScaleCommand scale:
                ExecuteFieldScale(scale);
                break;

            default:
                throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        }

        await Task.CompletedTask.ConfigureAwait(false);
    }

    /// <inheritdoc />
    public async ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct)
        where TCommand : notnull
    {
        VerifyThreadAffinity();
        ct.ThrowIfCancellationRequested();

        switch (command)
        {
            case CreateObjectCommand create:
            {
                SceneObjectDto created = await ExecuteCreateAsync(create, ct).ConfigureAwait(false);
                return (TResult)(object)created;
            }

            case UndoCommand:
            {
                bool undone = ExecuteUndo();
                return (TResult)(object)undone;
            }

            case AllocateFieldCommand alloc:
            {
                TensorRef tensor = ExecuteAllocateField(alloc);
                return (TResult)(object)tensor;
            }

            case AllocateRawBytesCommand rawAlloc:
            {
                TensorRef tensor = ExecuteAllocateRawBytes(rawAlloc);
                return (TResult)(object)tensor;
            }

            case SimulateSlowCommand slow:
            {
                if (slow.DurationMs < 0)
                {
                    throw new VivariumValidationException("DurationMs must be non-negative.");
                }

                await Task.Delay(slow.DurationMs, ct).ConfigureAwait(false);
                return (TResult)(object)slow.DurationMs;
            }

            default:
                throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        }
    }

    /// <inheritdoc />
    public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct)
        where TQuery : notnull
    {
        VerifyThreadAffinity();
        ct.ThrowIfCancellationRequested();

        switch (query)
        {
            case GetObjectsQuery getObjs:
            {
                SceneObjectDto[] items = getObjs.FilterKind.HasValue
                    ? _objects.Where(o => o.Kind == getObjs.FilterKind.Value).ToArray()
                    : _objects.ToArray();
                return ValueTask.FromResult((TResult)(object)items);
            }

            case GetHistoryQuery:
            {
                string[] labels = _undoStack.Reverse().Select(e => e.Label).ToArray();
                return ValueTask.FromResult((TResult)(object)labels);
            }

            case ComputeFieldStatsQuery statsQuery:
            {
                FieldStatsDto stats = ComputeFieldStats(statsQuery);
                return ValueTask.FromResult((TResult)(object)stats);
            }

            case ChecksumRawBytesQuery checksumQuery:
            {
                long sum = ComputeRawBytesChecksum(checksumQuery);
                return ValueTask.FromResult((TResult)(object)sum);
            }

            default:
                throw new VivariumMethodNotFoundException(typeof(TQuery).Name);
        }
    }

    /// <inheritdoc />
    public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct)
    {
        VerifyThreadAffinity();
        if (_activeTx is not null)
        {
            throw new VivariumRpcException(VivariumErrorCodes.TransactionAborted, "A transaction is already active.");
        }

        var tx = new ActiveTxState(this, label, CloneScene(), _nextObjectId);
        _activeTx = tx;
        return ValueTask.FromResult<IVivariumTransactionScope>(tx);
    }

    private async ValueTask<SceneObjectDto> ExecuteCreateAsync(CreateObjectCommand cmd, CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(cmd.Name))
        {
            using var errDoc = JsonDocument.Parse("{\"field\":\"name\",\"reason\":\"empty\"}");
            throw new VivariumValidationException("Object name must not be empty.", errDoc.RootElement);
        }

        RecordImplicitUndo($"Create {cmd.Name}");
        var obj = new SceneObjectDto(
            ObjectId: _nextObjectId++,
            Name: cmd.Name.Trim(),
            Kind: cmd.Kind,
            Position: new Vec3(cmd.X, cmd.Y, cmd.Z),
            Tag: cmd.Tag);
        _objects.Add(obj);

        if (Host is not null)
        {
            await Host.PublishEventAsync(
                "scene.object_created",
                new ObjectCreatedEvent(obj.ObjectId, obj.Name, obj.Kind),
                ct).ConfigureAwait(false);
        }

        return obj;
    }

    private void ExecuteMove(MoveObjectCommand cmd)
    {
        int idx = _objects.FindIndex(o => o.ObjectId == cmd.ObjectId);
        if (idx < 0)
        {
            throw new VivariumValidationException($"Object ID {cmd.ObjectId} does not exist.");
        }

        if (double.IsNaN(cmd.Dx) || double.IsNaN(cmd.Dy) || double.IsNaN(cmd.Dz))
        {
            throw new VivariumValidationException("Displacement components cannot be NaN.");
        }

        RecordImplicitUndo($"Move #{cmd.ObjectId}");
        SceneObjectDto cur = _objects[idx];
        _objects[idx] = cur with
        {
            Position = new Vec3(
                cur.Position.X + cmd.Dx,
                cur.Position.Y + cmd.Dy,
                cur.Position.Z + cmd.Dz),
        };
    }

    private void ExecuteRename(RenameObjectCommand cmd)
    {
        if (string.IsNullOrWhiteSpace(cmd.NewName))
        {
            throw new VivariumValidationException("NewName must not be empty.");
        }

        int idx = _objects.FindIndex(o => o.ObjectId == cmd.ObjectId);
        if (idx < 0)
        {
            throw new VivariumValidationException($"Object ID {cmd.ObjectId} does not exist.");
        }

        RecordImplicitUndo($"Rename #{cmd.ObjectId}");
        _objects[idx] = _objects[idx] with { Name = cmd.NewName.Trim() };
    }

    private bool ExecuteUndo()
    {
        if (_activeTx is not null)
        {
            throw new VivariumValidationException("Cannot invoke undo inside an open transaction.");
        }

        if (_undoStack.Count == 0)
        {
            return false;
        }

        (_, List<SceneObjectDto> snapshot, int prevNextId) = _undoStack.Pop();
        _objects.Clear();
        _objects.AddRange(snapshot);
        _nextObjectId = prevNextId;
        return true;
    }

    private TensorRef ExecuteAllocateField(AllocateFieldCommand cmd)
    {
        if (cmd.Rows <= 0 || cmd.Cols <= 0)
        {
            throw new VivariumValidationException("Rows and Cols must be positive integers.");
        }

        VivariumHost host = Host ?? throw new InvalidOperationException("VivariumHost is not attached.");
        VivariumMemoryLease lease = host.SharedMemory.Allocate(
            dtype: "f64",
            shape: [cmd.Rows, cmd.Cols],
            clientReadOnly: false);

        using (VivariumMemoryLease.LeasePin pin = lease.Pin())
        {
            Span<double> span = pin.AsSpan<double>();
            span.Fill(cmd.InitialValue);
            lease.Flush();
        }
        return lease.Descriptor;
    }

    private TensorRef ExecuteAllocateRawBytes(AllocateRawBytesCommand cmd)
    {
        if (cmd.ByteLength < 0)
        {
            throw new VivariumValidationException("ByteLength must be non-negative.");
        }

        VivariumHost host = Host ?? throw new InvalidOperationException("VivariumHost is not attached.");
        VivariumMemoryLease lease = host.SharedMemory.Allocate(
            dtype: "u8",
            shape: [cmd.ByteLength],
            clientReadOnly: false);

        using (VivariumMemoryLease.LeasePin pin = lease.Pin())
        {
            pin.AsByteSpan().Fill(cmd.FillValue);
            lease.Flush();
        }

        return lease.Descriptor;
    }

    private long ComputeRawBytesChecksum(ChecksumRawBytesQuery query)
    {
        VivariumMemoryLease lease = RequireLease(query.LeaseId);
        using VivariumMemoryLease.LeasePin pin = lease.Pin();
        ReadOnlySpan<byte> span = pin.AsByteSpan();
        long sum = 0;
        for (int i = 0; i < span.Length; i++)
        {
            sum += span[i];
        }

        return sum;
    }

    private void ExecuteFieldScale(ApplyFieldScaleCommand cmd)
    {
        VivariumMemoryLease lease = RequireLease(cmd.LeaseId);
        using (VivariumMemoryLease.LeasePin pin = lease.Pin())
        {
            Span<double> span = pin.AsSpan<double>();
            for (int i = 0; i < span.Length; i++)
            {
                span[i] *= cmd.Factor;
            }

            lease.Flush();
        }
    }

    private FieldStatsDto ComputeFieldStats(ComputeFieldStatsQuery query)
    {
        VivariumMemoryLease lease = RequireLease(query.LeaseId);
        using VivariumMemoryLease.LeasePin pin = lease.Pin();
        ReadOnlySpan<double> span = pin.AsSpan<double>();
        if (span.IsEmpty)
        {
            return new FieldStatsDto(0, 0.0, 0.0, 0.0, 0.0);
        }

        double min = span[0];
        double max = span[0];
        double sum = 0.0;
        for (int i = 0; i < span.Length; i++)
        {
            double v = span[i];
            if (v < min) min = v;
            if (v > max) max = v;
            sum += v;
        }

        return new FieldStatsDto(
            Count: span.Length,
            Min: min,
            Max: max,
            Sum: sum,
            Mean: sum / span.Length);
    }

    private VivariumMemoryLease RequireLease(string leaseId)
    {
        VivariumHost host = Host ?? throw new InvalidOperationException("VivariumHost is not attached.");
        if (!host.SharedMemory.TryGetLease(leaseId, out VivariumMemoryLease? lease) || lease is null)
        {
            throw new VivariumSharedMemoryException($"Shared-memory lease '{leaseId}' is not active.");
        }

        return lease;
    }

    private void RecordImplicitUndo(string label)
    {
        if (_activeTx is null)
        {
            _undoStack.Push((label, CloneScene(), _nextObjectId));
        }
    }

    private List<SceneObjectDto> CloneScene() => [.. _objects];

    private void VerifyThreadAffinity()
    {
        if (_expectedThreadId.HasValue &&
            Environment.CurrentManagedThreadId != _expectedThreadId.Value)
        {
            throw new InvalidOperationException(
                $"Thread affinity violation: expected thread {_expectedThreadId.Value}, actual {Environment.CurrentManagedThreadId}.");
        }
    }

    private sealed class ActiveTxState(
        TestCqrsApplication app,
        string label,
        List<SceneObjectDto> preTxSnapshot,
        int preTxNextId) : IVivariumTransactionScope
    {
        private bool _committed;
        private bool _disposed;

        public ValueTask CommitAsync(CancellationToken ct)
        {
            app.VerifyThreadAffinity();
            _committed = true;
            app._undoStack.Push((label, preTxSnapshot, preTxNextId));
            return ValueTask.CompletedTask;
        }

        public ValueTask DisposeAsync()
        {
            if (_disposed)
            {
                return ValueTask.CompletedTask;
            }

            app.VerifyThreadAffinity();
            _disposed = true;
            if (!_committed)
            {
                // Roll back scene state!
                app._objects.Clear();
                app._objects.AddRange(preTxSnapshot);
                app._nextObjectId = preTxNextId;
            }

            app._activeTx = null;
            return ValueTask.CompletedTask;
        }
    }
}
