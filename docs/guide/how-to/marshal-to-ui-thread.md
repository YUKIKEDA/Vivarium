---
sidebar_position: 3
---

# UI スレッド同期と対話型トランザクションを制御する

WPF / WinForms / Avalonia などのデスクトップアプリでは、ドメインモデルや UI バインディングを特定のメインスレッド上でのみ操作する必要があります。このガイドでは `DispatcherScheduler` の設定と、トランザクション中のスレッド親和性・排他制御の扱い方を説明します。

## 1. `DispatcherScheduler` を設定する

UI スレッド上で `TaskScheduler.FromCurrentSynchronizationContext()` を取得し、`VivariumHostOptions.DispatcherScheduler` に渡します。

```csharp
var uiScheduler = TaskScheduler.FromCurrentSynchronizationContext();

await using var host = new VivariumHost(
    router,
    bridge,
    new VivariumHostOptions
    {
        WindowTitle = "DesktopApp",
        DispatcherScheduler = uiScheduler,
    });
await host.StartAsync();
```

コンソールアプリやヘッドレスサービスで専用スレッドに固定したい場合は、サンプルの `SingleThreadDispatcherScheduler`（`samples/Vivarium.SampleHost/SingleThreadDispatcherScheduler.cs`）のように単一スレッドの `TaskScheduler` を渡せます。

## 2. `IVivariumTransactionScope` を実装する

`BeginTransactionAsync(string label, CancellationToken ct)` が返すスコープでは、`CommitAsync` が呼ばれないまま `DisposeAsync` が呼ばれたときにロールバックを行います。

```csharp
public sealed class UndoScope : IVivariumTransactionScope
{
    private bool _committed;
    private bool _disposed;

    public ValueTask CommitAsync(CancellationToken ct)
    {
        _committed = true;
        // Undo 履歴へコミットし、UI 再描画を再開
        return ValueTask.CompletedTask;
    }

    public ValueTask DisposeAsync()
    {
        if (_disposed)
        {
            return ValueTask.CompletedTask;
        }

        _disposed = true;
        if (!_committed)
        {
            // 変更を巻き戻し、UI 再描画を再開
        }

        return ValueTask.CompletedTask;
    }
}
```

## 3. 異常切断時と複数セッション同時接続時の挙動

```mermaid
sequenceDiagram
  participant PyA as セッション A (Jupyter)
  participant PyB as セッション B (内蔵スクリプト)
  participant Host as VivariumHost (_transactionGate)
  participant UI as UI スレッド (DispatcherScheduler)

  PyA->>Host: rpc.tx.begin
  Host->>UI: BeginTransactionAsync (排他ゲート取得)
  UI-->>Host: IVivariumTransactionScope

  PyB->>Host: コマンド送信
  Note over PyB,Host: _transactionGate 解放まで待機

  PyA->>Host: コマンド / クエリ実行
  Host->>UI: アクティブな TX スコープ内で実行
  UI-->>Host: 結果返却

  alt 正常コミット
    PyA->>Host: rpc.tx.commit
    Host->>UI: CommitAsync
  else 異常切断
    PyA--xHost: 接続切断検知
    Host->>UI: DisposeAsync でロールバック (タイムアウト保護付き)
  end

  Host->>Host: _transactionGate 解放
  Host->>UI: 待機していたセッション B のコマンドを実行
  UI-->>PyB: 結果返却
```

- **異常切断時のロールバック**: Python クライアントが `rpc.tx.commit` も `rpc.tx.rollback` も呼ぶ前に切断された場合、`VivariumHost` はホスト稼働中であれば `DispatcherScheduler` 経由（`WaitAsync(TimeSpan.FromSeconds(5))` 保護付き）で `scope.DisposeAsync()` を呼び出します。これにより UI スレッド外からの巻き戻しや例外握り潰しによるロック残留を防ぎます。
- **複数セッション間の排他**: あるセッションが `interactive=True` のトランザクションを開いている間、別セッションのドメインコマンド・クエリ・バッチトランザクションは `_transactionGate` の解放まで待機します（`rpc.ping`, `rpc.schema`, `rpc.shm.release` はブロックされません）。
- **ネスト禁止**: 同一セッションで既に開いている対話型トランザクション中に再度 `rpc.tx.begin` を呼ぶと、`VivariumErrorCodes.TransactionAborted`（`-32004`）が返ります。

## 関連リンク

- 排他ゲートの内部設計: [共有メモリの所有権モデルとトランザクション設計](../explanation/shared-memory-and-transactions.md)
- バッチと対話型の使い分けチュートリアル: [トランザクション・イベント・共有メモリを使う](../tutorials/transactions-events-and-tensors.md)
