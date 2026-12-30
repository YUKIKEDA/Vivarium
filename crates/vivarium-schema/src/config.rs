//! Loader and validator for `vivarium.toml` project configuration files.
//!
//! Resolves defaulting rules (such as deriving `env_prefix` and `app_folder` from
//! `package.name`) and rejects malformed identifiers before codegen or schema loading runs.

use std::fs;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

use crate::error::SchemaError;

/// Project configuration loaded from `vivarium.toml`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ProjectConfig {
    /// Package metadata section (`[package]`).
    pub package: PackageConfig,
    /// Code generation targets (`[codegen.*]`).
    #[serde(default)]
    pub codegen: CodegenConfig,
    /// Optional bundled CPython configuration (`[python_bundle]`).
    #[serde(default)]
    pub python_bundle: PythonBundleConfig,
}

/// Package metadata defined under `[package]` in `vivarium.toml`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PackageConfig {
    /// ASCII snake_case package identifier.
    pub name: String,
    /// Package semantic version string.
    #[serde(default = "default_version")]
    pub version: String,
    /// Environment variable prefix for IPC discovery (defaults to `UPPER_SNAKE_CASE(name)`).
    #[serde(default)]
    pub env_prefix: Option<String>,
    /// OS application folder name for session discovery (defaults to `name`).
    #[serde(default)]
    pub app_folder: Option<String>,
    /// Path to the entry `.viv` schema file, relative to `vivarium.toml`.
    #[serde(default = "default_schema_path")]
    pub schema: PathBuf,
}

/// Serde default for `package.version` when omitted from `vivarium.toml`.
fn default_version() -> String {
    "0.1.0".to_string()
}

/// Serde default for `package.schema` relative to `vivarium.toml`.
fn default_schema_path() -> PathBuf {
    PathBuf::from("schema.viv")
}

impl PackageConfig {
    /// Returns the explicit `env_prefix` or `UPPER_SNAKE_CASE(name)`.
    pub fn resolved_env_prefix(&self) -> String {
        self.env_prefix
            .clone()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| self.name.to_ascii_uppercase())
    }

    /// Returns the explicit `app_folder` or `name`.
    pub fn resolved_app_folder(&self) -> String {
        self.app_folder
            .clone()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| self.name.clone())
    }
}

/// Per-language code generation outputs configured under `[codegen]`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct CodegenConfig {
    /// Python guest SDK output settings.
    #[serde(default)]
    pub python: Option<TargetOutDir>,
    /// Rust host contract output settings.
    #[serde(default)]
    pub rust: Option<TargetOutDir>,
    /// C# host contract output settings.
    #[serde(default)]
    pub csharp: Option<CSharpCodegenConfig>,
    /// C++20 host contract output settings.
    #[serde(default)]
    pub cpp: Option<CppCodegenConfig>,
    /// Go host contract output settings.
    #[serde(default)]
    pub go: Option<GoCodegenConfig>,
    /// TypeScript host contract output settings.
    #[serde(default)]
    pub typescript: Option<TargetOutDir>,
}

/// Output directory setting for a code generation target.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TargetOutDir {
    /// Directory where generated files are written.
    pub out_dir: PathBuf,
}

/// C#-specific code generation settings.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct CSharpCodegenConfig {
    /// Directory where generated `.g.cs` files are written.
    pub out_dir: PathBuf,
    /// Optional C# namespace override.
    #[serde(default)]
    pub namespace: Option<String>,
}

/// C++20-specific code generation settings.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct CppCodegenConfig {
    /// Directory where generated `.hpp` headers are written.
    pub out_dir: PathBuf,
    /// Optional C++ namespace override.
    #[serde(default)]
    pub namespace: Option<String>,
}

/// Go-specific code generation settings.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct GoCodegenConfig {
    /// Directory where generated `.go` files are written.
    pub out_dir: PathBuf,
    /// Optional Go package name override.
    #[serde(default)]
    pub package: Option<String>,
}

/// Optional bundled CPython provisioning settings under `[python_bundle]`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PythonBundleConfig {
    /// Requested CPython version (for example `"3.14.11"`).
    #[serde(default)]
    pub version: Option<String>,
    /// Distribution kind (`"embed"` or `"standalone"`).
    #[serde(default)]
    pub distribution: Option<String>,
    /// Extra Python packages to install into the bundle.
    #[serde(default)]
    pub packages: Vec<String>,
    /// Optional `requirements.txt` path.
    #[serde(default)]
    pub requirements: Option<PathBuf>,
    /// Optional offline wheelhouse directory.
    #[serde(default)]
    pub wheelhouse: Option<PathBuf>,
    /// Optional local CPython archive override.
    #[serde(default)]
    pub archive_path: Option<PathBuf>,
    /// Optional custom archive download URL.
    #[serde(default)]
    pub archive_url: Option<String>,
    /// Optional expected SHA-256 hex digest for the archive.
    #[serde(default)]
    pub archive_sha256: Option<String>,
}

