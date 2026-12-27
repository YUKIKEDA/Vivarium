---
sidebar_position: 2
---

# Python SDK と Codegen CLI

自動生成される Python パッケージは標準ライブラリのみで動作し（`as_numpy()` / `copy_to_numpy()` 実行時のみ `numpy` を動的 import）、PEP 561（`py.typed`）および `.pyi` スタブを含みます。

ソースコードの docstring と型アノテーションから自動生成された完全な API 一覧は以下を参照してください:

- [vivarium_sdk_core (自動生成)](api/python-sdk-core.md)
- [vivarium_codegen (自動生成)](api/python-codegen.md)

## 自動生成パッケージのエクスポート

| シンボル | 役割 |
| --- | --- |
| `PACKAGE_NAME`, `ENV_PREFIX`, `APP_FOLDER_NAME` | ホストのパッケージ名・環境変数接頭辞・探索フォルダ名 |
| `connect(*, endpoint=None, token=None, pid=None, window_title=None, session_base_dir=None) -> AppClient` | 環境変数またはセッション探索から自動接続して `AppClient` を返却 |
| `list_sessions(*, pid=None, window_title=None, session_base_dir=None) -> list[SessionRecord]` | 生存中のホストセッション一覧を新しい順で返却 |
| `AppClient` | `BaseVivariumClient` を継承し、`<namespace>` 属性として各 `<Ns>Namespace` を公開 |
| `<Dto>`（`@dataclass(frozen=True, slots=True)`） | `to_wire()` / `from_wire(raw)` を持つイミュータブル DTO |
| `<Enum>`（`IntEnum`） | C# Enum のメンバー名と整数値を保持 |

## `vivarium_sdk_core`

### `BaseVivariumClient`

- `host_info: dict[str, Any]` — ハンドシェイク時に取得したホスト情報
- `ping() -> dict[str, Any]` — `rpc.ping` による生存確認
- `get_schema() -> dict[str, Any]` — `rpc.schema` からスキーマ JSON を取得
- `transaction(label="Python Transaction", *, interactive=False) -> TransactionScope` — バッチ／対話型トランザクションを開く
- `open_tensor(ref: TensorRef, *, auto_release=True) -> SharedTensor` — 共有メモリをゼロコピーでマップ
- `release_tensor(lease_id: str) -> bool` — `rpc.shm.release` を明示呼び出し
- `add_event_listener(callback)` — `rpc.event` 受信コールバックを登録
- `drain_events(topic=None) -> list[VivariumEventMessage]` — キュー内イベントを取り出し
- `wait_for_event(topic=None, *, timeout=5.0) -> VivariumEventMessage` — タイムアウト付きイベント待機
- `close()` — 接続をクローズ（`with` 文対応）

### `SyncRpcTransport`

- `connect_endpoint(endpoint, token, *, client_name="python-sdk")` — Windows Named Pipe / Unix Socket 接続＋認証
- `connect_stdio(token=None, *, reader=None, writer=None, client_name="python-stdio", redirect_stdout_to_stderr=True)` — `stdio` 接続（既定で `print()` を `stderr` へ退避し `close()` 時に復元）
- `call(method, params=None) -> Any` — JSON-RPC リクエスト送信・応答待機
- `notify(method, params=None) -> None` — 一方向通知送信
- `send_cancel(request_id: int) -> None` — `$/cancelRequest` 送信
- `wait_for_event(topic=None, *, timeout=5.0)` — バッファ付き・全トランスポート対応のタイムアウト待機
- `drain_events(topic=None)` / `add_event_listener(callback)` / `close()`

### `TransactionScope` / `SharedTensor` / `TensorRef` / `SessionRecord`

- `TransactionScope`: `label`, `interactive`, `executed_count`（バッチ完了時に反映）
- `SharedTensor`: `ref`, `as_memoryview()`, `as_numpy()`, `copy_to_numpy()`, `flush()`, `close(release_host_lease=True)`
- `TensorRef`: `lease_id`, `map_kind`, `map_path`, `offset_bytes`, `byte_length`, `dtype`, `shape`, `read_only`, `element_count`, `to_wire()`, `from_wire(raw)`
- `SessionRecord`: `pid`, `instance_id`, `package_name`, `transport`, `endpoint`, `token`, `window_title`, `started_at_utc`
- `VivariumEventMessage`: `topic`, `payload`

### 例外クラス階層

- `VivariumError(RuntimeError)`
  - `VivariumDiscoveryError`
  - `VivariumRpcError(code, message)`（属性: `code`, `rpc_message`）
    - `VivariumAuthError`（`-32001`）
    - `VivariumValidationError`（`-32002`）
    - `VivariumCancelledError`（`-32003`）
    - `VivariumTransactionError`（`-32004`）
    - `VivariumSharedMemoryError`（`-32005`）
    - `VivariumMethodNotFoundError`（`-32601`）
    - `VivariumInvalidParamsError`（`-32602`）
    - `VivariumHostError`（`-32603`）

## `vivarium_codegen`

Python API:

- `emit_python_sdk_from_file(schema_path, output_dir) -> Path`
- `emit_python_sdk(schema: dict[str, Any], output_dir) -> Path`

CLI（`vivarium-codegen` または `python -m vivarium_codegen`）:

| オプション | 必須 | 説明 |
| --- | --- | --- |
| `--schema` | はい | 入力 `vivarium.schema.json` のパス |
| `--out` | はい | 出力親ディレクトリ（`<out>/<packageName>/` を生成） |
