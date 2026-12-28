---
sidebar_position: 1
---

# 内蔵スクリプトランナーを組み込む

アプリケーション内からユーザーの Python スクリプトを子プロセスとして実行し、標準出力／標準エラーをリアルタイムに取得しながらタイムアウトやキャンセルで安全に停止する手順です。

## `VivariumProcessSupervisor.RunScriptAsync` を使う

`VivariumHost.StartAsync()` の完了後、`VivariumProcessSupervisor.RunScriptAsync(...)` を呼び出します。パイプ名と 256-bit 認証トークンは環境変数（`<ENV_PREFIX>_PIPE`, `<ENV_PREFIX>_TOKEN`）経由で子プロセスに自動注入されます。

```mermaid
sequenceDiagram
  participant App as .NET アプリ
  participant Sup as VivariumProcessSupervisor
  participant Host as VivariumHost
  participant Py as 子 Python プロセス

  App->>Sup: RunScriptAsync(host, scriptPath, timeout, onOutput, ct)
  Sup->>Py: 環境変数 (_PIPE, _TOKEN, PYTHONPATH) を注入して python -u 起動
  Py->>Host: connect() + rpc.handshake 認証
  Host-->>Py: 認証完了
  Py->>Host: JSON-RPC Command / Query 呼び出し
  Py-->>Sup: stdout / stderr 行出力
  Sup-->>App: onOutput コールバック (リアルタイム通知)

  alt 正常終了
    Py-->>Sup: プロセス終了 (ExitCode)
    Sup-->>App: VivariumProcessResult (ExitCode)
  else タイムアウトまたはキャンセル
    Sup->>Py: Kill(entireProcessTree: true)
    Host->>Host: セッション切断検知 -> 共有メモリリースと未コミット TX を自動回収
    Sup-->>App: VivariumProcessResult (TimedOut / WasCancelled)
  end
```

```csharp
using Vivarium.Runtime;
using Vivarium.Runtime.Supervision;

string sdkDir = router.ExportPythonSdk("./python_sdk");

VivariumProcessResult result = await VivariumProcessSupervisor.RunScriptAsync(
    host,
    scriptPath: "./plugins/user_script.py",
    pythonExecutable: null, // null の場合は VivariumPythonLocator が自動解決
    sdkDirectory: sdkDir,
    arguments: ["--iterations", "10"],
    timeout: TimeSpan.FromSeconds(30),
    onOutput: output =>
    {
        if (output.IsError)
        {
            Console.Error.WriteLine($"[py:err] {output.Line}");
        }
        else
        {
            Console.WriteLine($"[py:out] {output.Line}");
        }
    },
    ct: cancellationToken);

if (result.TimedOut)
{
    Console.WriteLine("タイムアウトしたためプロセスツリーを強制終了しました。");
}
else if (result.WasCancelled)
{
    Console.WriteLine("キャンセルされたためプロセスツリーを強制終了しました。");
}
else
{
    Console.WriteLine($"終了コード: {result.ExitCode}");
}
```

## インタープリタの自動解決順位

`pythonExecutable` を `null` または空白にした場合、`VivariumProcessSupervisor.RunScriptAsync` は `VivariumPythonLocator.Resolve()` を呼び出して以下の順で実行ファイルを探します。

1. `preferredPath`（明示指定時。存在しない・無効なエイリアスの場合はフォールバックせず `VivariumPythonNotFoundException` を送出）
2. アプリ同梱ポータブル Python（`<AppBaseDirectory>/python/python.exe`、Unix は `bin/python3` → `bin/python`）
3. `VIRTUAL_ENV` 環境変数が指す仮想環境（Windows は `Scripts\python.exe`、Unix は `bin/python3` → `bin/python`）
4. `PATH` 上の `python.exe`（Windows）/ `python3` → `python`（Unix）。Windows では `\Microsoft\WindowsApps\` 配下・0 バイトダミー・未解決 App Execution Alias を除外します。

## 注入される環境変数と安全機構

| 環境変数 | 内容 |
| --- | --- |
| `<ENV_PREFIX>_PIPE` | `host.Endpoint`（Windows Named Pipe または Unix Domain Socket パス） |
| `<ENV_PREFIX>_TOKEN` | `host.AuthToken`（256-bit ランダム認証トークン） |
| `PYTHONUNBUFFERED` | `"1"`（バッファリングなし） |
| `PYTHONUTF8` | `"1"`（UTF-8 モード有効） |
| `PYTHONPATH` | `sdkDirectory` 指定時に先頭へ追加（既存値は `Path.PathSeparator` で保持） |
| `PYTHONNOUSERSITE` | 同梱 Python 解決時のみ `"1"` を設定（併せて `PYTHONHOME` を削除してホスト環境から隔離） |

- 子プロセスは `-u` 付きで起動され、標準出力／標準エラーは UTF-8 で非同期に読み取られます。
- `timeout` 超過または `ct` キャンセル時は、`process.Kill(entireProcessTree: true)` で子・孫プロセスごと強制終了します。
- 強制終了後に残った共有メモリリースや未コミットの対話型トランザクションは、`VivariumHost` のセッション切断クリーンアップが自動回収します。詳細は [共有メモリの所有権モデルとトランザクション設計](../explanation/shared-memory-and-transactions.md) を参照してください。

## 関連リンク

- `VivariumProcessSupervisor` / `VivariumProcessResult` のシグネチャ: [Vivarium.Runtime API リファレンス](../reference/api/csharp-runtime.md)
- デスクトップアプリ（`samples/Vivarium.DesktopSample`）への組み込みと配布設計: [デスクトップアプリでの Python 環境と SDK の配布設計](distribute-python-env-and-sdk.md)
