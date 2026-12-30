//! Command-line entry point for validating normalized Vivarium schema IR JSON, exporting the
//! Python guest SDK, and provisioning portable CPython runtime bundles.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::{Parser, Subcommand};
use vivarium_codegen::generate_python_sdk_to_dir;
use vivarium_python::{ensure_bundle, BundleOptions};
use vivarium_schema::SchemaIr;

/// Top-level command-line parser for the `vivarium` binary.
#[derive(Debug, Parser)]
#[command(
    name = "vivarium",
    version,
    about = "Vivarium schema IR validation, Python guest SDK export, and bundle CLI"
)]
struct Cli {
    /// Selected top-level subcommand.
    #[command(subcommand)]
    command: TopCommand,
}

/// Top-level subcommands exposed by `vivarium`.
#[derive(Debug, Subcommand)]
enum TopCommand {
    /// Validate normalized `SchemaIr` JSON documents (`schemaVersion: "0.1"`).
    Schema {
        /// Schema operation to execute.
        #[command(subcommand)]
        action: SchemaCommand,
    },
    /// Export the Python guest SDK or manage portable CPython bundles.
    Python {
        /// Python subcommand to execute.
        #[command(subcommand)]
        action: Box<PythonCommand>,
    },
}

/// Subcommands under `vivarium schema`.
#[derive(Debug, Subcommand)]
enum SchemaCommand {
    /// Validate a normalized `SchemaIr` JSON file (`schemaVersion: "0.1"`).
    Check {
        /// Path to a normalized `SchemaIr` JSON file.
        #[arg(long)]
        ir: PathBuf,
    },
}

/// CLI arguments for `vivarium python bundle`.
#[derive(Debug, clap::Args)]
struct BundleArgs {
    /// Parent directory under which `output_subdir` is materialized.
    #[arg(long)]
    output_dir: PathBuf,
    /// Subdirectory name created inside `output_dir`.
    #[arg(long, default_value = "python")]
    output_subdir: String,
    /// Optional CPython version or short alias (`"3.14"`, `"3.15"`).
    #[arg(long)]
    version: Option<String>,
    /// Optional distribution flavor (`"embed"` or `"standalone"`).
    #[arg(long)]
    distribution: Option<String>,
    /// Optional target runtime identifier (defaults to the build host RID).
    #[arg(long)]
    rid: Option<String>,
    /// Optional archive cache directory overriding the OS user cache.
    #[arg(long)]
    cache_dir: Option<PathBuf>,
    /// Optional local archive path used instead of downloading.
    #[arg(long)]
    archive_path: Option<PathBuf>,
    /// Optional download URL overriding the built-in manifest.
    #[arg(long)]
    archive_url: Option<String>,
    /// Optional expected lowercase hex SHA-256 digest for archive verification.
    #[arg(long)]
    archive_sha256: Option<String>,
    /// Additional pip requirement specifiers (repeatable).
    #[arg(long = "package")]
    packages: Vec<String>,
    /// Optional `requirements.txt` file installed into the staged bundle.
    #[arg(long)]
    requirements: Option<PathBuf>,
    /// Optional local wheelhouse directory forwarded to `pip --find-links`.
    #[arg(long)]
    wheelhouse: Option<PathBuf>,
    /// Disallow network access and require cached/local archives and wheels.
    #[arg(long)]
    offline: bool,
}

/// Subcommands under `vivarium python`.
#[derive(Debug, Subcommand)]
enum PythonCommand {
    /// Generate a zero-dependency Python guest SDK from normalized `SchemaIr` JSON.
    ExportSdk {
        /// Path to a normalized `SchemaIr` JSON file (`schemaVersion: "0.1"`).
        #[arg(long)]
        ir: PathBuf,
        /// Destination directory receiving `<package_name>/`.
        #[arg(long)]
        out: PathBuf,
    },
    /// Download, verify, extract, and optionally install packages into a portable CPython directory.
    Bundle(Box<BundleArgs>),
}

/// Reads and validates a normalized [`SchemaIr`] JSON file from disk.
fn load_ir_json(path: &Path) -> Result<SchemaIr, String> {
    // Reject malformed JSON and violated IR invariants at the CLI boundary before running codegen.
    let raw = fs::read_to_string(path)
        .map_err(|e| format!("failed to read '{}': {e}", path.display()))?;
    SchemaIr::from_json(&raw)
        .map_err(|e| format!("invalid SchemaIr JSON '{}': {e}", path.display()))
}

