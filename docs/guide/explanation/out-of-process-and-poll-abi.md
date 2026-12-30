---
sidebar_position: 1
---

# アウトオブプロセス分離と Poll ABI のアーキテクチャ

## なぜプロセスを分離するのか

デスクトップアプリや業務ツールへ Python を組み込む方法には、`libpython` を直接リンクする「インプロセス埋め込み」と、別プロセスとして通信する「アウトオブプロセス IPC」の 2 通りがあります。Vivarium は次の理由からアウトオブプロセス IPC に特化しています。

| 観点 | インプロセス埋め込み (`libpython`) | Vivarium（アウトオブプロセス IPC） |
| --- | --- | --- |
| **障害隔離** | C 拡張や Python 例外のセグフォでホスト全体がクラッシュ | プラグインプロセス終了だけで済み、ホストは稼働継続 |
| **並列性と GIL** | Python GIL がネイティブスレッドと競合 | ホストの UI / ワーカースレッドは GIL の影響を受けない |
| **依存・バージョン管理** | アプリ本体と Python ABI が強結合 | 隔離済み CPython 3.14 / 3.15 や外部 venv / Jupyter を自由に選択可能 |
| **外部ツール連携** | VS Code / Jupyter から実行中アプリへ触れにくい | 認証付き IPC に外部 Python セッションをそのまま接続可能 |
| **大容量データ転送** | メモリ直接参照できる | 双方向ゼロコピー共有メモリ（`BlobRef` / `TensorRef`・DLPack）で同等の帯域を確保 |

## セキュリティ境界

Vivarium はローカルユーザー間・他プロセス間での誤接続やなりすましを防ぐため、次の境界を標準で適用します。

- **認証トークン必須**: 起動ごとに暗号学的乱数による 256-bit トークンを生成し、接続直後の `rpc.handshake` で定数時間比較による検証を行います。未認証接続のまま `handshake_timeout_ms` が経過したソケットは自動切断します。
- **OS レベルのアクセス制限**:
  - Windows: Named Pipe および名前付き共有メモリに Owner DACL を設定します。
  - Linux / macOS: Unix Domain Socket と共有メモリ・セッションファイル保存ディレクトリを権限 `0700`（ファイルは `0600`）で作成します。
- **制御チャネルと標準出力の分離**: `stdio` を RPC に多重化しないため、プラグインや NumPy / C 拡張の `print()` / ログ出力が JSON-RPC フレームを破損しません。

## Poll 型 C99 ABI の仕組み

多くの言語バインディング（C# NativeAOT、Go `CGO_ENABLED=0`、Node.js / Electron）では、バックグラウンドのネイティブスレッドからホスト言語の関数ポインタを直接呼び出す「逆コールバック」が制約やクラッシュ要因になります。

Vivarium の C99 ABI（`vivarium_ffi`）は、順方向呼び出しと単一イベントキューのみで完結する **Poll 型モデル** を採用しています。

```mermaid
flowchart LR
    Py["Python ゲスト"] -->|"IPC"| Core["vivarium-core\n(イベントキュー)"]
    Core -->|"wakeup signal\n(Win32 Event / pipe fd)"| HostLoop["ホスト側イベントループ"]
    HostLoop -->|"vivarium_host_wait_event()"| Core
    HostLoop -->|"vivarium_host_reply_ok() / reply_err()"| Core
    HostLoop -->|"vivarium_host_report_progress()"| Core
```

- **GUI スレッドへの安全な統合**: `vivarium_host_get_wakeup_handle` が OS 待機可能なハンドルを返すため、WPF / WinUI / Qt / macOS RunLoop / Electron のイベントループに自然に統合できます。
- **パニック遮断**: すべての C ABI 境界は `catch_unwind` で保護されており、予期しない内部エラーでもホストプロセスを `abort` させず `VIVARIUM_ERR_INTERNAL` を返します。
- **Go / TypeScript での簡潔さ**: Go の `NewCallback` や TypeScript の `koffi.register` が不要になり、ランタイムの GC やスレッド制約と衝突しません。
