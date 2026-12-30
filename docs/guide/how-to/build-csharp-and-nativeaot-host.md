---
sidebar_position: 2
---

# C# (.NET 8+ / NativeAOT) ホストを構築・組み込む

`bindings/csharp/Vivarium` は `[LibraryImport("vivarium_ffi")]` を使ったリフレクションゼロ・NativeAOT / Trim 互換の .NET パッケージです。

## 前提条件

- .NET 8 SDK 以上
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 契約定義の方法: C# 属性（Source Generator）と `.viv` スキーマ

C# 単体のアプリに組み込む場合は、`.viv` を書かずに済む **C# 属性 + 同梱 Roslyn Source Generator** が手軽です。複数ホスト言語（Go・TypeScript・Rust・C++）で同じ契約を共有する場合は **`.viv` スキーマ** を選択してください。

### C# 属性と Roslyn Source Generator で定義する（`.viv` 不要）

`Vivarium` NuGet パッケージには `Vivarium.Generator`（Roslyn `IIncrementalGenerator`）が同梱されています。`partial class` に `[VivariumContract]`・`[VivariumCommand]`・`[VivariumQuery]`・`[VivariumEvent]` を付与すると、ビルド時にリフレクションゼロの `Utf8JsonReader` / `Utf8JsonWriter` ディスパッチャ・`SchemaJson`・`ExportPythonSdk`・`CreateHost`・`Fault` がメモリ上で自動生成されます。

```csharp
using Vivarium;

public enum ShapeKind { Circle = 0, Rectangle = 1 }

public sealed record CanvasItem(int Id, string Name, ShapeKind Kind);

[VivariumUnion]
public abstract record StudioError
{
    public sealed record ItemNotFound(int Id) : StudioError;
}

public sealed record ItemAddedEvent(int Id, string Name);

[VivariumContract("my_studio")]
[VivariumEvent("canvas.item_added", typeof(ItemAddedEvent))]
public sealed partial class StudioHandler
{
    private readonly List<CanvasItem> _items = [];

    [VivariumCommand("canvas.add_item", Throws = typeof(StudioError))]
    public CanvasItem AddItem(VivariumRequestContext ctx, string name, ShapeKind kind = ShapeKind.Circle)
    {
        var item = new CanvasItem(_items.Count + 1, name, kind);
        _items.Add(item);
        PublishCanvasItemAdded(ctx.Host, new ItemAddedEvent(item.Id, item.Name));
        return item;
    }

    [VivariumQuery("canvas.get_item", Throws = typeof(StudioError))]
    public CanvasItem GetItem(int id) =>
        _items.FirstOrDefault(i => i.Id == id) ?? throw Fault(new StudioError.ItemNotFound(id));
}

// Python ゲスト SDK の出力（Rust コアの同一生成器を使用）とホスト起動
StudioHandler.ExportPythonSdk("./sdk_out");
var handler = new StudioHandler();
using var host = handler.CreateHost();
host.Start();
```

| 診断 ID | 内容 |
| --- | --- |
| `VIV001` | `[VivariumContract]` クラスに `partial` 修飾子が不足 |
| `VIV002` | `packageName` / `envPrefix` / `appFolder` が不正 |
| `VIV003` | ワイヤ名が不正・予約済み（`rpc.*` / `$/`）・重複 |
| `VIV004` | `[VivariumQuery]` メソッドが `void` / `Task` / `ValueTask` |
| `VIV005` | 未サポートの型、ネストした `Option<Option<T>>`、値型循環 |
| `VIV006` | `[VivariumUnion]` に派生レコードがない、または `kind` フィールドが存在 |
| `VIV007` | `Throws` 型が struct レコードまたは `[VivariumUnion]` ではない |

リポジトリ内の `ProjectReference` から使う場合は `Vivarium.Generator.csproj` を `OutputItemType="Analyzer"` で参照してください。実装とテストは `bindings/csharp/Vivarium.Generator.Tests/Program.cs` にあります。

### `.viv` スキーマで定義する（複数言語共有）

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

# サンプル実行（.viv スキーマ方式）
dotnet run --project samples/csharp/SampleHost.csproj -c Release

# サンプル実行（[VivariumContract] 直接定義・コンソール）
dotnet run --project samples/csharp-contract/SampleContractHost.csproj -c Release
```

- コンソールサンプル（`.viv` 方式）: `samples/csharp/Program.cs`
- コンソールサンプル（`[VivariumContract]` 方式）: `samples/csharp-contract/Program.cs`
- WPF デスクトップサンプル（`[VivariumContract]` 方式）: `samples/Vivarium.DesktopSample/`
- API 詳細: [C# API リファレンス](../reference/api/csharp-sdk.md)