/// Dispatches a parsed [`Cli`] invocation and returns a formatted error message on failure.
fn run(cli: Cli) -> Result<(), String> {
    match cli.command {
        TopCommand::Schema { action } => match action {
            SchemaCommand::Check { ir: ir_path } => {
                // Report section counts so CI logs immediately confirm the parsed IR shape.
                let ir = load_ir_json(&ir_path)?;
                println!(
                    "OK: {} (enums={}, structs={}, unions={}, methods={}, events={})",
                    ir.package_name,
                    ir.enums.len(),
                    ir.structs.len(),
                    ir.unions.len(),
                    ir.methods.len(),
                    ir.events.len()
                );
                Ok(())
            }
        },
        TopCommand::Python { action } => match *action {
            PythonCommand::ExportSdk { ir: ir_path, out } => {
                let ir = load_ir_json(&ir_path)?;
                let files = generate_python_sdk_to_dir(&ir, &out).map_err(|e| e.to_string())?;
                println!(
                    "Generated {} Python SDK file(s) -> {}",
                    files.len(),
                    out.display()
                );
                Ok(())
            }
            PythonCommand::Bundle(args) => {
                // Boxed args keep `TopCommand` compact; copy each optional override into `BundleOptions`.
                let mut opts = BundleOptions::new(args.output_dir);
                opts.output_subdir = args.output_subdir;
                opts.version = args.version;
                opts.distribution = args.distribution;
                opts.rid = args.rid;
                opts.cache_dir = args.cache_dir;
                opts.archive_path = args.archive_path;
                opts.archive_url = args.archive_url;
                opts.archive_sha256 = args.archive_sha256;
                opts.packages = args.packages;
                opts.requirements = args.requirements;
                opts.wheelhouse = args.wheelhouse;
                opts.offline = args.offline;
                let res = ensure_bundle(&opts).map_err(|e| e.to_string())?;
                println!(
                    "OK: {} (cache_hit={})",
                    res.executable_path.display(),
                    res.cache_hit
                );
                Ok(())
            }
        },
    }
}

/// Binary entry point parsing CLI arguments and printing errors to stderr.
fn main() -> ExitCode {
    let cli = Cli::parse();
    match run(cli) {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("error: {msg}");
            ExitCode::FAILURE
        }
    }
}

/// Unit tests exercising CLI command dispatch without spawning a subprocess.
#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicU64, Ordering};

    /// Creates a unique scratch directory under `std::env::temp_dir()`.
    fn make_temp_dir(prefix: &str) -> PathBuf {
        /// Monotonic suffix keeping temporary test directories unique within the process.
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let dir = std::env::temp_dir().join(format!(
            "vivarium_cli_{prefix}_{}_{}",
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    /// Returns a minimal valid `SchemaIr` JSON payload for CLI tests.
    fn sample_ir_json(package_name: &str) -> String {
        let env_prefix = package_name.to_ascii_uppercase();
        format!(
            r#"{{
                "schemaVersion": "0.1",
                "packageName": "{package_name}",
                "envPrefix": "{env_prefix}",
                "appFolder": "{package_name}",
                "methods": [
                    {{
                        "wireName": "ping",
                        "namespace": "",
                        "name": "ping",
                        "kind": "query",
                        "returnType": {{ "kind": "bool" }}
                    }}
                ]
            }}"#
        )
    }

    /// Verifies `schema check --ir` accepts valid IR JSON and rejects unsupported schema versions.
    #[test]
    fn cli_schema_check_validates_ir_json() {
        let dir = make_temp_dir("check");
        let valid_path = dir.join("valid.ir.json");
        let bad_path = dir.join("bad.ir.json");
        fs::write(&valid_path, sample_ir_json("demo")).unwrap();
        fs::write(&bad_path, r#"{"schemaVersion":"9.9"}"#).unwrap();

        run(Cli::parse_from([
            "vivarium",
            "schema",
            "check",
            "--ir",
            valid_path.to_str().unwrap(),
        ]))
        .expect("valid IR succeeds");

        assert!(run(Cli::parse_from([
            "vivarium",
            "schema",
            "check",
            "--ir",
            bad_path.to_str().unwrap(),
        ]))
        .is_err());
        let _ = fs::remove_dir_all(&dir);
    }

    /// Verifies `python export-sdk --ir <json> --out <dir>` writes the Python guest SDK package.
    #[test]
    fn cli_python_export_sdk_from_ir_json() {
        let dir = make_temp_dir("export");
        let ir_path = dir.join("schema.ir.json");
        let sdk_dir = dir.join("py_sdk");
        fs::write(&ir_path, sample_ir_json("ir_demo")).unwrap();

        run(Cli::parse_from([
            "vivarium",
            "python",
            "export-sdk",
            "--ir",
            ir_path.to_str().unwrap(),
            "--out",
            sdk_dir.to_str().unwrap(),
        ]))
        .expect("export-sdk succeeds");

        assert!(sdk_dir.join("ir_demo/__init__.py").is_file());
        assert!(sdk_dir.join("ir_demo/_models.py").is_file());
        assert!(sdk_dir.join("pyproject.toml").is_file());
        let _ = fs::remove_dir_all(&dir);
    }
}
