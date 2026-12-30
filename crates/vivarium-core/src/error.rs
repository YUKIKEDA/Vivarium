use thiserror::Error;

/// Standard JSON-RPC 2.0 and Vivarium domain error codes.
pub mod rpc_code {
    pub const UNAUTHORIZED: i32 = -32001;
    pub const VALIDATION_ERROR: i32 = -32002;
    pub const OPERATION_CANCELLED: i32 = -32003;
    pub const TRANSACTION_ABORTED: i32 = -32004;
    pub const SHARED_MEMORY_ERROR: i32 = -32005;
    pub const INVALID_REQUEST: i32 = -32600;
    pub const METHOD_NOT_FOUND: i32 = -32601;
    pub const INVALID_PARAMS: i32 = -32602;
    pub const INTERNAL_ERROR: i32 = -32603;
    pub const PARSE_ERROR: i32 = -32700;
}

/// Numeric status codes returned by `vivarium_ffi` C99 functions.
#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StatusCode {
    Ok = 0,
    InvalidArgument = 1,
    InvalidState = 2,
    Unauthorized = 3,
    NotFound = 4,
    SharedMemory = 5,
    PythonNotFound = 6,
    Io = 7,
    Internal = 8,
}

/// Errors produced by `vivarium-core`.
#[derive(Debug, Error)]
pub enum CoreError {
    #[error("invalid argument: {0}")]
    InvalidArgument(String),

    #[error("invalid state: {0}")]
    InvalidState(String),

    #[error("unauthorized: {0}")]
    Unauthorized(String),

    #[error("not found: {0}")]
    NotFound(String),

    #[error("shared memory error: {0}")]
    SharedMemory(String),

    #[error("Python interpreter not found; searched: {0:?}")]
    PythonNotFound(Vec<String>),

    #[error("schema error: {0}")]
    Schema(#[from] vivarium_schema::SchemaError),

    #[error("JSON error: {0}")]
    Json(#[from] serde_json::Error),

    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
}

impl CoreError {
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
