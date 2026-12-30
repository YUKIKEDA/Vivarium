//! Multi-language code generator for Vivarium v2.

#![warn(missing_docs)]

/// Shared identifier escaping and file-writing helpers for code generators.
pub mod naming;
/// Zero-dependency Python 3.11+ guest SDK generator.
pub mod python;
/// Pure-Rust host contract generator with embedded Python SDK export.
pub mod rust_gen;

use std::path::Path;

use thiserror::Error;
use vivarium_schema::SchemaIr;

pub use naming::{write_generated_files, GeneratedFile};

/// Supported code-generation target languages.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TargetLang {
    /// Python 3.11+ guest SDK.
    Python,
    /// Pure-Rust host contract module.
    Rust,
    /// C# host contract.
    CSharp,
    /// C++20 host contract header.
    Cpp,
    /// Go host contract package.
    Go,
    /// TypeScript host contract module.
    TypeScript,
}

impl TargetLang {
    /// Parses a case-insensitive target language name or common alias.
    pub fn parse(raw: &str) -> Result<Self, CodegenError> {
        match raw.to_ascii_lowercase().as_str() {
            "python" | "py" => Ok(Self::Python),
            "rust" | "rs" => Ok(Self::Rust),
            "csharp" | "cs" | "c#" => Ok(Self::CSharp),
            "cpp" | "c++" => Ok(Self::Cpp),
            "go" | "golang" => Ok(Self::Go),
            "typescript" | "ts" => Ok(Self::TypeScript),
            other => Err(CodegenError::UnsupportedLanguage(other.to_string())),
        }
    }
}

/// Optional language-specific code-generation overrides.
#[derive(Debug, Default, Clone)]
pub struct CodegenOptions {
    /// Custom namespace override for languages that use namespaces.
    pub namespace: Option<String>,
    /// Custom Go package name override.
    pub go_package: Option<String>,
}

/// Errors produced during code generation.
#[derive(Debug, Error)]
pub enum CodegenError {
    /// The requested target language is not supported on this branch.
    #[error("unsupported codegen target language: '{0}'")]
    UnsupportedLanguage(String),

    /// Schema parsing or normalization failed.
    #[error("schema error: {0}")]
    Schema(#[from] vivarium_schema::SchemaError),

    /// Serializing the schema IR to JSON failed.
    #[error("failed to serialize schema IR JSON: {0}")]
    Json(#[from] serde_json::Error),

    /// Writing generated output files to disk failed.
    #[error("I/O error writing generated files: {0}")]
    Io(#[from] std::io::Error),
}

/// Generates all files in memory for the requested target language.
pub fn generate(
    ir: &SchemaIr,
    lang: TargetLang,
    _options: &CodegenOptions,
) -> Result<Vec<GeneratedFile>, CodegenError> {
    match lang {
        TargetLang::Python => python::generate_python_sdk(ir),
        TargetLang::Rust => rust_gen::generate_rust_host(ir),
        other => Err(CodegenError::UnsupportedLanguage(format!(
            "{other:?} codegen arrives in a later stacked PR"
        ))),
    }
}

/// Generates and writes all target files to `out_dir`.
pub fn generate_to_dir(
    ir: &SchemaIr,
    lang: TargetLang,
    options: &CodegenOptions,
    out_dir: &Path,
) -> Result<Vec<GeneratedFile>, CodegenError> {
    let files = generate(ir, lang, options)?;
    write_generated_files(out_dir, &files)?;
    Ok(files)
}
