using System.Diagnostics;
using System.Runtime.InteropServices;
using Studio.Generated;
using Vivarium;

var handler = new SampleHandler();
using var host = new VivariumHost(
    StudioContract.SchemaJson,
    (ctx, method, payload) => StudioContract.DispatchAsync(handler, ctx, method, payload),
    new VivariumHostOptions { WindowTitle = "Vivarium C# Sample" },
    handler);
host.Start();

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

sealed class SampleHandler : IStudioHandler, IVivariumTransactionHandler
{
    private readonly object _gate = new();
    private int _nextId;
    private List<Note> _notes = [];
    private (int NextId, List<Note> Notes)? _snapshot;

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
        ctx.Host.PublishEventJson(StudioContract.Events.NoteAdded, StudioContract.EncodeJson(note, (w, v) => v.WriteJson(w)));
        return Task.FromResult(note);
    }

    public Task<List<Note>> NoteListAsync(VivariumRequestContext ctx)
    {
        lock (_gate) return Task.FromResult<List<Note>>([.. _notes]);
    }

    public Task<TensorRef> TensorAllocF32Async(VivariumRequestContext ctx, long count, float fill)
    {
        using var tensor = ctx.AllocTensor<float>("f32", [count]);
        tensor.AsSpan().Fill(fill);
        return Task.FromResult(tensor.Descriptor!);
    }

    public Task<double> TensorSumF32Async(VivariumRequestContext ctx, TensorRef tensor)
    {
        using var pin = ctx.PinLease(tensor.Blob.LeaseId);
        double sum = 0.0;
        foreach (float f in MemoryMarshal.Cast<byte, float>(pin.AsSpan())) sum += f;
        return Task.FromResult(sum);
    }

    public Task BeginAsync(ulong txId, string label, CancellationToken ct)
    {
        lock (_gate) _snapshot = (_nextId, [.. _notes]);
        return Task.CompletedTask;
    }

    public Task CommitAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate) _snapshot = null;
        return Task.CompletedTask;
    }

    public Task RollbackAsync(ulong txId, CancellationToken ct)
    {
        lock (_gate)
        {
            if (_snapshot is { } s) { _nextId = s.NextId; _notes = s.Notes; _snapshot = null; }
        }
        return Task.CompletedTask;
    }
}
