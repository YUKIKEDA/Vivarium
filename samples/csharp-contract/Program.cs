using System.Buffers.Binary;
using Vivarium;

namespace SampleContractHost;

/// <summary>Note entity exposed directly from C# without a <c>.viv</c> schema file.</summary>
/// <param name="Id">Unique integer note identifier.</param>
/// <param name="Text">Note body text.</param>
public sealed record Note(int Id, string Text);

/// <summary>Typed domain error returned when note validation fails.</summary>
[VivariumUnion]
public abstract record StudioError
{
    /// <summary>Prevents external derivation outside this union hierarchy.</summary>
    private StudioError()
    {
    }

    /// <summary>Indicates that the supplied note text was empty or whitespace.</summary>
    /// <param name="Reason">Human-readable validation failure reason.</param>
    public sealed record InvalidText(string Reason) : StudioError;
}

/// <summary>Hosts the <c>[VivariumContract]</c> sample and executes <c>samples/plugins/demo.py</c>.</summary>
internal static class Program
{
    /// <summary>Exports the Python guest SDK, starts the host, and runs <c>demo.py</c>.</summary>
    /// <returns>Exit code from the guest script (<c>0</c> on success).</returns>
    public static async Task<int> Main()
    {
        string samplesRoot = Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "..", "..", "..", ".."));
        string demoScript = Path.Combine(samplesRoot, "plugins", "demo.py");
        string sdkDir = Path.Combine(Path.GetTempPath(), $"vivarium_cs_contract_sdk_{Guid.NewGuid():N}");
        string? configuredPython = Environment.GetEnvironmentVariable("PYTHON");
        if (string.IsNullOrWhiteSpace(configuredPython))
        {
            configuredPython = null;
        }

        try
        {
            Directory.CreateDirectory(sdkDir);
            // Export the Python guest SDK directly from the SchemaIr emitted by Vivarium.Generator.
            SampleContractHandler.ExportPythonSdk(sdkDir);

            var handler = new SampleContractHandler();
            using VivariumHost host = handler.CreateHost(
                new VivariumHostOptions { WindowTitle = "Vivarium C# Contract Sample" },
                handler);
            host.Start();

            VivariumScriptResult result = await host.RunScriptAsync(new VivariumScriptOptions
            {
                ScriptPath = demoScript,
                PythonExecutable = configuredPython,
                SdkDirectory = sdkDir,
                TimeoutMs = 60_000,
                OnOutput = static line =>
                {
                    // Stream guest output directly so CI and local shells observe STUDIO_DEMO_OK.
                    if (line.IsStderr)
                    {
                        Console.Error.WriteLine(line.Line);
                    }
                    else
                    {
                        Console.WriteLine(line.Line);
                    }
                },
            }).ConfigureAwait(false);

            host.Stop();
            if (result.TimedOut || result.Cancelled)
            {
                await Console.Error.WriteLineAsync(
                    $"demo.py aborted (timedOut={result.TimedOut}, cancelled={result.Cancelled}).").ConfigureAwait(false);
                return 1;
            }
            return result.ExitCode;
        }
        finally
        {
            // Clean up the temporary generated Python SDK package on exit.
            if (Directory.Exists(sdkDir))
            {
                try
                {
                    Directory.Delete(sdkDir, recursive: true);
                }
                catch (IOException)
                {
                }
            }
        }
    }
}

/// <summary>
/// Studio contract handler defined solely via <see cref="VivariumContractAttribute"/> and
/// Roslyn source generation, without any <c>.viv</c> file or CLI codegen step.
/// </summary>
[VivariumContract("studio")]
[VivariumEvent("note.added", typeof(Note), Summary = "Fired when a note is added.")]
internal sealed partial class SampleContractHandler : IVivariumTransactionHandler
{
    /// <summary>Synchronizes access to note state and transaction snapshots across worker threads.</summary>
    private readonly object _gate = new();

    /// <summary>Monotonic identifier counter for newly added notes.</summary>
    private int _nextId;

    /// <summary>Current ordered list of stored notes.</summary>
    private List<Note> _notes = [];

    /// <summary>Rollback snapshot captured when a transaction starts, or <see langword="null"/> when idle.</summary>
    private (int NextId, List<Note> Notes)? _snapshot;

