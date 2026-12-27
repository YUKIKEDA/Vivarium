---
sidebar_position: 5
---

# エラー処理と実行中リクエストのキャンセルを実装する

C# 側のドメインエラーを Python 側で型付き例外として捕捉する方法と、長時間処理のキャンセル・イベント待機タイムアウト・`stdio` モード時のログ分離をまとめます。

## 1. ドメインエラーを返す・捕捉する

C# ハンドラで `VivariumValidationException` や `VivariumSharedMemoryException` などを投げると、JSON-RPC エラーコード付きで Python 側へ返り、対応する例外サブクラスが送出されます。

```csharp
if (string.IsNullOrWhiteSpace(cmd.Name))
{
    throw new VivariumValidationException("Object name must not be empty.");
}
```

```python
import sample_app

with sample_app.connect() as app:
    try:
        app.scene.create_object(name="   ")
    except sample_app.VivariumValidationError as exc:
        print(f"検証エラー ({exc.code}): {exc.rpc_message}")
    except sample_app.VivariumSharedMemoryError as exc:
        print(f"共有メモリエラー ({exc.code}): {exc.rpc_message}")
```

エラーコードの一覧は [ワイヤプロトコルとエラーコード](../reference/wire-protocol-and-error-codes.md) を参照してください。

## 2. 実行中リクエストをキャンセルする

C# 側では `IVivariumDispatcherBridge` に渡された `CancellationToken ct` を非同期処理やループへ伝搬します。

Python 側からは `$/cancelRequest` 通知を送れます。`VivariumHost` は受信ループ上でこの通知を即時処理し、対象リクエストの `CancellationTokenSource` をキャンセルして `-32003`（`VivariumCancelledError`）を返します。

```mermaid
sequenceDiagram
  participant Py as Python クライアント
  participant IO as VivariumHost 受信ループ
  participant Worker as 実行中ハンドラ (CancellationToken)

  Py->>IO: 長時間リクエスト送信 (id=6)
  IO->>Worker: CancellationTokenSource 作成 & ディスパッチ開始
  Py--)IO: $/cancelRequest 通知 (id=6)
  IO->>Worker: 受信ループ上で即座に cts.Cancel() 発火 (キュー待ちなし)
  Worker-->>IO: OperationCanceledException
  IO-->>Py: JSON-RPC error -32003 (VivariumCancelledError)
```

```python
# 実行中のリクエスト ID に対してキャンセル通知を送る
transport.send_cancel(request_id=6)
```

## 3. イベント待機タイムアウトを使う

`wait_for_event(topic=..., timeout=...)` は、Unix Domain Socket・Windows Named Pipe・`stdio` パイプのすべてでタイムアウトに対応しています（`timeout=None` のときのみ無期限待機）。

```python
try:
    event = app.wait_for_event("scene.object_created", timeout=2.0)
    print(event.topic, event.payload)
except TimeoutError:
    print("2 秒以内にイベントが届きませんでした。")
```

## 4. `stdio` モードで `print()` の混線を防ぐ

`SyncRpcTransport.connect_stdio()` は既定で `redirect_stdout_to_stderr=True` になっており、`writer` 未指定時に元の `sys.stdout.buffer` を JSON-RPC 出力専用として退避しつつ、`sys.stdout` を `sys.stderr` へ振り向けます。

- ユーザースクリプト内の `print("debug...")` が JSON-RPC フレームに混入して破損するのを防ぎます。
- `transport.close()`（または `rpc.handshake` 失敗時）に `sys.stdout` は自動で元へ復元されます。
- リダイレクトを無効化したい場合のみ `SyncRpcTransport.connect_stdio(redirect_stdout_to_stderr=False)` を指定してください。
