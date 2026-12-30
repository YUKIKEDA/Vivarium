---
sidebar_position: 6
---

# 内蔵スクリプトランナーで Python を監視実行する

ホストアプリケーションから Python スクリプトを子プロセスとして起動し、標準出力／標準エラーのリアルタイム取得・タイムアウト強制終了・キャンセルを行えます。

## 1. Python SDK を書き出す

各言語のコントラクト API は Python ゲスト SDK の出力関数（Rust: `contract.export_python_sdk`、C#: `StudioHandler.ExportPythonSdk`、C++20: `contract.export_python_sdk`、Go: `contract.ExportPythonSDK`、TS: `contract.exportPythonSdk`）を備えています。起動時にアプリのデータフォルダ等へ出力し、`sdk_directory` へ指定すると `PYTHONPATH` が自動設定されます。

```rust
contract.export_python_sdk(&sdk_dir)?;
```

## 2. `ScriptOptions` を構成して起動する

### Rust の例

```rust
use vivarium::{HostEvent, ScriptOptions};

let mut opts = ScriptOptions::new("plugins/demo.py");
opts.app_base_directory = Some(app_dir.clone());
opts.sdk_directory = Some(sdk_dir.clone());
opts.args = vec!["--mode".to_string(), "batch".to_string()];
opts.timeout_ms = 30_000;
opts.max_captured_output_bytes = 1024 * 1024;

let proc_id = host.spawn_script(opts)?;
```

`wait_event` ループで `HostEvent::ScriptOutput` と `HostEvent::ScriptExit` を受信します。

```rust
match ev {
    HostEvent::ScriptOutput { proc_id, is_stderr, line } => {
        if is_stderr {
            eprintln!("[py:{proc_id}] {line}");
        } else {
            println!("[py:{proc_id}] {line}");
        }
    }
    HostEvent::ScriptExit { proc_id, exit_code, timed_out, cancelled } => {
        println!("[py:{proc_id}] exit={exit_code} timed_out={timed_out} cancelled={cancelled}");
    }
    _ => {}
}
```

### C# の例（非同期実行 + コールバック + キャンセル）

```csharp
VivariumScriptResult result = await host.RunScriptAsync(
    new VivariumScriptOptions
    {
        ScriptPath = "plugins/demo.py",
        SdkDirectory = sdkDir,
        TimeoutMs = 30_000,
        OnOutput = line => Console.WriteLine($"{(line.IsStderr ? "[err]" : "[out]")} {line.Line}"),
    },
    cts.Token);
```

### C++20 の例（同期実行 + コールバック）

```cpp
vivarium::ScriptOptions opts;
opts.script_path = "plugins/demo.py";
opts.sdk_directory = sdk_dir.string();
opts.timeout_ms = 30000;
opts.on_output = [](bool is_stderr, const std::string& line) {
    (is_stderr ? std::cerr : std::cout) << line << '\n';
};
auto result = host.run_script(opts);
```

## 3. 実行中スクリプトの強制終了

ユーザーがキャンセルボタンを押した場合などは `host.kill_script(proc_id)`（C99 ABI: `vivarium_host_kill_script`）を呼び出します。Windows では Job Object、POSIX ではプロセスグループ単位で子孫プロセスごと終了させます。

## Python 実行ファイルの探索順序

`python_executable` を省略した場合、次の順でインタープリタを探します（C#: `VivariumPython.Resolve()`）。

1. 明示指定された `python_executable`
2. `app_base_directory` 配下の同梱 Python（`python/python.exe` または `python/bin/python3`）
3. `VIRTUAL_ENV` の仮想環境インタープリタ
4. `PATH` 上の `python3` / `python`（Windows Store エイリアスをスキップ）
5. 見つからない場合は `VIVARIUM_ERR_PYTHON_NOT_FOUND` を返却

## 環境変数の自動注入

ランナーは起動する Python プロセスに対し、次の環境変数を自動設定します。

- `<ENV_PREFIX>_PIPE`: 接続先 IPC エンドポイント
- `<ENV_PREFIX>_TOKEN`: 認証トークン
- `PYTHONPATH`: `sdk_directory` を先頭に追加
- `PYTHONUTF8=1`・`PYTHONNOUSERSITE=1`（および `PYTHONHOME` 隔離）
