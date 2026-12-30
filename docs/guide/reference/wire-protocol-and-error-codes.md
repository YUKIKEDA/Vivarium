---
sidebar_position: 3
---

# ワイヤプロトコル・共有メモリ記述子・エラーコード

Vivarium の制御プレーンは、LSP 互換の `Content-Length` フレーミング上に構築された **JSON-RPC 2.0** です。プロトコルバージョンは `"0.1"` です。

## フレーミング形式

```text
Content-Length: <byte-length>\r\n
\r\n
<utf8-json-body>
```

- 最大フレームサイズ既定値: `64 MiB`（`HostConfig::max_frame_bytes` / `vivarium_host_config_t::max_frame_bytes`）
- 接続エンドポイント:
  - Windows: Named Pipe（`\\.\pipe\vivarium-<pkg>-<pid>-<rand>`）
  - Linux / macOS: Unix Domain Socket（`$XDG_RUNTIME_DIR/vivarium/` または権限 `0700` の専用ディレクトリ）

## 予約 RPC メソッド

| メソッド | 種別 | パラメータ | 説明 |
| --- | --- | --- | --- |
| `rpc.handshake` | Request | `{ "protocolVersion": "0.1", "token": "<hex>", "clientName": "...", "clientPid": 1234 }` | 接続直後に必須。未認証状態の他メソッド呼び出しは `-32001` を返して切断。 |
| `rpc.ping` | Request | `{}` | 生存確認。`protocolVersion`, `packageName`, `hostPid`, `windowTitle` を返却。 |
| `rpc.schema` | Request | `{}` | ホストが保持する正規化 JSON IR（`schemaVersion: "0.1"`）を返却。 |
| `rpc.batch_transaction` | Request | `{ "label": "...", "commands": [{ "method": "...", "params": {...} }] }` | 複数コマンドを 1 トランザクションで順次実行。途中失敗時は `TX_ROLLBACK` を発行して `-32004`。 |
| `rpc.tx.begin` | Request | `{ "label": "..." }` | 対話型トランザクションを開始し、排他ゲートを取得。 |
| `rpc.tx.commit` | Request | `{}` | 対話型トランザクションをコミットし、排他ゲートを解放。 |
| `rpc.tx.rollback` | Request | `{}` | 対話型トランザクションをロールバックし、排他ゲートを解放。 |
| `rpc.shm.alloc` | Request | `{ "kind": "blob" \| "tensor", ... }` | ゲストセッション所有の共有メモリ領域を確保し、`BlobRef` または `TensorRef` を返却。 |
| `rpc.shm.release` | Request | `{ "leaseId": "..." }` | 所有権が一致するリースを解放し、`{ "released": true/false }` を返却。 |
| `$/cancelRequest` | Notification | `{ "id": 42 }` | 実行中リクエストへ協調キャンセルを通知。 |
| `$/progress` | Host → Client 通知 | `{ "id": 42, "progress": 0.5, "message": "..." }` | 進捗率（`0.0..=1.0`）と任意メッセージを通知。 |
| `rpc.event` | Host → Client 通知 | `{ "topic": "...", "payload": ... }` | 認証済みの全セッションへブロードキャストイベントを配信。 |

## 共有メモリ記述子（`BlobRef` / `TensorRef`）

### `BlobRef`

| JSON キー | 型 | 説明 |
| --- | --- | --- |
| `leaseId` | `string` | 128-bit ケイパビリティリース ID |
| `mapKind` | `string` | `"win_named"`（Windows）または `"file"`（POSIX `mmap`） |
| `mapPath` | `string` | 名前付きマッピング名またはファイルパス |
| `offsetBytes` | `number` | マッピング先頭からのバイトオフセット |
| `byteLength` | `number` | 論理データ長（バイト） |
| `readOnly` | `boolean` | ゲスト側からの書き込みを禁止する場合 `true` |
| `sessionOwned` | `boolean` | ゲストセッション所有のリースの場合 `true`（`with` 終了時に自動解放対象） |

### `TensorRef`

| JSON キー | 型 | 説明 |
| --- | --- | --- |
| `blob` | `BlobRef` | バッキング共有メモリバッファ |
| `dtype` | `string` | 下記 13 種の標準要素型名 |
| `shape` | `number[]` | 各次元の要素数 |
| `byteStrides` | `number[]` | 各次元のバイトストライド（`elem_size` の整数倍、非負） |

