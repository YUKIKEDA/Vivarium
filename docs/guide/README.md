---
slug: /
sidebar_label: はじめに
sidebar_position: 1
---

# Vivarium ドキュメント

**Vivarium** は、CQRS（コマンドディスパッチャ）構成の C#（.NET 8+）/ C++ アプリケーションに対し、既存のアーキテクチャや DI を乗っ取らずに **型安全な Python プラグイン実行基盤と外部 IDE / Jupyter 連携** を追加する、アウトオブプロセス・NativeAOT 対応のブリッジライブラリです。

## ドキュメントの構成

各ページは役割ごとに 4 つに分かれています。今の目的に合うセクションから読み始めてください。

| セクション | 読むタイミング |
| --- | --- |
| チュートリアル | 初めて触るとき。最小の C# ホスト構築から Python プラグイン実行までを順番に体験したい。 |
| ハウツーガイド | 特定の課題を解決したいとき（内蔵ランナー、外部アタッチ、UI スレッド同期、共有メモリ、NativeAOT 等）。 |
| リファレンス | 属性・クラス・メソッド・CLI・ワイヤプロトコル・エラーコード・スキーマ仕様の正確な定義を調べたいとき。 |
| 解説 | アウトオブプロセス分離、ゼロリフレクション設計、共有メモリ所有権やトランザクションの設計意図を理解したいとき。 |

## 目的別スタートガイド

| やりたいこと | 最初に読むページ |
| --- | --- |
| 最短で C# ホストと自動生成 Python SDK を動かす | [最初の Python プラグインを動かす](tutorials/first-python-plugin.md) |
| トランザクション・イベント・ゼロコピー NumPy 配列を試す | [トランザクション・イベント・共有メモリを使う](tutorials/transactions-events-and-tensors.md) |
| アプリ内蔵の安全・タイムアウト付き Python 実行を組み込む | [内蔵スクリプトランナーを組み込む](how-to/embed-python-script-runner.md) |
| デスクトップアプリで Python 環境と SDK を配布・初期化する | [デスクトップアプリでの Python 環境と SDK の配布設計](how-to/distribute-python-env-and-sdk.md) |
| VS Code / Jupyter から起動中のアプリへ自動接続する | [VS Code や Jupyter から接続する](how-to/attach-from-vscode-or-jupyter.md) |
| NativeAOT 単一バイナリとして公開する | [NativeAOT でパブリッシュする](how-to/publish-with-nativeaot.md) |
| C# 属性・ブリッジ契約の定義を調べる | [Vivarium.Abstractions API リファレンス](reference/api/csharp-abstractions.md) |
| C# ホスト・共有メモリ・プロセス監視 API を調べる | [Vivarium.Runtime API リファレンス](reference/api/csharp-runtime.md) |
| C++20 ホストを構築・組み込む | [C++20 ネイティブホストを構築する](how-to/build-cpp-host.md) |
| C++20 ホスト API を調べる | [vivarium_cpp API リファレンス](reference/api/cpp-runtime.md) |
| Python クライアント・共有メモリ・例外 API を調べる | [vivarium_sdk_core API リファレンス](reference/api/python-sdk-core.md) |
| JSON-RPC メソッドやエラーコード一覧を見る | [ワイヤプロトコルとエラーコード](reference/wire-protocol-and-error-codes.md) |

## 全体アーキテクチャ

```mermaid
flowchart TB
  subgraph Host["ホストプロセス (.NET 8+ / NativeAOT / C++)"]
    DTO["CQRS DTO + Vivarium.Generator"] --> VHost["VivariumHost (VivariumGeneratedRouter)"]
    VHost --> Bridge["IVivariumDispatcherBridge"]
    VHost --> Arena["VivariumSharedMemoryArena"]
  end

  subgraph IPC["OS IPC & 共有メモリ境界"]
    Pipe["Named Pipe / Unix Socket / stdio (JSON-RPC 2.0)"]
    Shm["OS 共有メモリ (Windows Named / Linux /dev/shm)"]
  end

  subgraph Client["Python プロセス (内蔵 / VS Code / Jupyter)"]
    SDK["自動生成 Python SDK (.py / .pyi)"] --> Core["vivarium_sdk_core (標準ライブラリのみ)"]
    Core --> NumPy["memoryview / numpy.ndarray"]
  end

  VHost <--> Pipe <--> Core
  Arena <--> Shm <--> NumPy
```

## チュートリアル

- [最初の Python プラグインを動かす](tutorials/first-python-plugin.md)
- [トランザクション・イベント・共有メモリを使う](tutorials/transactions-events-and-tensors.md)

## ハウツーガイド

- [内蔵スクリプトランナーを組み込む](how-to/embed-python-script-runner.md)
- [デスクトップアプリでの Python 環境と SDK の配布設計](how-to/distribute-python-env-and-sdk.md)
- [VS Code や Jupyter から接続する](how-to/attach-from-vscode-or-jupyter.md)
- [UI スレッド同期と対話型トランザクションを制御する](how-to/marshal-to-ui-thread.md)
- [共有メモリで大容量テンソルをゼロコピー転送する](how-to/transfer-zero-copy-tensors.md)
- [エラー処理と実行中リクエストのキャンセルを実装する](how-to/handle-errors-and-cancellation.md)
- [NativeAOT でパブリッシュする](how-to/publish-with-nativeaot.md)
- [スキーマ JSON から言語中立に Python SDK を生成する](how-to/generate-sdk-from-schema.md)
- [C++20 ネイティブホストを構築する](how-to/build-cpp-host.md)

## リファレンス

- [Vivarium.Abstractions API リファレンス](reference/api/csharp-abstractions.md)
- [Vivarium.Runtime API リファレンス](reference/api/csharp-runtime.md)
- [vivarium_sdk_core API リファレンス](reference/api/python-sdk-core.md)
- [vivarium_codegen API リファレンス](reference/api/python-codegen.md)
- [vivarium_cpp API リファレンス](reference/api/cpp-runtime.md)
- [ワイヤプロトコルとエラーコード](reference/wire-protocol-and-error-codes.md)
- [スキーマ仕様と共有メモリ TensorRef](reference/schema-and-shared-memory.md)

## 解説

- [アーキテクチャとプロセス・セキュリティ境界](explanation/architecture-and-process-boundary.md)
- [ゼロリフレクション設計と C#/Python コード生成パリティ](explanation/reflection-free-codegen.md)
- [共有メモリの所有権モデルとトランザクション設計](explanation/shared-memory-and-transactions.md)
