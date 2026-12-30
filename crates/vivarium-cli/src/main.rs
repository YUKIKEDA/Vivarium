use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::{Parser, Subcommand};
use vivarium_schema::{load_project_schema, load_schema, SchemaError, SchemaIr};

#[derive(Debug, Parser)]
#[command(
    name = "vivarium",
    version,
    about = "Vivarium v2 schema, codegen, and Python bundle CLI"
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
}

#[derive(Debug, Subcommand)]
enum SchemaCommand {
    /// Parse and validate a `vivarium.toml` project or `.viv` schema file.
    Check {
        /// Path to `vivarium.toml`.
        #[arg(long)]
        config: Option<PathBuf>,
        /// Path to a `.viv` schema file.
        #[arg(long)]
        schema: Option<PathBuf>,
    },
    /// Export the normalized `SchemaIr` JSON (`schemaVersion: "2.0"`).
    Dump {
        /// Path to `vivarium.toml`.
        #[arg(long)]
        config: Option<PathBuf>,
        /// Path to a `.viv` schema file.
        #[arg(long)]
        schema: Option<PathBuf>,
        /// Optional output JSON file path (writes to stdout when omitted).
        #[arg(long)]
        out: Option<PathBuf>,
    },
}

fn load_ir(config: Option<PathBuf>, schema: Option<PathBuf>) -> Result<SchemaIr, String> {
    match (config, schema) {
        (Some(cfg_path), None) => load_project_schema(&cfg_path)
            .map(|(_, ir)| ir)
            .map_err(|e| e.to_string()),
        (None, Some(schema_path)) => {
            let pkg = schema_path
                .file_stem()
                .and_then(|s| s.to_str())
                .unwrap_or("app")
                .to_ascii_lowercase()
                .replace('-', "_");
            let env_prefix = pkg.to_ascii_uppercase();
            load_schema(&schema_path, &pkg, &env_prefix, &pkg).map_err(|e| e.to_string())
        }
        (None, None) => {
            let default_cfg = PathBuf::from("vivarium.toml");
            if default_cfg.exists() {
                load_project_schema(&default_cfg)
                    .map(|(_, ir)| ir)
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
                let ir = load_ir(config, schema)?;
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
                let ir = load_ir(config, schema)?;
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
