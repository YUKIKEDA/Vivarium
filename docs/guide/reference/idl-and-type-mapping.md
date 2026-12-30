---
sidebar_position: 2
---

# `SchemaIr` 型モデルと 6 言語型マッピング

## 正規化 `SchemaIr` 構造（`schemaVersion: "0.1"`）

各ホスト言語の契約ビルダーは、次の要素を含む正規化 JSON IR（`SchemaIr`）を生成し、`vivarium_python_export_sdk` とランタイム RPC ルーターが共通で消費します。

- `packageName`: 生成する Python ゲストパッケージ名（ASCII `snake_case`）
- `envPrefix`: `<PREFIX>_PIPE` / `<PREFIX>_TOKEN` の接頭辞（既定値は `packageName` の大文字化）
- `appFolder`: セッション探索 JSON の保存サブディレクトリ名（既定値は `packageName` の PascalCase 化）
- `enums`: 明示的 `i32` 値を持つ列挙型
- `structs`: 名前付きレコード型（任意フィールドのデフォルト値対応）
- `unions`: `"kind"` タグ識別子を持つタグ付きユニオン（`{"kind": "<Variant>", ...}`）
- `methods`: `command`（排他実行・Batch トランザクション対象）と `query`（並列実行可・戻り値必須）
- `events`: ホストから全接続クライアントへ配信するブロードキャストイベント

### 検証ルール

- `rpc.*` および `$/` で始まるメソッド名・イベントトピック名は予約されているため使用できません。
- `query` は戻り値が必須です（void query は拒否されます）。
- `enum` の重複数値、同一契約内の重複型名、`union` バリアント内の `kind` フィールド名、`Option<Option<T>>` のネスト、`string` 以外の `Map` キー、および `List` / `Map` を介さない値型循環はすべて `SchemaIr::validate()` で拒否されます。

## 6 言語型マッピング

| `SchemaIr` 型 | Wire JSON | Rust | C# | C++20 | Go | TypeScript | Python |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `bool` | `boolean` | `bool` | `bool` | `bool` | `bool` | `boolean` | `bool` |
| `i32` | `number` | `i32` | `int` | `int32_t` | `int32` | `number` | `int` |
| `i64` | `number` | `i64` | `long` | `int64_t` | `int64` | `bigint` | `int` |
| `u32` | `number` | `u32` | `uint` | `uint32_t` | `uint32` | `number` | `int` |
| `u64` | `number` | `u64` | `ulong` | `uint64_t` | `uint64` | `bigint` | `int` |
| `f32` | `number` | `f32` | `float` | `float` | `float32` | `number` | `float` |
| `f64` | `number` | `f64` | `double` | `double` | `float64` | `number` | `float` |
| `string` | `string` | `String` | `string` | `std::string` | `string` | `string` | `str` |
| `bytes` | `string` (Base64) | `Vec<u8>` | `byte[]` | `std::vector<uint8_t>` | `[]byte` | `Uint8Array` | `bytes` |
| `JsonValue` | any JSON | `serde_json::Value` | `JsonElement` | `vivarium::Json` | `json.RawMessage` | `unknown` | `Any` |
| `BlobRef` | object | `BlobRef` | `BlobRef` | `vivarium::BlobRef` | `vivarium.BlobRef` | `BlobRef` | `BlobRef` |
| `TensorRef` | object | `TensorRef` | `TensorRef` | `vivarium::TensorRef` | `vivarium.TensorRef` | `TensorRef` | `TensorRef` |
| `List<T>` | `array` | `Vec<T>` | `List<T>` | `std::vector<T>` | `[]T` | `T[]` | `list[T]` |
| `Map<string, T>` | `object` | `BTreeMap<String, T>` | `Dictionary<string, T>` | `std::map<std::string, T>` | `map[string]T` | `Record<string, T>` | `dict[str, T]` |
| `Option<T>` | `T \| null` | `Option<T>` | `T?` | `std::optional<T>` | `*T` | `T \| null` | `T \| None` |
| `enum` | `number` (`i32`) | `vivarium_enum!` | `enum` | `VIVARIUM_ENUM` | `RegisterEnum` | `v.enum(...)` | `IntEnum` |
| `struct` | `object` | `vivarium_struct!` | `sealed record` | `VIVARIUM_STRUCT` / `VIVARIUM_STRUCT_FIELDS` | `struct` | `v.struct(...)` | `@dataclass` |
| `union` | `{"kind": ...}` | `vivarium_union!` | `[VivariumUnion] abstract record` | `VIVARIUM_UNION` (`std::variant`) | `RegisterUnion` interface | `v.union(...)` | `@dataclass` union |

:::note JavaScript の 64-bit 整数精度
TypeScript ホスト（`@vivarium/host`）では `i64` / `u64` を `bigint` へマップし、ロスレス JSON コーデック（`parseLosslessJson` / `stringifyLosslessJson`）でシリアライズ／デシリアライズします。±2⁵³ を超える 64-bit 整数も全 6 言語で丸めなく保持されます。
:::

## デフォルト値

フィールドまたはメソッド引数には、型に応じたデフォルト値を指定できます。

- `bool`: `true` / `false`
- 整数 (`i32`, `i64`, `u32`, `u64`): 整数値（符号なし型への負値はエラー）
- 浮動小数点 (`f32`, `f64`): 有限な浮動小数点値（`NaN` / `Infinity` はエラー）
- `string`: 文字列
- `Option<T>`: `none` または `T` の有効なデフォルト値
- `List<T>`: 空リスト `[]`（Python では共有ミュータブル既定値を避け、`field(default_factory=list)` と `None` 初期化へ変換されます）
- `enum`: 宣言済み列挙子

ワイヤー JSON 上でデフォルト値を持つフィールドが省略された場合、全言語のデコーダがデフォルト値を補完します。

## Python 予約語エスケープ

契約のパラメータ名やフィールド名が Python の予約語（例: `from`, `class`, `self`）と衝突した場合、Python ゲスト SDK 生成器は自動的に末尾へ `_` を付与します（例: `from` → `from_`）。ワイヤー JSON のキー名は元の識別子がそのまま維持されます。
