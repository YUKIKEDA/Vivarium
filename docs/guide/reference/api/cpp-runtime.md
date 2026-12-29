---
sidebar_position: 5
sidebar_label: vivarium_cpp
---

# vivarium_cpp API リファレンス

`cpp/include/vivarium/` が提供する C++20 ホストライブラリの公開 API 一覧です。すべてのヘッダは `<vivarium/vivarium.hpp>` から一括インクルードできます。

## ヘッダ構成

| ヘッダ | 主な役割 |
| --- | --- |
| `<vivarium/errors.hpp>` | `error_codes` 定数と `RpcException` 派生例外 |
| `<vivarium/json.hpp>` | 外部依存ゼロの RFC 8259 JSON パーサー・シリアライザー |
| `<vivarium/tensor_ref.hpp>` | `TensorRef` 記述子とバイト長オーバーフロー検証 |
| `<vivarium/schema.hpp>` | 中間スキーマ構造体と識別子変換ユーティリティ |
| `<vivarium/dispatcher.hpp>` | `CancellationSource`、`CancellationToken`、`ITransactionScope`、`IDispatcherScheduler` |
| `<vivarium/contract.hpp>` | `TypeCodec<T>`、`VIVARIUM_ENUM`、`VIVARIUM_DTO`、`ContractBuilder`、`TypedContractBuilder<TApp>` |
| `<vivarium/sdk_emitter.hpp>` | Python SDK 出力関数 `export_python_sdk` |
| `<vivarium/shared_memory.hpp>` | `MemoryLease`、`LeasePin`、`SharedMemoryArena` |
| `<vivarium/discovery.hpp>` | `SessionInfo` と `SessionRegistry` |
| `<vivarium/supervision.hpp>` | `PythonLocator`、`ProcessSupervisor`、`ScriptRunOptions`、`ProcessResult` |
| `<vivarium/host.hpp>` | `VivariumHostOptions`、`VivariumHost` |

## 契約登録とマクロ

| シンボル | 説明 |
| --- | --- |
| `VIVARIUM_ENUM(EnumType, Summary, ...)` | 列挙型と `VIVARIUM_ENUM_VALUE` の組を `TypeCodec<EnumType>` に登録します。 |
| `VIVARIUM_DTO(DtoType, Summary, ...)` | 1 個以上のフィールドを持つ構造体を `vivarium::field(...)` で登録します。 |
| `VIVARIUM_EMPTY_DTO(DtoType, Summary)` | フィールドを持たないコマンド・クエリ構造体を登録します。 |
| `vivarium::field(name, member_ptr, ...)` | 必須フィールド、既定値付きフィールド、または `std::nullopt` 既定フィールドを記述します。 |
| `ContractBuilder` | ラムダまたは関数オブジェクトでコマンド・クエリ・イベント・トランザクションファクトリを登録します。 |
| `TypedContractBuilder<TApp>` | `execute_command`、`execute_query`、`begin_transaction` を持つ CQRS クラスを直接バインドします。 |
| `Contract` | ビルド済みスキーマ JSON、RPC ディスパッチテーブル、イベントエンコーダを保持します。 |

## ホストとオプション

### `VivariumHostOptions`

| フィールド | 型 | 既定値 | 説明 |
| --- | --- | --- | --- |
| `custom_endpoint` | `std::optional<std::string>` | 空 | カスタム Named Pipe 名または Unix Domain Socket パス |
| `custom_auth_token` | `std::optional<std::string>` | 空 | 256-bit 認証トークンの明示指定（空の場合は暗号学的乱数で生成） |
| `window_title` | `std::optional<std::string>` | 空 | セッション探索 JSON に記録するウィンドウ／ドキュメントタイトル |
| `enable_session_discovery` | `bool` | `true` | 外部アタッチ用セッション JSON を出力するかどうか |
| `session_discovery_base_directory` | `std::string` | 空 | セッション探索ディレクトリの基底パス上書き |
| `shared_memory_directory` | `std::string` | 空 | ファイルバックド共有メモリ配置先の上書き |
| `dispatcher_scheduler` | `IDispatcherScheduler*` | `nullptr` | コマンド・クエリ・トランザクション境界を実行するスレッドスケジューラ |
| `max_frame_bytes` | `std::size_t` | `64 MiB` | LSP フレーム本文の最大バイト数 |
| `max_pending_requests_per_session` | `std::size_t` | `128` | セッションあたりの保留リクエスト FIFO 上限 |
| `interactive_transaction_timeout` | `std::optional<std::chrono::milliseconds>` | `30s` | 対話型トランザクションのアイドルタイムアウト |

### `VivariumHost`

| メソッド | 説明 |
| --- | --- |
| `start()` | IPC リスナーを起動し、必要に応じてセッション探索 JSON を原子的に書き込みます。 |
| `stop()` | リスナーと全セッションを停止し、未コミットのトランザクションをロールバックして共有メモリを解放します。 |
| `run_stream_session(stream, require_handshake, ct)` | 任意の `IByteStream` 上で単一 RPC セッションを実行します。 |
| `run_script(...)` | 現在のホストへ接続する子 Python プロセスを監視付きで起動します。 |
| `publish_event<TEvent>(topic, payload)` | 認証済みの全クライアントセッションへ `rpc.event` 通知を送信します。 |

## 共有メモリ・探索・プロセス監視

| 型・名前空間 | 主な API |
| --- | --- |
| `SharedMemoryArena` | `allocate(dtype, shape, client_read_only, owner_session_id)`、`create_from_span<T>(...)`、`try_get_lease(id)`、`release(id)`、`release_for_session(id, session_id)`、`release_session_leases(session_id)` |
| `MemoryLease` | `descriptor()`、`owner_session_id()`、`pin()`、`flush()`、`dispose()` |
| `MemoryLease::LeasePin` | `data()`、`size_bytes()`、`byte_span()`、`span<T>()` |
| `SessionRegistry` | `get_session_directory(...)`、`register_session(...)`、`discover_sessions(...)`、`purge_stale_sessions(...)`、`is_process_alive(pid)`、`get_process_start_time_utc_seconds(pid)` |
| `PythonLocator` | `resolve(preferred_path, app_base_dir)`、`try_resolve(...)`、`is_bundled_executable_path(...)` |
| `ProcessSupervisor` | `run_script(options)` |
