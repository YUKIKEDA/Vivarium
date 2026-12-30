# Vivarium

デスクトップ / 業務アプリケーションの **Python プラグイン基盤** を Rust コア + Schema-First + 逆方向コールバックゼロの Poll C99 ABI で設計したフレームワークです。

5 つのホスト言語 (**Rust**, **C# / .NET 8+ NativeAOT**, **C++20**, **Go `CGO_ENABLED=0`**, **TypeScript / Electron**) と、外部 PyPI 依存ゼロの **Sync / `asyncio` Python ゲスト SDK**、および **スタンドアロン CPython プロビジョナー** を単一の `.viv` 契約から生成・接続します。

公開前 (pre-1.0) のため、全パッケージ・クレートのバージョンは `0.1.0`、JSON IR / ハンドシェイクプロトコルバージョンは `0.1` で統一しています。

```mermaid
flowchart LR
    IDL["vivarium.toml / *.viv"] --> CLI["vivarium codegen (Rust)"]
    CLI --> PySDK["Python Guest SDK (Zero PyPI)"]
    CLI --> Hosts["Generated Host Contracts"]
    Hosts --> RustHost["Rust (vivarium)"]
    Hosts --> CsHost["C# (.NET 8 NativeAOT)"]
    Hosts --> CppHost["C++20 (Header-only)"]
    Hosts --> GoHost["Go (CGO_ENABLED=0)"]
    Hosts --> TsHost["TypeScript (koffi / Electron)"]
    RustHost & CsHost & CppHost & GoHost & TsHost --> FFI["vivarium_ffi (Poll C99 ABI)"]
    FFI --> Core["vivarium-core (IPC / R-W Gate / SHM)"]
    Core <-->|"Named Pipe / UDS + SHM (DLPack)"| PySDK
```

## 主な特徴

- **Out-of-Process IPC 専用**: `libpython` をホストへ埋め込まず、Named Pipe (Windows) / Unix Domain Socket (Linux / macOS) でプロセス分離します。プラグインのクラッシュや GIL がホストを巻き込みません。
- **Poll C99 ABI (`vivarium_ffi`)**: 逆方向関数ポインタコールバックを一切持ちません。単一イベントキューと OS 待機可能な wakeup ハンドル (Win32 Event / Unix pipe fd) を備え、GUI スレッド・NativeAOT・`CGO_ENABLED=0`・Electron のすべてに安全に統合できます。
- **Schema-First (`.viv` IDL → JSON IR `0.1`)**: `enum` / `struct` / tagged `union` / `throws` / `bytes` / `Option<T>` / `List<T>` / `Map<string, T>` / `BlobRef` / `TensorRef` を単一スキーマから全 6 言語へ出力します。
- **2 層双方向ゼロコピー SHM + DLPack**: `BlobRef` と DLPack 互換 `TensorRef` を Host ↔ Python 双方向で共有します。`ShmPin` 参照カウントで UAF を防ぎ、Electron (V8 Sandbox) では安全なコピーヘルパーを提供します。
- **R/W ゲートとトランザクション正規化**: `query` は並列実行、`command` は排他実行。Batch トランザクションの原子性・Interactive トランザクションの切断時自動ロールバックを `vivarium-core` が保証します。
- **CPython バンドル同梱**: `vivarium python bundle` CLI と `vivarium_python_ensure_bundle` C ABI が 16 エントリの SHA-256 固定マニフェストから隔離済み Python 3.14 / 3.15 を配置します。

## リポジトリ構成

```text
crates/
├── vivarium-schema/      # vivarium.toml / .viv パーサー & JSON IR (0.1)
├── vivarium-core/        # IPC, LSP フレーム, R/W ゲート, SHM, DLPack, Supervisor
├── vivarium-python/      # CPython プロビジョナー (CLI & オプション C ABI)
├── vivarium-ffi/         # vivarium_ffi cdylib/staticlib + include/vivarium_ffi.h
├── vivarium-codegen/     # Python + 5 ホスト言語コード生成器
├── vivarium-cli/         # `vivarium` CLI (schema check/dump, codegen, python bundle)
└── vivarium/             # Pure-Rust ホスト SDK
bindings/
├── csharp/Vivarium/      # .NET 8+ NativeAOT 対応 NuGet パッケージ
├── cpp/                  # 依存ゼロ C++20 ヘッダーオンリー + CMake パッケージ
├── go/                   # CGO_ENABLED=0 (ebitengine/purego)
└── typescript/           # @vivarium/host (koffi, V8-Sandbox 安全 SHM)
samples/                  # 5 言語の最小実行サンプル (studio.viv + demo.py)
tests/e2e/                # 6 ランタイム × 9 シナリオ = 54 件の横断 E2E スイート
docs/guide/               # 日本語 Diátaxis ドキュメント
website/                  # Docusaurus 3 サイト
```

## クイックスタート

```powershell
# CLI でスキーマ検証とコード生成
cargo run -p vivarium-cli -- schema check --config samples/shared/vivarium.toml
cargo run -p vivarium-cli -- codegen --config samples/shared/vivarium.toml

# バージョン整合性・6 言語ドキュメントコメント検証
python tools/check_docs_and_versions.py --self-test
python tools/check_docs_and_versions.py

# Python を含めた E2E テストの実行 (6 ランタイム 54 件)
cargo build --release -p vivarium-ffi
pytest -v tests/e2e
```

詳細な設計・各言語ガイド・API リファレンスは [docs/guide/intro.md](docs/guide/intro.md) を参照してください。

## 過去プロトタイプ

スクラップ・アンド・ビルド前のコードは `origin/v1` ブランチ (`1dde29f`) にアーカイブされています。

## ライセンス

MIT
