---
slug: /
sidebar_label: はじめに
sidebar_position: 1
---

# Vivarium ドキュメント

**Vivarium** は、デスクトップ / 業務アプリケーションに **型安全かつ高速な Python プラグイン実行基盤と外部 IDE / Jupyter 連携** を組み込むためのアウトオブプロセス IPC フレームワークです。

**Rust・C#（.NET 8+ / NativeAOT）・C++20・Go（`CGO_ENABLED=0`）・TypeScript（Node.js / Electron）** の 5 つのホスト言語に対応し、各ホスト言語のコード上で直接定義した契約から正規化 `SchemaIr` JSON と外部 PyPI 依存ゼロの Sync / `asyncio` Python ゲスト SDK を出力します。

## ドキュメントの構成

各ページは目的に応じて 4 つのセクションに分かれています。

| セクション | 読むタイミング |
| --- | --- |
| **チュートリアル** | 初めて Vivarium を触るとき。ホスト契約定義から Python プラグイン実行までを順番に体験したい。 |
| **ハウツーガイド** | 特定のタスクを解決したいとき（各ホスト言語での構築、内蔵ランナー、CPython 同梱、Jupyter 接続、共有メモリ転送、エラー・キャンセル処理）。 |
| **リファレンス** | CLI 引数、正規化 `SchemaIr` の型モデル、6 言語の型マッピング、ワイヤプロトコル、エラーコード、および全 API 定義を調べたいとき。 |
| **解説** | アウトオブプロセス分離、Poll ABI、ネイティブ契約と `SchemaIr` の設計、共有メモリ所有権・トランザクション制御を理解したいとき。 |

## 目的別スタートガイド

