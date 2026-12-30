---
sidebar_position: 2
---

# Schema-First 契約と多言語コード生成の設計

## 2 つの契約定義スタイルと単一の正規化 IR

Vivarium では、プロジェクト構成に応じて次の 2 つの契約定義スタイルを選べます。どちらも **同じ正規化 JSON IR（`schemaVersion: "0.1"`）** と **同じ Rust 実装の Python ゲスト SDK 生成器（`vivarium_python_export_sdk`）** に収束するため、Python 側の使い勝手・ワイヤ形式・共有メモリ挙動は完全に一致します。

| スタイル | 向いている構成 | 契約の書き方 | Python SDK の生成方法 |
| --- | --- | --- | --- |
| **`.viv` スキーマ定義（多言語共有）** | 複数ホスト言語で同じ契約を共有したい、スキーマレビューを先行したい | `vivarium.toml` + `.viv` ファイル | `vivarium codegen` CLI |
| **ホストコード直接定義（C# Source Generator / C++20 `vivarium::Contract`）** | C# または C++20 単体のアプリに素早く組み込みたい、`.viv` を覚えたくない | C# `[VivariumContract]` 等 / C++20 `vivarium::Contract<Handler>` + DTO マクロ | `ExportPythonSdk(dir)` / `contract.export_python_sdk(dir)` |

```mermaid
flowchart TB
    VIV["*.viv + vivarium.toml"] --> Schema["vivarium-schema\n(構文解析・型検証・IR 正規化)"]
    CSCF["C# [VivariumContract]\n(Roslyn Source Generator)"] --> IR
    CPPCF["C++20 Contract<Handler>\n(ヘッダーオンリー)"] --> IR
    Schema --> IR["正規化 JSON IR (0.1)"]
    IR --> Py["Python ゲスト SDK\n(.py / .pyi / py.typed)"]
    IR --> Rust["Rust (mod.rs)"]
    IR --> CS["C# (VivariumContract.g.cs)"]
    IR --> CPP["C++20 (vivarium_contract.hpp)"]
    IR --> Go["Go (contract.gen.go)"]
    IR --> TS["TypeScript (contract.gen.ts)"]
```

## 各ターゲット言語での設計方針

### ゼロリフレクション・低依存

- **C#**: `System.Text.Json` のリフレクションベースシリアライザや `JsonSerializerOptions` の動的コード生成を使わず、生成コードが `Utf8JsonReader` / `Utf8JsonWriter` を直接操作します。NativeAOT および IL Trimming の警告ゼロで単一バイナリ化できます。
- **C++20**: `nlohmann/json` などの外部ライブラリを要求せず、ヘッダーオンリー（`vivarium.hpp`）に UTF-8 JSON パーサー・シリアライザ・`Expected<T, E>`・Base64 変換を内蔵しています。
- **Python ゲスト SDK**: 生成されるパッケージは PyPI 外部パッケージ依存ゼロです。標準ライブラリのみで IPC・Base64・`mmap`・DLPack カプセル生成まで完結します。

### 境界での厳格な型変換

- **`bytes` の一貫した Base64 変換**: トップレベル引数・戻り値だけでなく、`struct` / `union` フィールド、`List<bytes>`、`Map<string, bytes>`、`Option<bytes>` の内部でも全言語で同じ Base64 エンコード／デコードを行います。
- **64-bit 整数の精度保持**: C++20 の `vivarium::Json` は `int64_t` / `uint64_t` / `double` を区別して保持するため、±2⁵³ を超える整数も丸め破損や未定義動作を起こしません（JavaScript の `number` 制限のみリファレンスに明記）。
- **デフォルト値と省略フィールド**: スキーマのデフォルト値は各言語の型コンストラクタだけでなく JSON デコード時にも補完されるため、後からオプショナルフィールドを追加しても古いクライアント／ホストとの互換性を保ちやすくなります。
- **ドキュメントコメントの伝播**: `.viv` の `///` コメントは各言語の標準形式（Python Google スタイル docstring、Rustdoc、C# XML ドキュメント、C++20 Doxygen、Go doc comment、TSDoc）へ変換されるため、VS Code や IDE 上のホバー・補完で常に契約説明を確認できます。
