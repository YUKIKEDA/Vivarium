//! Ergonomic pure-Rust host SDK for Vivarium v2.
//!
//! Wraps `vivarium-core` directly with zero C ABI overhead while exposing the exact same
//! Poll event loop, R/W gate, batch normalization, bidirectional shared memory, and
//! supervised script model as `vivarium_ffi`.

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

pub use vivarium_core::{
    compute_tensor_layout, resolve_python, rpc_code, BlobRef, CoreError, DType, DlDataType,
    DlDevice, DlManagedTensor, DlTensor, EventKind, Host, HostConfig, HostEvent, PythonSource,
    ScriptOptions, ShmArena, ShmPin, StatusCode, TensorRef, PROTOCOL_VERSION,
};
pub use vivarium_schema::SchemaIr;

/// Structured JSON-RPC error returned from generated host handler methods.
#[derive(Debug, Clone)]
pub struct RpcError {
    pub code: i32,
    pub message: String,
    pub data_json: Option<Vec<u8>>,
}

impl RpcError {
    pub fn new(code: i32, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
            data_json: None,
        }
    }

    pub fn validation(message: impl Into<String>) -> Self {
        Self::new(rpc_code::VALIDATION_ERROR, message)
    }

    pub fn domain<T: serde::Serialize>(message: impl Into<String>, payload: &T) -> Self {
        Self {
            code: rpc_code::VALIDATION_ERROR,
            message: message.into(),
            data_json: serde_json::to_vec(payload).ok(),
        }
    }

    pub fn cancelled() -> Self {
        Self::new(rpc_code::OPERATION_CANCELLED, "operation cancelled")
    }

    pub fn internal(message: impl Into<String>) -> Self {
        Self::new(rpc_code::INTERNAL_ERROR, message)
    }

    pub fn invalid_params(message: impl Into<String>) -> Self {
        Self::new(rpc_code::INVALID_PARAMS, message)
    }
}

/// Cooperative cancellation token passed to host handlers.
#[derive(Clone)]
pub struct CancelToken {
    flag: Arc<AtomicBool>,
}

impl CancelToken {
    pub fn new() -> Self {
        Self {
            flag: Arc::new(AtomicBool::new(false)),
        }
    }

    pub fn cancel(&self) {
        self.flag.store(true, Ordering::SeqCst);
    }

    pub fn is_cancelled(&self) -> bool {
        self.flag.load(Ordering::SeqCst)
    }
}

impl Default for CancelToken {
    fn default() -> Self {
        Self::new()
    }
}

/// Per-request context passed to generated Rust host handler methods.
pub struct RequestContext<'a> {
    pub host: &'a Host,
    pub req_id: u64,
    pub tx_id: u64,
    pub session_id: u64,
    pub cancel: CancelToken,
}

impl<'a> RequestContext<'a> {
    /// Emits a lightweight `$/progress` notification (clamped to `0.0..=1.0`).
    pub fn report_progress(&self, progress: f64, message: Option<&str>) {
        let _ = self.host.report_progress(self.req_id, progress, message);
    }

    /// Returns whether the caller requested cooperative cancellation.
    pub fn is_cancelled(&self) -> bool {
        self.cancel.is_cancelled()
    }

    /// Allocates a shared-memory blob owned by the calling session (or host if `tx` is broadcast).
    pub fn alloc_blob(
        &self,
        byte_len: usize,
        read_only: bool,
    ) -> Result<(BlobRef, ShmPin), CoreError> {
        self.host
            .shm()
            .alloc_blob(byte_len, read_only, Some(self.session_id))
    }

    /// Allocates a shared-memory tensor owned by the calling session.
    pub fn alloc_tensor(
        &self,
        dtype: DType,
        shape: &[i64],
        read_only: bool,
    ) -> Result<(TensorRef, ShmPin), CoreError> {
        self.host
            .shm()
            .alloc_tensor(dtype, shape, read_only, Some(self.session_id))
    }

    /// Pins an existing shared-memory lease by ID.
    pub fn pin_lease(&self, lease_id: &str) -> Result<ShmPin, CoreError> {
        self.host.shm().pin_lease(lease_id)
    }

    /// Releases a shared-memory lease by ID.
    pub fn release_lease(&self, lease_id: &str) -> bool {
        self.host.shm().release_lease_by_host(lease_id)
    }
}

/// Helper for running a blocking event loop with `wait_event` timeout polling.
pub fn run_event_loop<F>(host: &Host, mut on_event: F)
where
    F: FnMut(HostEvent),
{
    while let Some(ev) = host.wait_event(Some(Duration::from_millis(250))) {
        on_event(ev);
    }
}
