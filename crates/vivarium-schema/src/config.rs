use std::fs;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

use crate::error::SchemaError;

/// Project configuration loaded from `vivarium.toml`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ProjectConfig {
    pub package: PackageConfig,
    #[serde(default)]
    pub codegen: CodegenConfig,
    #[serde(default)]
    pub python_bundle: PythonBundleConfig,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PackageConfig {
    pub name: String,
    #[serde(default = "default_version")]
    pub version: String,
    #[serde(default)]
    pub env_prefix: Option<String>,
    #[serde(default)]
    pub app_folder: Option<String>,
    #[serde(default = "default_schema_path")]
    pub schema: PathBuf,
}

fn default_version() -> String {
    "0.1.0".to_string()
}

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

#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct CodegenConfig {
    #[serde(default)]
    pub python: Option<TargetOutDir>,
    #[serde(default)]
    pub rust: Option<TargetOutDir>,
    #[serde(default)]
    pub csharp: Option<CSharpCodegenConfig>,
    #[serde(default)]
    pub cpp: Option<CppCodegenConfig>,
    #[serde(default)]
    pub go: Option<GoCodegenConfig>,
    #[serde(default)]
    pub typescript: Option<TargetOutDir>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct TargetOutDir {
    pub out_dir: PathBuf,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct CSharpCodegenConfig {
    pub out_dir: PathBuf,
    #[serde(default)]
    pub namespace: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct CppCodegenConfig {
    pub out_dir: PathBuf,
    #[serde(default)]
    pub namespace: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct GoCodegenConfig {
    pub out_dir: PathBuf,
    #[serde(default)]
    pub package: Option<String>,
}

#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PythonBundleConfig {
    #[serde(default)]
    pub version: Option<String>,
    #[serde(default)]
    pub distribution: Option<String>,
    #[serde(default)]
    pub packages: Vec<String>,
    #[serde(default)]
    pub requirements: Option<PathBuf>,
    #[serde(default)]
    pub wheelhouse: Option<PathBuf>,
    #[serde(default)]
    pub archive_path: Option<PathBuf>,
    #[serde(default)]
    pub archive_url: Option<String>,
    #[serde(default)]
    pub archive_sha256: Option<String>,
}

impl ProjectConfig {
    /// Parses and validates a `vivarium.toml` document.
    pub fn from_toml_str(content: &str, path: &Path) -> Result<Self, SchemaError> {
        let cfg: Self = toml::from_str(content).map_err(|source| SchemaError::ConfigParse {
            path: path.to_path_buf(),
            source: Box::new(source),
        })?;
        cfg.validate(path)?;
        Ok(cfg)
    }

    /// Loads and validates `vivarium.toml` from disk.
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
        let base = config_path.parent().unwrap_or_else(|| Path::new("."));
        base.join(&self.package.schema)
    }

    fn validate(&self, path: &Path) -> Result<(), SchemaError> {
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
        Ok(())
    }
}

fn is_valid_package_name(name: &str) -> bool {
    let mut chars = name.chars();
    match chars.next() {
        Some(c) if c.is_ascii_lowercase() || c == '_' => {}
        _ => return false,
    }
    chars.all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '_')
}
