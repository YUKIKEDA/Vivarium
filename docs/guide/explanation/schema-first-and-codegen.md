---
sidebar_position: 2
---

# Schema-First 契約と多言語コード生成の設計

## 単一情報源としての `.viv` IDL

複数のホスト言語や Python プラグインを同時運用する場合、型定義・JSON フィールド名・デフォルト値・エラー形式を手作業で同期すると必ず乖離が発生します。

Vivarium では `vivarium.toml` と `.viv` IDL を **単一の情報源（Single Source of Truth）** として扱い、`vivarium codegen` が検証済みの正規化 JSON IR（`schemaVersion: "0.1"`）を介して全 6 言語のコントラクトを一括生成します。

```mermaid
flowchart TB
    VIV["*.viv + vivarium.toml"] --> Schema["vivarium-schema\n(構文解析・型検証・IR 正規化)"]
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
