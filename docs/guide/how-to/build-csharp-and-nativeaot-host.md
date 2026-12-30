---
sidebar_position: 2
---

# C# (.NET 8+ / NativeAOT) ホストを構築・組み込む

`bindings/csharp/Vivarium` は `[LibraryImport("vivarium_ffi")]` を使ったリフレクションゼロ・NativeAOT / Trim 互換の .NET パッケージです。同梱の Roslyn Source Generator（`Vivarium.Generator`）が C# 属性から正規化 `SchemaIr` JSON と高速ディスパッチャを生成します。

## 前提条件

- .NET 8 SDK 以上

## パッケージ導入とネイティブライブラリ解決

`Vivarium` NuGet パッケージには以下が同梱されます。

- `analyzers/dotnet/cs/Vivarium.Generator.dll`（Roslyn Source Generator）
- `runtimes/<rid>/native/` 配下の `vivarium_ffi` 共有ライブラリ
- `build/Vivarium.targets` および `buildTransitive/Vivarium.targets`（`PublishAot=true` 時のネイティブ配置）

```bash
dotnet add package Vivarium
```

実行時の `vivarium_ffi` 探索順序は次のとおりです。

1. 環境変数 `VIVARIUM_FFI_LIB`
2. 環境変数 `VIVARIUM_FFI_LIB_DIR`
3. `AppContext.BaseDirectory` 直下
4. `AppContext.BaseDirectory/runtimes/<rid>/native/`
5. .NET ランタイム既定のライブラリ探索パス

ソースから直接ビルドする場合は `cargo build --release -p vivarium-ffi` を実行したうえで、`dotnet pack bindings/csharp/Vivarium/Vivarium.csproj -c Release -o artifacts/nuget` で RID 別ライブラリ同梱の `.nupkg` を生成できます。

## 1. `[VivariumContract]` で契約を定義する

`partial class` に `[VivariumContract]`・`[VivariumCommand]`・`[VivariumQuery]`・`[VivariumEvent]` を付与すると、ビルド時に `Utf8JsonReader` / `Utf8JsonWriter` のみを使うリフレクションゼロのディスパッチャ・`SchemaJson`・`ExportPythonSdk`・`CreateHost`・`Fault` が生成されます。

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

// Python ゲスト SDK の出力とホスト起動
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
| `VIV005` | 未サポートの型、ネストした `Option<Option<T>>`、値型循環、重複 enum 値、非有限浮動小数点既定値 |
| `VIV006` | `[VivariumUnion]` に派生レコードがない、または `kind` フィールドが存在 |
| `VIV007` | `Throws` 型が struct レコードまたは `[VivariumUnion]` ではない |

リポジトリ内の `ProjectReference` から使う場合は `Vivarium.Generator.csproj` を `OutputItemType="Analyzer"` で参照してください。

## 2. トランザクションと共有メモリを実装する

契約クラスに `IVivariumTransactionHandler` を実装すると、`CreateHost(options)` が自動的にトランザクションハンドラへ接続します。

```csharp
using System.Runtime.InteropServices;
using Vivarium;

[VivariumContract("studio")]
[VivariumEvent("note.added", typeof(Note))]
public sealed partial class SampleHandler : IVivariumTransactionHandler
{
    private readonly object _gate = new();
    private int _nextId;
    private List<Note> _notes = [];
    private (int NextId, List<Note> Notes)? _snapshot;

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
        PublishNoteAdded(ctx.Host, note);
        return note;
    }

    [VivariumCommand("tensor.alloc_f32")]
    public TensorRef TensorAllocF32(VivariumRequestContext ctx, long count, float fill)
    {
        using var tensor = ctx.AllocTensor<float>("f32", [count]);
        tensor.AsSpan().Fill(fill);
        return tensor.Descriptor!;
    }

    [VivariumQuery("tensor.sum_f32")]
    public double TensorSumF32(VivariumRequestContext ctx, TensorRef tensor)
    {
        using var pin = ctx.PinLease(tensor.Blob.LeaseId);
        double sum = 0.0;
        foreach (float f in MemoryMarshal.Cast<byte, float>(pin.AsSpan())) sum += f;
        return sum;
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

using var host = handler.CreateHost(options);
host.Start();
```

`host.Dispose()` は実行中のハンドラタスクとスクリプト待機タスクの完了を待機したうえでネイティブハンドルを安全に解放します。WPF フルアプリの実装例は [WPF デスクトップアプリで UI スレッド同期・Undo/Redo・外部 IDE 連携を実装する](marshal-to-ui-thread.md) を参照してください。

## 4. ビルド・NuGet パック・NativeAOT 発行

```bash
# ライブラリビルドと NuGet パック（Vivarium.Generator.dll 同梱）
dotnet build bindings/csharp/Vivarium/Vivarium.csproj -c Release -warnaserror
dotnet pack bindings/csharp/Vivarium/Vivarium.csproj -c Release -o artifacts/nuget

# NativeAOT 単一バイナリ発行
dotnet publish tests/e2e/hosts/csharp_host/csharp_host.csproj -c Release -p:PublishAot=true -o artifacts/csharp-aot

# コンソールサンプル実行
dotnet run --project samples/csharp/SampleHost.csproj -c Release
```

- コンソールサンプル: `samples/csharp/Program.cs`
- WPF デスクトップサンプル: `samples/Vivarium.DesktopSample/`
- API 詳細: [C# API リファレンス](../reference/api/csharp-sdk.md)
