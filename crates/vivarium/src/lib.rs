//! Ergonomic pure-Rust host SDK for Vivarium v2.
//!
//! Wraps `vivarium-core` directly with zero C ABI overhead while exposing the exact same
//! Poll event loop, R/W gate, batch normalization, bidirectional shared memory, and
//! supervised script model as `vivarium_ffi`.

#![warn(missing_docs)]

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
    /// JSON-RPC numeric error code.
    pub code: i32,
    /// Human-readable error message.
    pub message: String,
    /// Optional serialized JSON error payload.
    pub data_json: Option<Vec<u8>>,
}

impl RpcError {
    /// Creates an error with an explicit JSON-RPC code and message.
    pub fn new(code: i32, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
            data_json: None,
        }
    }

    /// Creates a validation error (`rpc_code::VALIDATION_ERROR`).
    pub fn validation(message: impl Into<String>) -> Self {
        Self::new(rpc_code::VALIDATION_ERROR, message)
    }

    /// Creates a validation error carrying a typed JSON-serialized domain payload.
    pub fn domain<T: serde::Serialize>(message: impl Into<String>, payload: &T) -> Self {
        Self {
            code: rpc_code::VALIDATION_ERROR,
            message: message.into(),
            data_json: serde_json::to_vec(payload).ok(),
        }
    }

    /// Creates an operation-cancelled error (`rpc_code::OPERATION_CANCELLED`).
    pub fn cancelled() -> Self {
        Self::new(rpc_code::OPERATION_CANCELLED, "operation cancelled")
    }

    /// Creates an internal server error (`rpc_code::INTERNAL_ERROR`).
    pub fn internal(message: impl Into<String>) -> Self {
        Self::new(rpc_code::INTERNAL_ERROR, message)
    }

    /// Creates an invalid-parameters error (`rpc_code::INVALID_PARAMS`).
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
    /// Creates a new uncancelled token.
    pub fn new() -> Self {
        Self {
            flag: Arc::new(AtomicBool::new(false)),
        }
    }

    /// Marks the token as cancelled.
    pub fn cancel(&self) {
        self.flag.store(true, Ordering::SeqCst);
    }

    /// Returns whether cancellation has been requested.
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
    /// Borrowed host instance handling the request.
    pub host: &'a Host,
    /// Unique JSON-RPC request identifier.
    pub req_id: u64,
    /// Active transaction identifier, or `0` outside a transaction.
    pub tx_id: u64,
    /// Originating guest session identifier.
    pub session_id: u64,
    /// Cooperative cancellation token for this request.
    pub cancel: CancelToken,
}

impl RequestContext<'_> {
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
