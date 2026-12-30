//! Python guest SDK code generator for Vivarium schemas.
//!
//! Converts a validated [`vivarium_schema::SchemaIr`] into a zero-PyPI-dependency Python 3.11+
//! guest package supporting both synchronous and `asyncio` clients, shared-memory views, and
//! typed domain errors.

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]

/// Shared identifier casing, keyword escaping, string-literal quoting, and file-writing utilities.
pub mod naming;
/// Python guest SDK code generator.
pub mod python;

use std::path::Path;

use thiserror::Error;
use vivarium_schema::SchemaIr;

pub use naming::{write_generated_files, GeneratedFile};
pub use python::generate_python_sdk;

/// Errors produced during Python SDK code generation or output file writing.
#[derive(Debug, Error)]
pub enum CodegenError {
    /// Schema loading or validation failed.
    #[error("schema error: {0}")]
    Schema(#[from] vivarium_schema::SchemaError),

    /// Serializing normalized IR JSON failed.
    #[error("failed to serialize schema IR JSON: {0}")]
    Json(#[from] serde_json::Error),

    /// Writing generated files to disk failed.
    #[error("I/O error writing generated files: {0}")]
    Io(#[from] std::io::Error),
}

/// Generates all Python guest SDK files and writes them under `out_dir`.
///
/// # Errors
///
/// Returns any error from [`generate_python_sdk`] or [`CodegenError::Io`] if writing files fails.
pub fn generate_python_sdk_to_dir(
    ir: &SchemaIr,
    out_dir: &Path,
) -> Result<Vec<GeneratedFile>, CodegenError> {
    // Materialize all files in memory first so generation errors avoid partial writes on disk.
    let files = generate_python_sdk(ir)?;
    write_generated_files(out_dir, &files)?;
    Ok(files)
}
