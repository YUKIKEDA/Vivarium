# Vivarium

**Vivarium** は、**Rust・C#（.NET 8+ / NativeAOT）・C++20・Go（`CGO_ENABLED=0`）・TypeScript（Node.js / Electron）** で構築されたデスクトップ / 業務アプリケーションに対し、別プロセス分離された **型安全な Python プラグイン実行基盤と外部 IDE / Jupyter 連携** を追加するフレームワークです。

単一の `.viv` スキーマ契約から、各ホスト言語の型付きコントラクトと外部 PyPI 依存ゼロの Sync / `asyncio` Python ゲスト SDK を生成し、Named Pipe / Unix Domain Socket と双方向ゼロコピー共有メモリ（DLPack 互換）で接続します。

```mermaid
flowchart LR
    IDL["vivarium.toml / *.viv"] --> CLI["vivarium codegen"]
    CLI --> PySDK["Python ゲスト SDK (依存ゼロ)"]
    CLI --> Hosts["ホスト言語コントラクト"]
    Hosts --> RustHost["Rust (vivarium)"]
    Hosts --> CsHost["C# (.NET 8 NativeAOT)"]
    Hosts --> CppHost["C++20 (Header-only)"]
    Hosts --> GoHost["Go (CGO_ENABLED=0)"]
    Hosts --> TsHost["TypeScript (@vivarium/host)"]
    RustHost & CsHost & CppHost & GoHost & TsHost <-->|"Named Pipe / UDS + 共有メモリ (DLPack)"| PySDK
```

## 主な機能

- **アウトオブプロセス IPC 分離**: `libpython` をホストへリンクせず、Windows Named Pipe / Unix Domain Socket でプロセスを分離します。プラグイン側のクラッシュや GIL がホスト本体に影響しません。
- **多言語 `.viv` スキーマ生成 & C# / C++20 ホスト直接定義**: `vivarium.toml` と `.viv` からの 6 言語（Python / Rust / C# / C++20 / Go / TypeScript）一括生成に加え、C# では同梱の Roslyn Source Generator（`[VivariumContract]`）、C++20 ではヘッダーオンリー `vivarium::Contract<Handler>`（`vivarium/contract.hpp`）と DTO マクロを使い、`.viv` を書かずに同じ `SchemaIr` と Python ゲスト SDK を出力できます。
- **双方向ゼロコピー共有メモリ + DLPack**: バイト列 (`BlobRef`) と N 次元テンソル (`TensorRef`) をホスト ↔ Python 双方から確保し、NumPy / PyTorch とコピーなしで連携できます。
- **Read/Write ゲートとトランザクション**: `query` は並列実行、`command` は排他実行。Batch トランザクションのロールバックや Interactive トランザクションの切断時ロールバックをランタイムが保証します。
- **進捗通知と協調キャンセル**: 呼び出し単位の `timeout=` と `$/cancelRequest` 伝播、`on_progress` による `$/progress` 通知を標準装備しています。
- **スタンドアロン CPython 同梱**: `vivarium python bundle` CLI と `vivarium_python_ensure_bundle` C ABI で隔離済み CPython 3.14 / 3.15 をアプリに同梱できます。

## クイックスタート

```bash
# 1. スキーマ検証と 6 言語コード生成
cargo run -p vivarium-cli -- schema check --config samples/shared/vivarium.toml
cargo run -p vivarium-cli -- codegen --config samples/shared/vivarium.toml

# 2. Rust ホスト + Python ゲストサンプルの実行
cargo run --manifest-path samples/rust/Cargo.toml
# => STUDIO_DEMO_OK notes=2 sum=20.0
```

デスクトップ GUI（WPF）のフルサンプル（UI スレッド同期・Undo/Redo トランザクション・ゼロコピー NumPy ヒートマップ・外部 VS Code / Jupyter アタッチ）は、Visual Studio で **`samples/Vivarium.DesktopSample/Vivarium.DesktopSample.sln`** を開くか、次のコマンドでビルド・実行できます（Windows）。

```powershell
# samples/Vivarium.DesktopSample/Vivarium.DesktopSample.sln は Generated/VivariumContract.g.cs の自動生成と vivarium_ffi の不足時ビルドを組み込み済み
dotnet build samples/Vivarium.DesktopSample/Vivarium.DesktopSample.sln -c Debug -warnaserror
./samples/Vivarium.DesktopSample/bin/Debug/net8.0-windows/Vivarium.DesktopSample.exe --headless-smoke
```

C#・C++20・Go・TypeScript ホストから利用する場合は、事前に `vivarium_ffi` をリリースビルドします。

```bash
cargo build --release -p vivarium-ffi
```

## ドキュメント

チュートリアル・各言語ハウツーガイド・API リファレンス・設計解説は **[docs/guide/README.md](docs/guide/README.md)** から参照できます。

オフラインで閲覧できる HTML ドキュメントサイト（`website/build-files/index.html`）は次のコマンドでビルドできます。

```bash
npm --prefix website ci
npm --prefix website run build:files
```

## ライセンス

MIT
