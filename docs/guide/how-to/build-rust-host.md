---
sidebar_position: 1
---

# Rust ホストを構築・組み込む

純 Rust のホストアプリケーションでは、`vivarium` クレートを使って C ABI 境界を経由せずに `vivarium-core` を直接操作できます。

## 1. 依存関係の追加

`Cargo.toml` に `vivarium` と `serde_json` を追加します。

```toml
[dependencies]
vivarium = { path = "../../crates/vivarium" }
serde_json = "1"
```

## 2. マクロと `Contract<H>` で契約を定義する

`vivarium_enum!`・`vivarium_struct!`・`vivarium_union!` でワイヤ型を定義し、`Contract<H>` にイベント・コマンド・クエリを登録します。

```rust
use vivarium::{
    arg, vivarium_struct, vivarium_union, Contract, DType, RequestContext, RpcError,
    TensorRef, VivariumType,
};

vivarium_struct! {
    /// Note entity exposed directly from Rust.
    pub struct Note {
        /// Unique integer identifier assigned by the host.
        pub id: i32,
        /// UTF-8 note body text.
        pub text: String,
    }
}

vivarium_union! {
    /// Typed domain error returned when adding invalid notes.
    pub enum StudioError {
        /// Indicates blank or whitespace-only note text.
        InvalidText {
            /// Human-readable validation failure reason.
            reason: String,
        },
    }
}
```

## 3. ハンドラと `Contract::run` を組み込む

```rust
use std::sync::{Arc, Mutex};
use vivarium::{HostConfig, TransactionCallbacks};

#[derive(Default)]
struct State {
    next_id: i32,
    notes: Vec<Note>,
    snapshot: Option<(i32, Vec<Note>)>,
}

#[derive(Default)]
struct Handler {
    state: Mutex<State>,
}

impl Handler {
    fn note_add(&self, ctx: &RequestContext<'_>, text: String) -> Result<Note, StudioError> {
        if text.trim().is_empty() {
            return Err(StudioError::InvalidText {
                reason: "text must not be empty".to_string(),
            });
        }
        let mut st = self.state.lock().unwrap();
        st.next_id += 1;
        let note = Note { id: st.next_id, text };
        st.notes.push(note.clone());
        drop(st);
        let ev = serde_json::to_vec(&note.to_wire()).unwrap();
        let _ = ctx.host.publish_event("note.added", &ev);
        Ok(note)
    }

    fn note_list(&self) -> Vec<Note> {
        self.state.lock().unwrap().notes.clone()
    }

    fn tensor_alloc_f32(&self, ctx: &RequestContext<'_>, count: i64, fill: f32) -> Result<TensorRef, RpcError> {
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

    fn tensor_sum_f32(&self, ctx: &RequestContext<'_>, tensor: TensorRef) -> Result<f64, RpcError> {
        let pin = ctx
            .pin_lease(&tensor.blob.lease_id)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let offset = usize::try_from(tensor.blob.offset_bytes)
            .map_err(|_| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid offset"))?;
        let byte_len = usize::try_from(tensor.blob.byte_length)
            .ok()
            .filter(|&l| l % 4 == 0)
            .ok_or_else(|| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid length"))?;
        let end = offset
            .checked_add(byte_len)
            .filter(|&e| e <= pin.byte_length())
            .ok_or_else(|| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "out of bounds"))?;
        let mut sum = 0.0f64;
        unsafe {
            let bytes = &pin.as_slice()[offset..end];
            for &chunk in bytes.as_chunks::<4>().0 {
                sum += f64::from(f32::from_ne_bytes(chunk));
            }
        }
        Ok(sum)
    }
}

let contract = Contract::<Handler>::new("studio")
    .event::<Note>("note.added", "Fired when a note is added.")
    .command1("note.add", (arg::<String>("text"),), |h, ctx, text| h.note_add(ctx, text))
    .query0("note.list", (), |h, _ctx| h.note_list())
    .command2("tensor.alloc_f32", (arg::<i64>("count"), arg::<f32>("fill")), |h, ctx, c, f| {
        h.tensor_alloc_f32(ctx, c, f)
    })
    .query1("tensor.sum_f32", (arg::<TensorRef>("tensor"),), |h, ctx, t| h.tensor_sum_f32(ctx, t));

contract.export_python_sdk("./sdk_out")?;
let host = Arc::new(contract.create_host(HostConfig::new(String::new()))?);
host.start()?;

let handler = Arc::new(Handler::default());
let tx = TransactionCallbacks {
    on_begin: Box::new(|h: &Handler, _, _| {
        let mut st = h.state.lock().unwrap();
        st.snapshot = Some((st.next_id, st.notes.clone()));
        Ok(())
    }),
    on_commit: Box::new(|h: &Handler, _| {
        h.state.lock().unwrap().snapshot = None;
        Ok(())
    }),
    on_rollback: Box::new(|h: &Handler, _| {
        let mut st = h.state.lock().unwrap();
        if let Some((next_id, notes)) = st.snapshot.take() {
            st.next_id = next_id;
            st.notes = notes;
        }
        Ok(())
    }),
};
contract.run(&host, handler, Some(tx), |_| {});
```

`Contract::run` はクエリを並列実行し、コマンドとトランザクション境界を専用 FIFO レーンで直列実行します。`Host::stop` を呼ぶとキュー排出と実行中ワーカーの完了を待ってから戻ります。

## 実行可能なサンプル

```bash
cargo run --manifest-path samples/rust/Cargo.toml
```

- サンプル全体: `samples/rust/src/main.rs`
- API 詳細: [Rust SDK API リファレンス](../reference/api/rust-sdk.md)
