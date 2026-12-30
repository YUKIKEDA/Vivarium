//! Source location spans and error types for configuration loading and `.viv` schema processing.

use std::fmt;
use std::path::PathBuf;
use thiserror::Error;

/// 1-based line and column location inside a `.viv` source file.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Span {
    /// 1-based line number.
    pub line: usize,
    /// 1-based column number.
    pub column: usize,
}

impl Span {
    /// Constructs a new 1-based source span.
    pub const fn new(line: usize, column: usize) -> Self {
        Self { line, column }
    }
}

impl fmt::Display for Span {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}:{}", self.line, self.column)
    }
}

/// Errors produced when loading `vivarium.toml` or parsing/validating `.viv` schemas.
#[derive(Debug, Error)]
pub enum SchemaError {
    /// Filesystem I/O failure while reading a config or schema file.
    #[error("I/O error reading '{path}': {source}")]
    Io {
        /// File path associated with the failure.
        path: PathBuf,
        /// Underlying I/O error.
        #[source]
        source: std::io::Error,
    },

    /// TOML syntax or deserialization error in `vivarium.toml`.
    #[error("invalid config '{path}': {source}")]
    ConfigParse {
        /// Path to the invalid `vivarium.toml`.
        path: PathBuf,
        /// Underlying TOML parser error.
        #[source]
        source: Box<toml::de::Error>,
    },

    /// Semantic validation error in `vivarium.toml`.
    #[error("invalid config '{path}': {message}")]
    ConfigValidation {
        /// Path to the invalid `vivarium.toml`.
        path: PathBuf,
        /// Human-readable validation failure description.
        message: String,
    },

    /// Lexical or grammar syntax error in a `.viv` source file.
    #[error("{path}:{span}: syntax error: {message}")]
    Syntax {
        /// Source file path.
        path: PathBuf,
        /// Location where the syntax error occurred.
        span: Span,
        /// Human-readable syntax error description.
        message: String,
    },

    /// Semantic validation error in a `.viv` source file.
    #[error("{path}:{span}: validation error: {message}")]
    Validation {
        /// Source file path.
        path: PathBuf,
        /// Location where the validation error occurred.
        span: Span,
        /// Human-readable validation failure description.
        message: String,
    },

    /// Circular `import` chain detected across `.viv` files.
    #[error("import cycle detected: {cycle}")]
    ImportCycle {
        /// Formatted cycle path chain.
        cycle: String,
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
