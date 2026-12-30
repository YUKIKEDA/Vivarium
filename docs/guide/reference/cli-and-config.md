---
sidebar_position: 1
---

# `vivarium` CLI とホスト設定リファレンス

## `vivarium` CLI サブコマンド

`cargo run -p vivarium-cli -- <subcommand>` またはビルド済み `vivarium` バイナリから実行します。

### `schema check`

ホスト契約が出力した正規化 `SchemaIr` JSON（`schemaVersion: "0.1"`）を検証します。型参照不整合・重複識別子・予約プレフィックス・値型循環がある場合は非ゼロ終了します。

```bash
vivarium schema check --ir path/to/schema.ir.json
```

| オプション | 説明 |
| --- | --- |
| `--ir <path>` | 正規化 `SchemaIr` JSON ファイルのパス（必須） |

### `python export-sdk`

正規化 `SchemaIr` JSON から外部 PyPI 依存ゼロの Python ゲスト SDK（`<package_name>/` と `pyproject.toml`）を生成します。

```bash
vivarium python export-sdk --ir path/to/schema.ir.json --out ./sdk_out
```

| オプション | 説明 |
| --- | --- |
| `--ir <path>` | 正規化 `SchemaIr` JSON ファイルのパス（必須） |
| `--out <dir>` | `<package_name>/` を出力するディレクトリ（必須） |

### `python bundle`

SHA-256 固定マニフェストから隔離済み CPython ランタイムを取得・展開し、必要に応じて `pip install` と `.vivarium-stamp.json` による冪等キャッシュを行います。

```bash
vivarium python bundle \
  --output-dir ./dist/runtime \
  --version 3.14.11 \
  --cache-dir ./cache/python
```

| オプション | 既定値 | 説明 |
| --- | --- | --- |
| `--output-dir <dir>` | （必須） | バンドル配置先の親ディレクトリ |
| `--output-subdir <name>` | `python` | `output-dir` 配下に作成するサブディレクトリ名 |
| `--version <ver>` | `3.14.11` | CPython バージョン（`3.14`, `3.15` の短縮指定可） |
| `--distribution <kind>` | 環境に応じて自動選択 | `embed`（Windows のみ・`pip` なし）または `standalone` |
| `--rid <rid>` | 実行環境から自動検出 | `win-x64`, `win-arm64`, `linux-x64`, `linux-arm64`, `osx-x64`, `osx-arm64` |
| `--cache-dir <dir>` | OS 別ユーザーキャッシュ | アーカイブキャッシュ保存先 |
| `--archive-path <file>` | なし | ダウンロードの代わりにローカルアーカイブを使用 |
| `--archive-url <url>` | マニフェスト値 | カスタムアーカイブ URL |
| `--archive-sha256 <hex>` | マニフェスト値 | SHA-256 検証ダイジェスト |
| `--package <spec>` | なし | インストールする pip 要件（複数回指定可） |
| `--requirements <file>` | なし | インストールする `requirements.txt` |
| `--wheelhouse <dir>` | なし | `--find-links` へ渡すローカル wheel ディレクトリ |
| `--offline` | `false` | ネットワークアクセスを禁止しキャッシュ・ローカル資産のみ使用 |

---

## ホストランタイム設定（`HostConfig` / 各言語 Options）

各言語の契約ビルダーから `create_host` / `CreateHost` / `make_host` / `NewHost` / `createHost` を呼ぶ際に、以下の実行時オプションを指定できます。

| 項目（Rust `HostConfig` 名） | 説明 |
| --- | --- |
| `custom_endpoint` | IPC エンドポイントパスを明示指定（空の場合は自動生成） |
| `custom_auth_token` | 256-bit 認証トークンを明示指定（空の場合は暗号論的乱数で生成） |
| `window_title` | セッション探索 JSON に記録する識別用タイトル |
| `enable_session_discovery` | 外部 VS Code / Jupyter アタッチ用のセッション探索ファイル書き出しを有効化 |
| `session_discovery_base_dir` | セッション探索ディレクトリの上書き（テスト・ポータブル配置向け） |
| `shared_memory_dir` | 共有メモリバッキングファイルの配置ディレクトリ上書き |
| `xdg_runtime_dir` | Unix 環境での `XDG_RUNTIME_DIR` ソケット配置ディレクトリ上書き |
| `max_frame_bytes` | 1 フレームあたりの最大 JSON-RPC ペイロードバイト数（0 は既定値 64 MiB） |
| `max_concurrent_sessions` | 同時認証済みクライアント上限数（0 は無制限） |
| `max_shm_bytes_per_session` | セッション単位の共有メモリ確保上限バイト数（0 は無制限） |
| `max_total_shm_bytes` | ホスト全体の共有メモリ確保上限バイト数（0 は無制限） |
| `interactive_tx_timeout_ms` | Interactive トランザクション無通信タイムアウト（ms、0 で自動ロールバック無効） |
| `handshake_timeout_ms` | 未認証ソケットのハンドシェイク待機タイムアウト（ms、既定値 15000、0 で無効） |

各言語のホストオプション型では、`on_session_closed`（C# は `OnSessionClosed`、Go は `OnSessionClosed`、TS は `onSessionClosed`）によるセッション切断通知コールバックも共通で利用できます。また Go の `HostOptions` では 0 値が既定値 `15000` を意味するため、ハンドシェイクタイムアウトを無効化する際は `DisableHandshakeTimeout: true` を指定します。C# の `VivariumHostOptions` では追加で `CommandScheduler` と `QueryScheduler`（UI スレッド同期用 `TaskScheduler`）を指定できます。各言語の正確な型定義は [API リファレンス](api/rust-sdk.md) を参照してください。
