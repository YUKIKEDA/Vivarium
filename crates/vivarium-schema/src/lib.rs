//! Normalized, language-neutral Vivarium schema IR (`schemaVersion: "0.1"`) and validator.
//!
//! Host-language contract builders emit normalized [`SchemaIr`] JSON documents directly; call
//! [`SchemaIr::from_json`] to parse and validate an IR payload before serving RPC traffic or
//! generating the Python guest SDK.
//!
//! # Examples
//!
//! ```
//! use vivarium_schema::{SchemaIr, SCHEMA_VERSION};
//!
//! let json = r#"{
//!   "schemaVersion": "0.1",
//!   "packageName": "demo",
//!   "envPrefix": "DEMO",
//!   "appFolder": "Demo",
//!   "methods": [
//!     {
//!       "wireName": "ping",
//!       "namespace": "",
//!       "name": "ping",
//!       "kind": "query",
//!       "returnType": { "kind": "bool" }
//!     }
//!   ]
//! }"#;
//! let ir = SchemaIr::from_json(json)?;
//! assert_eq!(ir.schema_version, SCHEMA_VERSION);
//! assert_eq!(ir.methods.len(), 1);
//! # Ok::<(), vivarium_schema::SchemaError>(())
//! ```

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]
#![cfg_attr(not(test), deny(clippy::unwrap_used))]

mod error;
mod ir;
pub mod wire;

pub use error::SchemaError;
pub use ir::{
    DefaultValueIr, EnumIr, EnumMemberIr, EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr,
    StructIr, TypeRefIr, UnionIr, UnionVariantIr, SCHEMA_VERSION,
};
