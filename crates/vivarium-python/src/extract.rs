//! Safe archive extraction helpers for CPython `.zip` and `.tar.gz` distributions.
//!
//! Rejects absolute paths, `..` traversal, NUL-truncated names, and symlinks/hardlinks escaping
//! the extraction root. Normalizes `python-build-standalone`'s leading `python/` prefix so both
//! Windows embeddable and standalone layouts expose a consistent root directory.

use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::{Component, Path, PathBuf};

use flate2::read::GzDecoder;
use tar::{Archive, EntryType};
use zip::ZipArchive;

use crate::error::ProvisionError;
use crate::manifest::ArchiveFormat;

/// Maximum uncompressed size permitted for any single extracted archive entry (256 MiB).
pub const MAX_EXTRACTED_FILE_BYTES: u64 = 256 * 1024 * 1024;
/// Maximum cumulative uncompressed size permitted across an entire archive (1 GiB).
pub const MAX_EXTRACTED_TOTAL_BYTES: u64 = 1024 * 1024 * 1024;

/// Copies `reader` into `writer` while enforcing per-file and archive-wide extraction byte caps.
fn copy_entry_bounded<R: Read, W: Write>(
    reader: &mut R,
    writer: &mut W,
    total_bytes: &mut u64,
    entry_name: &str,
) -> Result<u64, ProvisionError> {
    let mut buf = [0u8; 65536];
    let mut file_bytes = 0u64;
    loop {
        let n = reader.read(&mut buf)?;
        if n == 0 {
            break;
        }
        file_bytes = file_bytes.saturating_add(n as u64);
        if file_bytes > MAX_EXTRACTED_FILE_BYTES {
            return Err(ProvisionError::Extract(format!(
                "archive entry '{entry_name}' exceeds single-file cap ({MAX_EXTRACTED_FILE_BYTES} bytes)"
            )));
        }
        *total_bytes = total_bytes.saturating_add(n as u64);
        if *total_bytes > MAX_EXTRACTED_TOTAL_BYTES {
            return Err(ProvisionError::Extract(format!(
                "archive extraction exceeded total cap ({MAX_EXTRACTED_TOTAL_BYTES} bytes)"
            )));
        }
        writer.write_all(&buf[..n])?;
    }
    Ok(file_bytes)
}

/// Extracts a CPython archive into `dest_dir`, normalizes layout, cleans test/cache dirs,
/// ensures root `LICENSE`/`LICENSE.txt`, and returns the resolved Python executable path.
///
/// # Errors
///
/// Returns [`ProvisionError::Extract`] if archive contents are malformed or missing the
/// interpreter executable, or [`ProvisionError::Io`] on filesystem failure.
pub fn extract_archive(
    archive_path: &Path,
    format: ArchiveFormat,
    dest_dir: &Path,
    is_target_windows: bool,
) -> Result<PathBuf, ProvisionError> {
    // Always extract into a clean target directory so stale files from an interrupted run
    // cannot linger alongside the new distribution.
    if dest_dir.exists() {
        fs::remove_dir_all(dest_dir)?;
    }
    fs::create_dir_all(dest_dir)?;

    match format {
        ArchiveFormat::Zip => extract_zip(archive_path, dest_dir)?,
        ArchiveFormat::TarGz => extract_tar_gz(archive_path, dest_dir)?,
    }

    // Drop bytecode caches and stdlib tests to shrink redistributed bundles, then make sure
    // PSF/CPython licensing sits at the bundle root.
    cleanup_unneeded(dest_dir);
    ensure_root_license(dest_dir)?;

    find_python_executable(dest_dir, is_target_windows).ok_or_else(|| {
        let expected = if is_target_windows {
            "python.exe"
        } else {
            "bin/python3 (or bin/python)"
        };
        ProvisionError::Extract(format!(
            "extracted archive missing expected interpreter '{expected}' under '{}'",
            dest_dir.display()
        ))
    })
}

/// Locates the Python interpreter executable inside an extracted `python_dir`.
pub fn find_python_executable(python_dir: &Path, is_target_windows: bool) -> Option<PathBuf> {
    if is_target_windows {
        let p = python_dir.join("python.exe");
        return p.is_file().then_some(p);
    }
    let py3 = python_dir.join("bin").join("python3");
    if py3.is_file() {
        return Some(py3);
    }
    let py = python_dir.join("bin").join("python");
    py.is_file().then_some(py)
}

