use thiserror::Error;

/// Errors returned by the CPython bundle provisioner.
#[derive(Debug, Error)]
pub enum ProvisionError {
    #[error("invalid option or manifest lookup: {0}")]
    InvalidOption(String),

    #[error("download failed for '{url}': {message}")]
    Download { url: String, message: String },

    #[error("SHA-256 mismatch for '{path}': expected {expected}, got {actual}")]
    ChecksumMismatch {
        path: String,
        expected: String,
        actual: String,
    },

    #[error("archive extraction error: {0}")]
    Extract(String),

    #[error("pip install error: {0}")]
    PipInstall(String),

    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),

    #[error("JSON error: {0}")]
    Json(#[from] serde_json::Error),
}
