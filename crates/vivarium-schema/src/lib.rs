//! Project configuration loader, `.viv` IDL parser, validator, and normalized JSON IR.
//!
//! Call [`parse_schema_str`] for self-contained in-memory schemas, [`load_schema`] when a
//! schema uses relative `import` statements on disk, or [`load_project_schema`] to read both
//! `vivarium.toml` and its entry `.viv` file.
//!
//! # Examples
//!
//! ```
//! use std::path::Path;
//! use vivarium_schema::{parse_schema_str, SCHEMA_VERSION};
//!
//! let ir = parse_schema_str(
//!     "query ping() -> bool;\n",
//!     Path::new("demo.viv"),
//!     "demo",
//!     "DEMO",
//!     "demo",
//! )?;
//! assert_eq!(ir.schema_version, SCHEMA_VERSION);
//! assert_eq!(ir.methods.len(), 1);
//! # Ok::<(), vivarium_schema::SchemaError>(())
//! ```

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]

mod ast;
mod config;
mod error;
mod ir;
mod lexer;
mod parser;
mod resolve;

pub use config::{
    CSharpCodegenConfig, CodegenConfig, CppCodegenConfig, GoCodegenConfig, PackageConfig,
    ProjectConfig, PythonBundleConfig, TargetOutDir,
};
pub use error::{SchemaError, Span};
pub use ir::{
    DefaultValueIr, EnumIr, EnumMemberIr, EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr,
    StructIr, TypeRefIr, UnionIr, UnionVariantIr, SCHEMA_VERSION,
};
pub use resolve::{load_project_schema, load_schema, parse_schema_str};
