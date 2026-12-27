---
sidebar_position: 8
---

# スキーマ JSON から言語中立に Python SDK を生成する

Vivarium の Python SDK 生成器は中間スキーマ（`vivarium.schema.json`）だけを入力とする独立パッケージ（`python/vivarium_codegen`）として分離されています。将来の C++ 単体ホスト（`vivarium-cpp`）など C# 以外のホストからでも、同じ形式でスキーマ JSON を出力するだけで同一の Python SDK を生成できます。

## 1. スキーマ JSON を出力する

`Vivarium.SampleHost` の場合、`--emit-schema` で埋め込みスキーマを書き出せます。

```bash
dotnet run --project samples/Vivarium.SampleHost -c Release -- --emit-schema ./artifacts/vivarium.schema.json
```

プログラムコードから取得する場合は `VivariumGeneratedRouter.Instance.SchemaJson` を使用します。

## 2. `vivarium_codegen` CLI で SDK を生成する

標準ライブラリのみで動作するため、追加の依存インストールは不要です。

```bash
PYTHONPATH=python python -m vivarium_codegen \
  --schema ./artifacts/vivarium.schema.json \
  --out ./artifacts/generated_sdk_py
```

`python/` を `pip install ./python` でインストールすれば、`vivarium-codegen` コマンドとして直接呼び出せます。

```bash
vivarium-codegen --schema ./artifacts/vivarium.schema.json --out ./artifacts/generated_sdk_py
```

生成先には `./artifacts/generated_sdk_py/pyproject.toml`（`pip install -e` / `uv pip install -e` 対応）と `./artifacts/generated_sdk_py/<packageName>/` ディレクトリが作成され、以下が出力されます。

- `pyproject.toml`: 仮想環境へそのままインストールできるパッケージ定義
- `__init__.py` / `__init__.pyi`: クライアント、名前空間クラス、`connect()`、`list_sessions()`、公開シンボルの再エクスポート
- `types.py` / `types.pyi`: `IntEnum`、`@dataclass(frozen=True, slots=True)` DTO（`to_wire` / `from_wire` 付き）
- `py.typed`: PEP 561 マーカー
- `_errors.py`, `_transport.py`, `_discovery.py`, `_transaction.py`, `_shm.py`, `_client.py`: ゼロ依存ランタイムコア

## 3. C# エミッタとのバイト一致パリティを検証する

CI と同じ方法で、C# `router.ExportPythonSdk(...)` の出力と Python `vivarium_codegen` の出力が全ファイル・バイト単位で一致することを検証できます。

```bash
dotnet run --project samples/Vivarium.SampleHost -c Release --no-build -- --emit-sdk ./artifacts/generated_sdk
PYTHONPATH=python python -m vivarium_codegen --schema ./artifacts/vivarium.schema.json --out ./artifacts/generated_sdk_py
python -c "import pathlib; a=pathlib.Path('artifacts/generated_sdk'); b=pathlib.Path('artifacts/generated_sdk_py'); fa=sorted(p.relative_to(a) for p in a.rglob('*') if p.is_file()); fb=sorted(p.relative_to(b) for p in b.rglob('*') if p.is_file()); assert fa==fb, (fa, fb); diffs=[str(r) for r in fa if (a/r).read_bytes()!=(b/r).read_bytes()]; assert not diffs, diffs; print(f'PARITY OK: {len(fa)} files')"
```

## 関連リンク

- スキーマ JSON の構造定義: [スキーマ仕様と共有メモリ TensorRef](../reference/schema-and-shared-memory.md)
- パリティ保証の設計: [ゼロリフレクション設計と C#/Python コード生成パリティ](../explanation/reflection-free-codegen.md)
