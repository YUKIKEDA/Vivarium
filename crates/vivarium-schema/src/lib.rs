//! Vivarium v2 schema loader, `.viv` IDL parser, validator, and normalized JSON IR.

#![warn(missing_docs)]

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
