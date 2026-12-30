//! Command-line entry point for validating Vivarium schemas, generating host/guest bindings,
//! and provisioning portable CPython runtime bundles.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::{Parser, Subcommand};
use vivarium_codegen::{generate_to_dir, CodegenOptions, TargetLang};
use vivarium_python::{ensure_bundle, BundleOptions};
use vivarium_schema::{load_project_schema, load_schema, ProjectConfig, SchemaError, SchemaIr};

/// Top-level command-line parser for the `vivarium` binary.
#[derive(Debug, Parser)]
#[command(
    name = "vivarium",
    version,
    about = "Vivarium schema, codegen, and Python bundle CLI"
)]
struct Cli {
    /// Selected top-level subcommand.
    #[command(subcommand)]
    command: TopCommand,
}

/// Top-level subcommands exposed by `vivarium`.
#[derive(Debug, Subcommand)]
enum TopCommand {
    /// Validate or export `.viv` schemas.
    Schema {
        /// Schema operation to execute.
        #[command(subcommand)]
        action: SchemaCommand,
    },
    /// Generate Python guest SDK and host language bindings from a `.viv` schema or `SchemaIr` JSON.
    Codegen {
        /// Path to `vivarium.toml`.
        #[arg(long)]
        config: Option<PathBuf>,
        /// Path to a `.viv` schema file.
        #[arg(long)]
        schema: Option<PathBuf>,
        /// Path to a normalized `SchemaIr` JSON file (`schemaVersion: "0.1"`).
        #[arg(long)]
        ir: Option<PathBuf>,
        /// Target language (`python`, `rust`, `csharp`, `cpp`, `go`, `typescript`).
        #[arg(long)]
        lang: Option<String>,
        /// Output directory (required with `--schema`/`--ir` and `--lang`).
        #[arg(long)]
        out: Option<PathBuf>,
        /// Optional namespace override (C# / C++).
        #[arg(long)]
        namespace: Option<String>,
        /// Optional package override (Go).
        #[arg(long)]
        go_package: Option<String>,
    },
    /// Manage portable CPython bundles.
    Python {
        /// Portable Python subcommand to execute.
        #[command(subcommand)]
        action: PythonCommand,
    },
}

/// Subcommands under `vivarium schema`.
#[derive(Debug, Subcommand)]
enum SchemaCommand {
    /// Parse and validate a `vivarium.toml` project or `.viv` schema file.
    Check {
        /// Path to `vivarium.toml`.
        #[arg(long)]
        config: Option<PathBuf>,
        /// Path to a standalone `.viv` schema file.
        #[arg(long)]
        schema: Option<PathBuf>,
    },
    /// Export the normalized `SchemaIr` JSON (`schemaVersion: "0.1"`).
    Dump {
        /// Path to `vivarium.toml`.
        #[arg(long)]
        config: Option<PathBuf>,
        /// Path to a standalone `.viv` schema file.
        #[arg(long)]
        schema: Option<PathBuf>,
        /// Destination file path; prints JSON to stdout when omitted.
        #[arg(long)]
        out: Option<PathBuf>,
    },
}

/// Subcommands under `vivarium python`.
#[derive(Debug, Subcommand)]
enum PythonCommand {
    /// Download, verify, extract, and optionally install packages into a portable CPython directory.
    Bundle {
        /// Optional `vivarium.toml` supplying `[python_bundle]` defaults.
        #[arg(long)]
        config: Option<PathBuf>,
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
    },
}

/// Loads a normalized [`SchemaIr`] from either `--config`, `--schema`, or a default `vivarium.toml`.
///
/// When `--schema` is passed directly without a project manifest, derives the package name and
/// uppercase environment variable prefix from the `.viv` file stem.
fn load_ir(
    config: Option<PathBuf>,
    schema: Option<PathBuf>,
) -> Result<(Option<(PathBuf, ProjectConfig)>, SchemaIr), String> {
    match (config, schema) {
        (Some(cfg_path), None) => load_project_schema(&cfg_path)
            .map(|(cfg, ir)| (Some((cfg_path, cfg)), ir))
            .map_err(|e| e.to_string()),
        (None, Some(schema_path)) => {
            // Synthesize package/env-prefix identifiers matching project conventions when no
            // `vivarium.toml` is supplied.
            let pkg = schema_path
                .file_stem()
                .and_then(|s| s.to_str())
                .unwrap_or("app")
                .to_ascii_lowercase()
                .replace('-', "_");
            let env_prefix = pkg.to_ascii_uppercase();
            load_schema(&schema_path, &pkg, &env_prefix, &pkg)
                .map(|ir| (None, ir))
                .map_err(|e| e.to_string())
        }
        (None, None) => {
            // Auto-discover `vivarium.toml` in the current working directory if present.
            let default_cfg = PathBuf::from("vivarium.toml");
            if default_cfg.exists() {
                load_project_schema(&default_cfg)
                    .map(|(cfg, ir)| (Some((default_cfg, cfg)), ir))
                    .map_err(|e| e.to_string())
            } else {
                Err("specify --config <vivarium.toml> or --schema <path.viv>".to_string())
            }
        }
        (Some(_), Some(_)) => Err("pass either --config or --schema, not both".to_string()),
    }
}

