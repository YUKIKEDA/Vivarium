# Vivarium Repository Guide for Agents

Keep each invariant in **one source of truth** and push validation down into Rust core, codegen, and CI instead of duplicating hand-maintained logic across host languages.

## Single Sources of Truth

| Concern | Authoritative Source | Generated / Consumed By |
| --- | --- | --- |
| Wire JSON-RPC schema & bidirectional firewall | `crates/vivarium-schema/src/wire.rs` | `vivarium-core` (`dispatch_domain_method`, `dispatch_batch_transaction`, `reply_ok`, `reply_err`, `publish_event`) |
| C99 Poll ABI (enums, structs, offsets, 29 symbols) | `crates/vivarium-ffi/abi.json` | `tools/generate_ffi_bindings.py` → `vivarium_ffi.h`, `tests/abi_layout.rs`, `NativeFfi.g.cs`, `ffi_abi_gen.go`, `ffi_abi.gen.ts` |
| Zero-dependency Python guest SDK runtime | `crates/vivarium-codegen/templates/python/` | `vivarium_python_export_sdk` (used by all 5 host languages) |
| API reference documentation | `abi.json` + `tree-sitter` CST/ASTs + Python `ast` | `tools/generate_api_docs.py` → `docs/guide/reference/api/*.md` |

## Enforced Invariants

| Rule | Enforcer |
| --- | --- |
| Wire params, results, domain `error.data`, and events match `SchemaIr` (strict Base64, non-object rejection, top-level `null` defaults vs strict struct nullability) | `cargo test -p vivarium-schema -p vivarium-core` and `pytest tests/e2e` |
| Single-owner interactive Tx serialization, duplicate in-flight wire `id` rejection (`-32600`), bounded non-blocking broadcast writers, 0-byte SHM lease cap (`MAX_LEASES_PER_SESSION`), and callback RPC non-deadlock | `cargo test -p vivarium-core` and `pytest tests/e2e/test_adversarial_conformance.py` across all 6 runtimes |
| C99 ABI discriminants, struct sizes, field offsets, and symbols stay identical across Rust, C, C#, Go, and TypeScript | `python tools/generate_ffi_bindings.py --check`, `cargo test -p vivarium-ffi --test abi_layout`, `NativeMethods.VerifyAbiLayout()`, `TestGeneratedABILayout` |
| No `.unwrap()` panics or lock-poisoning cascades in `vivarium-core`, `vivarium-schema`, or `vivarium-ffi` | `#![cfg_attr(not(test), deny(clippy::unwrap_used))]` + `cargo clippy --workspace --all-targets --all-features -- -D warnings` |
| Go `purego` pins OS threads across FFI calls and TLS `vivarium_last_error_message()` reads, with clean `unsafe.Pointer` usage | `CGO_ENABLED=0 go vet ./...`, `go test ./...`, and `CGO_ENABLED=1 go test -race ./...` on Linux/macOS (`bindings/go`) |
| Packaged artifacts work out of tree without `VIVARIUM_FFI_LIB` (multi-RID NuGet JIT + NativeAOT, CMake `find_package`, npm tarball, Go exe-dir) and all 7 crates carry complete crates.io metadata | `.github/workflows/ci.yml` consumer smoke, multi-RID `.nupkg` ZIP check, `cargo package --no-verify`, and `.github/workflows/release.yml` |
| Public and private declarations carry complete doc comments and explanatory inline comments; API docs match live ASTs | `python tools/check_docs_and_versions.py --self-test`, `python tools/check_docs_and_versions.py --require-built-artifacts`, `python tools/generate_api_docs.py --self-test --check`, `npm --prefix website run build:all` |

## Pre-Push Checks

1. `python tools/generate_ffi_bindings.py --self-test` and `--check`
2. `python tools/generate_api_docs.py --self-test` and `--check`
3. `python tools/check_docs_and_versions.py --self-test` and `--require-built-artifacts` (run separately; `--self-test` exits early)
4. `cargo fmt --all -- --check`, `cargo clippy --workspace --all-targets --all-features -- -D warnings`, `RUSTDOCFLAGS="-D warnings" cargo doc --workspace --no-deps --all-features`, `cargo test --workspace --all-features`, `cargo package -p vivarium-schema --allow-dirty --no-verify`
5. `pytest tests/e2e` (including `test_adversarial_conformance.py`) across all 6 runtimes when runtime, FFI, or binding code changes
6. `npm --prefix website run typecheck` and `npm --prefix website run build:all` when `docs/guide/**`, `website/**`, or API docs change
