---
sidebar_position: 3
---

# 共有メモリの所有権モデルとトランザクション設計

このページでは、Vivarium がどのように大容量メモリリークと複数クライアント間の状態破損を防いでいるかを解説します。

## 共有メモリの所有権と自動回収

共有メモリは OS リソース（Windows のページファイルバックド Named Mapping、Linux の `/dev/shm` 上のファイルマッピング）を占有します。正常系では Python 側の `with app.open_tensor(ref):` 終了時に `rpc.shm.release` が呼ばれますが、ユーザースクリプトがクラッシュしたり無限ループで強制終了されたりすると解放 RPC が届きません。

Vivarium では以下の仕組みでこれを防ぎます。

```mermaid
flowchart TB
  Req["VivariumHost.ProcessQueuedRequestAsync"]
  Scope["BeginSessionScope(sessionId) (AsyncLocal)"]
  Ctx["ExecutionContext 自動伝搬"]
  UI["DispatcherScheduler (UI スレッド)"]
  Handler["IVivariumDispatcherBridge ハンドラ"]
  Alloc["SharedMemory.Allocate (OwnerSessionId 自動記録)"]
  Disconnect["クライアント切断 -> CleanupSessionAsync"]
  Release["ReleaseSessionLeases(sessionId) で一括解放"]

  Req --> Scope --> Ctx --> UI --> Handler --> Alloc
  Disconnect --> Release
  Alloc -.->|SessionId 一致で回収| Release
```

1. `VivariumHost.ProcessQueuedRequestAsync` がリクエスト実行前に `SharedMemory.BeginSessionScope(session.SessionId)` で `AsyncLocal<string?>` にセッション ID を設定します。
2. `ExecutionContext` は `Task.Factory.StartNew(..., DispatcherScheduler)` を越えて自動伝搬するため、UI スレッド上のハンドラから `host.SharedMemory.Allocate(...)` や `CreateFromSpan(...)` を `ownerSessionId` 省略で呼んでも、そのセッション ID が自動的に `VivariumMemoryLease.OwnerSessionId` へ記録されます。
3. クライアント接続が閉じられると、`CleanupSessionAsync` が `SharedMemory.ReleaseSessionLeases(session.SessionId)` を呼び、そのセッションが確保したままのリースとバッキングファイルを一括解放します。

## バッチトランザクション vs 対話型トランザクション

GUI アプリケーションでは、Python の `for` ループで 100 個のオブジェクトを移動したときに「100 回の Undo 履歴と 100 回の画面再描画」が発生すると実用になりません。Vivarium は 2 つのトランザクションモードを使い分けます。

| 観点 | バッチモード (`interactive=False`, 既定) | 対話型モード (`interactive=True`) |
| --- | --- | --- |
| 通信回数 | `with` 終了時に `rpc.batch_transaction` で **1 往復** | 各コマンド・クエリごとに往復（`rpc.tx.begin` 〜 `commit`/`rollback`） |
| 途中の Query / 戻り値あり Command | 不可（`VivariumTransactionError`） | 可能（途中状態を読み取りながら分岐できる） |
| 失敗時のロールバック | ホスト側で一括ロールバックし `-32004` を返却 | Python 例外時に `rpc.tx.rollback`、異常切断時もホストが自動ロールバック |
| 推奨用途 | ループ内の一括更新・大量プロパティー変更 | クエリ結果を見て次のコマンドを決める対話的ワークフロー |

## 複数セッション間の排他と異常切断時の安全性

内蔵スクリプトと外部 Jupyter が同じホストへ同時接続している状況で、セッション A が `interactive=True` トランザクションを開いている最中にセッション B のコマンドが割り込むと、セッション B の操作がセッション A の Undo スコープへ混入・巻き添えロールバックされる危険があります。

これを防ぐため、`VivariumHost` は **writer 優先のリーダー/ライターゲート** で以下を保証します。

- 読取専用 Query は複数セッションから同時に共有リーダーロックを取得して並行実行できます（トランザクション非開催時）。
- Command・バッチトランザクション・対話型トランザクション（`rpc.tx.begin`）は排他ライターロックを取得します。対話型トランザクションを開始したセッションはゲート所有権を保持し、同一セッションの後続コマンド／クエリは再入して実行されます。
- 別セッションからのドメインコマンド／クエリ／バッチトランザクションはゲート解放まで安全に待機します（`rpc.ping`, `rpc.schema`, `rpc.shm.release` のみ非ブロック）。
- セッションが異常切断した場合、ホスト稼働中であれば `DispatcherScheduler` 経由（タイムアウト保護と排他破棄クレーム付き）で `IVivariumTransactionScope.DisposeAsync()` を呼び、UI スレッド親和性を保ったままロールバックしてゲートを解放します。
