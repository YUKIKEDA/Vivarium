---
sidebar_position: 2
---

# ゼロリフレクション設計と C#/Python コード生成パリティ

Vivarium は **Single Source of Truth（単一ソースからの自動生成）** と **実行時リフレクションゼロ** を中核の設計原則としています。

## Roslyn Incremental Generator パイプライン

`Vivarium.Generator`（`VivariumIncrementalGenerator`）はコンパイル時に属性付き DTO を解析し、静的な `VivariumGeneratedRouter` と埋め込み `vivarium.schema.json` を生成します。

```mermaid
flowchart TB
  Src["C# DTO ソースコード"]
  Attr["ForAttributeWithMetadataName (Command / Query / Event)"]
  Pkg["CompilationProvider.Select (PackageConfigSpec)"]
  Model["シンボル非保持・値等価モデル (sealed record + EquatableArray)"]
  Out["RegisterSourceOutput"]
  Router["VivariumGeneratedRouter.g.cs (JsonElement / Utf8JsonWriter)"]
  Schema["埋め込み vivarium.schema.json"]

  Src --> Attr --> Model
  Src --> Pkg --> Model
  Model --> Out
  Out --> Router
  Out --> Schema
```

### なぜインクリメンタル・値等価モデルなのか

Roslyn のパイプラインで `Compilation` や `INamedTypeSymbol` を直接下流へ流すと、IDE 上の無関係な 1 文字編集でもジェネレータ全体が毎回再実行されます。Vivarium では以下を徹底しています。

- `ForAttributeWithMetadataName` で `[VivariumCommand]` / `[VivariumQuery]` / `[VivariumEvent]` 対象型だけを抽出する。
- パイプラインを流れるすべてのモデルをシンボル非保持の `sealed record` と `EquatableArray<T>` に変換し、無関係な構文編集では Roslyn のキャッシュ（`Cached` / `Unchanged`）がヒットする。
- 全 DTO・Enum・メソッド・イベントをキー昇順で決定論的にソートしてから出力するため、ビルド順序に依存しない再現可能なコードとスキーマが得られる。

### 実行時リフレクションゼロのシリアライズ

生成される `VivariumGeneratedRouter` は `System.Text.Json` のリフレクションシリアライザを使わず、`JsonElement` の直接読み取りと `Utf8JsonWriter` への直接書き込みコードを展開します。

- **Nullable 値型**: `default(T?)` を明示出力し、JSON `null` が `0` や `false` に化けるのを防ぎます。
- **ネストコレクション**: ループ変数に再帰深度サフィックス（`_el_0`, `_kv_1` 等）を付け、`double[][]` やネスト辞書でも変数名衝突を起こしません。
- **動的型**: `JsonElement` や `object`（`any`）も `VivariumWireJson.WriteJsonElement` / `WriteAny` 経由でリフレクションを使わず出力します。

## C# / Python / C++ エミッタのバイト一致パリティ

Vivarium は Python SDK を生成する経路を 3 つ持っています。

1. **C# ランタイム内蔵エミッタ**（`VivariumPythonSdkEmitter`）: ホストアプリから `router.ExportPythonSdk(...)` で直接出力する経路。
2. **言語中立 Python CLI**（`python/vivarium_codegen`）: `vivarium.schema.json` のみを入力として SDK を出力する経路。
3. **C++20 ランタイム内蔵エミッタ**（`vivarium::export_python_sdk`）: `python/vivarium_sdk_core/*.py` をビルド時に生バイト配列として埋め込み、C++20 ホスト単体で SDK を出力する経路。

3 つのエミッタは同一の中間スキーマ（`vivarium.schema.json`）を入力とし、改行コード（LF）や折り返し規則、Python 予約語エスケープ規則まで完全に揃えています。CI では 3 経路の出力パッケージ全体が **全ファイル・バイト単位で完全一致すること** を自動検証しているため、C# ホストと C++ ホストの間で Python SDK の仕様ドリフトが起きません。