/// Extracts a ZIP archive into `dest_dir`, stripping a shared `python/` wrapper if present.
///
/// Every entry path is validated against traversal and absolute-path escapes before creating
/// directories or writing files.
fn extract_zip(archive_path: &Path, dest_dir: &Path) -> Result<(), ProvisionError> {
    let file = File::open(archive_path)?;
    let mut zip =
        ZipArchive::new(file).map_err(|e| ProvisionError::Extract(format!("open zip: {e}")))?;

    // Inspect all entry names first so we only strip `python/` when the entire archive sits
    // inside that single top-level directory (unlike flat python.org embeddable zips).
    let mut names = Vec::with_capacity(zip.len());
    for i in 0..zip.len() {
        let entry = zip
            .by_index(i)
            .map_err(|e| ProvisionError::Extract(format!("read zip entry: {e}")))?;
        names.push(entry.name().to_string());
    }
    let strip_python = should_strip_python_prefix(&names);
    let mut total_bytes = 0u64;

    for i in 0..zip.len() {
        let mut entry = zip
            .by_index(i)
            .map_err(|e| ProvisionError::Extract(format!("read zip entry: {e}")))?;
        let raw_name = entry.name().to_string();
        let Some(rel) = normalize_entry_rel_path(&raw_name, strip_python)? else {
            continue;
        };
        let target = join_safe(dest_dir, &rel, &raw_name)?;
        ensure_no_symlink_ancestors(dest_dir, &target, &raw_name)?;
        // Treat trailing `/` or `\` as directories as well as flagged zip directory entries.
        if entry.is_dir() || raw_name.ends_with('/') || raw_name.ends_with('\\') {
            fs::create_dir_all(&target)?;
            continue;
        }
        if entry.size() > MAX_EXTRACTED_FILE_BYTES {
            return Err(ProvisionError::Extract(format!(
                "zip entry '{raw_name}' declared size {} exceeds single-file cap ({MAX_EXTRACTED_FILE_BYTES})",
                entry.size()
            )));
        }
        if let Some(parent) = target.parent() {
            fs::create_dir_all(parent)?;
        }
        let mut out = File::create(&target)?;
        copy_entry_bounded(&mut entry, &mut out, &mut total_bytes, &raw_name)?;
        // Mask off setuid/setgid/sticky bits and only restore standard rwx permissions on Unix.
        #[cfg(unix)]
        if let Some(mode) = entry.unix_mode() {
            use std::os::unix::fs::PermissionsExt;
            let _ = fs::set_permissions(&target, fs::Permissions::from_mode(mode & 0o777));
        }
    }
    Ok(())
}

