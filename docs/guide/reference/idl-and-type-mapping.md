---
sidebar_position: 2
---

# `.viv` スキーマ言語仕様と 6 言語型マッピング

## 構文要素

`.viv` は Vivarium 契約を単一ファイル（または `import` 分割ファイル）で記述する IDL です。

```text
import "common/types.viv";

/// 列挙型
enum EntityKind {
    Empty = 0,
    Mesh = 1,
}

/// 構造体（デフォルト値対応）
struct Vec3 {
    x: f64 = 0.0,
    y: f64 = 0.0,
    z: f64 = 0.0,
}

/// タグ付きユニオン（ワイヤ表現は {"kind": "<Variant>", ...}）
union SceneError {
    NotFound { id: i64 },
    InvalidName { reason: string },
    Locked,
}

/// 名前空間・メソッド・イベント
namespace scene {
    /// 書き込み操作（排他実行・Batch トランザクション対象）
    command create_entity(name: string, pos: Vec3) -> i64 throws SceneError;

    /// 読み取り操作（並列実行可・戻り値必須）
    query get_pos(id: i64) -> Vec3 throws SceneError;

    /// ホストから全接続クライアントへ配信されるイベント
    event entity_created(Vec3);
}
```

### コメント規則

- `///` コメントは直後の型・フィールド・列挙子・名前空間・メソッド・パラメータ・イベントのドキュメントとして JSON IR に保持され、全 6 言語の生成コードへ伝播します。
- `//`（2 本スラッシュ）と `/* ... */` ブロックコメントは生成コードへ出力されません。

### 予約・制約ルール

- `import` は相対パス解決され、ダイヤモンド依存は重複排除、循環参照は検証エラーになります。
- `rpc.*` および `$/` で始まるメソッド名・イベントトピック名は予約されているため使用できません。
- `query` は戻り値が必須です（void query はエラー）。
- `enum` の重複数値、同一型・名前空間内の重複名、`union` バリアント内の `kind` フィールド名、`Option<Option<T>>` のネスト、`string` 以外の `Map` キーはすべて検証時に拒否されます。

## 6 言語型マッピング

| `.viv` 型 | Wire JSON | Python | Rust | C# | C++20 | Go | TypeScript |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `bool` | `boolean` | `bool` | `bool` | `bool` | `bool` | `bool` | `boolean` |
| `i32` | `number` | `int` | `i32` | `int` | `int32_t` | `int32` | `number` |
| `i64` | `number` | `int` | `i64` | `long` | `int64_t` | `int64` | `bigint` |
| `u32` | `number` | `int` | `u32` | `uint` | `uint32_t` | `uint32` | `number` |
| `u64` | `number` | `int` | `u64` | `ulong` | `uint64_t` | `uint64` | `bigint` |
| `f32` | `number` | `float` | `f32` | `float` | `float` | `float32` | `number` |
| `f64` | `number` | `float` | `f64` | `double` | `double` | `float64` | `number` |
| `string` | `string` | `str` | `String` | `string` | `std::string` | `string` | `string` |
| `bytes` | `string` (Base64) | `bytes` | `Vec<u8>` | `byte[]` | `std::vector<uint8_t>` | `[]byte` | `Uint8Array` |
| `JsonValue` | any JSON | `Any` | `serde_json::Value` | `JsonElement` | `vivarium::Json` | `json.RawMessage` | `unknown` |
| `BlobRef` | object | `BlobRef` | `BlobRef` | `BlobRef` | `vivarium::BlobRef` | `vivarium.BlobRef` | `BlobRef` |
| `TensorRef` | object | `TensorRef` | `TensorRef` | `TensorRef` | `vivarium::TensorRef` | `vivarium.TensorRef` | `TensorRef` |
| `List<T>` | `array` | `list[T]` | `Vec<T>` | `List<T>` | `std::vector<T>` | `[]T` | `T[]` |
| `Map<string, T>` | `object` | `dict[str, T]` | `BTreeMap<String, T>` | `Dictionary<string, T>` | `std::map<std::string, T>` | `map[string]T` | `Record<string, T>` |
| `Option<T>` / `T?` | `T \| null` | `T \| None` | `Option<T>` | `T?` | `std::optional<T>` | `*T` | `T \| null` |
| `enum` | `number` (`i32`) | `IntEnum` | `enum` | `enum` | `enum class : int32_t` | `type E int32` | `enum` |
| `struct` | `object` | `@dataclass` | `struct` | `sealed record` | `struct` | `struct` | `interface` |
| `union` | `{"kind": ...}` | `@dataclass` union | `#[serde(tag="kind")] enum` | `abstract record` | `std::variant<...>` | `Variant` interface + wrapper | discriminated union |

:::note JavaScript の 64-bit 整数精度
TypeScript ホスト（`@vivarium/host`）では `.viv` の `i64` / `u64` を `bigint` へマップし、ゼロ依存のロスレス JSON コーデック（`parseLosslessJson` / `stringifyLosslessJson`）でシリアライズ／デシリアライズします。これにより ±2⁵³ を超える 64-bit 整数も全 6 言語で丸めなく保持されます。
:::

## デフォルト値

フィールドまたはメソッド引数には、型に応じたデフォルト値を指定できます。

- `bool`: `true` / `false`
- 整数 (`i32`, `i64`, `u32`, `u64`): 整数リテラル（符号なし型への負値は検証エラー）
- 浮動小数点 (`f32`, `f64`): 小数または指数リテラル
- `string`: 文字列リテラル
- `Option<T>`: `none` または `T` の有効なデフォルト値
- `List<T>`: `[]`（Python では共有ミュータブル既定値を避け、`field(default_factory=list)` および `None` 初期化へ変換されます）
- `enum`: `EnumName.MemberName`

ワイヤー JSON 上でデフォルト値を持つフィールドが省略された場合、全言語のデコーダがスキーマ定義のデフォルト値を補完します。

## キーワードエスケープ

`.viv` の識別子がターゲット言語の予約語（例: Python の `from` や `class`、Rust の `type`、C# の `event` 等）と衝突した場合、各言語のコード生成器が自動的に安全な識別子へエスケープします。ワイヤー JSON のキー名は元の `.viv` 識別子がそのまま維持されます。

- Python: 末尾に `_` を付与（例: `from` → `from_`）
- Rust: `r#` 生識別子を使用（例: `type` → `r#type`）
- C#: `@` 接頭辞を使用（例: `event` → `@event`）
- C++20 / Go / TypeScript: 各言語で安全な接尾辞または識別子変換を適用
