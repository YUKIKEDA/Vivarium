# Vivarium

**Vivarium** は、**Rust・C#（.NET 8+ / NativeAOT）・C++20・Go（`CGO_ENABLED=0`）・TypeScript（Node.js / Electron）** で構築されたデスクトップ / 業務アプリケーションに対し、別プロセス分離された **型安全な Python プラグイン実行基盤と外部 IDE / Jupyter 連携** を追加するフレームワークです。

各ホスト言語の標準的な構文で契約を直接定義すると、正規化 `SchemaIr` JSON（`schemaVersion: "0.1"`）と外部 PyPI 依存ゼロの Sync / `asyncio` Python ゲスト SDK をそのまま出力できます。ホストと Python プロセスは Named Pipe / Unix Domain Socket と双方向ゼロコピー共有メモリ（DLPack 互換）で接続します。

```mermaid
flowchart LR
    RustDef["Rust (vivarium::Contract)"] --> IR["SchemaIr JSON (0.1)"]
    CsDef["C# ([VivariumContract])"] --> IR
    CppDef["C++20 (vivarium::Contract)"] --> IR
    GoDef["Go (vivarium.NewContract)"] --> IR
    TsDef["TypeScript (VivariumContract)"] --> IR
    IR --> PySDK["Python ゲスト SDK (依存ゼロ)"]
    RustDef & CsDef & CppDef & GoDef & TsDef <-->|"Named Pipe / UDS + 共有メモリ (DLPack)"| PySDK
```

## 主な機能

- **アウトオブプロセス IPC 分離**: `libpython` をホストへリンクせず、Windows Named Pipe / Unix Domain Socket でプロセスを分離します。プラグイン側のクラッシュや GIL がホスト本体に影響しません。
- **ホスト言語ネイティブの契約定義**: Rust（マクロ + `Contract<H>`）、C#（Roslyn Source Generator `[VivariumContract]`）、C++20（`vivarium/contract.hpp` + DTO マクロ）、Go（`vivarium.NewContract`）、TypeScript（`VivariumContract` + `v.*`）で契約を書き、同じ Rust 実装の生成器（`vivarium_python_export_sdk`）から Python ゲスト SDK を出力します。
- **双方向ゼロコピー共有メモリ + DLPack**: バイト列 (`BlobRef`) と N 次元テンソル (`TensorRef`) をホスト ↔ Python 双方から確保し、NumPy / PyTorch とコピーなしで連携できます。
- **Read/Write ゲートとトランザクション**: `query` は並列実行、`command` は排他実行。Batch トランザクションのロールバックや Interactive トランザクションの切断時ロールバックをランタイムが保証します。
- **進捗通知と協調キャンセル**: 呼び出し単位の `timeout=` と `$/cancelRequest` 伝播、`on_progress` による `$/progress` 通知を標準装備しています。
- **スタンドアロン CPython 同梱**: `vivarium python bundle` CLI と `vivarium_python_ensure_bundle` C ABI で隔離済み CPython 3.14 / 3.15 をアプリに同梱できます。

## クイックスタート

Rust ホストのサンプルを実行すると、コード内の契約定義から Python ゲスト SDK を出力し、`samples/plugins/demo.py` を別プロセスで起動して通信します。

```bash
cargo run --manifest-path samples/rust/Cargo.toml
# => STUDIO_DEMO_OK notes=2 sum=20.0
```

C#・C++20・Go・TypeScript ホストから利用する場合は、事前に `vivarium_ffi` をリリースビルドします。

```bash
cargo build --release -p vivarium-ffi
```

各言語のサンプルもすべて同じ `studio` 契約と `samples/plugins/demo.py` で動作します。

```bash
# C# ([VivariumContract] Roslyn Source Generator)
dotnet run --project samples/csharp/SampleHost.csproj -c Release

# C++20 (vivarium/contract.hpp)
cmake -S samples/cpp -B artifacts/cpp-sample-build -DCMAKE_BUILD_TYPE=Release
cmake --build artifacts/cpp-sample-build --config Release
./artifacts/cpp-sample-build/vivarium_sample_cpp

# Go (CGO_ENABLED=0)
cd samples/go && CGO_ENABLED=0 go run .

# TypeScript (@vivarium/host)
cd samples/typescript && npm ci && npm run build && node dist/main.js
```

デスクトップ GUI（WPF）のフルサンプル（UI スレッド同期・Undo/Redo トランザクション・ゼロコピー NumPy ヒートマップ・外部 VS Code / Jupyter アタッチ）は、Visual Studio で **`samples/Vivarium.DesktopSample/Vivarium.DesktopSample.sln`** を開くか、次のコマンドでビルド・実行できます（Windows）。

```powershell
dotnet build samples/Vivarium.DesktopSample/Vivarium.DesktopSample.sln -c Debug -warnaserror
./samples/Vivarium.DesktopSample/bin/Debug/net8.0-windows/Vivarium.DesktopSample.exe --headless-smoke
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