/// Extracts a gzip-compressed tar archive into `dest_dir`, stripping a leading `python/` prefix.
///
/// Validates both member paths and link targets against escaping `dest_dir`. Hardlinks (and
/// symlinks that fail on unprivileged Windows hosts) are deferred until all regular files are
/// materialized, then copied from the validated source path.
fn extract_tar_gz(archive_path: &Path, dest_dir: &Path) -> Result<(), ProvisionError> {
    let file = File::open(archive_path)?;
    let gz = GzDecoder::new(file);
    let mut archive = Archive::new(gz);
    // Defer both symlinks and hardlinks until all regular files/directories are extracted so
    // chained symlinks cannot be used as stepping stones to write outside `dest_dir`.
    let mut deferred_symlinks: Vec<(PathBuf, String, String)> = Vec::new();
    let mut deferred_links: Vec<(PathBuf, PathBuf, String)> = Vec::new();
    let mut total_bytes = 0u64;

    for entry_res in archive
        .entries()
        .map_err(|e| ProvisionError::Extract(format!("read tar: {e}")))?
    {
        let mut entry =
            entry_res.map_err(|e| ProvisionError::Extract(format!("read tar entry: {e}")))?;
        let raw_name = entry
            .path()
            .map_err(|e| ProvisionError::Extract(format!("tar path: {e}")))?
            .to_string_lossy()
            .into_owned();
        // `python-build-standalone` tarballs always wrap contents under `python/`.
        let Some(rel) = normalize_entry_rel_path(&raw_name, true)? else {
            continue;
        };
        let target = join_safe(dest_dir, &rel, &raw_name)?;
        ensure_no_symlink_ancestors(dest_dir, &target, &raw_name)?;
        let etype = entry.header().entry_type();
        let mode = entry.header().mode().unwrap_or(0);

        match etype {
            EntryType::Directory => {
                fs::create_dir_all(&target)?;
            }
            EntryType::Regular | EntryType::GNUSparse | EntryType::Continuous => {
                if let Some(parent) = target.parent() {
                    fs::create_dir_all(parent)?;
                }
                let mut out = File::create(&target)?;
                copy_entry_bounded(&mut entry, &mut out, &mut total_bytes, &raw_name)?;
                // Preserve rwx bits (dropping special bits like setuid/setgid) on Unix hosts.
                #[cfg(unix)]
                if mode != 0 {
                    use std::os::unix::fs::PermissionsExt;
                    let _ = fs::set_permissions(&target, fs::Permissions::from_mode(mode & 0o777));
                }
                #[cfg(not(unix))]
                let _ = mode;
            }
            EntryType::Symlink => {
                if let Some(parent) = target.parent() {
                    fs::create_dir_all(parent)?;
                }
                let link_target = entry
                    .link_name()
                    .map_err(|e| ProvisionError::Extract(format!("tar symlink target: {e}")))?
                    .ok_or_else(|| {
                        ProvisionError::Extract(format!("symlink '{raw_name}' missing target"))
                    })?;
                let link_str = link_target.to_string_lossy().into_owned();
                let _ = validate_link_target(dest_dir, &target, &link_str, false, &raw_name)?;
                deferred_symlinks.push((target, link_str, raw_name));
            }
            EntryType::Link => {
                if let Some(parent) = target.parent() {
                    fs::create_dir_all(parent)?;
                }
                let link_target = entry
                    .link_name()
                    .map_err(|e| ProvisionError::Extract(format!("tar hardlink target: {e}")))?
                    .ok_or_else(|| {
                        ProvisionError::Extract(format!("hardlink '{raw_name}' missing target"))
                    })?;
                let link_str = link_target.to_string_lossy().into_owned();
                let Some(rel_link) = normalize_entry_rel_path(&link_str, true)? else {
                    continue;
                };
                let resolved = join_safe(dest_dir, &rel_link, &raw_name)?;
                deferred_links.push((target, resolved, raw_name));
            }
            _ => {}
        }
    }

    // Materialize deferred hardlinks only after verifying neither destination nor source walks
    // through any symlink.
    for (dst, src, orig_name) in deferred_links {
        ensure_no_symlink_ancestors(dest_dir, &dst, &orig_name)?;
        ensure_no_symlink_ancestors(dest_dir, &src, &orig_name)?;
        if src.is_file() {
            let mut in_f = File::open(&src)?;
            let mut out_f = File::create(&dst)?;
            copy_entry_bounded(&mut in_f, &mut out_f, &mut total_bytes, &orig_name)?;
        } else if src.is_dir() {
            copy_dir_recursive(&src, &dst, &mut total_bytes, &orig_name)?;
        } else {
            return Err(ProvisionError::Extract(format!(
                "link entry '{orig_name}' references missing target '{}'",
                src.display()
            )));
        }
    }

    // Validate every deferred symlink against the actual on-disk tree (following internal symlinks
    // up to 8 hops) so chained links cannot escape `dest_dir`.
    let mut created_symlinks: Vec<(PathBuf, String, String)> = Vec::new();
    for (link_path, link_str, orig_name) in deferred_symlinks {
        ensure_no_symlink_ancestors(dest_dir, &link_path, &orig_name)?;
        let resolved = resolve_link_no_escape(dest_dir, &link_path, &link_str, &orig_name)?;
        let _ = fs::remove_file(&link_path);
        #[cfg(unix)]
        {
            let _ = &resolved;
            std::os::unix::fs::symlink(&link_str, &link_path).map_err(|e| {
                ProvisionError::Extract(format!("create symlink '{orig_name}': {e}"))
            })?;
        }
        #[cfg(windows)]
        {
            // On Windows without Developer Mode, symlink creation fails with ERROR_PRIVILEGE_NOT_HELD.
            let _ = std::os::windows::fs::symlink_file(&link_str, &link_path)
                .or_else(|_| std::os::windows::fs::symlink_dir(&link_str, &link_path));
            if !link_path.exists() {
                ensure_no_symlink_ancestors(dest_dir, &resolved, &orig_name)?;
                if resolved.is_file() {
                    let mut in_f = File::open(&resolved)?;
                    let mut out_f = File::create(&link_path)?;
                    copy_entry_bounded(&mut in_f, &mut out_f, &mut total_bytes, &orig_name)?;
                } else if resolved.is_dir() {
                    copy_dir_recursive(&resolved, &link_path, &mut total_bytes, &orig_name)?;
                } else {
                    return Err(ProvisionError::Extract(format!(
                        "link entry '{orig_name}' references missing target '{}'",
                        resolved.display()
                    )));
                }
            }
        }
        created_symlinks.push((link_path, link_str, orig_name));
    }

    // Re-verify all created symlinks once the full symlink graph exists to catch forward chains
    // such as `a/b -> ../c` combined with `a/b/escape -> ../../outside`.
    for (link_path, link_str, orig_name) in &created_symlinks {
        let _ = resolve_link_no_escape(dest_dir, link_path, link_str, orig_name)?;
    }
    Ok(())
}

