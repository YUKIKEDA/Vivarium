//! Shared identifier casing, keyword escaping, string-literal quoting, and file-writing utilities
//! used by the Python guest SDK generator.

/// Converts `PascalCase`, `camelCase`, `kebab-case`, or `snake_case` to `snake_case`.
pub fn to_snake_case(input: &str) -> String {
    let mut out = String::with_capacity(input.len() + 4);
    let chars: Vec<char> = input.chars().collect();
    for (i, &c) in chars.iter().enumerate() {
        // Collapse hyphen and space separators into a single underscore without leading repeats.
        if c == '-' || c == ' ' {
            if !out.ends_with('_') && !out.is_empty() {
                out.push('_');
            }
            continue;
        }
        if c.is_ascii_uppercase() {
            if i > 0 {
                let prev = chars[i - 1];
                // Split acronyms only before the final uppercase letter preceding a lowercase run
                // (for example, `HTTPServer` -> `http_server`).
                let next_lower = chars.get(i + 1).is_some_and(|nc| nc.is_ascii_lowercase());
                if (prev.is_ascii_lowercase()
                    || prev.is_ascii_digit()
                    || (prev.is_ascii_uppercase() && next_lower))
                    && !out.ends_with('_')
                {
                    out.push('_');
                }
            }
            out.push(c.to_ascii_lowercase());
        } else {
            out.push(c);
        }
    }
    out
}

/// Converts `snake_case` or `kebab-case` to `PascalCase`.
pub fn to_pascal_case(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    // Track word boundaries so the first character and every character after a separator is uppercased.
    let mut cap_next = true;
    for c in input.chars() {
        if c == '_' || c == '-' || c == ' ' {
            cap_next = true;
        } else if cap_next {
            out.push(c.to_ascii_uppercase());
            cap_next = false;
        } else {
            out.push(c);
        }
    }
    if out.is_empty() {
        return "_".to_string();
    }
    if out.chars().next().is_some_and(|c| c.is_ascii_digit()) {
        out.insert(0, '_');
    }
    out
}

/// Escapes Python 3.11+ reserved keywords and `self` by appending `_`.
pub fn python_ident(raw: &str) -> String {
    let snake = to_snake_case(raw);
    // Append a trailing underscore for PEP 8 keyword/self collision avoidance.
    if is_python_keyword_or_self(&snake) {
        format!("{snake}_")
    } else {
        snake
    }
}

/// Returns `true` if `ident` is a Python reserved keyword or `self`.
pub fn is_python_keyword_or_self(ident: &str) -> bool {
    matches!(
        ident,
        "False"
            | "None"
            | "True"
            | "and"
            | "as"
            | "assert"
            | "async"
            | "await"
            | "break"
            | "class"
            | "continue"
            | "def"
            | "del"
            | "elif"
            | "else"
            | "except"
            | "finally"
            | "for"
            | "from"
            | "global"
            | "if"
            | "import"
            | "in"
            | "is"
            | "lambda"
            | "nonlocal"
            | "not"
            | "or"
            | "pass"
            | "raise"
            | "return"
            | "try"
            | "while"
            | "with"
            | "yield"
            | "self"
    )
}

/// Formats a Python string literal safely using double quotes, escaping all control bytes.
pub fn py_string_literal(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    // Escape backslashes, quotes, and every ASCII control character (< 0x20 or DEL) so
    // generated Python literals never contain raw NUL or terminal control bytes.
    for ch in s.chars() {
        match ch {
            '\\' => out.push_str("\\\\"),
            '"' => out.push_str("\\\""),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 || c == '\x7f' => {
                out.push_str(&format!("\\x{:02x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

/// Writes every generated file under `out_dir`, creating missing parent directories as needed.
pub fn write_generated_files(
    out_dir: &std::path::Path,
    files: &[GeneratedFile],
) -> std::io::Result<()> {
    for f in files {
        let dest = out_dir.join(&f.relative_path);
        // Guard against bare filenames where `parent()` is empty on relative paths.
        if let Some(parent) = dest.parent() {
            if !parent.as_os_str().is_empty() {
                std::fs::create_dir_all(parent)?;
            }
        }
        std::fs::write(dest, &f.content)?;
    }
    Ok(())
}

/// A single generated file relative to a target output directory.
#[derive(Debug, Clone)]
pub struct GeneratedFile {
    /// Output path relative to the generation root directory.
    pub relative_path: String,
    /// UTF-8 file contents to write.
    pub content: String,
}
