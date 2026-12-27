---
sidebar_position: 4
---

# スキーマ仕様と共有メモリ TensorRef

## `vivarium.schema.json`（`schemaVersion: "1.0"`）

C# の `Vivarium.Generator` が生成し、C# / Python 双方の SDK エミッタが入力とする言語中立スキーマです。

```json
{
  "schemaVersion": "1.0",
  "packageName": "sample_app",
  "envPrefix": "SAMPLE_APP",
  "appFolderName": "sample_app",
  "enums": [
    {
      "name": "EntityKind",
      "summary": "Categorizes objects managed in the sample simulation scene.",
      "members": [{ "name": "Mesh", "value": 0 }, { "name": "Sensor", "value": 1 }]
    }
  ],
  "dtos": [
    {
      "name": "Vec3",
      "summary": "Represents a 3D Cartesian coordinate or displacement vector.",
      "fields": [
        {
          "cSharpName": "X",
          "wireName": "x",
          "pythonName": "x",
          "type": { "kind": "float", "nullable": false },
          "hasDefault": false
        }
      ]
    }
  ],
  "methods": [
    {
      "method": "scene.get_objects",
      "namespace": "scene",
      "actionName": "get_objects",
      "kind": "query",
      "parameters": [],
      "returnType": { "kind": "array", "elementType": { "kind": "dto", "targetName": "SceneObjectDto", "nullable": false }, "nullable": false }
    }
  ],
  "events": [
    {
      "topic": "scene.object_created",
      "payloadType": { "kind": "dto", "targetName": "ObjectCreatedEvent", "nullable": false }
    }
  ]
}
```

## 型マッピング表

| C# 型 | スキーマ `kind` | Python 型注釈 | 備考 |
| --- | --- | --- | --- |
| `bool` | `bool` | `bool` | Nullable は `bool \| None` |
| `byte` / `sbyte` / `short` / `ushort` / `int` / `uint` / `long` / `ulong` | `int` | `int` | 整数型全般 |
| `float` / `double` / `decimal` | `float` | `float` | 浮動小数・decimal |
| `string` | `str` | `str` | 文字列 |
| `TensorRef` | `tensor_ref` | `TensorRef` | ゼロコピー共有メモリ参照 |
| `enum` | `enum` | `<EnumName>` (`IntEnum`) | ワイヤ上は整数値 |
| `class` / `record` / `struct` | `dto` | `<DtoName>` (`@dataclass`) | 再帰自己参照にも対応 |
| `T[]` / `IEnumerable<T>` / `List<T>` | `array` | `list[T]` | ネスト配列対応 |
| `IDictionary<string, T>` / `IReadOnlyDictionary<string, T>` | `dict` | `dict[str, T]` | キーは `string` |
| `JsonElement` / `object` | `any` | `Any` | 動的 JSON 値 |

## デフォルト値と識別子エスケープ規則

- **非 Null デフォルト値の `from_wire`**: `hasDefault=True` かつ `defaultPythonLiteral != "None"` のフィールドは、受信 JSON にキーが存在しない場合のみ既定値へフォールバックします（例: `angular=(0.5 if "angular" not in raw else float(raw["angular"]))`）。100 文字を超える場合は自動的に複数行へ折り返されます。
- **Python 予約語エスケープ**: C# の名前空間・アクション名・引数名・プロパティ名を `snake_case` 化した結果が Python 3.11+ の予約語 35 語（`False`, `None`, `True`, `and`, `as`, `assert`, `async`, `await`, `break`, `class`, `continue`, `def`, `del`, `elif`, `else`, `except`, `finally`, `for`, `from`, `global`, `if`, `import`, `in`, `is`, `lambda`, `nonlocal`, `not`, `or`, `pass`, `raise`, `return`, `try`, `while`, `with`, `yield`）または `self` と衝突する場合、Python 識別子のみ末尾に `_` を付与します。`wireName` および JSON-RPC メソッド名は元の値を維持します。

## 共有メモリ `TensorRef` 仕様

| `dtype` コード | 要素サイズ | C# / C++ 対応型 | Python `memoryview` 形式 | NumPy `dtype` |
| --- | --- | --- | --- | --- |
| `u8` | 1 byte | `byte` / `uint8_t` | `B` | `\|u1` |
| `u16` | 2 bytes | `ushort` / `uint16_t` | `H` | `<u2` |
| `i32` | 4 bytes | `int` / `int32_t` | `i` | `<i4` |
| `i64` | 8 bytes | `long` / `int64_t` | `q` | `<i8` |
| `f32` | 4 bytes | `float` / `float` | `f` | `<f4` |
| `f64` | 8 bytes | `double` / `double` | `d` | `<f8` |

| `mapKind` | OS バッキング機構 | 既定の配置・命名 |
| --- | --- | --- |
| `win_named` | Windows ページファイルバックド Named Mapping（ディスク I/O なし） | `Local\vivarium_shm_<pid>_<leaseId>` |
| `file` | POSIX ファイルマッピング（Linux 既定はインメモリ `tmpfs` `/dev/shm`） | `/dev/shm/vivarium-<user>/vivarium_shm_<pid>_<leaseId>.bin` |