    /// <summary>Validates and appends a note, then broadcasts <c>note.added</c> to connected guests.</summary>
    /// <param name="ctx">Request context used to broadcast the event notification.</param>
    /// <param name="text">Non-empty note text supplied by the caller.</param>
    /// <returns>The newly created <see cref="Note"/> record.</returns>
    [VivariumCommand("note.add", Throws = typeof(StudioError))]
    public Note NoteAdd(VivariumRequestContext ctx, string text)
    {
        if (string.IsNullOrWhiteSpace(text))
        {
            throw Fault(new StudioError.InvalidText("text must not be empty"), "invalid text");
        }

        Note note;
        lock (_gate)
        {
            _nextId++;
            note = new Note(_nextId, text);
            _notes.Add(note);
        }

        // Publish outside the lock so IPC broadcast never blocks concurrent state operations.
        PublishNoteAdded(ctx.Host, note);
        return note;
    }

    /// <summary>Returns a snapshot copy of all stored notes.</summary>
    /// <returns>Copied list of current <see cref="Note"/> records.</returns>
    [VivariumQuery("note.list")]
    public List<Note> NoteList()
    {
        lock (_gate)
        {
            return [.. _notes];
        }
    }

    /// <summary>Allocates a 1D <c>f32</c> shared-memory tensor owned by the calling session and fills it.</summary>
    /// <param name="ctx">Request context owning the allocated tensor lease.</param>
    /// <param name="count">Number of <see langword="float"/> elements to allocate.</param>
    /// <param name="fill">Initial value written to every element.</param>
    /// <returns>Wire descriptor referencing the allocated tensor.</returns>
    [VivariumCommand("tensor.alloc_f32")]
    public TensorRef TensorAllocF32(VivariumRequestContext ctx, long count, float fill)
    {
        // Disposing the handle releases only the host pin; the guest session retains the lease.
        using SharedTensor<float> tensor = ctx.AllocTensor<float>("f32", [count]);
        tensor.AsSpan().Fill(fill);
        return tensor.Descriptor
            ?? throw new VivariumRpcException(VivariumErrorCodes.SharedMemoryError, "Missing TensorRef descriptor.");
    }

    /// <summary>Pins a shared-memory <c>f32</c> tensor lease, validates bounds, and sums its elements.</summary>
    /// <param name="ctx">Request context used to pin the lease.</param>
    /// <param name="tensor">Wire descriptor identifying the tensor lease to sum.</param>
    /// <returns>Double-precision sum of all tensor elements.</returns>
    [VivariumQuery("tensor.sum_f32")]
    public double TensorSumF32(VivariumRequestContext ctx, TensorRef tensor)
    {
        using SharedBlob pin = ctx.PinLease(tensor.Blob.LeaseId);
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
            sum += BinaryPrimitives.ReadSingleLittleEndian(slice.Slice(i, sizeof(float)));
        }
        return sum;
    }

    /// <summary>Captures a rollback snapshot when a transaction begins.</summary>
    /// <param name="txId">Native transaction identifier.</param>
    /// <param name="label">Human-readable transaction label.</param>
    /// <param name="ct">Host shutdown cancellation token.</param>
    /// <returns>Completed task once the snapshot is recorded.</returns>
    public Task BeginAsync(ulong txId, string label, CancellationToken ct)
    {
        lock (_gate)
        {
            _snapshot = (_nextId, [.. _notes]);
        }
        return Task.CompletedTask;
    }

    /// <summary>Discards the rollback snapshot when a transaction commits.</summary>
    /// <param name="txId">Native transaction identifier.</param>
    /// <param name="ct">Host shutdown cancellation token.</param>
    /// <returns>Completed task once committed.</returns>
    public Task CommitAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate)
        {
            _snapshot = null;
        }
        return Task.CompletedTask;
    }

    /// <summary>Restores the pre-transaction snapshot when a transaction rolls back.</summary>
    /// <param name="txId">Native transaction identifier.</param>
    /// <param name="ct">Host shutdown cancellation token.</param>
    /// <returns>Completed task once rolled back.</returns>
    public Task RollbackAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate)
        {
            if (_snapshot is { } snapshot)
            {
                _nextId = snapshot.NextId;
                _notes = snapshot.Notes;
                _snapshot = null;
            }
        }
        return Task.CompletedTask;
    }
}
