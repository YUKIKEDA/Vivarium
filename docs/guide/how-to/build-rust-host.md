---
sidebar_position: 1
---

# Rust ホストを構築・組み込む

純 Rust のホストアプリケーションでは、`vivarium` クレートを使って C ABI 境界を経由せずに `vivarium-core` を直接操作できます。

## 1. 依存関係の追加

`Cargo.toml` に `vivarium`（および必要に応じて `serde` / `serde_json`）を追加します。

```toml
[dependencies]
vivarium = { path = "../../crates/vivarium" }
serde_json = "1"
```

## 2. コード生成設定 (`vivarium.toml`)

```toml
[codegen.rust]
out_dir = "../rust/src/generated"
```

`vivarium codegen --config vivarium.toml` を実行すると、`mod.rs` に以下が生成されます。

- `PACKAGE_NAME` / `ENV_PREFIX` / `SCHEMA_JSON`
- `enum` / `struct` / `union` 型定義（`bytes` フィールドは `Vec<u8>` + Base64 `serde` 自動変換）
- `<Pkg>Handler` トレイト（`.viv` の `///` コメント付き）
- `dispatch_request` / `is_query`
- `events` モジュール（イベントトピック定数）
- `PYTHON_SDK_FILES` / `export_python_sdk`

## 3. ハンドラトレイトを実装する

```rust
use generated::{Note, StudioError, StudioHandler, events};
use vivarium::{DType, RequestContext, RpcError, TensorRef};

impl StudioHandler for Handler {
    fn note_add(&mut self, ctx: &RequestContext<'_>, text: String) -> Result<Note, StudioError> {
        if text.trim().is_empty() {
            return Err(StudioError::InvalidText {
                reason: "text must not be empty".to_string(),
            });
        }
        let note = Note { id: 1, text };
        let ev = serde_json::to_vec(&note).unwrap();
        let _ = ctx.host.publish_event(events::NOTE_ADDED, &ev);
        Ok(note)
    }

    fn note_list(&mut self, _ctx: &RequestContext<'_>) -> Result<Vec<Note>, RpcError> {
        Ok(vec![])
    }

    fn tensor_alloc_f32(
        &mut self,
        ctx: &RequestContext<'_>,
        count: i64,
        fill: f32,
    ) -> Result<TensorRef, RpcError> {
        let (desc, pin) = ctx
            .alloc_tensor(DType::F32, &[count], false)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let n = count.max(0) as usize;
        unsafe {
            let ptr = pin.as_mut_ptr().cast::<f32>();
            for i in 0..n {
                std::ptr::write(ptr.add(i), fill);
            }
        }
        let _ = pin.flush();
        Ok(desc)
    }

    fn tensor_sum_f32(
        &mut self,
        ctx: &RequestContext<'_>,
        tensor: TensorRef,
    ) -> Result<f64, RpcError> {
        let pin = ctx
            .pin_lease(&tensor.blob.lease_id)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let byte_len = usize::try_from(tensor.blob.byte_length)
            .ok()
            .filter(|&len| len <= pin.byte_length())
            .ok_or_else(|| {
                RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "out of bounds")
            })?;
        let count = byte_len / std::mem::size_of::<f32>();
        let mut sum = 0.0f64;
        unsafe {
            for &v in std::slice::from_raw_parts(pin.as_ptr().cast::<f32>(), count) {
                sum += f64::from(v);
            }
        }
        Ok(sum)
    }
}
```

## 4. `Host` を起動してイベントループを回す

```rust
use std::sync::Arc;
use generated::{dispatch_request, SCHEMA_JSON};
use vivarium::{CancelToken, Host, HostConfig, HostEvent, RequestContext};

let mut cfg = HostConfig::new(SCHEMA_JSON);
cfg.window_title = "My Rust App".to_string();
cfg.enable_session_discovery = true;

let host = Arc::new(Host::create(cfg)?);
host.start()?;

while let Some(ev) = host.wait_event(None) {
    match ev {
        HostEvent::Request { req_id, tx_id, session_id, method, payload_json, .. } => {
            let ctx = RequestContext {
                host: &host,
                req_id,
                tx_id,
                session_id,
                cancel: CancelToken::new(),
            };
            match dispatch_request(&mut handler, &ctx, &method, &payload_json) {
                Ok(json) => { let _ = host.reply_ok(req_id, &json); }
                Err(err) => {
                    let _ = host.reply_err(req_id, err.code, &err.message, err.data_json.as_deref());
                }
            }
        }
        HostEvent::TxBegin { req_id, .. }
        | HostEvent::TxCommit { req_id, .. }
        | HostEvent::TxRollback { req_id, .. } => {
            let _ = host.reply_ok(req_id, b"null");
        }
        _ => {}
    }
}
```

## 実行可能なサンプル

```bash
cargo run --manifest-path samples/rust/Cargo.toml
```

- サンプル全体: `samples/rust/src/main.rs`
- API 詳細: [Rust SDK API リファレンス](../reference/api/rust-sdk.md)
