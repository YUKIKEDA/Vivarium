//! Ergonomic pure-Rust host SDK for Vivarium.
//!
//! Wraps [`vivarium_core`] directly with zero C ABI overhead while exposing the same Poll event
//! loop, R/W gate, batch normalization, bidirectional shared memory, and supervised script
//! lifecycle as `vivarium_ffi`.

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]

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
    /// JSON-RPC numeric error code (for example [`rpc_code::VALIDATION_ERROR`]).
    pub code: i32,
    /// Human-readable error message returned in `error.message`.
    pub message: String,
    /// Optional serialized JSON bytes attached to `error.data`.
    pub data_json: Option<Vec<u8>>,
}

impl RpcError {
    /// Creates an error with an explicit JSON-RPC status code and message.
    pub fn new(code: i32, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
            data_json: None,
        }
    }

    /// Creates a validation error using [`rpc_code::VALIDATION_ERROR`].
    pub fn validation(message: impl Into<String>) -> Self {
        Self::new(rpc_code::VALIDATION_ERROR, message)
    }

    /// Creates a typed domain error carrying `payload` serialized as JSON `error.data`.
    pub fn domain<T: serde::Serialize>(message: impl Into<String>, payload: &T) -> Self {
        Self {
            code: rpc_code::VALIDATION_ERROR,
            message: message.into(),
            data_json: serde_json::to_vec(payload).ok(),
        }
    }

    /// Creates a cancellation error using [`rpc_code::OPERATION_CANCELLED`].
    pub fn cancelled() -> Self {
        Self::new(rpc_code::OPERATION_CANCELLED, "operation cancelled")
    }

    /// Creates an internal server error using [`rpc_code::INTERNAL_ERROR`].
    pub fn internal(message: impl Into<String>) -> Self {
        Self::new(rpc_code::INTERNAL_ERROR, message)
    }

    /// Creates an invalid-parameters error using [`rpc_code::INVALID_PARAMS`].
    pub fn invalid_params(message: impl Into<String>) -> Self {
        Self::new(rpc_code::INVALID_PARAMS, message)
    }
}

/// Cooperative cancellation token shared between the event loop and a handler invocation.
///
/// Cloning produces a handle backed by the same atomic flag.
///
/// # Examples
///
/// ```
/// use vivarium::CancelToken;
///
/// let token = CancelToken::new();
/// let observer = token.clone();
/// assert!(!observer.is_cancelled());
/// token.cancel();
/// assert!(observer.is_cancelled());
/// ```
#[derive(Clone)]
pub struct CancelToken {
    /// Shared atomic flag observed by handler threads and flipped on `$/cancelRequest`.
    flag: Arc<AtomicBool>,
}

impl CancelToken {
    /// Creates a new uncancelled token.
    pub fn new() -> Self {
        Self {
            flag: Arc::new(AtomicBool::new(false)),
        }
    }

    /// Signals cancellation to all clones of this token.
    pub fn cancel(&self) {
        // `SeqCst` ensures cancellation is immediately visible across worker threads without
        // relying on external synchronization.
        self.flag.store(true, Ordering::SeqCst);
    }

    /// Returns `true` after [`Self::cancel`] has been called on any clone.
    pub fn is_cancelled(&self) -> bool {
        self.flag.load(Ordering::SeqCst)
    }
}

impl Default for CancelToken {
    fn default() -> Self {
        Self::new()
    }
}

/// Per-request execution context passed to generated Rust host handler methods.
pub struct RequestContext<'a> {
    /// Reference to the owning [`Host`].
    pub host: &'a Host,
    /// Unique request token identifying this RPC invocation.
    pub req_id: u64,
    /// Active transaction ID, or `0` when executing outside a transaction.
    pub tx_id: u64,
    /// Originating guest session ID.
    pub session_id: u64,
    /// Cooperative cancellation token associated with `req_id`.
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

    /// Allocates a shared-memory blob owned by the calling session.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::SharedMemory`] if quota limits are exceeded or mapping creation fails.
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
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::SharedMemory`] if the shape is invalid, overflows, or exceeds quotas.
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

    /// Pins an existing shared-memory lease by ID so its mapping stays alive.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::SharedMemory`] if `lease_id` is unknown or already released.
    pub fn pin_lease(&self, lease_id: &str) -> Result<ShmPin, CoreError> {
        self.host.shm().pin_lease(lease_id)
    }

    /// Releases a shared-memory lease by ID on behalf of the host.
    ///
    /// Active [`ShmPin`] guards remain valid until dropped.
    pub fn release_lease(&self, lease_id: &str) -> bool {
        self.host.shm().release_lease_by_host(lease_id)
    }
}

/// Runs a blocking event loop polling `host` until [`Host::stop`] closes the queue.
pub fn run_event_loop<F>(host: &Host, mut on_event: F)
where
    F: FnMut(HostEvent),
{
    // A finite timeout lets the loop exit promptly once `Host::stop` wakes and drains the queue.
    while let Some(ev) = host.wait_event(Some(Duration::from_millis(250))) {
        on_event(ev);
    }
}
