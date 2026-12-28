---
sidebar_position: 3
---

# ワイヤプロトコルとエラーコード

Vivarium Wire Protocol v1.0 は、LSP 互換の `Content-Length` フレーミング上の **JSON-RPC 2.0** です。

## フレーミング形式

各メッセージは以下の ASCII ヘッダと UTF-8 JSON 本文で構成されます。

```text
Content-Length: <byte-length>\r\n
\r\n
<utf8-json-body>
```

- 最大フレームサイズ既定値: `64 MiB`（`LspFrameCodec.DefaultMaxFrameBytes` / `VivariumHostOptions.MaxFrameBytes`）
- ヘッダ行長上限: `4096` バイト

## システム予約 RPC メソッド

| メソッド | 種別 | パラメータ | 説明 |
| --- | --- | --- | --- |
| `rpc.handshake` | Request | `{ "protocolVersion": "1.0", "token": "<hex>", "clientName": "...", "clientPid": 1234 }` | 接続直後の最初の呼び出しとして必須。未認証時の他メソッドは `-32001` を返して即時切断。 |
| `rpc.ping` | Request | `{}` | ホスト生存確認。`protocolVersion`, `packageName`, `hostPid`, `windowTitle` を返却。 |
| `rpc.schema` | Request | `{}` | ホストに埋め込まれた `vivarium.schema.json` を返却。 |
| `rpc.batch_transaction` | Request | `{ "label": "...", "commands": [{ "method": "...", "params": {...} }] }` | 1 トランザクション内で順次実行。途中失敗時はロールバックして `-32004`。 |
| `rpc.tx.begin` | Request | `{ "label": "..." }` | 対話型トランザクションを開始し、`{ "txId": "..." }` を返却。排他ゲートを取得。 |
| `rpc.tx.commit` | Request | `{ "txId": "..." }` | 対話型トランザクションをコミットし、排他ゲートを解放。 |
| `rpc.tx.rollback` | Request | `{ "txId": "..." }` | 対話型トランザクションを破棄・ロールバックし、排他ゲートを解放。 |
| `rpc.shm.release` | Request | `{ "leaseId": "..." }` | 指定した共有メモリリースを明示解放し、`{ "released": true/false }` を返却。 |
| `$/cancelRequest` | Notification | `{ "id": 42 }` | 実行中リクエストの `CancellationTokenSource` を受信ループ上で即時キャンセル。 |
| `rpc.event` | Host → Client 通知 | `{ "topic": "...", "payload": {...} }` | 認証済みの全クライアントセッションへ非同期イベントを配信。 |

## エラーコード一覧

| コード | C# 定数 (`VivariumErrorCodes`) | Python 例外 | 意味 |
| --- | --- | --- | --- |
| `-32001` | `Unauthorized` | `VivariumAuthError` | 認証トークン不一致またはハンドシェイク未実行 |
| `-32002` | `ValidationError` | `VivariumValidationError` | CQRS ハンドラのドメイン検証エラー |
| `-32003` | `OperationCancelled` | `VivariumCancelledError` | リクエストのキャンセル（`$/cancelRequest` 等） |
| `-32004` | `TransactionAborted` | `VivariumTransactionError` | バッチ／対話型トランザクション失敗・ロールバック・ネスト違反 |
| `-32005` | `SharedMemoryError` | `VivariumSharedMemoryError` | 共有メモリリースの取得・操作エラー |
| `-32600` | `InvalidRequest` | `VivariumRpcError` | 不正な JSON-RPC 2.0 リクエスト構造 |
| `-32601` | `MethodNotFound` | `VivariumMethodNotFoundError` | 未知または未公開の RPC メソッド／イベントトピック |
| `-32602` | `InvalidParams` | `VivariumInvalidParamsError` | パラメータのデシリアライズ失敗・必須プロパティ欠落 |
| `-32603` | `InternalError` | `VivariumHostError` | ホスト側の未処理例外 |
| `-32700` | （パースエラー） | `VivariumRpcError` | JSON 構文エラー |

## 環境変数

| 環境変数 | 用途 |
| --- | --- |
| `<ENV_PREFIX>_PIPE` | 接続先 Named Pipe または Unix Domain Socket パス（内蔵実行時に自動注入） |
| `<ENV_PREFIX>_TOKEN` | 256-bit 認証トークン（内蔵実行時に自動注入） |
| `<ENV_PREFIX>_STDIO` | `"1"` のとき `stdio` モードで接続 |
| `VIVARIUM_AOT_TEST_HOST_BIN` | `pytest` E2E で NativeAOT 版 `TestHost` を追加テストするためのバイナリパス |
| `VIVARIUM_DOTNET_BIN` | `pytest` E2E で使用する `dotnet` 実行ファイルの上書き（既定: `"dotnet"`） |