/// Returns `true` when every non-empty archive entry resides under a single `python/` prefix.
fn should_strip_python_prefix(names: &[String]) -> bool {
    let mut saw_any = false;
    for raw in names {
        let norm = raw.replace('\\', "/");
        let norm = norm.trim_start_matches('/').trim_start_matches("./");
        if norm.is_empty() {
            continue;
        }
        saw_any = true;
        if !norm.starts_with("python/") && norm != "python" {
            return false;
        }
    }
    saw_any
}

/// Normalizes an archive entry path into a safe relative [`PathBuf`].
///
/// Truncates at the first NUL byte, converts backslashes to slashes, strips leading `./`,
/// optionally strips a leading `python/` directory, and rejects absolute paths, Windows drive
/// prefixes, or `..` components. Returns `Ok(None)` for empty or root-only directory entries.
fn normalize_entry_rel_path(
    raw: &str,
    strip_python: bool,
) -> Result<Option<PathBuf>, ProvisionError> {
    // Reject NUL bytes outright instead of truncating, blocking NUL-injection attacks.
    if raw.contains('\0') {
        return Err(ProvisionError::Extract(
            "archive entry path contains NUL byte".to_string(),
        ));
    }
    let mut norm = raw.replace('\\', "/");
    while let Some(rest) = norm.strip_prefix("./") {
        norm = rest.to_string();
    }
    if norm.starts_with('/') {
        return Err(ProvisionError::Extract(format!(
            "archive entry '{raw}' uses absolute path"
        )));
    }
    if norm.is_empty() || norm == "." {
        return Ok(None);
    }
    if strip_python {
        if norm == "python" {
            return Ok(None);
        }
        if let Some(rest) = norm.strip_prefix("python/") {
            norm = rest.to_string();
        }
    }
    let norm = norm.trim_end_matches('/');
    if norm.is_empty() {
        return Ok(None);
    }
    // Rebuild the path component-by-component so any `..`, root, or drive prefix fails outright.
    let mut rel = PathBuf::new();
    for comp in Path::new(norm).components() {
        match comp {
            Component::Normal(part) => rel.push(part),
            Component::CurDir => {}
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => {
                return Err(ProvisionError::Extract(format!(
                    "archive entry '{raw}' escapes destination directory"
                )));
            }
        }
    }
    if rel.as_os_str().is_empty() {
        Ok(None)
    } else {
        Ok(Some(rel))
    }
}

/// Joins a validated relative path onto `dest_dir` and double-checks containment.
fn join_safe(dest_dir: &Path, rel: &Path, orig_name: &str) -> Result<PathBuf, ProvisionError> {
    if rel.is_absolute() {
        return Err(ProvisionError::Extract(format!(
            "archive entry '{orig_name}' is absolute"
        )));
    }
    let joined = dest_dir.join(rel);
    if !joined.starts_with(dest_dir) {
        return Err(ProvisionError::Extract(format!(
            "archive entry '{orig_name}' escapes destination"
        )));
    }
    Ok(joined)
}

