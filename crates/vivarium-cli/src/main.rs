//! Command-line entry point for validating normalized Vivarium schema IR JSON, exporting the
//! Python guest SDK, and provisioning portable CPython runtime bundles.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::{Parser, Subcommand};
use serde_json::json;
use vivarium_codegen::generate_python_sdk_to_dir;
use vivarium_core::{get_session_directory, list_live_sessions, purge_stale_sessions};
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
    /// Inspect or purge local session discovery metadata.
    Sessions {
        /// Session operation to execute.
        #[command(subcommand)]
        action: SessionsCommand,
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
        /// Emit machine-readable JSON output.
        #[arg(long)]
        json: bool,
    },
}

/// Subcommands under `vivarium sessions`.
#[derive(Debug, Subcommand)]
enum SessionsCommand {
    /// List live host sessions recorded for `app_folder`.
    List {
        /// Application discovery folder name (`appFolder` in `SchemaIr`).
        #[arg(long)]
        app_folder: String,
        /// Optional contract package filter.
        #[arg(long)]
        package: Option<String>,
        /// Optional override base directory for session discovery files.
        #[arg(long)]
        base_dir: Option<PathBuf>,
        /// Optional override for Unix `XDG_RUNTIME_DIR`.
        #[arg(long)]
        xdg_runtime_dir: Option<String>,
        /// Emit machine-readable JSON output.
        #[arg(long)]
        json: bool,
    },
    /// Remove stale session files belonging to dead or recycled PIDs.
    Purge {
        /// Application discovery folder name (`appFolder` in `SchemaIr`).
        #[arg(long)]
        app_folder: String,
        /// Optional override base directory for session discovery files.
        #[arg(long)]
        base_dir: Option<PathBuf>,
        /// Optional override for Unix `XDG_RUNTIME_DIR`.
        #[arg(long)]
        xdg_runtime_dir: Option<String>,
        /// Emit machine-readable JSON output.
        #[arg(long)]
        json: bool,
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
    /// Emit machine-readable JSON output.
    #[arg(long)]
    json: bool,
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
        /// Emit machine-readable JSON output.
        #[arg(long)]
        json: bool,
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
            SchemaCommand::Check {
                ir: ir_path,
                json: as_json,
            } => {
                // Report section counts so CI logs immediately confirm the parsed IR shape.
                let ir = load_ir_json(&ir_path)?;
                if as_json {
                    println!(
                        "{}",
                        json!({
                            "ok": true,
                            "packageName": ir.package_name,
                            "enums": ir.enums.len(),
                            "structs": ir.structs.len(),
                            "unions": ir.unions.len(),
                            "methods": ir.methods.len(),
                            "events": ir.events.len(),
                        })
                    );
                } else {
                    println!(
                        "OK: {} (enums={}, structs={}, unions={}, methods={}, events={})",
                        ir.package_name,
                        ir.enums.len(),
                        ir.structs.len(),
                        ir.unions.len(),
                        ir.methods.len(),
                        ir.events.len()
                    );
                }
                Ok(())
            }
        },
        TopCommand::Python { action } => match *action {
            PythonCommand::ExportSdk {
                ir: ir_path,
                out,
                json: as_json,
            } => {
                let ir = load_ir_json(&ir_path)?;
                let files = generate_python_sdk_to_dir(&ir, &out).map_err(|e| e.to_string())?;
                if as_json {
                    println!(
                        "{}",
                        json!({
                            "ok": true,
                            "packageName": ir.package_name,
                            "out": out.display().to_string(),
                            "fileCount": files.len(),
                        })
                    );
                } else {
                    println!(
                        "Generated {} Python SDK file(s) -> {}",
                        files.len(),
                        out.display()
                    );
                }
                Ok(())
            }
            PythonCommand::Bundle(args) => {
                let as_json = args.json;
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
                if as_json {
                    println!(
                        "{}",
                        json!({
                            "ok": true,
                            "executablePath": res.executable_path.display().to_string(),
                            "pythonDir": res.python_dir.display().to_string(),
                            "cacheHit": res.cache_hit,
                        })
                    );
                } else {
                    println!(
                        "OK: {} (cache_hit={})",
                        res.executable_path.display(),
                        res.cache_hit
                    );
                }
                Ok(())
            }
        },
        TopCommand::Sessions { action } => match action {
            SessionsCommand::List {
                app_folder,
                package,
                base_dir,
                xdg_runtime_dir,
                json: as_json,
            } => {
                let dir = get_session_directory(
                    &app_folder,
                    base_dir.as_deref(),
                    xdg_runtime_dir.as_deref(),
                )
                .map_err(|e| e.to_string())?;
                let sessions =
                    list_live_sessions(&dir, package.as_deref()).map_err(|e| e.to_string())?;
                if as_json {
                    println!(
                        "{}",
                        json!({
                            "directory": dir.display().to_string(),
                            "sessions": sessions,
                        })
                    );
                } else if sessions.is_empty() {
                    println!("No live sessions in {}", dir.display());
                } else {
                    for s in sessions {
                        println!(
                            "{} pid={} instance={} endpoint={}",
                            s.package_name, s.pid, s.instance_id, s.endpoint
                        );
                    }
                }
                Ok(())
            }
            SessionsCommand::Purge {
                app_folder,
                base_dir,
                xdg_runtime_dir,
                json: as_json,
            } => {
                let dir = get_session_directory(
                    &app_folder,
                    base_dir.as_deref(),
                    xdg_runtime_dir.as_deref(),
                )
                .map_err(|e| e.to_string())?;
                let removed = purge_stale_sessions(&dir).map_err(|e| e.to_string())?;
                if as_json {
                    println!(
                        "{}",
                        json!({
                            "directory": dir.display().to_string(),
                            "removed": removed,
                        })
                    );
                } else {
                    println!(
                        "Purged {removed} stale session file(s) from {}",
                        dir.display()
                    );
                }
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

    /// Verifies `sessions list --json` and `sessions purge --json` handle live and stale entries.
    #[test]
    fn cli_sessions_list_and_purge() {
        let dir = make_temp_dir("sessions");
        let sess_dir = get_session_directory("DemoApp", Some(&dir), None).unwrap();
        fs::create_dir_all(&sess_dir).unwrap();
        let stale = vivarium_core::SessionInfo {
            protocol_version: vivarium_core::PROTOCOL_VERSION.to_string(),
            instance_id: "dead1".to_string(),
            package_name: "demo".to_string(),
            window_title: "Dead".to_string(),
            pid: 999_999,
            process_start_time: 1,
            endpoint: "pipe".to_string(),
            auth_token: "tok".to_string(),
        };
        let live = vivarium_core::SessionInfo {
            protocol_version: vivarium_core::PROTOCOL_VERSION.to_string(),
            instance_id: "live1".to_string(),
            package_name: "demo".to_string(),
            window_title: "Live".to_string(),
            pid: std::process::id(),
            process_start_time: vivarium_core::process_start_time(std::process::id()).unwrap_or(0),
            endpoint: "pipe".to_string(),
            auth_token: "tok".to_string(),
        };
        fs::write(
            sess_dir.join("session-999999-dead1.json"),
            serde_json::to_vec(&stale).unwrap(),
        )
        .unwrap();
        fs::write(
            sess_dir.join(format!("session-{}-live1.json", std::process::id())),
            serde_json::to_vec(&live).unwrap(),
        )
        .unwrap();

        let listed = list_live_sessions(&sess_dir, Some("demo")).unwrap();
        assert_eq!(listed.len(), 1);
        assert_eq!(listed[0].instance_id, "live1");

        run(Cli::parse_from([
            "vivarium",
            "sessions",
            "list",
            "--app-folder",
            "DemoApp",
            "--base-dir",
            dir.to_str().unwrap(),
            "--json",
        ]))
        .expect("sessions list succeeds");

        run(Cli::parse_from([
            "vivarium",
            "sessions",
            "purge",
            "--app-folder",
            "DemoApp",
            "--base-dir",
            dir.to_str().unwrap(),
            "--json",
        ]))
        .expect("sessions purge succeeds");

        assert!(!sess_dir.join("session-999999-dead1.json").exists());
        assert!(sess_dir
            .join(format!("session-{}-live1.json", std::process::id()))
            .exists());
        let _ = fs::remove_dir_all(&dir);
    }
}
