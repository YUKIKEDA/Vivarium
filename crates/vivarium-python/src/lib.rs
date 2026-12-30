//! Portable CPython provisioner for Vivarium.
//!
//! Shared between the `vivarium python bundle` CLI command and the optional runtime C ABI
//! `vivarium_python_ensure_bundle`.
//!
//! Provisioning flows through five stages:
//! 1. [`manifest`] resolves version aliases, target RID, and distribution flavor (`embed` vs
//!    `standalone`) to a pinned archive URL and SHA-256 digest.
//! 2. [`provisioner`] serializes cache access with an OS file lock, downloads missing archives to
//!    a PID-scoped temp file, and verifies SHA-256 before promoting them into the cache.
//! 3. [`extract`] safely unpacks `.zip` and `.tar.gz` archives while rejecting path traversal and
//!    escaping links, normalizes the optional top-level `python/` directory, and ensures a root
//!    license file is present.
//! 4. [`pth`] patches Windows embeddable `python*._pth` files and installs `sitecustomize.py` so
//!    `PYTHONPATH` remains visible even when `sys.flags.isolated` is enabled.
//! 5. [`provisioner`] optionally installs Python packages into the staged tree, writes
//!    [`STAMP_FILE`], and atomically swaps the staging directory into place.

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
