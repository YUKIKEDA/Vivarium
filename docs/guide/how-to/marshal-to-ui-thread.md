---
sidebar_position: 11
---

# WPF デスクトップアプリで UI スレッド同期・Undo/Redo・外部 IDE 連携を実装する

WPF や WinForms などのデスクトップアプリケーションでは、画面要素や `ObservableCollection<T>` を特定の UI スレッド（STA `Dispatcher`）以外から操作できません。このガイドでは、同梱サンプル `samples/Vivarium.DesktopSample`（**Vivarium Studio**）を題材に、UI スレッド同期・対話型トランザクションによるアトミック Undo/Redo・リアルタイムスクリプト監視実行・ゼロコピーヒートマップ描画・外部 VS Code / Jupyter アタッチを実装する手順を示します。

## サンプルの構成

| ファイル | 役割 |
| --- | --- |
| `samples/Vivarium.DesktopSample/vivarium.toml` | `vivarium_studio` パッケージ名、`VIVARIUM_STUDIO` 環境変数接頭辞、C# 出力設定 |
| `samples/Vivarium.DesktopSample/vivarium_studio.viv` | `ShapeKind`・`CanvasItemDto`・`StudioError`・`canvas` / `heatmap` コントラクト |
| `samples/Vivarium.DesktopSample/StudioDocument.cs` | `Dispatcher.CheckAccess()` 保護付き状態モデル、Undo/Redo スナップショット、BGRA32 変換 |
| `samples/Vivarium.DesktopSample/StudioHandler.cs` | 生成 `IVivariumStudioHandler` と `IVivariumTransactionHandler` の実装 |
| `samples/Vivarium.DesktopSample/WorkspaceBootstrapper.cs` | 内蔵 Python SDK 出力と VS Code / Jupyter ワークスペース生成 |
| `samples/Vivarium.DesktopSample/MainWindow.xaml.cs` | 実行 UI、出力ログ、キャンセル制御、選択イベント配信 |
| `samples/Vivarium.DesktopSample/Plugins/*.py` | スパイラル描画（1 Undo）、ゼロコピー NumPy ヒートマップ、外部アタッチデモ |

## 1. `CommandScheduler` と `QueryScheduler` に UI スレッドを設定する

WPF の `Loaded` イベントや STA スレッド初期化直後に `TaskScheduler.FromCurrentSynchronizationContext()` を取得し、`VivariumHostOptions` へ渡します。

```csharp
// ヘッドレス実行（App.xaml.cs --headless-smoke）時は先に SynchronizationContext を設定する
SynchronizationContext.SetSynchronizationContext(
    new DispatcherSynchronizationContext(Dispatcher.CurrentDispatcher));
TaskScheduler uiScheduler = TaskScheduler.FromCurrentSynchronizationContext();

using var host = new VivariumHost(
    VivariumStudioContract.SchemaJson,
    (ctx, method, payload) => VivariumStudioContract.DispatchAsync(handler, ctx, method, payload),
    new VivariumHostOptions
    {
        WindowTitle = "Vivarium Studio",
        CommandScheduler = uiScheduler,
        QueryScheduler = uiScheduler,
        EnableSessionDiscovery = true,
    },
    handler);
handler.Host = host;
host.Start();
```

- `CommandScheduler` を指定すると、すべての `command` とトランザクションコールバック（`BeginAsync` / `CommitAsync` / `RollbackAsync`）が UI スレッド上で実行されます。
- `QueryScheduler` も同じ `uiScheduler` に指定すると、`query` から `ObservableCollection<CanvasItemDto>` を直接読み取ってもスレッド違反が起きません。重い読み取り処理をバックグラウンドで並列実行したい場合は `QueryScheduler` を省略します。

## 2. トランザクション境界でアトミック Undo/Redo を構成する

`IVivariumTransactionHandler` で変更前スナップショットを記録し、`CommitAsync` で初めて 1 件の Undo 履歴として確定します。異常切断や例外発生時は `RollbackAsync` が呼ばれてキャンバスを元の状態へ戻します。

```csharp
public Task BeginAsync(ulong txId, string label, CancellationToken ct)
{
    ct.ThrowIfCancellationRequested();
    _document.EnsureUiThread();
    _activeTx = new ActiveTransaction(txId, label, _document.CaptureSnapshot());
    return Task.CompletedTask;
}

public Task CommitAsync(ulong txId, CancellationToken ct)
{
    ct.ThrowIfCancellationRequested();
    _document.EnsureUiThread();
    if (_activeTx is { } tx && tx.TxId == txId)
    {
        _activeTx = null;
        _document.PushUndoEntry(tx.Label, tx.Before);
        _document.NotifyVisualChanged();
    }
    return Task.CompletedTask;
}

public Task RollbackAsync(ulong txId, CancellationToken ct)
{
    ct.ThrowIfCancellationRequested();
    _document.EnsureUiThread();
    if (_activeTx is { } tx && tx.TxId == txId)
    {
        _activeTx = null;
        _document.RestoreSnapshot(tx.Before);
    }
    return Task.CompletedTask;
}
```