/// Resolves a tar symlink or hardlink target and rejects any path escaping `dest_dir`.
///
/// Symlinks resolve relative to `dest_path`'s parent directory, whereas hardlinks resolve
/// relative to `dest_dir`. Each `..` step pops from `resolved` and verifies the remaining path
/// stays prefixed by `dest_dir`.
fn validate_link_target(
    dest_dir: &Path,
    dest_path: &Path,
    link_target: &str,
    is_hardlink: bool,
    orig_name: &str,
) -> Result<PathBuf, ProvisionError> {
    if link_target.contains('\0') {
        return Err(ProvisionError::Extract(format!(
            "link entry '{orig_name}' target contains NUL byte"
        )));
    }
    let clean = link_target;
    if clean.is_empty() || clean.starts_with('/') || Path::new(clean).is_absolute() {
        return Err(ProvisionError::Extract(format!(
            "link entry '{orig_name}' has invalid target '{link_target}'"
        )));
    }
    let base = if is_hardlink {
        dest_dir
    } else {
        dest_path.parent().unwrap_or(dest_dir)
    };
    let mut resolved = base.to_path_buf();
    // Walk components lexically so escaping `..` fails even when the target does not exist yet.
    for comp in Path::new(&clean.replace('\\', "/")).components() {
        match comp {
            Component::Normal(p) => resolved.push(p),
            Component::CurDir => {}
            Component::ParentDir => {
                if !resolved.pop() || !resolved.starts_with(dest_dir) {
                    return Err(ProvisionError::Extract(format!(
                        "link entry '{orig_name}' targets '{link_target}' outside destination"
                    )));
                }
            }
            _ => {
                return Err(ProvisionError::Extract(format!(
                    "link entry '{orig_name}' has invalid target component"
                )));
            }
        }
    }
    if !resolved.starts_with(dest_dir) {
        return Err(ProvisionError::Extract(format!(
            "link entry '{orig_name}' escapes destination"
        )));
    }
    Ok(resolved)
}

/// Removes `__pycache__` directories and stdlib `lib/python*/test` suites to trim bundle size.
fn cleanup_unneeded(dir: &Path) {
    // Iterative DFS avoids recursion limits on deep stdlib/site-packages trees.
    let mut stack = vec![dir.to_path_buf()];
    while let Some(cur) = stack.pop() {
        let Ok(entries) = fs::read_dir(&cur) else {
            continue;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                let name = entry.file_name().to_string_lossy().into_owned();
                if name == "__pycache__" {
                    let _ = fs::remove_dir_all(&path);
                } else {
                    stack.push(path);
                }
            }
        }
    }
    // Remove CPython's bundled regression test suite when present in standalone layouts.
    let lib_dir = dir.join("lib");
    if let Ok(entries) = fs::read_dir(lib_dir) {
        for entry in entries.flatten() {
            let p = entry.path();
            let name = entry.file_name().to_string_lossy().into_owned();
            if p.is_dir() && name.starts_with("python") {
                let test_dir = p.join("test");
                if test_dir.is_dir() {
                    let _ = fs::remove_dir_all(test_dir);
                }
            }
        }
    }
}

/// Ensures a `LICENSE` or `LICENSE.txt` file exists at the bundle root.
///
/// Standalone archives sometimes place `LICENSE` inside a subdirectory; when missing at the
/// root, the first matching file found via DFS is copied to `dir/LICENSE.txt`.
fn ensure_root_license(dir: &Path) -> Result<(), ProvisionError> {
    if dir.join("LICENSE.txt").is_file() || dir.join("LICENSE").is_file() {
        return Ok(());
    }
    let mut stack = vec![dir.to_path_buf()];
    while let Some(cur) = stack.pop() {
        let Ok(entries) = fs::read_dir(&cur) else {
            continue;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                stack.push(path);
            } else {
                let name = entry.file_name().to_string_lossy().to_ascii_lowercase();
                if name == "license.txt" || name == "license" {
                    fs::copy(&path, dir.join("LICENSE.txt"))?;
                    return Ok(());
                }
            }
        }
    }
    Err(ProvisionError::Extract(format!(
        "extracted Python archive under '{}' has no LICENSE or LICENSE.txt",
        dir.display()
    )))
}

