# Vivarium Python SDK Core & Code Generator

This package provides:

- `vivarium_sdk_core`: Zero-dependency synchronous and `asyncio` JSON-RPC 2.0 transport,
  session discovery, transaction scopes, and OS shared-memory `TensorRef` / `SharedTensor`
  helpers powering generated Vivarium Python SDKs.
- `vivarium_codegen` (`vivarium-codegen` CLI): Generates typed, `ruff`- and `ty`-clean
  Python SDK packages (`.py` and `.pyi` stubs with Google-style docstrings) from a
  language-neutral `vivarium.schema.json` file.

## Installation

```bash
pip install ./python
```

For editable development installs:

```bash
pip install -e ./python
```

## CLI Usage

```bash
vivarium-codegen --schema path/to/vivarium.schema.json --out path/to/output_dir
```

Or via module invocation:

```bash
python -m vivarium_codegen --schema path/to/vivarium.schema.json --out path/to/output_dir
```

## Runtime Dependencies

None. Requires Python 3.11 or newer. `numpy` is optional and only imported when
`SharedTensor.as_numpy()` or `SharedTensor.copy_to_numpy()` is called.
