---
id: schema-idl
title: .viv IDL と vivarium.toml リファレンス
sidebar_position: 4
---

# `.viv` IDL と `vivarium.toml` リファレンス

## `vivarium.toml`

```toml
[package]
name = "e2e_app"           # ASCII snake_case
version = "0.1.0"
env_prefix = "E2E_APP"     # 省略時は UPPER_SNAKE_CASE(name)
app_folder = "e2e_app"     # 省略時は name
schema = "e2e.viv"

[codegen.python]
out_dir = "../generated/python"

[codegen.rust]
out_dir = "../hosts/rust_host/src/generated"

[codegen.csharp]
out_dir = "../hosts/csharp_host/Generated"
namespace = "E2eApp.Generated"

[codegen.cpp]
out_dir = "../hosts/cpp_host/generated"
namespace = "e2e_app"

[codegen.go]
out_dir = "../hosts/go_host/generated"
package = "generated"

[codegen.typescript]
out_dir = "../hosts/ts_host/src/generated"
```

## サポート型

| `.viv` 型 | Wire JSON | 備考 |
| --- | --- | --- |
| `bool` | boolean | |
| `i32`, `i64`, `u32`, `u64`, `f32`, `f64` | number | |
| `string` | string | UTF-8 |
| `bytes` | string | Base64 エンコード |
| `JsonValue` | any | 任意の JSON 値 |
| `BlobRef` | object | 第 1 層 SHM 記述子 |
| `TensorRef` | object | 第 2 層 DLPack 互換 SHM 記述子 |
| `List<T>` | array | |
| `Map<string, T>` | object | キーは `string` のみ |
| `Option<T>` (`T?`) | `T \| null` | ネスト禁止 |
| `enum` | number (`i32`) | 重複値禁止 |
| `struct` | object | デフォルト値対応 |
| `union` | object | `{"kind":"<Variant>", ...}` (`kind` フィールド名禁止) |

## `throws` とエラーコード

メソッドに `throws ErrorUnion` を付与すると、JSON-RPC `-32002` + `error.data` としてタグ付き `union` を送受信します。

| コード | 意味 |
| --- | --- |
| `-32001` | 認証失敗 (`Unauthorized`) |
| `-32002` | バリデーション / ドメインエラー (`ValidationError`) |
| `-32003` | キャンセル (`OperationCancelled`) |
| `-32004` | トランザクション中断 (`TransactionAborted`) |
| `-32005` | 共有メモリエラー (`SharedMemoryError`) |
| `-32601` | メソッド未定義 (`MethodNotFound`) |
| `-32602` | パラメータ不正 (`InvalidParams`) |
| `-32603` | ホスト内部エラー (`InternalError`) |

## 正規化 JSON IR (`0.1`)

`vivarium schema dump --config vivarium.toml` で `schemaVersion: "0.1"` の正規化 JSON IR を確認できます。