impl ProjectConfig {
    /// Parses and validates a `vivarium.toml` document from memory.
    ///
    /// # Examples
    ///
    /// ```
    /// use std::path::Path;
    /// use vivarium_schema::ProjectConfig;
    ///
    /// let cfg = ProjectConfig::from_toml_str(
    ///     "[package]\nname = \"studio\"\n",
    ///     Path::new("vivarium.toml"),
    /// )?;
    /// assert_eq!(cfg.package.resolved_env_prefix(), "STUDIO");
    /// # Ok::<(), vivarium_schema::SchemaError>(())
    /// ```
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::ConfigParse`] if `content` is invalid TOML or missing required
    /// keys, or [`SchemaError::ConfigValidation`] if identifiers or enum values violate rules.
    pub fn from_toml_str(content: &str, path: &Path) -> Result<Self, SchemaError> {
        let cfg: Self = toml::from_str(content).map_err(|source| SchemaError::ConfigParse {
            path: path.to_path_buf(),
            source: Box::new(source),
        })?;
        cfg.validate(path)?;
        Ok(cfg)
    }

    /// Reads, parses, and validates a `vivarium.toml` file from disk.
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::Io`] if reading fails, [`SchemaError::ConfigParse`] on invalid
    /// TOML, or [`SchemaError::ConfigValidation`] if validation fails.
    pub fn load(path: &Path) -> Result<Self, SchemaError> {
        let text = fs::read_to_string(path).map_err(|source| SchemaError::Io {
            path: path.to_path_buf(),
            source,
        })?;
        Self::from_toml_str(&text, path)
    }

    /// Resolves the entry `.viv` schema path relative to the `vivarium.toml` directory.
    pub fn resolve_schema_path(&self, config_path: &Path) -> PathBuf {
        if self.package.schema.is_absolute() {
            return self.package.schema.clone();
        }
        // When `config_path` is a bare filename with no parent component, `parent()` returns
        // `Some("")`, whereas `None` only occurs for root/prefix paths; treat missing parent as `.`.
        let base = config_path.parent().unwrap_or_else(|| Path::new("."));
        base.join(&self.package.schema)
    }

    /// Validates semantic constraints that TOML deserialization alone cannot express.
    ///
    /// Empty optional strings (`distribution = ""` or `env_prefix = ""`) are accepted here
    /// because downstream resolution falls back to defaults.
    fn validate(&self, path: &Path) -> Result<(), SchemaError> {
        // Package names become Python/Rust/Go/C# identifiers and IPC path segments, so enforce
        // strict ASCII snake_case at the config boundary.
        if !is_valid_package_name(&self.package.name) {
            return Err(SchemaError::ConfigValidation {
                path: path.to_path_buf(),
                message: format!(
                    "package.name '{}' must be a non-empty ASCII snake_case identifier",
                    self.package.name
                ),
            });
        }
        if self.package.version.trim().is_empty() {
            return Err(SchemaError::ConfigValidation {
                path: path.to_path_buf(),
                message: "package.version must not be empty".to_string(),
            });
        }
        // Restrict CPython bundle kinds to the two layouts supported by the bundler.
        if let Some(dist) = &self.python_bundle.distribution {
            if !dist.is_empty() && dist != "embed" && dist != "standalone" {
                return Err(SchemaError::ConfigValidation {
                    path: path.to_path_buf(),
                    message: format!(
                        "python_bundle.distribution '{}' must be 'embed' or 'standalone'",
                        dist
                    ),
                });
            }
        }
        // env_prefix is interpolated into `<PREFIX>_PIPE` and `<PREFIX>_TOKEN` env var names.
        if let Some(prefix) = &self.package.env_prefix {
            if !prefix.is_empty()
                && !prefix
                    .bytes()
                    .all(|b| b.is_ascii_uppercase() || b.is_ascii_digit() || b == b'_')
            {
                return Err(SchemaError::ConfigValidation {
                    path: path.to_path_buf(),
                    message: format!(
                        "package.env_prefix '{}' must contain only ASCII uppercase letters, digits, and '_'",
                        prefix
                    ),
                });
            }
        }
        // Reject traversal segments and Windows reserved device names in app_folder.
        if let Some(folder) = &self.package.app_folder {
            if !folder.is_empty() && !is_valid_app_folder(folder) {
                return Err(SchemaError::ConfigValidation {
                    path: path.to_path_buf(),
                    message: format!(
                        "package.app_folder '{}' is invalid (must be a safe ASCII directory name)",
                        folder
                    ),
                });
            }
        }
        Ok(())
    }
}

/// Returns `true` when `name` is a non-empty ASCII snake_case identifier (`[a-z_][a-z0-9_]*`).
pub(crate) fn is_valid_package_name(name: &str) -> bool {
    let mut chars = name.chars();
    // Require a leading letter or underscore so generated identifiers never start with a digit.
    match chars.next() {
        Some(c) if c.is_ascii_lowercase() || c == '_' => {}
        _ => return false,
    }
    chars.all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '_')
}

/// Returns `true` when `folder` is a safe single-segment directory name across POSIX and Windows.
pub(crate) fn is_valid_app_folder(folder: &str) -> bool {
    if folder.is_empty() || folder == "." || folder == ".." || folder.ends_with('.') {
        return false;
    }
    if !folder
        .chars()
        .all(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.'))
    {
        return false;
    }
    let stem = folder.split('.').next().unwrap_or("").to_ascii_uppercase();
    !matches!(
        stem.as_str(),
        "CON"
            | "PRN"
            | "AUX"
            | "NUL"
            | "COM1"
            | "COM2"
            | "COM3"
            | "COM4"
            | "COM5"
            | "COM6"
            | "COM7"
            | "COM8"
            | "COM9"
            | "LPT1"
            | "LPT2"
            | "LPT3"
            | "LPT4"
            | "LPT5"
            | "LPT6"
            | "LPT7"
            | "LPT8"
            | "LPT9"
    )
}
