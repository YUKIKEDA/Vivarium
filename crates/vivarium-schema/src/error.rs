//! Error types returned when reading, parsing, or validating normalized Vivarium schema IR.

use std::path::PathBuf;
use thiserror::Error;

/// Errors produced when loading or validating normalized [`crate::SchemaIr`] documents.
#[derive(Debug, Error)]
pub enum SchemaError {
    /// Filesystem I/O failure while reading a schema IR file.
    #[error("I/O error reading '{path}': {source}")]
    Io {
        /// File path associated with the failure.
        path: PathBuf,
        /// Underlying I/O error.
        #[source]
        source: std::io::Error,
    },

    /// Invariant validation error in a deserialized [`crate::SchemaIr`].
    #[error("invalid schema IR: {message}")]
    IrValidation {
        /// Human-readable validation failure description.
        message: String,
    },

    /// JSON IR serialization or deserialization failure.
    #[error("failed to serialize or parse schema IR JSON: {0}")]
    Json(#[from] serde_json::Error),
}
