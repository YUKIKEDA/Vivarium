# Vivarium v2

Vivarium v2 is a zero-base redesign for connecting multi-language host applications (Rust, C#, C++20, Go, TypeScript) to CPython guest scripts and external IDE/Jupyter sessions over out-of-process IPC and bidirectional zero-copy shared memory.

The previous v1 codebase is preserved on the `v1` branch (`1dde29f`).

## Workspace layout (PR 1: workspace and schema)

```text
crates/
├── vivarium-schema/   # vivarium.toml loader, .viv IDL parser, validator, normalized JSON IR
├── vivarium-core/     # Runtime engine (PR 2)
├── vivarium-ffi/      # Pure C99 Poll ABI `vivarium_ffi` (PR 2)
├── vivarium-python/   # CPython bundle provisioner (PR 3)
├── vivarium-codegen/  # Python guest SDK and 5-language host codegen (PR 3-5)
├── vivarium/          # Pure Rust host SDK (PR 3)
└── vivarium-cli/      # `vivarium` CLI binary
```

## Quick commands

```bash
cargo test --workspace
cargo run -p vivarium-cli -- schema check --schema path/to/schema.viv
cargo run -p vivarium-cli -- schema dump --schema path/to/schema.viv --out schema.ir.json
```

Full documentation, samples, and multi-language bindings are delivered across the stacked PR series described in Issue #62.