| やりたいこと | 最初に読むページ |
| --- | --- |
| 最短でホスト契約と Python プラグインを動かす | [最初の Python プラグインを動かす](tutorials/first-python-plugin.md) |
| トランザクション・イベント・ゼロコピー NumPy 配列を試す | [トランザクション・イベント・共有メモリを使う](tutorials/transactions-events-and-tensors.md) |
| Rust ホストアプリに組み込む | [Rust ホストを構築・組み込む](how-to/build-rust-host.md) |
| C# (.NET 8+ / NativeAOT) アプリに組み込む | [C# / NativeAOT ホストを構築・組み込む](how-to/build-csharp-and-nativeaot-host.md) |
| WPF デスクトップアプリで UI スレッド同期・Undo/Redo・外部アタッチを実装する | [WPF デスクトップアプリで UI スレッド同期・Undo/Redo・外部 IDE 連携を実装する](how-to/marshal-to-ui-thread.md) |
| C++20 アプリに CMake パッケージとして組み込む | [C++20 ネイティブホストを構築・組み込む](how-to/build-cpp-host.md) |
| Go (`CGO_ENABLED=0`) アプリに組み込む | [Go ホストを構築・組み込む](how-to/build-go-host.md) |
| Node.js / Electron アプリに組み込む | [TypeScript / Electron ホストを構築・組み込む](how-to/build-typescript-electron-host.md) |
| アプリ内から Python スクリプトを監視実行する | [内蔵スクリプトランナーで Python を監視実行する](how-to/embed-python-script-runner.md) |
| 隔離済み CPython ランタイムと SDK を同梱配布する | [スタンドアロン CPython 環境と SDK を同梱・配布する](how-to/distribute-bundled-python.md) |
| VS Code / Jupyter から起動中のアプリへ接続する | [起動中のアプリへ VS Code や Jupyter から接続する](how-to/attach-from-vscode-or-jupyter.md) |
| 大容量バイナリやテンソルをゼロコピー転送する | [共有メモリと DLPack で大容量データをゼロコピー転送する](how-to/transfer-zero-copy-tensors.md) |
| 型付きエラー・進捗・キャンセルを扱う | [型付きドメインエラー・進捗通知・キャンセルを実装する](how-to/handle-errors-and-cancellation.md) |
| `SchemaIr` の型モデルと 6 言語の型対応を調べる | [SchemaIr 型モデルと 6 言語型マッピング](reference/schema-ir-and-type-mapping.md) |
| 予約 RPC・共有メモリ記述子・エラーコード一覧を見る | [ワイヤプロトコルとエラーコード](reference/wire-protocol-and-error-codes.md) |
| C99 ABI や各言語 SDK の全公開 API を調べる | [C99 ABI リファレンス](reference/api/c-ffi.md) / [API リファレンス一覧](#リファレンス) |

## 全体構成

```mermaid
flowchart TB
  subgraph Host["ホストプロセス"]
    App["アプリケーション本体 (Rust / C# / C++20 / Go / TypeScript)"]
    Contract["ネイティブ契約 (Contract / Source Generator)"]
    Runtime["Vivarium ランタイム (R/W Gate / SHM / Script Supervisor)"]
    App --> Contract --> Runtime
  end

  subgraph Boundary["OS IPC & 共有メモリ境界"]
    Pipe["Named Pipe / Unix Domain Socket (JSON-RPC 2.0)"]
    Shm["OS 共有メモリ (BlobRef / TensorRef・DLPack)"]
  end

  subgraph Guest["Python プロセス (内蔵 / VS Code / Jupyter)"]
    SDK["生成 Python SDK (標準ライブラリのみ / Sync・asyncio)"]
    NumPy["memoryview / numpy.ndarray / PyTorch"]
    SDK --> NumPy
  end

  Runtime <--> Pipe <--> SDK
  Runtime <--> Shm <--> NumPy
```

## チュートリアル

- [最初の Python プラグインを動かす](tutorials/first-python-plugin.md)
- [トランザクション・イベント・共有メモリを使う](tutorials/transactions-events-and-tensors.md)

## ハウツーガイド

- [Rust ホストを構築・組み込む](how-to/build-rust-host.md)
- [C# / NativeAOT ホストを構築・組み込む](how-to/build-csharp-and-nativeaot-host.md)
- [C++20 ネイティブホストを構築・組み込む](how-to/build-cpp-host.md)
- [Go ホストを構築・組み込む](how-to/build-go-host.md)
- [TypeScript / Electron ホストを構築・組み込む](how-to/build-typescript-electron-host.md)
- [内蔵スクリプトランナーで Python を監視実行する](how-to/embed-python-script-runner.md)
- [スタンドアロン CPython 環境と SDK を同梱・配布する](how-to/distribute-bundled-python.md)
- [起動中のアプリへ VS Code や Jupyter から接続する](how-to/attach-from-vscode-or-jupyter.md)
- [共有メモリと DLPack で大容量データをゼロコピー転送する](how-to/transfer-zero-copy-tensors.md)
- [型付きドメインエラー・進捗通知・キャンセルを実装する](how-to/handle-errors-and-cancellation.md)
- [WPF デスクトップアプリで UI スレッド同期・Undo/Redo・外部 IDE 連携を実装する](how-to/marshal-to-ui-thread.md)

## リファレンス

- [vivarium CLI とホスト設定リファレンス](reference/cli-and-config.md)
- [SchemaIr 型モデルと 6 言語型マッピング](reference/schema-ir-and-type-mapping.md)
- [ワイヤプロトコルとエラーコード](reference/wire-protocol-and-error-codes.md)
- API リファレンス:
  - [Rust SDK (`vivarium` / `vivarium-core` / `vivarium-python`)](reference/api/rust-sdk.md)
  - [C# (`Vivarium` NuGet)](reference/api/csharp-sdk.md)
  - [C++20 (`vivarium.hpp`)](reference/api/cpp-sdk.md)
  - [Go (`bindings/go`)](reference/api/go-sdk.md)
  - [TypeScript (`@vivarium/host`)](reference/api/typescript-sdk.md)
  - [Python ゲスト SDK ランタイム](reference/api/python-guest-runtime.md)
  - [C99 ABI (`vivarium_ffi.h`)](reference/api/c-ffi.md)

## 解説

- [アウトオブプロセス分離と Poll ABI のアーキテクチャ](explanation/out-of-process-and-poll-abi.md)
- [ネイティブ契約定義と正規化 SchemaIr の設計](explanation/native-contracts-and-schema-ir.md)
- [双方向共有メモリの所有権モデルとトランザクション制御](explanation/shared-memory-and-transactions.md)
