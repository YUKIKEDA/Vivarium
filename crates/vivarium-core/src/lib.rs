//! Vivarium v2 runtime engine.
//!
//! Provides local IPC (Named Pipes / Unix Domain Sockets), LSP `Content-Length` framing,
//! JSON-RPC 2.0 routing with writer-preferring R/W gating, batch transaction normalization,
//! bidirectional zero-copy shared memory with DLPack export, session discovery, and
//! asynchronous supervised Python script execution.

pub mod discovery;
pub mod error;
pub mod event;
pub mod host;
pub mod lsp;
pub mod security;
pub mod shm;
pub mod supervisor;
pub mod transport;
pub mod wakeup;

pub use discovery::{
    get_session_directory, is_process_alive, process_start_time, purge_stale_sessions,
    register_session, unregister_session, SessionInfo,
};
pub use error::{rpc_code, CoreError, StatusCode};
pub use event::{EventKind, HostEvent};
pub use host::{Host, HostConfig, PROTOCOL_VERSION};
pub use shm::{
    compute_tensor_layout, BlobRef, DType, DlDataType, DlDevice, DlManagedTensor, DlTensor,
    ShmArena, ShmPin, TensorRef,
};
pub use supervisor::{resolve_python, PythonSource, ScriptOptions};