Python 側（`Plugins/01_spiral_layout.py`）では `with app.transaction("Generate Spiral Layout", interactive=True):` で 24 個の図形を追加しても、Undo 履歴には **1 ステップ** だけ登録されます。

## 3. 内蔵スクリプト実行・ライブ出力・キャンセル

`host.RunScriptAsync` を使うと、子プロセスの標準出力／標準エラーをリアルタイムに受け取りながら `CancellationToken` でプロセスツリーごと安全に停止できます。

```csharp
VivariumScriptResult result = await _host.RunScriptAsync(
    new VivariumScriptOptions
    {
        ScriptPath = scriptPath,
        SdkDirectory = _sdkDir,
        TimeoutMs = 30_000,
        OnOutput = outLine =>
        {
            _ = Dispatcher.BeginInvoke(() =>
            {
                string prefix = outLine.IsStderr ? "[py:err]" : "[py:out]";
                AppendLog($"{prefix} {outLine.Line}");
            });
        },
    },
    cts.Token);
```

## 4. ゼロコピー共有メモリで 2D ヒートマップを反映する

`heatmap.allocate` は `ctx.AllocTensor<float>("f32", [height, width], clientReadOnly: false)` で呼び出し元セッション所有のテンソルを確保し、`TensorRef` を返します。Python 側（`Plugins/02_numpy_heatmap.py`）は NumPy または標準ライブラリ `memoryview` で値を直接書き込んで `tensor.flush()` し、`heatmap.commit(tensor=ref)` を呼び出します。

ホスト側の `HeatmapCommitAsync` では、ワイヤ上のバイト長を信用せず `ctx.PinLease(tensor.Blob.LeaseId)` で取得した `pin.Length` に対して境界チェックを行ったうえで `BitmapSource.Create`（`PixelFormats.Bgra32`）へ反映します。

## 5. 外部 VS Code / Jupyter からウィンドウを指定して接続する

`EnableSessionDiscovery = true` と `WindowTitle = "Vivarium Studio"` を設定した状態で起動すると、外部プロセスから環境変数なしで自動検出できます（`Plugins/03_external_attach_demo.py`）。

```python
import vivarium_studio

sessions = vivarium_studio.list_sessions(window_title="Vivarium Studio")
with vivarium_studio.connect(window_title="Vivarium Studio") as app:
    probe = app.canvas.add_item(
        name="ExternalProbe",
        kind=vivarium_studio.ShapeKind.Sensor,
        x=400.0,
        y=260.0,
        size=42.0,
        color_hex="#22C55E",
    )
```

## ビルドと実行（Windows）

Visual Studio で **`samples/Vivarium.DesktopSample/Vivarium.DesktopSample.sln`** を開くと、`Vivarium.DesktopSample` が既定のスタートアッププロジェクトとして設定された状態で、`Vivarium` 参照のビルド・`Generated/VivariumContract.g.cs` の自動生成・不足時の `vivarium_ffi.dll` ビルドが自動で行われ、そのまま F5 で起動できます（`.csproj` 単体ではなく `.sln` を使ってください）。

CLI からビルド・確認する場合は次の手順を実行します。

```powershell
# 1. Vivarium.DesktopSample.sln をビルド（Debug / Release いずれもコード生成を自動実行）
dotnet build samples/Vivarium.DesktopSample/Vivarium.DesktopSample.sln -c Release -warnaserror

# 2a. ヘッドレススモーク検証（スパイラル Undo/Redo + ゼロコピーヒートマップ + 外部アタッチ）
./samples/Vivarium.DesktopSample/bin/Release/net8.0-windows/Vivarium.DesktopSample.exe --headless-smoke
# => HEADLESS_SMOKE_OK: items=25, heatmap=128x128, ...

# 2b. GUI として起動
dotnet run --no-build --project samples/Vivarium.DesktopSample/Vivarium.DesktopSample.csproj -c Release
```

## 関連ドキュメント

- [C# / NativeAOT ホストを構築・組み込む](build-csharp-and-nativeaot-host.md)
- [内蔵スクリプトランナーで Python を監視実行する](embed-python-script-runner.md)
- [起動中のアプリへ VS Code や Jupyter から接続する](attach-from-vscode-or-jupyter.md)
- [共有メモリと DLPack で大容量データをゼロコピー転送する](transfer-zero-copy-tensors.md)
