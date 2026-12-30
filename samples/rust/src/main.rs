//! Sample pure-Rust Vivarium host defined natively via [`vivarium::contract`].
//!
//! Exports the Python guest SDK to a temporary directory and runs `plugins/demo.py` against it.

use std::path::PathBuf;
use std::process::Command;
use std::sync::{Arc, Mutex};
use std::thread;

use vivarium::{
    arg, vivarium_struct, vivarium_union, Contract, DType, HostConfig, RequestContext, RpcError,
    TensorRef, TransactionCallbacks,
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

/// In-memory note store shared between the host event loop and handler invocations.
#[derive(Default)]
struct State {
    /// Monotonic identifier assigned to newly created notes.
    next_id: i32,
    /// Current ordered list of notes.
    notes: Vec<Note>,
    /// Checkpoint captured on `tx_begin` for rollback if a transaction aborts.
    snapshot: Option<(i32, Vec<Note>)>,
}

/// Request handler binding native `studio` contract methods to [`State`].
#[derive(Default)]
struct Handler {
    /// Shared mutex-protected note store.
    state: Mutex<State>,
}

impl Handler {
    /// Appends a non-empty note, releases the lock, and broadcasts `note.added`.
    fn note_add(&self, ctx: &RequestContext<'_>, text: String) -> Result<Note, StudioError> {
        if text.trim().is_empty() {
            return Err(StudioError::InvalidText {
                reason: "text must not be empty".to_string(),
            });
        }
        let mut st = self.state.lock().unwrap();
        st.next_id += 1;
        let note = Note {
            id: st.next_id,
            text,
        };
        st.notes.push(note.clone());
        // Drop the state lock before publishing the IPC notification to avoid holding it over I/O.
        drop(st);
        let ev = serde_json::to_vec(&vivarium::VivariumType::to_wire(&note)).unwrap();
        let _ = ctx.host.publish_event("note.added", &ev);
        Ok(note)
    }

    /// Returns a cloned snapshot of all stored notes.
    fn note_list(&self) -> Vec<Note> {
        self.state.lock().unwrap().notes.clone()
    }

    /// Allocates a 1-D `f32` shared-memory tensor and fills every element with `fill`.
    fn tensor_alloc_f32(
        &self,
        ctx: &RequestContext<'_>,
        count: i64,
        fill: f32,
    ) -> Result<TensorRef, RpcError> {
        let (desc, pin) = ctx
            .alloc_tensor(DType::F32, &[count], false)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let n = count.max(0) as usize;
        // SAFETY: `alloc_tensor` created a writable, `f32`-aligned mapping of `n * size_of::<f32>()`
        // bytes, and `pin` keeps the mapping live for the duration of this loop.
        unsafe {
            let ptr = pin.as_mut_ptr().cast::<f32>();
            for i in 0..n {
                std::ptr::write(ptr.add(i), fill);
            }
        }
        let _ = pin.flush();
        Ok(desc)
    }

    /// Pins a caller-supplied `f32` shared-memory tensor and returns the `f64` sum of its elements.
    fn tensor_sum_f32(&self, ctx: &RequestContext<'_>, tensor: TensorRef) -> Result<f64, RpcError> {
        let pin = ctx
            .pin_lease(&tensor.blob.lease_id)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let offset = usize::try_from(tensor.blob.offset_bytes).map_err(|_| {
            RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid offset")
        })?;
        let byte_len = usize::try_from(tensor.blob.byte_length)
            .ok()
            .filter(|&l| l % 4 == 0)
            .ok_or_else(|| {
                RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid length")
            })?;
        let end = offset
            .checked_add(byte_len)
            .filter(|&e| e <= pin.byte_length())
            .ok_or_else(|| {
                RpcError::new(
                    vivarium::rpc_code::SHARED_MEMORY_ERROR,
                    "tensor ref exceeds pinned lease bounds",
                )
            })?;
        let mut sum = 0.0f64;
        // SAFETY: `pin` stays alive for this block and `end <= pin.byte_length()` was verified above.
        // Reading bytes with `from_ne_bytes` respects `offset` without assuming `f32` pointer alignment.
        unsafe {
            let bytes = &pin.as_slice()[offset..end];
            for &chunk in bytes.as_chunks::<4>().0 {
                sum += f64::from(f32::from_ne_bytes(chunk));
            }
        }
        Ok(sum)
    }
}

/// Exports the Python guest SDK, starts the host, executes `plugins/demo.py`, and cleans up.
fn main() {
    let contract = Contract::<Handler>::new("studio")
        .event::<Note>("note.added", "Fired when a note is added.")
        .command1("note.add", (arg::<String>("text"),), |h, ctx, text| {
            h.note_add(ctx, text)
        })
        .query0("note.list", (), |h, _ctx| h.note_list())
        .command2(
            "tensor.alloc_f32",
            (arg::<i64>("count"), arg::<f32>("fill")),
            |h, ctx, count, fill| h.tensor_alloc_f32(ctx, count, fill),
        )
        .query1(
            "tensor.sum_f32",
            (arg::<TensorRef>("tensor"),),
            |h, ctx, tensor| h.tensor_sum_f32(ctx, tensor),
        );

    let sdk_dir = std::env::temp_dir().join(format!("vivarium_rs_sdk_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&sdk_dir);
    contract
        .export_python_sdk(&sdk_dir)
        .expect("export python sdk");

    let mut cfg = HostConfig::new(String::new());
    cfg.window_title = "Vivarium Rust Sample".to_string();
    let host = Arc::new(contract.create_host(cfg).expect("create host"));
    host.start().expect("start host");

    let handler = Arc::new(Handler::default());
    let h_loop = Arc::clone(&host);
    // Run the host event loop on a worker thread so the main thread waits on `demo.py`.
    let loop_thread = thread::spawn(move || {
        let tx = TransactionCallbacks {
            on_begin: Box::new(|h: &Handler, _tx_id, _label| {
                let mut st = h.state.lock().unwrap();
                st.snapshot = Some((st.next_id, st.notes.clone()));
                Ok(())
            }),
            on_commit: Box::new(|h: &Handler, _tx_id| {
                h.state.lock().unwrap().snapshot = None;
                Ok(())
            }),
            on_rollback: Box::new(|h: &Handler, _tx_id| {
                let mut st = h.state.lock().unwrap();
                if let Some((next_id, notes)) = st.snapshot.take() {
                    st.next_id = next_id;
                    st.notes = notes;
                }
                Ok(())
            }),
        };
        contract.run(&h_loop, handler, Some(tx), |_| {});
    });

    // Hand endpoint, token, and generated Python SDK location to the guest script.
    let py = std::env::var("PYTHON").unwrap_or_else(|_| "python".to_string());
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("..");
    let status = Command::new(py)
        .arg(root.join("plugins").join("demo.py"))
        .env("STUDIO_PIPE", host.endpoint())
        .env("STUDIO_TOKEN", host.auth_token())
        .env("PYTHONPATH", &sdk_dir)
        .status()
        .expect("run demo.py");

    host.stop();
    let _ = loop_thread.join();
    let _ = std::fs::remove_dir_all(&sdk_dir);
    std::process::exit(status.code().unwrap_or(1));
}
