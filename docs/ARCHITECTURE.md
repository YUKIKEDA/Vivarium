# Vivarium アーキテクチャ・ワイヤプロトコル仕様 (v1.0)

## 1. 全体構造とスレッド境界

Vivarium はホストプロセス（.NET / C++）とユーザースクリプト（CPython）を OS プロセス境界で分離し、LSP 互換の `Content-Length` フレーミング上の **JSON-RPC 2.0** と **OS 共有メモリ (`TensorRef`)** を組み合わせて通信します。

* **受信・フレーミング層 (`VivariumHost`)**: バックグラウンド I/O スレッドでフレームを読み取り、`rpc.handshake` トークン認証および `$/cancelRequest` キャンセル通知を即時処理します。
* **実行キューと UI スレッド同期**: 認証済みの各セッションは単一リーダーの FIFO `Channel` を持ち、リクエスト順序を厳密に保ちます。`VivariumHostOptions.DispatcherScheduler` が指定されている場合、`IVivariumDispatcherBridge` への呼び出しはすべてそのスケジューラ（UI メインスレッド等）上で実行されます。
* **書き込み排他制御**: 各セッションの送信ストリームは `SemaphoreSlim(1, 1)` で保護され、RPC レスポンスと非同期イベント通知（`rpc.event`）のバイト列が混線しないことを保証します。

## 2. トランスポートとセキュリティ境界

| 環境・モード | トランスポート | アクセス制限・認証 |
| :--- | :--- | :--- |
| Windows | Named Pipe (`\\.\pipe\vivarium_<pkg>_<pid>_<id>`) | 現在ログオンユーザーの SID のみに `PipeAccessRights.FullControl` ACL を設定 ＋ 256-bit トークン定数時間比較 |
| Linux / macOS | Unix Domain Socket (`$XDG_RUNTIME_DIR/vivarium/...` または `/tmp/viv-<user>/...`) | ディレクトリ `0700`・ソケットファイル `0600` パーミッション ＋ 256-bit トークン定数時間比較 |
| 内蔵 `stdio` | 標準入出力ストリーム (`RunStreamSessionAsync`) | 親プロセス直結パイプ（任意で `rpc.handshake` 併用可） |

## 3. システム予約 RPC メソッド一覧

* `rpc.handshake`: `{ "protocolVersion": "1.0", "token": "<hex>", "clientName": "...", "clientPid": 1234 }`
  * 接続直後の最初の呼び出しとして必須。失敗または未実行時の他メソッド呼び出しは `-32001` を返して即時切断します。
* `rpc.ping`: ホスト生存確認と PID・ウィンドウタイトルの取得。
* `rpc.schema`: ホストに埋め込まれた `vivarium.schema.json` を返却。
* `rpc.batch_transaction`: `{ "label": "...", "commands": [{ "method": "...", "params": {...} }] }`
  * `BeginTransactionAsync(label)` スコープ内で順次ディスパッチし、全件成功時に `CommitAsync` を呼びます。途中で失敗した場合はコミットせず `DisposeAsync` でロールバックし、`-32004` を返します。
* `rpc.tx.begin` / `rpc.tx.commit` / `rpc.tx.rollback`: クエリを途中に挟む対話型トランザクション制御。セッション切断時に未コミットのトランザクションがあれば自動ロールバックされます。
* `rpc.shm.release`: `{ "leaseId": "..." }` 共有メモリリースの明示解放。セッション切断時にもそのセッションに紐づくリースは自動回収されます。
* `$/cancelRequest`: `{ "id": 42 }` 実行中のリクエストに紐づく `CancellationTokenSource` を即時キャンセルします（エラーコード `-32003`）。
* `rpc.event`（ホスト → クライアント通知）: `{ "topic": "scene.object_created", "payload": {...} }`。

## 4. 共有メモリ `TensorRef` 仕様

| `dtype` コード | 要素サイズ | C# / C++ 対応型 | Python `memoryview` 形式 | NumPy `dtype` |
| :--- | :--- | :--- | :--- | :--- |
| `u8` | 1 byte | `byte` / `uint8_t` | `B` | `\|u1` |
| `u16` | 2 bytes | `ushort` / `uint16_t` | `H` | `<u2` |
| `i32` | 4 bytes | `int` / `int32_t` | `i` | `<i4` |
| `i64` | 8 bytes | `long` / `int64_t` | `q` | `<i8` |
| `f32` | 4 bytes | `float` / `float` | `f` | `<f4` |
| `f64` | 8 bytes | `double` / `double` | `d` | `<f8` |

* Windows では既定でページファイルバックドの Named Mapping（`mapKind: "win_named"`, `Local\vivarium_shm_<pid>_<leaseId>`）を使用し、ディスク I/O を一切発生させません。
* Linux では既定でインメモリ `tmpfs` である `/dev/shm/vivarium-<user>/` 上の `0600` ファイルマッピング（`mapKind: "file"`）を使用します。
* C# 側では `VivariumMemoryLease.AsSpan<T>()` および C++ FFI へそのまま渡せる `VivariumMemoryLease.NativePointer`（`nint`）を提供します。

## 5. 中間スキーマ (`vivarium.schema.json`) と C++ ホスト対応

`Vivarium.Generator`（Roslyn）は C# コードから `VivariumSchema`（JSON 形式）を構築し、C# バイナリ内に埋め込みます。Python 側の `vivarium_codegen` CLI はこの JSON のみを入力として Python SDK パッケージ一式を生成できるため、C++ 単体ホスト（`vivarium-cpp`）を実装する際も同じスキーマ JSON を出力するだけで Python SDK 生成基盤とランタイムを 100% 共有できます。
