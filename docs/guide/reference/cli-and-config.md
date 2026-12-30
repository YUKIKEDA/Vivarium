---
sidebar_position: 1
---

# `vivarium` CLI と `vivarium.toml` リファレンス

## `vivarium` CLI サブコマンド

`cargo run -p vivarium-cli -- <subcommand>` またはビルド済み `vivarium` バイナリから実行します。

### `schema check`

`vivarium.toml` および `.viv` スキーマを解析・型検証します。エラーがある場合は行・列番号付きで非ゼロ終了します。

```bash
vivarium schema check --config samples/shared/vivarium.toml
vivarium schema check --schema path/to/schema.viv
```

| オプション | 説明 |
| --- | --- |
| `--config <path>` | `vivarium.toml` のパス |
| `--schema <path>` | 単体 `.viv` ファイルのパス（`--config` の代わりに使用） |

### `schema dump`

検証済みの正規化 JSON IR（`schemaVersion: "0.1"`）を標準出力または指定ファイルへ出力します。

```bash
vivarium schema dump --config samples/shared/vivarium.toml --out schema.ir.json
```

| オプション | 説明 |
| --- | --- |
| `--config <path>` | `vivarium.toml` のパス |
| `--schema <path>` | 単体 `.viv` ファイルのパス |
| `--out <path>` | 出力先 JSON ファイルパス（省略時は標準出力） |

### `codegen`

`vivarium.toml` の `[codegen.<lang>]` 設定に従い、Python ゲスト SDK と各ホスト言語のコントラクトを一括生成します。

```bash
vivarium codegen --config samples/shared/vivarium.toml
```

| オプション | 説明 |
| --- | --- |
| `--config <path>` | `vivarium.toml` のパス（必須） |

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

## `vivarium.toml` 設定仕様

```toml
[package]
name = "studio"                    # ASCII snake_case（必須）
version = "0.1.0"                  # パッケージバージョン
env_prefix = "STUDIO"              # 省略時は UPPER_SNAKE_CASE(name)
app_folder = "vivarium_studio"     # 省略時は name（セッション探索用フォルダ名）
schema = "studio.viv"              # ルート .viv ファイルパス（vivarium.toml 相対）

[codegen.python]
out_dir = "../generated/python"

[codegen.rust]
out_dir = "../rust/src/generated"

[codegen.csharp]
out_dir = "../csharp/Generated"
namespace = "Studio.Generated"     # 省略時は <PascalName>.Generated

[codegen.cpp]
out_dir = "../cpp/generated"
namespace = "studio"               # 省略時は package.name

[codegen.go]
out_dir = "../go/generated"
package = "generated"              # 省略時は package.name

[codegen.typescript]
out_dir = "../typescript/src/generated"
```

### `[package]` キー一覧

| キー | 必須 | 説明 |
| --- | --- | --- |
| `name` | はい | 生成パッケージ名・識別子ベース（ASCII `snake_case`） |
| `version` | いいえ | 契約パッケージバージョン（例: `"0.1.0"`） |
| `env_prefix` | いいえ | `<PREFIX>_PIPE` / `<PREFIX>_TOKEN` の接頭辞 |
| `app_folder` | いいえ | セッション探索 JSON の保存サブディレクトリ名 |
| `schema` | はい | エントリポイント `.viv` ファイルの相対パス |

### `[codegen.<lang>]` 対応ターゲット

| セクション | 生成物 | 追加オプション |
| --- | --- | --- |
| `[codegen.python]` | `<pkg>/__init__.py`, `__init__.pyi`, `_models.py`, `_runtime.py`, `_shm.py`, `_errors.py`, `py.typed`, `pyproject.toml` | なし |
| `[codegen.rust]` | `mod.rs`（型・`<Pkg>Handler`・`dispatch_request`・埋め込み Python SDK） | なし |
| `[codegen.csharp]` | `VivariumContract.g.cs`（ゼロリフレクション `Utf8JsonReader`/`Writer`） | `namespace` |
| `[codegen.cpp]` | `vivarium_contract.hpp`（依存ゼロ C++20 ヘッダー） | `namespace` |
| `[codegen.go]` | `contract.gen.go`（`CGO_ENABLED=0`） | `package` |
| `[codegen.typescript]` | `contract.gen.ts`（strict ESM TypeScript） | なし |