/// Verifies no existing directory prefix or target entry beneath `dest_dir` is a symlink.
fn ensure_no_symlink_ancestors(
    dest_dir: &Path,
    target: &Path,
    orig_name: &str,
) -> Result<(), ProvisionError> {
    let rel = target.strip_prefix(dest_dir).map_err(|_| {
        ProvisionError::Extract(format!("archive entry '{orig_name}' escapes destination"))
    })?;
    let mut cur = dest_dir.to_path_buf();
    for comp in rel.components() {
        cur.push(comp);
        if let Ok(meta) = fs::symlink_metadata(&cur) {
            if meta.file_type().is_symlink() {
                return Err(ProvisionError::Extract(format!(
                    "archive entry '{orig_name}' traverses symlink '{}'",
                    cur.display()
                )));
            }
        }
    }
    Ok(())
}

/// Resolves `link_target` relative to `link_path`'s parent while following existing internal
/// symlinks (up to 8 hops) and rejecting any path or hop escaping `dest_dir`.
fn resolve_link_no_escape(
    dest_dir: &Path,
    link_path: &Path,
    link_target: &str,
    orig_name: &str,
) -> Result<PathBuf, ProvisionError> {
    /// Maximum chained symlink hops followed during extraction containment checks.
    const MAX_SYMLINK_HOPS: usize = 8;
    let initial = validate_link_target(dest_dir, link_path, link_target, false, orig_name)?;
    let mut work: Vec<(PathBuf, usize)> = vec![(initial, 0)];
    let mut final_path = dest_dir.to_path_buf();
    while let Some((candidate, hops)) = work.pop() {
        if hops > MAX_SYMLINK_HOPS {
            return Err(ProvisionError::Extract(format!(
                "symlink '{orig_name}' exceeds maximum hop depth ({MAX_SYMLINK_HOPS})"
            )));
        }
        let rel = candidate.strip_prefix(dest_dir).map_err(|_| {
            ProvisionError::Extract(format!("symlink '{orig_name}' escapes destination"))
        })?;
        let mut cur = dest_dir.to_path_buf();
        let parts: Vec<_> = rel.components().collect();
        let mut redirected = false;
        for (idx, comp) in parts.iter().enumerate() {
            cur.push(comp);
            if let Ok(meta) = fs::symlink_metadata(&cur) {
                if meta.file_type().is_symlink() {
                    let target = fs::read_link(&cur).map_err(|e| {
                        ProvisionError::Extract(format!("read symlink '{}': {e}", cur.display()))
                    })?;
                    let target_str = target.to_string_lossy().into_owned();
                    let next_base =
                        validate_link_target(dest_dir, &cur, &target_str, false, orig_name)?;
                    let mut next = next_base;
                    for rem in &parts[idx + 1..] {
                        next.push(rem);
                    }
                    // Verify remaining components still stay inside `dest_dir`.
                    if !next.starts_with(dest_dir) {
                        return Err(ProvisionError::Extract(format!(
                            "chained symlink '{orig_name}' escapes destination"
                        )));
                    }
                    work.push((next, hops + 1));
                    redirected = true;
                    break;
                }
            }
        }
        if !redirected {
            final_path = cur;
        }
    }
    Ok(final_path)
}

/// Recursively copies directory contents from `src` to `dst` while enforcing extraction caps
/// and refusing to follow symlinks.
fn copy_dir_recursive(
    src: &Path,
    dst: &Path,
    total_bytes: &mut u64,
    orig_name: &str,
) -> Result<(), ProvisionError> {
    fs::create_dir_all(dst)?;
    for entry in fs::read_dir(src)? {
        let entry = entry?;
        let ft = entry.file_type()?;
        if ft.is_symlink() {
            return Err(ProvisionError::Extract(format!(
                "link entry '{orig_name}' references symlink '{}'",
                entry.path().display()
            )));
        }
        let from = entry.path();
        let to = dst.join(entry.file_name());
        if ft.is_dir() {
            copy_dir_recursive(&from, &to, total_bytes, orig_name)?;
        } else {
            let mut in_f = File::open(&from)?;
            let mut out_f = File::create(&to)?;
            copy_entry_bounded(&mut in_f, &mut out_f, total_bytes, orig_name)?;
        }
    }
    Ok(())
}
