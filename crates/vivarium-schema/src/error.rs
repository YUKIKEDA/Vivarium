use std::fmt;
use std::path::PathBuf;
use thiserror::Error;

/// 1-based line and column location inside a `.viv` source file.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Span {
    pub line: usize,
    pub column: usize,
}

impl Span {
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
    #[error("I/O error reading '{path}': {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },

    #[error("invalid config '{path}': {source}")]
    ConfigParse {
        path: PathBuf,
        #[source]
        source: Box<toml::de::Error>,
    },

    #[error("invalid config '{path}': {message}")]
    ConfigValidation { path: PathBuf, message: String },

    #[error("{path}:{span}: syntax error: {message}")]
    Syntax {
        path: PathBuf,
        span: Span,
        message: String,
    },

    #[error("{path}:{span}: validation error: {message}")]
    Validation {
        path: PathBuf,
        span: Span,
        message: String,
    },

    #[error("import cycle detected: {cycle}")]
    ImportCycle { cycle: String },

    #[error("failed to serialize or parse schema IR JSON: {0}")]
    Json(#[from] serde_json::Error),
}