### サポート `dtype` 一覧（DLPack 対応）

| `dtype` | バイト幅 | DLPack `code` | DLPack `bits` | NumPy `typestr` |
| --- | --- | --- | --- | --- |
| `bool` | 1 | `6` (`kDLBool`) | 8 | `\|b1` |
| `i8` | 1 | `0` (`kDLInt`) | 8 | `\|i1` |
| `i16` | 2 | `0` (`kDLInt`) | 16 | `<i2` |
| `i32` | 4 | `0` (`kDLInt`) | 32 | `<i4` |
| `i64` | 8 | `0` (`kDLInt`) | 64 | `<i8` |
| `u8` | 1 | `1` (`kDLUInt`) | 8 | `\|u1` |
| `u16` | 2 | `1` (`kDLUInt`) | 16 | `<u2` |
| `u32` | 4 | `1` (`kDLUInt`) | 32 | `<u4` |
| `u64` | 8 | `1` (`kDLUInt`) | 64 | `<u8` |
| `f16` | 2 | `2` (`kDLFloat`) | 16 | `<f2` |
| `bf16` | 2 | `4` (`kDLBfloat`) | 16 | `<u2` |
| `f32` | 4 | `2` (`kDLFloat`) | 32 | `<f4` |
| `f64` | 8 | `2` (`kDLFloat`) | 64 | `<f8` |

## エラーコード一覧

### JSON-RPC エラーコード

| コード | C# / Go / TS 定数 | Python 例外 | 意味 |
| --- | --- | --- | --- |
| `-32001` | `Unauthorized` | `VivariumAuthError` | ハンドシェイク未完了または認証トークン不一致 |
| `-32002` | `ValidationError` | `VivariumValidationError` / `<Type>Error` | バリデーション失敗または `throws` 型付きドメインエラー |
| `-32003` | `OperationCancelled` | `VivariumCancelledError` | 協調キャンセル（`$/cancelRequest` 等） |
| `-32004` | `TransactionAborted` | `VivariumTransactionError` | トランザクション失敗・ロールバック・ネスト違反・Batch 中 `query` |
| `-32005` | `SharedMemoryError` | `VivariumSharedMemoryError` | 共有メモリ確保・クォータ超過・所有権違反・DLPack 境界検証失敗 |
| `-32601` | `MethodNotFound` | `VivariumMethodNotFoundError` | 未知の RPC メソッド |
| `-32602` | `InvalidParams` | `VivariumInvalidParamsError` | 必須パラメータ欠落または型変換エラー |
| `-32603` | `InternalError` | `VivariumHostError` | ホスト内部の未処理エラー |

### C99 ABI ステータスコード (`vivarium_status_t`)

| 値 | 定数 | 意味 |
| --- | --- | --- |
| `0` | `VIVARIUM_OK` | 正常終了 |
| `1` | `VIVARIUM_ERR_INVALID_ARGUMENT` | null ポインタ、不正 UTF-8、範囲外引数 |
| `2` | `VIVARIUM_ERR_INVALID_STATE` | 現在のホスト状態で許可されない操作 |
| `3` | `VIVARIUM_ERR_UNAUTHORIZED` | 認証・セキュリティ検証失敗 |
| `4` | `VIVARIUM_ERR_NOT_FOUND` | 対象 ID が存在しない |
| `5` | `VIVARIUM_ERR_SHARED_MEMORY` | 共有メモリ確保・クォータ・DLPack 検証失敗 |
| `6` | `VIVARIUM_ERR_PYTHON_NOT_FOUND` | 利用可能な CPython が見つからない |
| `7` | `VIVARIUM_ERR_IO` | ファイルシステム / IPC I/O 失敗 |
| `8` | `VIVARIUM_ERR_INTERNAL` | 予期しない内部エラーまたは境界で捕捉されたパニック |

## 環境変数

| 環境変数 | 用途 |
| --- | --- |
| `<ENV_PREFIX>_PIPE` | 接続先 Named Pipe または Unix Domain Socket パス |
| `<ENV_PREFIX>_TOKEN` | 256-bit 認証トークン |
| `VIVARIUM_FFI_LIB` | Go バインディング（`bindings/go`）で読み込む `vivarium_ffi` 共有ライブラリの明示パス |
| `PYTHON` | 各言語サンプルやホストが優先利用する Python 実行ファイルパス |
