use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::{Parser, Subcommand};
use vivarium_codegen::{generate_to_dir, CodegenOptions, TargetLang};
use vivarium_python::{ensure_bundle, BundleOptions};
use vivarium_schema::{load_project_schema, load_schema, ProjectConfig, SchemaError, SchemaIr};

#[derive(Debug, Parser)]
#[command(
    name = "vivarium",
    version,
    about = "Vivarium schema, codegen, and Python bundle CLI"
)]
struct Cli {
    #[command(subcommand)]
    command: TopCommand,
}

#[derive(Debug, Subcommand)]
enum TopCommand {
    /// Validate or export `.viv` schemas.
    Schema {
        #[command(subcommand)]
        action: SchemaCommand,
    },
    /// Generate Python guest SDK and host language bindings from a `.viv` schema.
    Codegen {
        /// Path to `vivarium.toml`.
        #[arg(long)]
        config: Option<PathBuf>,
        /// Path to a `.viv` schema file.
        #[arg(long)]
        schema: Option<PathBuf>,
        /// Target language (`python`, `rust`, `csharp`, `cpp`, `go`, `typescript`).
        #[arg(long)]
        lang: Option<String>,
        /// Output directory (required with `--schema` and `--lang`).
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
        #[command(subcommand)]
        action: PythonCommand,
    },
}

#[derive(Debug, Subcommand)]
enum SchemaCommand {
    /// Parse and validate a `vivarium.toml` project or `.viv` schema file.
    Check {
        #[arg(long)]
        config: Option<PathBuf>,
        #[arg(long)]
        schema: Option<PathBuf>,
    },
    /// Export the normalized `SchemaIr` JSON (`schemaVersion: "0.1"`).
    Dump {
        #[arg(long)]
        config: Option<PathBuf>,
        #[arg(long)]
        schema: Option<PathBuf>,
        #[arg(long)]
        out: Option<PathBuf>,
    },
}

#[derive(Debug, Subcommand)]
enum PythonCommand {
    /// Download, verify, extract, and optionally install packages into a portable CPython directory.
    Bundle {
        #[arg(long)]
        config: Option<PathBuf>,
        #[arg(long)]
        output_dir: PathBuf,
        #[arg(long, default_value = "python")]
        output_subdir: String,
        #[arg(long)]
        version: Option<String>,
        #[arg(long)]
        distribution: Option<String>,
        #[arg(long)]
        rid: Option<String>,
        #[arg(long)]
        cache_dir: Option<PathBuf>,
        #[arg(long)]
        archive_path: Option<PathBuf>,
        #[arg(long)]
        archive_url: Option<String>,
        #[arg(long)]
        archive_sha256: Option<String>,
        #[arg(long = "package")]
        packages: Vec<String>,
        #[arg(long)]
        requirements: Option<PathBuf>,
        #[arg(long)]
        wheelhouse: Option<PathBuf>,
        #[arg(long)]
        offline: bool,
    },
}

fn load_ir(
    config: Option<PathBuf>,
    schema: Option<PathBuf>,
) -> Result<(Option<(PathBuf, ProjectConfig)>, SchemaIr), String> {
    match (config, schema) {
        (Some(cfg_path), None) => load_project_schema(&cfg_path)
            .map(|(cfg, ir)| (Some((cfg_path, cfg)), ir))
            .map_err(|e| e.to_string()),
        (None, Some(schema_path)) => {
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
            lang,
            out,
            namespace,
            go_package,
        } => {
            let (cfg_opt, ir) = load_ir(config, schema)?;
            if let Some(lang_str) = lang {
                let target = TargetLang::parse(&lang_str).map_err(|e| e.to_string())?;
                let out_dir =
                    out.ok_or_else(|| "--out is required when --lang is set".to_string())?;
                let opts = CodegenOptions {
                    namespace,
                    go_package,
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

fn write_output_file(path: &Path, content: &str) -> Result<(), String> {
    if let Some(parent) = path.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)
                .map_err(|e| format!("failed to create '{}': {e}", parent.display()))?;
        }
    }
    fs::write(path, content).map_err(|e| format!("failed to write '{}': {e}", path.display()))
}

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

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicU64, Ordering};

    #[test]
    fn cli_schema_check_and_dump_roundtrip() {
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
}
