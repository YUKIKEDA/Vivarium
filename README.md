# Vivarium

Vivarium connects multi-language host applications (Rust, C#, C++20, Go, and TypeScript) to CPython guest scripts and external IDE or Jupyter sessions over out-of-process IPC and bidirectional zero-copy shared memory.

The previous prototype is archived on the `v1` branch (`1dde29f`). Because Vivarium is pre-1.0, all workspace crates, bindings, and protocol versions start at `0.1.0` (`0.1` for the IR and handshake strings).

## Workspace layout

```text
crates/
├── vivarium-schema/   # vivarium.toml loader, .viv IDL parser, validator, normalized JSON IR
├── vivarium-core/     # Runtime engine
├── vivarium-ffi/      # Pure C99 Poll ABI `vivarium_ffi`
├── vivarium-python/   # CPython bundle provisioner
├── vivarium-codegen/  # Python guest SDK and 5-language host codegen
├── vivarium/          # Pure Rust host SDK
└── vivarium-cli/      # `vivarium` CLI binary
```

## Quick commands

```bash
cargo test --workspace --all-features
cargo run -p vivarium-cli -- schema check --schema path/to/schema.viv
cargo run -p vivarium-cli -- schema dump --schema path/to/schema.viv --out schema.ir.json
python tools/check_docs_and_versions.py --self-test
python tools/check_docs_and_versions.py
```
