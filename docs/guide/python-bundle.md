---
id: python-bundle
title: CPython スタンドアロン同梱
sidebar_position: 11
---

# CPython スタンドアロン同梱

`crates/vivarium-python` は、16 エントリの SHA-256 固定マニフェスト (CPython `3.14.11` / `3.15.3`) から隔離済みランタイムを取得・展開・キャッシュします。

## CLI (`vivarium python bundle`)

```bash
cargo run -p vivarium-cli -- python bundle \
  --output-dir ./dist/runtime \
  --cache-dir ./cache/python
```

主な機能:
- `fs2` ファイルロックによる並行ビルド安全性
- tar/zip パストラバーサル防止、Windows 非管理者環境での symlink コピーフォールバック
- `__pycache__` / `test` ディレクトリ削除、ルート `LICENSE` 確認
- Windows `._pth` + `sitecustomize.py` ブリッジによる `PYTHONHOME` 隔離
- `--wheelhouse` / `--offline` 対応、`.vivarium-stamp.json` による冪等スキップ

## C ABI (`vivarium_python_ensure_bundle`)

`vivarium-ffi` は既定で `python-provisioner` feature を有効にしており、C# / C++20 / Go / TypeScript から直接呼び出して実行時にランタイムを準備できます。不要な場合は `--no-default-features` で除外できます。
