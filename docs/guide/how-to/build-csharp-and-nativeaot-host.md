---
sidebar_position: 2
---

# C# (.NET 8+ / NativeAOT) ホストを構築・組み込む

`bindings/csharp/Vivarium` は `[LibraryImport("vivarium_ffi")]` を使ったリフレクションゼロ・NativeAOT / Trim 互換の .NET パッケージです。

## 前提条件

- .NET 8 SDK 以上
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 1. プロジェクト参照とコード生成

```toml
# vivarium.toml
[codegen.csharp]
out_dir = "../csharp/Generated"
namespace = "Studio.Generated"
```

`.csproj` で `Vivarium` を参照します。生成された `VivariumContract.g.cs` は `Utf8JsonReader` / `Utf8JsonWriter` のみを使用するため、`PublishAot=true` や `PublishTrimmed=true` でもリフレクション警告が発生しません。

## 2. ハンドラとトランザクションを実装する

```csharp
using System.Runtime.InteropServices;
using Studio.Generated;
using Vivarium;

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
            throw new VivariumDomainException<StudioError>(
                "invalid text",
                err,
                StudioContract.EncodeJson(err, (w, v) => v.WriteJson(w)));
        }
        Note note;
        lock (_gate)
        {
            _nextId++;
            note = new Note(_nextId, text);
            _notes.Add(note);
        }
        ctx.Host.PublishEventJson(
            StudioContract.Events.NoteAdded,
            StudioContract.EncodeJson(note, (w, v) => v.WriteJson(w)));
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
```

## 3. UI スレッド同期（WPF / WinUI / Avalonia）

`VivariumHostOptions.CommandScheduler` に UI スレッドの `TaskScheduler` を指定すると、`command` およびトランザクション境界（`BeginAsync` / `CommitAsync` / `RollbackAsync`）を UI スレッド上で実行できます。`ObservableCollection<T>` など UI スレッド専用モデルを `query` からも読む場合は、`QueryScheduler` にも同じスケジューラを指定します（省略時はスレッドプールで並列実行されます）。

```csharp
TaskScheduler uiScheduler = TaskScheduler.FromCurrentSynchronizationContext();
var options = new VivariumHostOptions
{
    WindowTitle = "My Desktop App",
    EnableSessionDiscovery = true,
    CommandScheduler = uiScheduler,
    QueryScheduler = uiScheduler,
};

using var host = new VivariumHost(
    StudioContract.SchemaJson,
    (ctx, method, payload) => StudioContract.DispatchAsync(handler, ctx, method, payload),
    options,
    handler);
host.Start();
```

`host.Dispose()` は実行中のハンドラタスクとスクリプト待機タスクの完了を待機したうえでネイティブハンドルを安全に解放します。WPF フルアプリの実装例は [WPF デスクトップアプリで UI スレッド同期・Undo/Redo・外部 IDE 連携を実装する](marshal-to-ui-thread.md) を参照してください。

## 4. ビルド・NuGet パック・NativeAOT 発行

```bash
# ライブラリビルドと NuGet パック
dotnet build bindings/csharp/Vivarium/Vivarium.csproj -c Release -warnaserror
dotnet pack bindings/csharp/Vivarium/Vivarium.csproj -c Release -o artifacts/nuget

# NativeAOT 単一バイナリ発行
dotnet publish tests/e2e/hosts/csharp_host/csharp_host.csproj -c Release -p:PublishAot=true -o artifacts/csharp-aot

# サンプル実行
dotnet run --project samples/csharp/SampleHost.csproj -c Release
```

- サンプル全体: `samples/csharp/Program.cs`
- API 詳細: [C# API リファレンス](../reference/api/csharp-sdk.md)
