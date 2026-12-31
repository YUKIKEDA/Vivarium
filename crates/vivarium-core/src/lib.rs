//! Runtime engine for Vivarium out-of-process RPC, shared memory, and script supervision.
//!
//! Provides local IPC (Windows Named Pipes and Unix Domain Sockets), LSP `Content-Length`
//! framing, JSON-RPC 2.0 routing with writer-preferring R/W gating, batch transaction
//! normalization, bidirectional zero-copy shared memory with DLPack export, session
//! discovery, and asynchronous supervised Python script execution.
//!
//! Most host applications drive [`Host`] through [`Host::wait_event`] or via the C99 Poll ABI
//! in `vivarium_ffi`.

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]
#![cfg_attr(not(test), deny(clippy::unwrap_used))]

/// Acquires a [`std::sync::Mutex`] guard, recovering cleanly if a prior holder panicked.
pub(crate) fn lock_unpoisoned<T>(mutex: &std::sync::Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(|e| e.into_inner())
}

/// Live host session discovery registration and stale-entry purging.
pub mod discovery;
/// Error types, [`StatusCode`] mapping, and JSON-RPC numeric error codes.
pub mod error;
/// Poll queue event types returned by [`Host::wait_event`] and [`Host::try_pop_event`].
pub mod event;
/// Core Poll-based RPC host, R/W gate, and transaction coordinator.
pub mod host;
/// LSP `Content-Length` framing codec with payload size limits.
pub mod lsp;
/// OS-specific IPC/SHM security helpers (Win32 DACLs and Unix `0o700` checks).
pub mod security;
/// Bidirectional zero-copy shared-memory arena, pins, and DLPack exporter.
pub mod shm;
/// CPython executable resolution and supervised async script runner.
pub mod supervisor;
/// Cross-platform local IPC stream listener and client connectors.
pub mod transport;
/// OS-waitable wakeup handle signaling event-queue readiness.
pub mod wakeup;

pub use discovery::{
    get_session_directory, is_process_alive, list_live_sessions, process_start_time,
    purge_stale_sessions, register_session, unregister_session, SessionInfo,
};
pub use error::{rpc_code, CoreError, StatusCode};
pub use event::{EventKind, HostEvent};
pub use host::{Host, HostConfig, PROTOCOL_VERSION};
pub use shm::{
    compute_tensor_layout, BlobRef, DType, DlDataType, DlDevice, DlManagedTensor, DlTensor,
    ShmArena, ShmPin, TensorRef,
};
pub use supervisor::{resolve_python, PythonSource, ScriptOptions};
