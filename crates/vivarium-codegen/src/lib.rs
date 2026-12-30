//! Multi-language code generator for Vivarium schemas.
//!
//! Converts a validated [`vivarium_schema::SchemaIr`] into strongly typed host contracts and the
//! Python guest SDK. Every host generator embeds both the normalized compact `SchemaIr` JSON (for
//! `rpc.schema` responses) and the pre-generated Python guest SDK bundle so hosts remain
//! self-contained at runtime.

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]

/// Zero-dependency C++20 header host contract generator.
pub mod cpp;
/// C# (.NET 8 NativeAOT) host contract generator.
pub mod csharp;
/// Go (`CGO_ENABLED=0`) host contract generator.
pub mod go_gen;
/// Shared identifier casing, keyword escaping, and file-writing utilities.
pub mod naming;
/// Python guest SDK code generator.
pub mod python;
/// Pure-Rust host contract code generator.
pub mod rust_gen;
/// TypeScript (`koffi`) host contract generator.
pub mod ts_gen;

use std::path::Path;

use thiserror::Error;
use vivarium_schema::SchemaIr;

pub use naming::{write_generated_files, GeneratedFile};

/// Target language supported by the Vivarium code generator.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TargetLang {
    /// Python guest SDK (`__init__.py`, `_models.py`, runtime templates).
    Python,
    /// Pure-Rust host handler trait and wire types.
    Rust,
    /// C# host contract targeting .NET 8+.
    CSharp,
    /// C++20 header-only host contract.
    Cpp,
    /// Go host contract (`CGO_ENABLED=0`).
    Go,
    /// TypeScript host contract.
    TypeScript,
}

impl TargetLang {
    /// Parses a case-insensitive language name or common alias.
    ///
    /// # Errors
    ///
    /// Returns [`CodegenError::UnsupportedLanguage`] if `raw` does not match a known target.
    ///
    /// # Examples
    ///
    /// ```
    /// use vivarium_codegen::TargetLang;
    ///
    /// assert_eq!(TargetLang::parse("py").unwrap(), TargetLang::Python);
    /// assert_eq!(TargetLang::parse("TypeScript").unwrap(), TargetLang::TypeScript);
    /// assert!(TargetLang::parse("cobol").is_err());
    /// ```
    pub fn parse(raw: &str) -> Result<Self, CodegenError> {
        // Normalize ASCII casing so CLI flags and config strings accept common shorthand aliases.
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

/// Optional language-specific overrides passed to [`generate`] and [`generate_to_dir`].
#[derive(Debug, Default, Clone)]
pub struct CodegenOptions {
    /// Explicit namespace override for targets that group symbols under a namespace.
    pub namespace: Option<String>,
    /// Explicit Go package name override.
    pub go_package: Option<String>,
}

/// Errors produced during code generation or output file writing.
#[derive(Debug, Error)]
pub enum CodegenError {
    /// The requested language name is unknown or unavailable in this build.
    #[error("unsupported codegen target language: '{0}'")]
    UnsupportedLanguage(String),

    /// Schema loading or validation failed.
    #[error("schema error: {0}")]
    Schema(#[from] vivarium_schema::SchemaError),

    /// Serializing normalized IR JSON embedded in generated code failed.
    #[error("failed to serialize schema IR JSON: {0}")]
    Json(#[from] serde_json::Error),

    /// Writing generated files to disk failed.
    #[error("I/O error writing generated files: {0}")]
    Io(#[from] std::io::Error),
}

/// Generates all files in memory for the requested target language.
///
/// # Errors
///
/// Returns [`CodegenError::UnsupportedLanguage`] if `lang` is not enabled on this branch, or
/// [`CodegenError::Json`] if embedding the schema IR fails.
pub fn generate(
    ir: &SchemaIr,
    lang: TargetLang,
    options: &CodegenOptions,
) -> Result<Vec<GeneratedFile>, CodegenError> {
    // Delegate directly to each target backend; Python and TypeScript ignore namespace overrides.
    match lang {
        TargetLang::Python => python::generate_python_sdk(ir),
        TargetLang::Rust => rust_gen::generate_rust_host(ir),
        TargetLang::CSharp => csharp::generate_csharp_host(ir, options),
        TargetLang::Cpp => cpp::generate_cpp_host(ir, options),
        TargetLang::Go => go_gen::generate_go_host(ir, options),
        TargetLang::TypeScript => ts_gen::generate_ts_host(ir),
    }
}

/// Generates all target files and writes them under `out_dir`.
///
/// # Errors
///
/// Returns any error from [`generate`] or [`CodegenError::Io`] if writing files fails.
pub fn generate_to_dir(
    ir: &SchemaIr,
    lang: TargetLang,
    options: &CodegenOptions,
    out_dir: &Path,
) -> Result<Vec<GeneratedFile>, CodegenError> {
    // Materialize all files in memory first so generation errors avoid partial writes on disk.
    let files = generate(ir, lang, options)?;
    write_generated_files(out_dir, &files)?;
    Ok(files)
}
