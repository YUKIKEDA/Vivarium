---
sidebar_position: 8
---

# スキーマ JSON から言語中立に Python SDK を生成する

Vivarium の Python SDK 生成器は中間スキーマ（`vivarium.schema.json`）だけを入力とするゼロ依存ネイティブ C++20 実装（`vivarium_core` 内蔵）と、スタンドアロン Python CLI（`python/vivarium_codegen`）で構成されています。C# の `router.ExportPythonSdk(...)` も C++ の `export_python_sdk(...)` も `vivarium_core` をインメモリで呼び出すため、外部 Python インタープリタなしでも SDK を出力できます。

## 1. スキーマ JSON を出力する

`Vivarium.TestHost` の場合、`--emit-schema` で埋め込みスキーマを書き出せます。

```bash
dotnet run --project tests/Vivarium.TestHost -c Release -- --emit-schema ./artifacts/vivarium.schema.json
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

## 3. C# / Python / C++ エミッタの 3 経路バイト一致パリティを検証する

CI と同じ方法で、C# `router.ExportPythonSdk(...)`、Python `vivarium_codegen`、C++ `vivarium_cpp_test_host --emit-sdk` の出力が全ファイル・バイト単位で一致することを検証できます。

```bash
dotnet run --project tests/Vivarium.TestHost -c Release --no-build -- --emit-sdk ./artifacts/generated_sdk
./artifacts/cpp-build/vivarium_cpp_test_host --emit-sdk ./artifacts/generated_sdk_cpp
PYTHONPATH=python python -m vivarium_codegen --schema ./artifacts/vivarium.schema.json --out ./artifacts/generated_sdk_py
python -c "import pathlib; cs=pathlib.Path('artifacts/generated_sdk'); py=pathlib.Path('artifacts/generated_sdk_py'); cpp=pathlib.Path('artifacts/generated_sdk_cpp'); f_cs=sorted(p.relative_to(cs) for p in cs.rglob('*') if p.is_file()); f_py=sorted(p.relative_to(py) for p in py.rglob('*') if p.is_file()); f_cpp=sorted(p.relative_to(cpp) for p in cpp.rglob('*') if p.is_file()); assert f_cs==f_py==f_cpp; diffs=[str(r) for r in f_cs if not ((cs/r).read_bytes()==(py/r).read_bytes()==(cpp/r).read_bytes())]; assert not diffs, diffs; print(f'3-WAY PARITY OK: {len(f_cs)} files')"
```

## 関連リンク

- スキーマ JSON の構造定義: [スキーマ仕様と共有メモリ TensorRef](../reference/schema-and-shared-memory.md)
- パリティ保証の設計: [ゼロリフレクション設計と C#/Python コード生成パリティ](../explanation/reflection-free-codegen.md)
