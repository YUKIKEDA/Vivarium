//! Portable CPython provisioner for Vivarium.
//!
//! Shared between the `vivarium python bundle` CLI command and the optional runtime C ABI
//! `vivarium_python_ensure_bundle`.

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]

/// Error types returned by the bundle provisioner.
pub mod error;
/// Safe archive extraction helpers for `.zip` and `.tar.gz` distributions.
pub mod extract;
/// Built-in CPython distribution manifest and RID/version resolution.
pub mod manifest;
/// Idempotent CPython bundle provisioning and package installation.
pub mod provisioner;
/// Windows embeddable `._pth` patching and `PYTHONPATH` bridge generation.
pub mod pth;

pub use error::ProvisionError;
pub use manifest::{
    ArchiveFormat, DistributionKind, ManifestEntry, DEFAULT_VERSION, LATEST_VERSION,
};
pub use provisioner::{ensure_bundle, sha256_file, BundleOptions, BundleResult, STAMP_FILE};
