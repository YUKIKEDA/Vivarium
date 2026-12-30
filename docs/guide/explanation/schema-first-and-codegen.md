---
sidebar_position: 2
---

# ネイティブ契約定義と正規化 `SchemaIr` の設計

## 単一の正規化 IR と共通 Python SDK 生成器

Vivarium では、5 つのホスト言語すべてが各言語のネイティブ構文で契約を直接定義します。すべてのビルダー／Source Generator が **同じ正規化 JSON IR（`schemaVersion: "0.1"`）** を生成し、**同じ Rust 実装の Python ゲスト SDK 生成器（`vivarium_python_export_sdk`）** を呼び出すため、どのホスト言語を使っても Python 側の使い勝手・ワイヤ形式・共有メモリ挙動は完全に一致します。

```mermaid
flowchart TB
    RS["Rust\nvivarium::Contract + macros"] --> IR["正規化 SchemaIr JSON (0.1)"]
    CS["C#\n[VivariumContract] Roslyn Generator"] --> IR
    CPP["C++20\nvivarium/contract.hpp"] --> IR
    GO["Go\nvivarium.NewContract"] --> IR
    TS["TypeScript\nVivariumContract + v.*"] --> IR
    IR --> Core["vivarium-core\n(R/W ゲート・rpc.schema 配信)"]
    IR --> Py["vivarium_python_export_sdk\n(Python ゲスト SDK .py / .pyi / py.typed)"]
```

## 設計方針

### ゼロリフレクション・最小依存

- **C#**: `Vivarium.Generator`（Roslyn `IIncrementalGenerator`）が `Utf8JsonReader` / `Utf8JsonWriter` を直接操作するコードを生成するため、NativeAOT および IL Trimming の警告ゼロで単一バイナリ化できます。
- **C++20**: `nlohmann/json` などの外部ライブラリを要求せず、ヘッダーオンリー（`vivarium.hpp` / `contract.hpp`）に UTF-8 JSON パーサー・シリアライザ・`Expected<T, E>`・Base64 変換を内蔵しています。
- **Rust**: `vivarium_enum!` / `vivarium_struct!` / `vivarium_union!` マクロと `Contract<H>` が手続きマクロなしで `SchemaIr` 登録と JSON エンコード／デコードを完結させます。
- **Go / TypeScript**: Go は `CGO_ENABLED=0`（`purego`）で `json.Decoder.UseNumber()`、TypeScript は `parseLosslessJson` / `stringifyLosslessJson` で 64-bit 整数精度を維持します。
- **Python ゲスト SDK**: 生成されるパッケージは PyPI 外部パッケージ依存ゼロです。標準ライブラリのみで IPC・Base64・`mmap`・DLPack カプセル生成まで完結します。

### 境界での厳格な型変換

- **`bytes` の一貫した Base64 変換**: トップレベル引数・戻り値だけでなく、`struct` / `union` フィールド、`List<bytes>`、`Map<string, bytes>`、`Option<bytes>` の内部でも全言語で同じ Base64 エンコード／デコードを行います。
- **64-bit 整数の精度保持**: C++20 の `vivarium::Json` は `int64_t` / `uint64_t` / `double` を区別し、TypeScript は `bigint`、Go は `json.Number` で保持するため、±2⁵³ を超える整数も丸め破損や未定義動作を起こしません。
- **デフォルト値と省略フィールド**: デフォルト値はコンストラクタだけでなく JSON デコード時にも補完されるため、後からオプショナルフィールドを追加しても既存クライアントとの互換性を維持できます。
- **無効パラメータの即時分離**: 構文エラー・型不一致・必須フィールド欠落・非オブジェクト `params` はすべて JSON-RPC `-32602 (InvalidParams)` として返り、ハンドラ内部の例外（`-32603`）と明確に区別されます。
