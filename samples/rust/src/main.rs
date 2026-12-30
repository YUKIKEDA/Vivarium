//! Sample pure-Rust Vivarium host demonstrating notes CRUD, transactions, events, and
//! shared-memory `f32` tensor exchange with `plugins/demo.py`.

/// Generated schema types, event constants, and request dispatcher for the sample app.
mod generated;

use std::path::PathBuf;
use std::process::Command;
use std::sync::{Arc, Mutex};
use std::thread;

use generated::{
    dispatch_request, events, Note, StudioError, StudioHandler, ENV_PREFIX, SCHEMA_JSON,
};
use vivarium::{
    CancelToken, DType, Host, HostConfig, HostEvent, RequestContext, RpcError, TensorRef,
};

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

/// Request handler binding generated `StudioHandler` methods to [`State`].
struct Handler {
    /// Shared mutex-protected note store.
    state: Arc<Mutex<State>>,
}

impl StudioHandler for Handler {
    /// Appends a non-empty note, releases the lock, and broadcasts `events::NOTE_ADDED`.
    fn note_add(&mut self, ctx: &RequestContext<'_>, text: String) -> Result<Note, StudioError> {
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
        let ev = serde_json::to_vec(&note).unwrap();
        let _ = ctx.host.publish_event(events::NOTE_ADDED, &ev);
        Ok(note)
    }

    /// Returns a cloned snapshot of all stored notes.
    fn note_list(&mut self, _ctx: &RequestContext<'_>) -> Result<Vec<Note>, RpcError> {
        Ok(self.state.lock().unwrap().notes.clone())
    }

    /// Allocates a 1-D `f32` shared-memory tensor and fills every element with `fill`.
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
    fn tensor_sum_f32(
        &mut self,
        ctx: &RequestContext<'_>,
        tensor: TensorRef,
    ) -> Result<f64, RpcError> {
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

/// Starts the sample host, runs the event loop on a background thread, executes `plugins/demo.py`,
/// and stops the host once the Python script exits.
fn main() {
    let mut cfg = HostConfig::new(SCHEMA_JSON);
    cfg.window_title = "Vivarium Rust Sample".to_string();
    let host = Arc::new(Host::create(cfg).expect("create host"));
    host.start().expect("start host");

    let state = Arc::new(Mutex::new(State::default()));
    let h_loop = Arc::clone(&host);
    let st_loop = Arc::clone(&state);
    // Run the host Poll loop on a worker thread so the main thread can wait for `demo.py` to exit.
    let loop_thread = thread::spawn(move || {
        while let Some(ev) = h_loop.wait_event(None) {
            match ev {
                HostEvent::Request {
                    req_id,
                    tx_id,
                    session_id,
                    method,
                    payload_json,
                    ..
                } => {
                    let mut app = Handler {
                        state: Arc::clone(&st_loop),
                    };
                    let ctx = RequestContext {
                        host: &h_loop,
                        req_id,
                        tx_id,
                        session_id,
                        cancel: CancelToken::new(),
                    };
                    match dispatch_request(&mut app, &ctx, &method, &payload_json) {
                        Ok(bytes) => {
                            let _ = h_loop.reply_ok(req_id, &bytes);
                        }
                        Err(err) => {
                            let _ = h_loop.reply_err(
                                req_id,
                                err.code,
                                &err.message,
                                err.data_json.as_deref(),
                            );
                        }
                    }
                }
                HostEvent::TxBegin { req_id, .. } => {
                    let mut st = st_loop.lock().unwrap();
                    st.snapshot = Some((st.next_id, st.notes.clone()));
                    let _ = h_loop.reply_ok(req_id, b"null");
                }
                HostEvent::TxCommit { req_id, .. } => {
                    st_loop.lock().unwrap().snapshot = None;
                    let _ = h_loop.reply_ok(req_id, b"null");
                }
                HostEvent::TxRollback { req_id, .. } => {
                    let mut st = st_loop.lock().unwrap();
                    if let Some((next_id, notes)) = st.snapshot.take() {
                        st.next_id = next_id;
                        st.notes = notes;
                    }
                    let _ = h_loop.reply_ok(req_id, b"null");
                }
                _ => {}
            }
        }
    });

    // Hand endpoint and auth token to the guest script via the schema-derived env var prefix.
    let py = std::env::var("PYTHON").unwrap_or_else(|_| "python".to_string());
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("..");
    let status = Command::new(py)
        .arg(root.join("plugins").join("demo.py"))
        .env(format!("{ENV_PREFIX}_PIPE"), host.endpoint())
        .env(format!("{ENV_PREFIX}_TOKEN"), host.auth_token())
        .env("PYTHONPATH", root.join("generated").join("python"))
        .status()
        .expect("run demo.py");

    host.stop();
    let _ = loop_thread.join();
    assert!(status.success(), "demo.py failed with {status}");
}
