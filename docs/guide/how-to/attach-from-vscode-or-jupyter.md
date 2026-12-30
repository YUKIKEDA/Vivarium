---
sidebar_position: 8
---

# 起動中のアプリへ VS Code や Jupyter から接続する

内蔵ランナーから起動したスクリプトだけでなく、起動中のデスクトップアプリに対して VS Code の Python デバッガや Jupyter Notebook から対話的に接続できます。

## 1. ホスト側でセッションディスカバリを有効にする

ホスト設定で `enable_session_discovery` を有効にし、複数ウィンドウを識別できるよう `window_title` を設定します。

### Rust

```rust
let mut cfg = HostConfig::new(String::new());
cfg.enable_session_discovery = true;
cfg.window_title = "ProjectA - MyStudio".to_string();
let host = contract.create_host(cfg)?;
```

### C#

```csharp
var options = new VivariumHostOptions
{
    EnableSessionDiscovery = true,
    WindowTitle = "ProjectA - MyStudio",
};
```

### C++20 / Go / TypeScript

- C++20: `opts.enable_session_discovery = true; opts.window_title = "ProjectA - MyStudio";`
- Go: `&vivarium.HostOptions{EnableSessionDiscovery: true, WindowTitle: "ProjectA - MyStudio"}`
- TypeScript: `{ enableSessionDiscovery: true, windowTitle: "ProjectA - MyStudio" }`

セッションメタデータ（`<pid>_<instanceId>.json`）は、次の OS 別ディレクトリへ権限 `0700`（ファイル `0600`）で書き出されます。

| OS | 保存先 |
| --- | --- |
| Windows | `%LOCALAPPDATA%\Vivarium\sessions\<app_folder>\` |
| Linux | `$XDG_RUNTIME_DIR/vivarium/sessions/<app_folder>/`（未設定時は `/tmp/vivarium-<uid>/sessions/<app_folder>/`） |
| macOS | `$XDG_RUNTIME_DIR/vivarium/sessions/<app_folder>/` または `/tmp/vivarium-<uid>/sessions/<app_folder>/` |

## 2. 外部 Python / VS Code から接続する

生成された Python SDK を `PYTHONPATH` または `pip install` で読み込める状態にして、`connect()` を呼び出します。

```python
import studio

# 起動中ホストを自動検出して接続
with studio.connect() as app:
    print(app.ping())
    notes = app.note.list()
    print(notes)
```

複数ウィンドウが起動している場合は、`window_title` や `pid` フィルタで対象ホストを絞り込めます。フィルタを指定した場合は継承された `<ENV_PREFIX>_PIPE` / `<ENV_PREFIX>_TOKEN` 環境変数を使わず、ライブセッション JSON を直接探索します。

```python
import studio

sessions = studio.list_sessions(window_title="ProjectA")
for s in sessions:
    print(s["pid"], s.get("windowTitle"), s["endpoint"])

with studio.connect(window_title="ProjectA") as app:
    print(app.ping())
```

## 3. Jupyter Notebook（`asyncio`）から接続する

Jupyter はイベントループが既に稼働しているため、`await connect_async()` を利用すると快適に対話操作できます。

```python
import studio

app = await studio.connect_async()
try:
    notes = await app.note.list()
    display(notes)
finally:
    await app.close()
```

終了済みホストの古いセッション JSON は `list_sessions()` / `discover_sessions()` 実行時の PID 生存確認で自動的に除外されます。
