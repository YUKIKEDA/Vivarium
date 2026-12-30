---
id: quickstart
title: クイックスタート
sidebar_position: 2
---

# クイックスタート

`samples/shared/vivarium.toml` と `samples/shared/studio.viv` を使い、契約生成からホスト・Python 実行までの最短手順を示します。

## 1. 契約ファイル (`vivarium.toml` / `studio.viv`)

```toml
[package]
name = "studio"
version = "0.1.0"
env_prefix = "STUDIO"
app_folder = "vivarium_studio_sample"
schema = "studio.viv"

[codegen.python]
out_dir = "../generated/python"

[codegen.rust]
out_dir = "../rust/src/generated"
```

## 2. 検証とコード生成

```bash
cargo run -p vivarium-cli -- schema check --config samples/shared/vivarium.toml
cargo run -p vivarium-cli -- schema dump --config samples/shared/vivarium.toml
cargo run -p vivarium-cli -- codegen --config samples/shared/vivarium.toml
```

## 3. リリース FFI ライブラリのビルド

C# / C++20 / Go / TypeScript から接続する場合は `vivarium_ffi` をリリースビルドします。

```bash
cargo build --release -p vivarium-ffi
```

生成物:
- Windows: `target/release/vivarium_ffi.dll` (+ `vivarium_ffi.dll.lib`)
- Linux: `target/release/libvivarium_ffi.so`
- macOS: `target/release/libvivarium_ffi.dylib`

## 4. サンプルの実行 (Rust)

```bash
cargo run --manifest-path samples/rust/Cargo.toml
```

`demo.py` が Batch トランザクション・型付きドメインエラー (`StudioError`)・ゼロコピー `TensorRef` 更新を実行し、`STUDIO_DEMO_OK notes=2 sum=20.0` を出力して終了します。
