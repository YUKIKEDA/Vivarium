---
id: host-rust
title: Rust ホストガイド
sidebar_position: 5
---

# Rust ホストガイド (`vivarium`)

`crates/vivarium` は `vivarium-core` を直接ラップする純 Rust ホスト SDK です。FFI 境界のオーバーヘッドなしで利用できます。

## 特徴

- `run_event_loop` によるシンプルな Poll ループ
- `RpcError::domain("msg", &err)` による型付き `throws` 応答
- `ctx.alloc_tensor` / `ctx.pin_lease` による RAII ピン管理
- `CancelToken` による協調キャンセル

## 実行例

```bash
cargo run --manifest-path samples/rust/Cargo.toml
```

実装全体は `samples/rust/src/main.rs` を参照してください。
