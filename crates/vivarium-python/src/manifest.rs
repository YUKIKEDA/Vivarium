//! Built-in manifest of pinned CPython archives and platform/distribution resolution helpers.
//!
//! Covers CPython 3.14.11 and 3.15.3 across Windows (embeddable and standalone), Linux, and
//! macOS on x64 and arm64.

use serde::{Deserialize, Serialize};

use crate::error::ProvisionError;

/// Default CPython version provisioned when no version is explicitly requested.
pub const DEFAULT_VERSION: &str = "3.14.11";
/// Latest CPython version included in the built-in manifest.
pub const LATEST_VERSION: &str = "3.15.3";

/// Supported CPython archive distribution flavors.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum DistributionKind {
    /// Minimal Windows embeddable distribution from python.org (no `pip`).
    Embed,
    /// Self-contained `python-build-standalone` distribution with `pip` support.
    Standalone,
}

impl DistributionKind {
    /// Returns the canonical lowercase string name (`"embed"` or `"standalone"`).
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Embed => "embed",
            Self::Standalone => "standalone",
        }
    }
}

/// Supported archive container formats for CPython distributions.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ArchiveFormat {
    /// ZIP archive (`.zip`).
    Zip,
    /// Gzip-compressed tarball (`.tar.gz` or `.tgz`).
    TarGz,
}

impl ArchiveFormat {
    /// Infers the archive format from a file path or URL suffix.
    ///
    /// # Errors
    ///
    /// Returns [`ProvisionError::InvalidOption`] if the suffix is not `.zip`, `.tar.gz`, or `.tgz`.
    pub fn infer_from_path(path: &str) -> Result<Self, ProvisionError> {
        let lower = path.to_ascii_lowercase();
        if lower.ends_with(".zip") {
            Ok(Self::Zip)
        } else if lower.ends_with(".tar.gz") || lower.ends_with(".tgz") {
            Ok(Self::TarGz)
        } else {
            Err(ProvisionError::InvalidOption(format!(
                "cannot infer archive format from '{path}' (expected .zip, .tar.gz, or .tgz)"
            )))
        }
    }
}

/// Pinned built-in manifest entry describing one downloadable CPython distribution.
#[derive(Debug, Clone, Copy)]
pub struct ManifestEntry {
    /// Exact CPython version string (for example `"3.14.11"`).
    pub version: &'static str,
    /// Distribution flavor (`embed` or `standalone`).
    pub distribution: DistributionKind,
    /// Target runtime identifier (for example `"win-x64"` or `"linux-x64"`).
    pub rid: &'static str,
    /// HTTPS download URL for the archive.
    pub url: &'static str,
    /// Expected lowercase hex SHA-256 digest.
    pub sha256: &'static str,
    /// Archive container format.
    pub format: ArchiveFormat,
    /// Canonical cached filename on disk.
    pub file_name: &'static str,
}

