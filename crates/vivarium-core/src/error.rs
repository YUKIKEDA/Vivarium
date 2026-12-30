//! Core error enum, C ABI [`StatusCode`] mapping, and JSON-RPC numeric error code constants.

use thiserror::Error;

/// Standard JSON-RPC 2.0 and Vivarium application error codes.
pub mod rpc_code {
    /// Missing or invalid authentication token during `rpc.handshake`.
    pub const UNAUTHORIZED: i32 = -32001;
    /// Domain or contract validation failure; typed payloads live in `error.data`.
    pub const VALIDATION_ERROR: i32 = -32002;
    /// Request terminated cooperatively after `$/cancelRequest`.
    pub const OPERATION_CANCELLED: i32 = -32003;
    /// Batch or interactive transaction rolled back or rejected.
    pub const TRANSACTION_ABORTED: i32 = -32004;
    /// Shared-memory quota, ownership, lease, or DLPack bounds failure.
    pub const SHARED_MEMORY_ERROR: i32 = -32005;
    /// Malformed JSON-RPC request envelope.
    pub const INVALID_REQUEST: i32 = -32600;
    /// Requested method name is not registered in the loaded schema.
    pub const METHOD_NOT_FOUND: i32 = -32601;
    /// Missing or ill-typed request parameters.
    pub const INVALID_PARAMS: i32 = -32602;
    /// Unhandled host error or panic caught at an ABI boundary.
    pub const INTERNAL_ERROR: i32 = -32603;
    /// Malformed JSON syntax inside an LSP message payload.
    pub const PARSE_ERROR: i32 = -32700;
}

/// Numeric status codes returned by `vivarium_ffi` C99 functions.
///
/// Discriminants match `vivarium_status_t` in `vivarium_ffi.h`.
#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StatusCode {
    /// Operation completed successfully.
    Ok = 0,
    /// Caller supplied a null pointer, invalid UTF-8, or out-of-range value.
    InvalidArgument = 1,
    /// Host lifecycle state does not permit the requested operation.
    InvalidState = 2,
    /// Authentication or OS IPC security check failed.
    Unauthorized = 3,
    /// Referenced request, lease, or script process ID does not exist.
    NotFound = 4,
    /// Shared-memory allocation, quota, ownership, or DLPack error.
    SharedMemory = 5,
    /// No usable CPython interpreter could be located.
    PythonNotFound = 6,
    /// Underlying OS filesystem or IPC I/O failure.
    Io = 7,
    /// Unexpected internal failure or panic caught at the C ABI boundary.
    Internal = 8,
}

/// Errors produced by `vivarium-core`.
#[derive(Debug, Error)]
pub enum CoreError {
    /// Caller passed an invalid parameter, schema JSON, or malformed option.
    #[error("invalid argument: {0}")]
    InvalidArgument(String),

    /// Operation is illegal in the current host lifecycle state.
    #[error("invalid state: {0}")]
    InvalidState(String),

    /// Authentication token check or OS directory/pipe permission check failed.
    #[error("unauthorized: {0}")]
    Unauthorized(String),

    /// Requested lease, session, request, or script process ID was not found.
    #[error("not found: {0}")]
    NotFound(String),

    /// Shared-memory allocation, quota, cross-session ownership, or DLPack bounds failed.
    #[error("shared memory error: {0}")]
    SharedMemory(String),

    /// No CPython interpreter was found across all searched candidate paths.
    #[error("Python interpreter not found; searched: {0:?}")]
    PythonNotFound(Vec<String>),

    /// Schema parsing or validation error while creating a [`crate::Host`].
    #[error("schema error: {0}")]
    Schema(#[from] vivarium_schema::SchemaError),

    /// JSON serialization or deserialization error.
    #[error("JSON error: {0}")]
    Json(#[from] serde_json::Error),

    /// Underlying filesystem or IPC I/O error.
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
}

impl CoreError {
    /// Maps this error variant to the corresponding C ABI [`StatusCode`].
    pub fn status_code(&self) -> StatusCode {
        match self {
            Self::InvalidArgument(_) | Self::Schema(_) | Self::Json(_) => {
                StatusCode::InvalidArgument
            }
            Self::InvalidState(_) => StatusCode::InvalidState,
            Self::Unauthorized(_) => StatusCode::Unauthorized,
            Self::NotFound(_) => StatusCode::NotFound,
            Self::SharedMemory(_) => StatusCode::SharedMemory,
            Self::PythonNotFound(_) => StatusCode::PythonNotFound,
            Self::Io(_) => StatusCode::Io,
        }
    }
}
