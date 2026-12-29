---
sidebar_position: 3
---

# VS Code や Jupyter から接続する

起動中のホストアプリケーションに対し、VS Code や Jupyter Notebook など外部の Python プロセスからパイプ名や認証トークンを意識せずに接続する手順です。

## 1. ホスト側でセッションディスカバリを有効にする

`VivariumHostOptions.EnableSessionDiscovery` は既定で `true` です。`WindowTitle` を設定しておくと、複数ウィンドウを同時起動している場合でもタイトル部分一致で接続先を選べます。

```csharp
await using var host = new VivariumHost(
    router,
    bridge,
    new VivariumHostOptions
    {
        WindowTitle = "Case42 - MyApp",
        EnableSessionDiscovery = true, // 既定値
    });
await host.StartAsync();
```

セッション情報は以下のディレクトリに `<pid>_<instanceId>.json` としてアトミックに書き出されます（Unix ではディレクトリ `0700`・ファイル `0600` で作成）。

| OS | 既定の保存先 |
| --- | --- |
| Windows | `%LOCALAPPDATA%\<AppFolderName>\sessions\` |
| Linux / macOS | `$XDG_RUNTIME_DIR/<AppFolderName>/sessions/`（未設定時は `/tmp/vivarium-<user>/<AppFolderName>/sessions/`） |

## 2. 生成された Python SDK を開発環境に取り込む

`router.ExportPythonSdk(sdkRoot)` は、パッケージ本体 `<packageName>/` と同時に **`pyproject.toml`** を `<sdkRoot>/` に出力します。外部の VS Code や Jupyter から使う場合は、次のいずれかを選びます。

### 方法 A: `pip` / `uv` で仮想環境へインストールする（推奨）

```bash
pip install -e "<sdkRoot>"
# または
uv pip install -e "<sdkRoot>"
```

### 方法 B: VS Code の `.vscode/settings.json` で参照する（インストール不要）

```json
{
  "python.analysis.extraPaths": ["C:/path/to/python_sdk"],
  "terminal.integrated.env.windows": {
    "PYTHONPATH": "C:/path/to/python_sdk"
  }
}
```

### 方法 C: Jupyter Notebook で `sys.path` に追加する

```python
import sys
sys.path.insert(0, r"C:\path\to\python_sdk")
import my_app
```

アプリ配布側がワークスペースを自動初期化する方法は [デスクトップアプリでの Python 環境と SDK の配布設計](distribute-python-env-and-sdk.md) を参照してください。

## 3. Python から接続する

`connect()` は以下の優先順位で接続先を自動解決します（`resolve_connection`）。

1. 明示引数 `endpoint` と `token` が両方指定されていればそれを使用
2. `pid` / `window_title` / `session_base_dir` が未指定のとき、環境変数 `<ENV_PREFIX>_STDIO=1` または `<ENV_PREFIX>_PIPE` + `<ENV_PREFIX>_TOKEN` を使用
3. セッション JSON ファイルを走査し、PID 生存・プロセス起動時刻照合・（Unix 時）ソケットファイル存在確認を通過したセッションを起動時刻が新しい順に選択

```mermaid
flowchart TD
  Start["my_app.connect(...) 呼び出し"]
  Explicit{"endpoint と token を明示指定?"}
  Connect["指定エンドポイントへ接続 + rpc.handshake"]
  HasFilter{"pid / window_title / session_base_dir 指定あり?"}
  EnvCheck{"環境変数 _STDIO=1 または _PIPE + _TOKEN あり?"}
  EnvConnect["環境変数のパイプまたは stdio で接続"]
  Scan["sessions/*.json を走査"]
  Validate["生存確認 (PID 生存 + 起動時刻照合 + Unix ソケット存在) & フィルタ適用"]
  Found{"一致セッションあり?"}
  PickNewest["起動時刻が最新のセッションへ接続 + rpc.handshake"]
  Err["VivariumDiscoveryError を送出"]

  Start --> Explicit
  Explicit -->|Yes| Connect
  Explicit -->|No| HasFilter
  HasFilter -->|No| EnvCheck
  HasFilter -->|Yes| Scan
  EnvCheck -->|Yes| EnvConnect
  EnvCheck -->|No| Scan
  Scan --> Validate --> Found
  Found -->|Yes| PickNewest
  Found -->|No| Err
```

```python
import my_app

# 起動中のセッション一覧を確認する
for s in my_app.list_sessions():
    print(s.pid, s.window_title, s.started_at_utc, s.endpoint)

# 最新セッションへ自動接続
with my_app.connect() as app:
    print(app.ping())

# ウィンドウタイトル部分一致または PID で接続先を絞り込む
with my_app.connect(window_title="Case42") as app:
    print(app.ping())

with my_app.connect(pid=12345) as app:
    print(app.ping())
```

### Jupyter / `asyncio` 環境での非同期接続

通常の `connect()` と `AppClient` は同期トランスポート（`SyncRpcTransport`）を使うため、呼び出し中は現在のスレッドをブロックします。Jupyter の非同期セルや `asyncio` アプリケーションでは、生成済みの `connect_async()` と `AsyncAppClient` を使用します。

```python
import my_app

# Jupyter のトップレベル await セルまたは async def 内で利用
async with await my_app.connect_async() as app:
    info = await app.ping()
    async with app.transaction("Async batch"):
        # void コマンドはメモリ上でバッファリングされ、ブロック終了時に一括送信されます
        pass
    print(info)
```

`AsyncBaseVivariumClient` は内部の `SyncRpcTransport` 呼び出しを `asyncio.Lock` と `asyncio.to_thread()` で直列化・オフロードします。外部依存は不要で、Windows Named Pipe・Unix Domain Socket・`stdio` のいずれでも動作し、アイドル時に常駐スレッドを保持しません。

## 4. テスト等でセッションディレクトリを隔離する

自動テストやサンドボックス環境では、C# 側の `VivariumHostOptions.SessionDiscoveryBaseDirectory` と Python 側の `session_base_dir` 引数に同じ一時ディレクトリを渡すと、他プロセスと干渉せずにディスカバリできます。

```python
sessions = my_app.list_sessions(session_base_dir="./tmp_sessions")
with my_app.connect(session_base_dir="./tmp_sessions") as app:
    print(app.ping())
```

## トラブルシューティング

- `VivariumDiscoveryError` が送出される場合: ホストが起動していないか、`EnableSessionDiscovery = false` になっているか、フィルタ（`pid` / `window_title`）が一致していません。
- 古いセッション JSON が残っている場合: ホスト起動時の `VivariumSessionRegistry.RegisterSession` が死んだ PID や PID 再利用済みのファイルを自動削除します。Python 側の `discover_sessions()` も同様に除外します。