/// Complete list of built-in CPython distribution entries.
pub const ALL_ENTRIES: &[ManifestEntry] = &[
    // CPython 3.14.11
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Embed,
        rid: "win-x64",
        url: "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-amd64.zip",
        sha256: "52b9775fe08eb7344068fb2ea161482cd78fdccbbe921603271cd60aaaec5964",
        format: ArchiveFormat::Zip,
        file_name: "python-3.14.11-embed-amd64.zip",
    },
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Embed,
        rid: "win-arm64",
        url: "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-arm64.zip",
        sha256: "e3468b4af2bec7dd6390a271f347213b1a18658b0bf33a9d2b73554a2fba536e",
        format: ArchiveFormat::Zip,
        file_name: "python-3.14.11-embed-arm64.zip",
    },
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Standalone,
        rid: "win-x64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
        sha256: "2f672c11688b2da2978d8cdad544ae6b8260e015a913f0890b57855da0d7a69d",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.14.11+20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Standalone,
        rid: "win-arm64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
        sha256: "4293429d2be4d04c44dfa43310d4e58a96a4c15e57209285837b92fdf5bc04a6",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.14.11+20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Standalone,
        rid: "linux-x64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
        sha256: "af8720bd1e0d71d84f3da6cbf0d8ac93fc1bc381e868f173c880a3f134bd0b19",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.14.11+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Standalone,
        rid: "linux-arm64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
        sha256: "0d5e1d3b73331d78d11d2d8653f20fb6efb1ac2fac62845cd7fdd87dc2da2758",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.14.11+20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Standalone,
        rid: "osx-x64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
        sha256: "9e108fdb39f20ebcd1e618c3ece8d34e9b98731429e5f81729c867e94604b191",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.14.11+20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.14.11",
        distribution: DistributionKind::Standalone,
        rid: "osx-arm64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
        sha256: "31560ea435133f1f81691492e56a84471e618ce242a835eb87e24c79c57c993c",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.14.11+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
    },
    // CPython 3.15.3
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Embed,
        rid: "win-x64",
        url: "https://www.python.org/ftp/python/3.15.3/python-3.15.3-embed-amd64.zip",
        sha256: "7a81e95e5d28752c0a22b3eb6511738ce22749c78d58785bcd41678477b1be50",
        format: ArchiveFormat::Zip,
        file_name: "python-3.15.3-embed-amd64.zip",
    },
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Embed,
        rid: "win-arm64",
        url: "https://www.python.org/ftp/python/3.15.3/python-3.15.3-embed-arm64.zip",
        sha256: "6f31ac98574250e30522ca0e09fce5b1489ac89857b84091c0ec7955afee87d2",
        format: ArchiveFormat::Zip,
        file_name: "python-3.15.3-embed-arm64.zip",
    },
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Standalone,
        rid: "win-x64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
        sha256: "54093039080d089b12c3f769ce81cbe7f5b1508de1b228acd9f336d5d41d01ae",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.15.3+20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Standalone,
        rid: "win-arm64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
        sha256: "a42d463c7183f29fcdcacae8ffec343afd54d2479e0e756e60dae9b54e223254",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.15.3+20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Standalone,
        rid: "linux-x64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
        sha256: "8b24d2ebd7326059c68fabc9101526523421fc54b3a56e89e77b113111677da5",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.15.3+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Standalone,
        rid: "linux-arm64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
        sha256: "f3cc37a6c2bc9e6e7b1dbae6c4b831a9c40721e06030b8421d0dc1669057e46d",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.15.3+20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Standalone,
        rid: "osx-x64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
        sha256: "db6b7cd50c3ef04829f2d188d1ca78c4c3a5779f3dc9818229d83d08686ad198",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.15.3+20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
    },
    ManifestEntry {
        version: "3.15.3",
        distribution: DistributionKind::Standalone,
        rid: "osx-arm64",
        url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
        sha256: "84b278fa787bc1df60ca98b94e717170ac663718e63e0babaa5777d152578646",
        format: ArchiveFormat::TarGz,
        file_name: "cpython-3.15.3+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
    },
];

/// Detects the normalized runtime identifier (RID) of the current host platform.
///
/// # Errors
///
/// Returns [`ProvisionError::InvalidOption`] on unsupported operating systems or architectures.
pub fn detect_host_rid() -> Result<&'static str, ProvisionError> {
    // Map Rust target OS/ARCH constants to .NET-style RID strings used throughout Vivarium.
    let os = match std::env::consts::OS {
        "windows" => "win",
        "macos" => "osx",
        "linux" => "linux",
        other => {
            return Err(ProvisionError::InvalidOption(format!(
                "unsupported OS '{other}'"
            )));
        }
    };
    let arch = match std::env::consts::ARCH {
        "x86_64" => "x64",
        "aarch64" => "arm64",
        other => {
            return Err(ProvisionError::InvalidOption(format!(
                "unsupported architecture '{other}'"
            )));
        }
    };
    match (os, arch) {
        ("win", "x64") => Ok("win-x64"),
        ("win", "arm64") => Ok("win-arm64"),
        ("linux", "x64") => Ok("linux-x64"),
        ("linux", "arm64") => Ok("linux-arm64"),
        ("osx", "x64") => Ok("osx-x64"),
        ("osx", "arm64") => Ok("osx-arm64"),
        _ => Err(ProvisionError::InvalidOption(format!(
            "unsupported RID '{os}-{arch}'"
        ))),
    }
}

