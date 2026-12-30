//! Multi-language code generator for Vivarium v2.

pub mod naming;
pub mod python;
pub mod rust_gen;

use std::path::Path;

use thiserror::Error;
use vivarium_schema::SchemaIr;

pub use naming::{write_generated_files, GeneratedFile};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TargetLang {
    Python,
    Rust,
    CSharp,
    Cpp,
    Go,
    TypeScript,
}

impl TargetLang {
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

#[derive(Debug, Default, Clone)]
pub struct CodegenOptions {
    pub namespace: Option<String>,
    pub go_package: Option<String>,
}

#[derive(Debug, Error)]
pub enum CodegenError {
    #[error("unsupported codegen target language: '{0}'")]
    UnsupportedLanguage(String),

    #[error("schema error: {0}")]
    Schema(#[from] vivarium_schema::SchemaError),

    #[error("failed to serialize schema IR JSON: {0}")]
    Json(#[from] serde_json::Error),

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
