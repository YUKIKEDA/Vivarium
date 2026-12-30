//! Windows embeddable `python*._pth` patching and `PYTHONPATH` bridge installation.
//!
//! Because any `python*._pth` file forces CPython into isolated mode (`sys.flags.isolated = 1`),
//! `PYTHONPATH` is ignored unless a `sitecustomize.py` bridge forwards its entries to `sys.path`.

use std::fs;
use std::path::Path;

use crate::error::ProvisionError;

/// Filename of the `PYTHONPATH` forwarding script installed alongside patched `._pth` files.
pub const SITECUSTOMIZE_FILE: &str = "sitecustomize.py";
/// Comment marker identifying Vivarium-managed `sitecustomize.py` scripts.
pub const SITECUSTOMIZE_MARKER: &str = "# Vivarium PYTHONPATH bridge";

/// Embedded `sitecustomize.py` body written beside patched `python*._pth` files.
const SITECUSTOMIZE_SCRIPT: &str = "\
# Vivarium PYTHONPATH bridge
# Windows embeddable CPython sets sys.flags.isolated=1 whenever a python*._pth file is present,
# which ignores PYTHONPATH even after enabling `import site`.
# Forward PYTHONPATH entries to sys.path while keeping PYTHONHOME and user site-packages isolated.
import os
import sys

_raw = os.environ.get(\"PYTHONPATH\", \"\")
if _raw:
    for _entry in reversed(_raw.split(os.pathsep)):
        if _entry:
            _abs = os.path.abspath(_entry)
            if _abs not in sys.path:
                sys.path.insert(0, _abs)
";

/// Patches any `python*._pth` files in `python_dir` to enable `import site` and writes
/// `sitecustomize.py` so `PYTHONPATH` entries remain visible while staying isolated.
///
/// # Errors
///
/// Returns [`ProvisionError::Io`] if enumerating or updating files inside `python_dir` fails.
pub fn patch_directory(python_dir: &Path) -> Result<usize, ProvisionError> {
    let mut patched = 0usize;
    for entry in fs::read_dir(python_dir)? {
        let entry = entry?;
        let path = entry.path();
        if !path.is_file() {
            continue;
        }
        let name = entry.file_name().to_string_lossy().to_ascii_lowercase();
        if name.starts_with("python") && name.ends_with("._pth") {
            let orig = fs::read_to_string(&path)?;
            let updated = patch_pth_content(&orig);
            // Skip rewriting when already patched so mtimes stay stable across re-runs.
            if updated != orig {
                fs::write(&path, updated)?;
            }
            patched += 1;
        }
    }
    if patched > 0 {
        let sc_path = python_dir.join(SITECUSTOMIZE_FILE);
        // Install or refresh the bridge only if missing or lacking the Vivarium marker.
        let needs_write = !sc_path.exists()
            || !fs::read_to_string(&sc_path)
                .map(|s| s.contains(SITECUSTOMIZE_MARKER))
                .unwrap_or(false);
        if needs_write {
            fs::write(sc_path, SITECUSTOMIZE_SCRIPT)?;
        }
    }
    Ok(patched)
}

/// Rewrites a `python*._pth` file payload so `import site` is uncommented or appended.
pub fn patch_pth_content(content: &str) -> String {
    // Preserve the original line-ending convention (CRLF on Windows, LF on POSIX).
    let newline = if content.contains("\r\n") {
        "\r\n"
    } else {
        "\n"
    };
    let normalized = content.replace("\r\n", "\n");
    let mut lines: Vec<String> = normalized.split('\n').map(str::to_string).collect();
    // Avoid emitting an extra blank line when splitting a payload that already ends with `\n`.
    if normalized.ends_with('\n') && lines.last().is_some_and(String::is_empty) {
        lines.pop();
    }

    let mut found_import_site = false;
    for line in &mut lines {
        let trimmed = line.trim();
        if trimmed == "import site" {
            found_import_site = true;
        } else if let Some(rest) = trimmed.strip_prefix('#') {
            if rest.trim() == "import site" {
                *line = "import site".to_string();
                found_import_site = true;
            }
        }
    }

    if !found_import_site {
        lines.push("import site".to_string());
    }
    let mut out = lines.join(newline);
    out.push_str(newline);
    out
}
