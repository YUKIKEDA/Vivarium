//! Error types produced while resolving, downloading, verifying, and extracting CPython bundles.

use thiserror::Error;

/// Errors returned by the CPython bundle provisioner.
#[derive(Debug, Error)]
pub enum ProvisionError {
    /// A caller-supplied option was invalid or no matching manifest entry existed.
    #[error("invalid option or manifest lookup: {0}")]
    InvalidOption(String),

    /// Downloading a CPython archive failed.
    #[error("download failed for '{url}': {message}")]
    Download {
        /// Archive URL that failed to download.
        url: String,
        /// Underlying transport or HTTP error description.
        message: String,
    },

    /// The downloaded or local archive did not match its expected SHA-256 digest.
    #[error("SHA-256 mismatch for '{path}': expected {expected}, got {actual}")]
    ChecksumMismatch {
        /// Path to the verified archive file.
        path: String,
        /// Expected lowercase hex SHA-256 digest.
        expected: String,
        /// Computed lowercase hex SHA-256 digest.
        actual: String,
    },

    /// Extracting or validating the archive layout failed.
    #[error("archive extraction error: {0}")]
    Extract(String),

    /// Running `pip install` inside the staged runtime failed.
    #[error("pip install error: {0}")]
    PipInstall(String),

    /// Underlying filesystem I/O failed.
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),

    /// Serializing or parsing `.vivarium-stamp.json` failed.
    #[error("JSON error: {0}")]
    Json(#[from] serde_json::Error),
}