/// Normalizes an optional caller-provided RID or falls back to [`detect_host_rid`].
///
/// # Errors
///
/// Returns [`ProvisionError::InvalidOption`] if `requested` is not a supported RID.
pub fn normalize_rid(requested: Option<&str>) -> Result<String, ProvisionError> {
    let raw = match requested.map(str::trim).filter(|s| !s.is_empty()) {
        Some(r) => r.to_ascii_lowercase(),
        None => return Ok(detect_host_rid()?.to_string()),
    };
    // Accept legacy Windows 10 RID aliases (`win10-*`) alongside canonical `win-*` identifiers.
    match raw.as_str() {
        "win10-x64" | "win-x64" => Ok("win-x64".to_string()),
        "win10-arm64" | "win-arm64" => Ok("win-arm64".to_string()),
        "linux-x64" => Ok("linux-x64".to_string()),
        "linux-arm64" => Ok("linux-arm64".to_string()),
        "osx-x64" => Ok("osx-x64".to_string()),
        "osx-arm64" => Ok("osx-arm64".to_string()),
        _ => Err(ProvisionError::InvalidOption(format!(
            "unsupported target RID '{raw}'"
        ))),
    }
}

/// Returns `true` when `rid` targets Windows (`win-*`).
pub fn is_windows_rid(rid: &str) -> bool {
    rid.starts_with("win-")
}

/// Resolves an optional version alias (`"3.14"`, `"3.15"`) or returns [`DEFAULT_VERSION`].
pub fn resolve_version(requested: Option<&str>) -> String {
    match requested.map(str::trim).filter(|s| !s.is_empty()) {
        None => DEFAULT_VERSION.to_string(),
        Some("3.14") => DEFAULT_VERSION.to_string(),
        Some("3.15") => LATEST_VERSION.to_string(),
        Some(other) => other.to_string(),
    }
}

/// Selects the appropriate [`DistributionKind`] based on target RID and package needs.
///
/// # Errors
///
/// Returns [`ProvisionError::InvalidOption`] if an unsupported combination (such as `embed` on
/// non-Windows or with pip packages) is requested.
pub fn resolve_distribution(
    requested: Option<&str>,
    rid: &str,
    has_packages: bool,
) -> Result<DistributionKind, ProvisionError> {
    let is_win = is_windows_rid(rid);
    match requested.map(str::trim).filter(|s| !s.is_empty()) {
        None => {
            // Default to `embed` on Windows only when no pip packages are needed, keeping
            // minimal bundles small; switch to `standalone` whenever pip or POSIX is required.
            if has_packages || !is_win {
                Ok(DistributionKind::Standalone)
            } else {
                Ok(DistributionKind::Embed)
            }
        }
        Some(raw) => {
            let dist = match raw.to_ascii_lowercase().as_str() {
                "embed" => DistributionKind::Embed,
                "standalone" => DistributionKind::Standalone,
                _ => {
                    return Err(ProvisionError::InvalidOption(format!(
                        "unsupported distribution '{raw}' (expected 'embed' or 'standalone')"
                    )));
                }
            };
            if dist == DistributionKind::Embed && !is_win {
                return Err(ProvisionError::InvalidOption(format!(
                    "distribution 'embed' is only supported on Windows RIDs (got '{rid}')"
                )));
            }
            if dist == DistributionKind::Embed && has_packages {
                return Err(ProvisionError::InvalidOption(
                    "distribution 'embed' lacks pip; use 'standalone' when installing packages"
                        .to_string(),
                ));
            }
            Ok(dist)
        }
    }
}

/// Looks up a built-in [`ManifestEntry`] matching `(version, distribution, rid)`.
///
/// # Errors
///
/// Returns [`ProvisionError::InvalidOption`] if no built-in entry matches.
pub fn find_entry(
    version: &str,
    distribution: DistributionKind,
    rid: &str,
) -> Result<&'static ManifestEntry, ProvisionError> {
    ALL_ENTRIES
        .iter()
        .find(|e| e.version == version && e.distribution == distribution && e.rid == rid)
        .ok_or_else(|| {
            ProvisionError::InvalidOption(format!(
                "no built-in manifest entry for CPython '{version}' ({}, {rid}); supply archive_path or archive_url",
                distribution.as_str()
            ))
        })
}