/// Dispatches a parsed [`Cli`] invocation and returns a formatted error message on failure.
fn run(cli: Cli) -> Result<(), String> {
    match cli.command {
        TopCommand::Schema { action } => match action {
            SchemaCommand::Check { config, schema } => {
                let (_, ir) = load_ir(config, schema)?;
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
            SchemaCommand::Dump {
                config,
                schema,
                out,
            } => {
                let (_, ir) = load_ir(config, schema)?;
                let json = ir
                    .to_json_pretty()
                    .map_err(|e: SchemaError| e.to_string())?;
                if let Some(out_path) = out {
                    write_output_file(&out_path, &format!("{json}\n"))?;
                } else {
                    println!("{json}");
                }
                Ok(())
            }
        },
        TopCommand::Codegen {
            config,
            schema,
            ir: ir_path,
            lang,
            out,
            namespace,
            go_package,
        } => {
            // Single-language mode overrides `[codegen.*]` sections in `vivarium.toml`.
            let (cfg_opt, ir) = if let Some(json_path) = ir_path {
                if config.is_some() || schema.is_some() {
                    return Err("pass only one of --config, --schema, or --ir".to_string());
                }
                let raw = fs::read_to_string(&json_path)
                    .map_err(|e| format!("failed to read '{}': {e}", json_path.display()))?;
                let parsed = SchemaIr::from_json(&raw)
                    .map_err(|e| format!("invalid SchemaIr JSON '{}': {e}", json_path.display()))?;
                (None, parsed)
            } else {
                load_ir(config, schema)?
            };
            if let Some(lang_str) = lang {
                let target = TargetLang::parse(&lang_str).map_err(|e| e.to_string())?;
                let out_dir =
                    out.ok_or_else(|| "--out is required when --lang is set".to_string())?;
                // Fall back to `[codegen.<lang>]` settings from `vivarium.toml` when CLI
                // overrides are omitted so MSBuild and scripts do not duplicate namespaces.
                let resolved_namespace = namespace.or_else(|| {
                    cfg_opt.as_ref().and_then(|(_, cfg)| match target {
                        TargetLang::CSharp => cfg.codegen.csharp.as_ref()?.namespace.clone(),
                        TargetLang::Cpp => cfg.codegen.cpp.as_ref()?.namespace.clone(),
                        _ => None,
                    })
                });
                let resolved_go_package = go_package.or_else(|| {
                    cfg_opt.as_ref().and_then(|(_, cfg)| match target {
                        TargetLang::Go => cfg.codegen.go.as_ref()?.package.clone(),
                        _ => None,
                    })
                });
                let opts = CodegenOptions {
                    namespace: resolved_namespace,
                    go_package: resolved_go_package,
                };
                let files =
                    generate_to_dir(&ir, target, &opts, &out_dir).map_err(|e| e.to_string())?;
                println!(
                    "Generated {} file(s) for {:?} -> {}",
                    files.len(),
                    target,
                    out_dir.display()
                );
                return Ok(());
            }

            // Batch mode: run every target enabled under `[codegen.*]` relative to the config dir.
            let Some((cfg_path, cfg)) = cfg_opt else {
                return Err("specify --lang and --out, or pass --config <vivarium.toml> with [codegen.*] sections".to_string());
            };
            let base = cfg_path.parent().unwrap_or_else(|| Path::new("."));
            let mut total = 0usize;
            if let Some(c) = &cfg.codegen.python {
                let dest = base.join(&c.out_dir);
                total +=
                    generate_to_dir(&ir, TargetLang::Python, &CodegenOptions::default(), &dest)
                        .map_err(|e| e.to_string())?
                        .len();
            }
            if let Some(c) = &cfg.codegen.rust {
                let dest = base.join(&c.out_dir);
                total += generate_to_dir(&ir, TargetLang::Rust, &CodegenOptions::default(), &dest)
                    .map_err(|e| e.to_string())?
                    .len();
            }
            if let Some(c) = &cfg.codegen.csharp {
                let dest = base.join(&c.out_dir);
                let opts = CodegenOptions {
                    namespace: c.namespace.clone(),
                    go_package: None,
                };
                total += generate_to_dir(&ir, TargetLang::CSharp, &opts, &dest)
                    .map_err(|e| e.to_string())?
                    .len();
            }
            if let Some(c) = &cfg.codegen.cpp {
                let dest = base.join(&c.out_dir);
                let opts = CodegenOptions {
                    namespace: c.namespace.clone(),
                    go_package: None,
                };
                total += generate_to_dir(&ir, TargetLang::Cpp, &opts, &dest)
                    .map_err(|e| e.to_string())?
                    .len();
            }
            if let Some(c) = &cfg.codegen.go {
                let dest = base.join(&c.out_dir);
                let opts = CodegenOptions {
                    namespace: None,
                    go_package: c.package.clone(),
                };
                total += generate_to_dir(&ir, TargetLang::Go, &opts, &dest)
                    .map_err(|e| e.to_string())?
                    .len();
            }
            if let Some(c) = &cfg.codegen.typescript {
                let dest = base.join(&c.out_dir);
                total += generate_to_dir(
                    &ir,
                    TargetLang::TypeScript,
                    &CodegenOptions::default(),
                    &dest,
                )
                .map_err(|e| e.to_string())?
                .len();
            }
            println!("Generated {total} file(s) from {}", cfg_path.display());
            Ok(())
        }
        TopCommand::Python { action } => match action {
            PythonCommand::Bundle {
                config,
                output_dir,
                output_subdir,
                version,
                distribution,
                rid,
                cache_dir,
                archive_path,
                archive_url,
                archive_sha256,
                packages,
                requirements,
                wheelhouse,
                offline,
            } => {
                let mut opts = BundleOptions::new(output_dir);
                opts.output_subdir = output_subdir;
                // Load `[python_bundle]` defaults first, resolving relative paths against the
                // directory containing `vivarium.toml`; CLI flags override individual fields below.
                if let Some(cfg_path) = config {
                    let cfg = ProjectConfig::load(&cfg_path).map_err(|e| e.to_string())?;
                    let b = cfg.python_bundle;
                    let base = cfg_path.parent().unwrap_or_else(|| Path::new("."));
                    opts.version = b.version;
                    opts.distribution = b.distribution;
                    opts.packages = b.packages;
                    opts.requirements = b.requirements.map(|p| base.join(p));
                    opts.wheelhouse = b.wheelhouse.map(|p| base.join(p));
                    opts.archive_path = b.archive_path.map(|p| base.join(p));
                    opts.archive_url = b.archive_url;
                    opts.archive_sha256 = b.archive_sha256;
                }
                if version.is_some() {
                    opts.version = version;
                }
                if distribution.is_some() {
                    opts.distribution = distribution;
                }
                opts.rid = rid;
                opts.cache_dir = cache_dir;
                if archive_path.is_some() {
                    opts.archive_path = archive_path;
                }
                if archive_url.is_some() {
                    opts.archive_url = archive_url;
                }
                if archive_sha256.is_some() {
                    opts.archive_sha256 = archive_sha256;
                }
                if !packages.is_empty() {
                    opts.packages = packages;
                }
                if requirements.is_some() {
                    opts.requirements = requirements;
                }
                if wheelhouse.is_some() {
                    opts.wheelhouse = wheelhouse;
                }
                opts.offline = offline;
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

/// Creates any missing parent directories and writes UTF-8 `content` to `path`.
fn write_output_file(path: &Path, content: &str) -> Result<(), String> {
    if let Some(parent) = path.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)
                .map_err(|e| format!("failed to create '{}': {e}", parent.display()))?;
        }
    }
    fs::write(path, content).map_err(|e| format!("failed to write '{}': {e}", path.display()))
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

/// Unit tests exercising the CLI command dispatch without spawning a subprocess.
#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicU64, Ordering};

    /// Verifies `schema check` and `schema dump` produce valid round-trippable `SchemaIr` JSON.
    #[test]
    fn cli_schema_check_and_dump_roundtrip() {
        /// Monotonic suffix keeping temporary test directories unique within the process.
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let dir = std::env::temp_dir().join(format!(
            "vivarium_cli_test_{}_{}",
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let schema_path = dir.join("demo.viv");
        let out_path = dir.join("out/schema.ir.json");
        fs::write(&schema_path, "query ping() -> bool;\n").unwrap();

        run(Cli::parse_from([
            "vivarium",
            "schema",
            "check",
            "--schema",
            schema_path.to_str().unwrap(),
        ]))
        .expect("check succeeds");

        run(Cli::parse_from([
            "vivarium",
            "schema",
            "dump",
            "--schema",
            schema_path.to_str().unwrap(),
            "--out",
            out_path.to_str().unwrap(),
        ]))
        .expect("dump succeeds");

        let dumped = fs::read_to_string(&out_path).unwrap();
        let ir = SchemaIr::from_json(&dumped).unwrap();
        assert_eq!(ir.methods.len(), 1);
        let _ = fs::remove_dir_all(&dir);
    }

    /// Verifies single-language `codegen --config ... --lang csharp` honors `[codegen.csharp].namespace`.
    #[test]
    fn cli_codegen_single_lang_uses_config_namespace() {
        /// Monotonic suffix keeping temporary test directories unique within the process.
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let dir = std::env::temp_dir().join(format!(
            "vivarium_cli_ns_test_{}_{}",
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let schema_path = dir.join("demo.viv");
        let cfg_path = dir.join("vivarium.toml");
        let out_dir = dir.join("Generated");
        fs::write(&schema_path, "query ping() -> bool;\n").unwrap();
        fs::write(
            &cfg_path,
            "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nenv_prefix = \"DEMO\"\n\
             app_folder = \"demo\"\nschema = \"demo.viv\"\n\n\
             [codegen.csharp]\nout_dir = \"Generated\"\nnamespace = \"Custom.Demo.Generated\"\n",
        )
        .unwrap();

        run(Cli::parse_from([
            "vivarium",
            "codegen",
            "--config",
            cfg_path.to_str().unwrap(),
            "--lang",
            "csharp",
            "--out",
            out_dir.to_str().unwrap(),
        ]))
        .expect("single-lang codegen succeeds");

        let generated = fs::read_to_string(out_dir.join("VivariumContract.g.cs")).unwrap();
        assert!(
            generated.contains("namespace Custom.Demo.Generated;"),
            "expected config namespace in generated C# contract"
        );
        let _ = fs::remove_dir_all(&dir);
    }

    /// Verifies `codegen --ir <json> --lang python --out <dir>` generates a guest SDK and rejects
    /// combining `--config` with `--ir`.
    #[test]
    fn cli_codegen_from_ir_json_generates_python_sdk() {
        /// Monotonic suffix keeping temporary test directories unique within the process.
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let dir = std::env::temp_dir().join(format!(
            "vivarium_cli_ir_test_{}_{}",
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let schema_path = dir.join("ir_demo.viv");
        let ir_path = dir.join("schema.ir.json");
        let sdk_dir = dir.join("py_sdk");
        fs::write(&schema_path, "query ping() -> bool;\n").unwrap();

        run(Cli::parse_from([
            "vivarium",
            "schema",
            "dump",
            "--schema",
            schema_path.to_str().unwrap(),
            "--out",
            ir_path.to_str().unwrap(),
        ]))
        .expect("dump succeeds");

        run(Cli::parse_from([
            "vivarium",
            "codegen",
            "--ir",
            ir_path.to_str().unwrap(),
            "--lang",
            "python",
            "--out",
            sdk_dir.to_str().unwrap(),
        ]))
        .expect("ir codegen succeeds");
        assert!(sdk_dir.join("ir_demo/__init__.py").is_file());

        let conflict = run(Cli::parse_from([
            "vivarium",
            "codegen",
            "--config",
            "vivarium.toml",
            "--ir",
            ir_path.to_str().unwrap(),
            "--lang",
            "python",
            "--out",
            sdk_dir.to_str().unwrap(),
        ]));
        assert!(conflict.is_err());
        let _ = fs::remove_dir_all(&dir);
    }
}
