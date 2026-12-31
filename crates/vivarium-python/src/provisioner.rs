//! Idempotent portable CPython bundle provisioner.
//!
//! Resolves archives from local paths, custom URLs, or the built-in manifest; serializes cache
//! downloads with an OS file lock; validates SHA-256 checksums; extracts into a sibling staging
//! directory; patches Windows `._pth` files; optionally installs pip dependencies; and records
//! `.vivarium-stamp.json` before swapping the staging directory into place.

use std::fs::{self, File, OpenOptions};
use std::io::{Read, Write};
use std::path::{Component, Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

use fs2::FileExt;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

use crate::error::ProvisionError;
use crate::extract::{extract_archive, find_python_executable};
use crate::manifest::{
    detect_host_rid, find_entry, is_windows_rid, normalize_rid, resolve_distribution,
    resolve_version, ArchiveFormat,
};
use crate::pth;

/// Filename written inside each provisioned bundle directory for idempotency checks.
pub const STAMP_FILE: &str = ".vivarium-stamp.json";
/// Maximum archive download size permitted by the provisioner (512 MiB).
pub const MAX_DOWNLOAD_BYTES: u64 = 512 * 1024 * 1024;
/// Monotonic counter paired with PID to keep concurrent staging/backup/part names unique.
static PROVISION_SEQ: AtomicU64 = AtomicU64::new(0);

/// Generates a process- and invocation-unique suffix token for temporary paths.
fn next_unique_token() -> String {
    format!(
        "{}-{}",
        std::process::id(),
        PROVISION_SEQ.fetch_add(1, Ordering::Relaxed)
    )
}

/// Validates `output_subdir` as a non-empty relative path containing only normal segments.
fn validate_output_subdir(subdir: &str) -> Result<PathBuf, ProvisionError> {
    if subdir.trim().is_empty() || subdir.contains('\0') {
        return Err(ProvisionError::InvalidOption(
            "output_subdir must be a non-empty relative path without NUL bytes".to_string(),
        ));
    }
    if subdir.starts_with('/') || subdir.starts_with('\\') {
        return Err(ProvisionError::InvalidOption(format!(
            "output_subdir '{subdir}' must be relative"
        )));
    }
    let normalized = subdir.replace('\\', "/");
    let mut rel = PathBuf::new();
    for path_view in [Path::new(subdir), Path::new(&normalized)] {
        if path_view.is_absolute() {
            return Err(ProvisionError::InvalidOption(format!(
                "output_subdir '{subdir}' must be relative"
            )));
        }
        let mut built = PathBuf::new();
        for comp in path_view.components() {
            match comp {
                Component::Normal(seg) => {
                    let s = seg.to_string_lossy();
                    if s.is_empty() || s == "." || s == ".." {
                        return Err(ProvisionError::InvalidOption(format!(
                            "output_subdir '{subdir}' contains invalid segment"
                        )));
                    }
                    built.push(seg);
                }
                _ => {
                    return Err(ProvisionError::InvalidOption(format!(
                        "output_subdir '{subdir}' must contain only normal path segments"
                    )));
                }
            }
        }
        if built.as_os_str().is_empty() {
            return Err(ProvisionError::InvalidOption(format!(
                "output_subdir '{subdir}' must not be empty"
            )));
        }
        rel = built;
    }
    Ok(rel)
}

/// Validates a custom download URL (HTTPS only) and returns `(url_path, safe_cache_filename)`.
fn validate_and_name_custom_url(custom_url: &str) -> Result<(String, String), ProvisionError> {
    let trimmed = custom_url.trim();
    if trimmed.is_empty() || trimmed.chars().any(|c| c.is_control() || c.is_whitespace()) {
        return Err(ProvisionError::InvalidOption(
            "archive_url must not be empty or contain whitespace/control characters".to_string(),
        ));
    }
    if trimmed.len() <= 8 || !trimmed[..8].eq_ignore_ascii_case("https://") {
        return Err(ProvisionError::InvalidOption(
            "archive_url must use the https:// scheme".to_string(),
        ));
    }
    let after_scheme = &trimmed[8..];
    let host_end = after_scheme
        .find(['/', '?', '#'])
        .unwrap_or(after_scheme.len());
    if host_end == 0 {
        return Err(ProvisionError::InvalidOption(
            "archive_url must include a host name".to_string(),
        ));
    }
    let no_frag = trimmed.split('#').next().unwrap_or(trimmed);
    let url_path = no_frag.split('?').next().unwrap_or(no_frag);
    let raw_name = url_path
        .rsplit('/')
        .next()
        .filter(|s| !s.is_empty())
        .unwrap_or("python-archive");
    let decoded = raw_name.replace("%2B", "+").replace("%2b", "+");
    // Replace any unexpected byte (including `%`, `\`, `:`) so cache names cannot escape `cache_dir`.
    let sanitized: String = decoded
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '+' | '-') {
                c
            } else {
                '_'
            }
        })
        .collect();
    let trimmed_base = sanitized.trim_start_matches('.').replace("..", "_");
    let safe_base = if trimmed_base.is_empty() {
        "python-archive".to_string()
    } else if trimmed_base.len() > 96 {
        trimmed_base[trimmed_base.len() - 96..].to_string()
    } else {
        trimmed_base
    };
    let digest = Sha256::digest(trimmed.as_bytes());
    let mut prefix = String::with_capacity(16);
    for b in &digest[..8] {
        prefix.push_str(&format!("{b:02x}"));
    }
    Ok((url_path.to_string(), format!("{prefix}-{safe_base}")))
}

/// Opens a persistent lock file without truncating existing content.
fn open_lock_file(path: &Path) -> Result<File, ProvisionError> {
    Ok(OpenOptions::new()
        .create(true)
        .read(true)
        .write(true)
        .truncate(false)
        .open(path)?)
}

/// Options for provisioning a self-contained portable CPython runtime.
#[derive(Debug, Clone)]
pub struct BundleOptions {
    /// Destination directory containing the provisioned subdirectory.
    pub output_dir: PathBuf,
    /// Subdirectory name created under `output_dir` (defaults to `"python"`).
    pub output_subdir: String,
    /// Optional CPython version or short alias (`"3.14"`, `"3.15"`, or exact version).
    pub version: Option<String>,
    /// Optional distribution flavor (`"embed"` or `"standalone"`).
    pub distribution: Option<String>,
    /// Optional target runtime identifier (defaults to the current host RID).
    pub rid: Option<String>,
    /// Optional archive cache directory overriding the OS user cache directory.
    pub cache_dir: Option<PathBuf>,
    /// Optional local archive path used instead of downloading.
    pub archive_path: Option<PathBuf>,
    /// Optional download URL overriding the built-in manifest.
    pub archive_url: Option<String>,
    /// Optional expected SHA-256 hex digest for verifying the archive.
    pub archive_sha256: Option<String>,
    /// Additional pip requirement specs to install into the bundle.
    pub packages: Vec<String>,
    /// Optional path to a `requirements.txt` file installed into the bundle.
    pub requirements: Option<PathBuf>,
    /// Optional local wheelhouse directory passed to `pip --find-links`.
    pub wheelhouse: Option<PathBuf>,
    /// Disallow network access and require local/cached archives and wheels.
    pub offline: bool,
}

impl BundleOptions {
    /// Creates default provisioning options targeting `output_dir/python`.
    pub fn new(output_dir: impl Into<PathBuf>) -> Self {
        Self {
            output_dir: output_dir.into(),
            output_subdir: "python".to_string(),
            version: None,
            distribution: None,
            rid: None,
            cache_dir: None,
            archive_path: None,
            archive_url: None,
            archive_sha256: None,
            packages: Vec::new(),
            requirements: None,
            wheelhouse: None,
            offline: false,
        }
    }
}

/// Result returned after a bundle check or extraction completes.
#[derive(Debug, Clone)]
pub struct BundleResult {
    /// Root directory of the provisioned CPython runtime.
    pub python_dir: PathBuf,
    /// Full path to the resolved Python executable inside `python_dir`.
    pub executable_path: PathBuf,
    /// `true` if an existing stamped bundle matched and extraction was skipped.
    pub cache_hit: bool,
}

/// Metadata persisted in [`STAMP_FILE`] to detect when an existing bundle matches the request.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
struct BundleStamp {
    /// Resolved CPython version string recorded at extraction time.
    version: String,
    /// Distribution flavor name (`"embed"` or `"standalone"`).
    distribution: String,
    /// Normalized target runtime identifier (for example `"win-x64"`).
    rid: String,
    /// Lowercase hex SHA-256 digest of the source archive.
    archive_sha256: String,
    /// Requested pip requirement specs in caller order.
    packages: Vec<String>,
    /// Lowercase hex SHA-256 digest of the `requirements.txt` file, if provided.
    requirements_sha256: Option<String>,
}

/// Ensures a portable CPython runtime exists at `<output_dir>/<output_subdir>`.
///
/// Uses an OS file lock on the cache directory, verifies SHA-256 digests, extracts atomically
/// via a sibling staging directory, patches Windows embeddable `._pth` files with a `PYTHONPATH`
/// bridge, optionally runs `pip install`, and records `.vivarium-stamp.json` for idempotency.
///
/// # Errors
///
/// Returns [`ProvisionError`] if option validation, archive download, checksum verification,
/// extraction, `pip install`, or filesystem operations fail.
pub fn ensure_bundle(options: &BundleOptions) -> Result<BundleResult, ProvisionError> {
    let rel_subdir = validate_output_subdir(&options.output_subdir)?;
    let rid = normalize_rid(options.rid.as_deref())?;
    let is_win = is_windows_rid(&rid);
    let has_packages = !options.packages.is_empty() || options.requirements.is_some();
    let dist = resolve_distribution(options.distribution.as_deref(), &rid, has_packages)?;
    let version = resolve_version(options.version.as_deref());

    let final_dir = options.output_dir.join(&rel_subdir);
    let final_parent = final_dir.parent().unwrap_or(&options.output_dir);
    let leaf_name = final_dir
        .file_name()
        .ok_or_else(|| ProvisionError::InvalidOption("invalid output_subdir".to_string()))?
        .to_string_lossy()
        .into_owned();
    fs::create_dir_all(final_parent)?;

    // Hold the target lock across stamp check -> download -> extract -> swap (lock order:
    // target_lock -> cache_lock) so concurrent callers observe a completed stamped bundle.
    let target_lock =
        open_lock_file(&final_parent.join(format!(".{leaf_name}.vivarium-bundle.lock")))?;
    target_lock.lock_exclusive()?;

    // Hash the requirements file up front so any dependency edit invalidates the bundle stamp.
    let req_sha = match &options.requirements {
        Some(p) => Some(sha256_file(p)?),
        None => None,
    };

    let (archive_path, format, expected_sha) = resolve_archive(options, &version, dist, &rid)?;
    // Verify the archive digest even on cache hits or local archive paths when an expected hash
    // is known, preventing tampered or partially written files from being extracted.
    let actual_sha = sha256_file(&archive_path)?;
    if let Some(expected) = &expected_sha {
        if !actual_sha.eq_ignore_ascii_case(expected) {
            return Err(ProvisionError::ChecksumMismatch {
                path: archive_path.display().to_string(),
                expected: expected.to_ascii_lowercase(),
                actual: actual_sha,
            });
        }
    }

    let stamp = BundleStamp {
        version: version.clone(),
        distribution: dist.as_str().to_string(),
        rid: rid.clone(),
        archive_sha256: actual_sha.clone(),
        packages: options.packages.clone(),
        requirements_sha256: req_sha,
    };

    // Fast path: skip extraction and pip when the existing stamp matches verbatim and the
    // interpreter executable is still present on disk.
    let stamp_path = final_dir.join(STAMP_FILE);
    if final_dir.is_dir() && stamp_path.is_file() {
        if let Ok(text) = fs::read_to_string(&stamp_path) {
            if let Ok(existing) = serde_json::from_str::<BundleStamp>(&text) {
                if existing == stamp {
                    if let Some(exe) = find_python_executable(&final_dir, is_win) {
                        return Ok(BundleResult {
                            python_dir: final_dir,
                            executable_path: exe,
                            cache_hit: true,
                        });
                    }
                }
            }
        }
    }

    // Extract into a uniquely named sibling staging directory so concurrent runs never collide.
    let tok = next_unique_token();
    let staging = final_parent.join(format!(".{leaf_name}-staging-{tok}"));
    let backup = final_parent.join(format!(".{leaf_name}-backup-{tok}"));
    let _ = fs::remove_dir_all(&staging);

    let staged_res = (|| {
        let exe_in_staging = extract_archive(&archive_path, format, &staging, is_win)?;
        if is_win {
            let _ = pth::patch_directory(&staging)?;
        }
        if has_packages {
            install_packages(&exe_in_staging, &rid, options)?;
        }
        // Write the stamp only after extraction, patching, and pip install succeed so callers
        // never observe a valid stamp on an incomplete directory.
        let stamp_json = serde_json::to_string_pretty(&stamp)?;
        fs::write(staging.join(STAMP_FILE), stamp_json)?;
        Ok::<(), ProvisionError>(())
    })();
    if let Err(err) = staged_res {
        let _ = fs::remove_dir_all(&staging);
        return Err(err);
    }

    // Move any existing bundle aside before renaming `staging` into place, restoring the backup
    // if the final rename fails so a working installation is never lost.
    let had_existing = fs::symlink_metadata(&final_dir).is_ok();
    if had_existing {
        let _ = fs::remove_dir_all(&backup);
        if let Err(e) = fs::rename(&final_dir, &backup) {
            let _ = fs::remove_dir_all(&staging);
            return Err(ProvisionError::Io(e));
        }
    }
    if let Err(swap_err) = fs::rename(&staging, &final_dir) {
        let _ = fs::remove_dir_all(&staging);
        if had_existing {
            let _ = fs::rename(&backup, &final_dir);
        }
        return Err(ProvisionError::Io(swap_err));
    }
    if had_existing {
        let _ = fs::remove_dir_all(&backup);
    }

    let final_exe = find_python_executable(&final_dir, is_win).ok_or_else(|| {
        ProvisionError::Extract(format!(
            "missing Python executable after rename under '{}'",
            final_dir.display()
        ))
    })?;
    Ok(BundleResult {
        python_dir: final_dir,
        executable_path: final_exe,
        cache_hit: false,
    })
}

/// Resolves the archive file path, format, and optional expected SHA-256 digest.
///
/// Prefers `options.archive_path` when supplied; otherwise checks the locked cache directory
/// and downloads from `options.archive_url` or the built-in manifest when needed.
fn resolve_archive(
    options: &BundleOptions,
    version: &str,
    dist: crate::manifest::DistributionKind,
    rid: &str,
) -> Result<(PathBuf, ArchiveFormat, Option<String>), ProvisionError> {
    if let Some(local) = &options.archive_path {
        if !local.is_file() {
            return Err(ProvisionError::InvalidOption(format!(
                "archive_path '{}' does not exist",
                local.display()
            )));
        }
        let fmt = ArchiveFormat::infer_from_path(&local.to_string_lossy())?;
        return Ok((
            local.clone(),
            fmt,
            options.archive_sha256.clone().filter(|s| !s.is_empty()),
        ));
    }

    let (url, file_name, fmt, expected_sha) = if let Some(custom_url) = &options.archive_url {
        let (url_path, fname) = validate_and_name_custom_url(custom_url)?;
        let sha = options
            .archive_sha256
            .as_deref()
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .ok_or_else(|| {
                ProvisionError::InvalidOption(
                    "custom archive_url requires a 64-character hex archive_sha256".to_string(),
                )
            })?;
        if sha.len() != 64 || !sha.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Err(ProvisionError::InvalidOption(
                "archive_sha256 must be a 64-character hexadecimal SHA-256 digest".to_string(),
            ));
        }
        let fmt = ArchiveFormat::infer_from_path(&url_path)?;
        (
            custom_url.trim().to_string(),
            fname,
            fmt,
            Some(sha.to_string()),
        )
    } else {
        let entry = find_entry(version, dist, rid)?;
        (
            entry.url.to_string(),
            entry.file_name.to_string(),
            entry.format,
            Some(entry.sha256.to_string()),
        )
    };

    let cache_dir = options
        .cache_dir
        .clone()
        .or_else(|| std::env::var_os("VIVARIUM_PYTHON_CACHE_DIR").map(PathBuf::from))
        .unwrap_or_else(default_cache_dir);
    fs::create_dir_all(&cache_dir)?;

    // Serialize concurrent builds sharing the user cache so only one process downloads a given
    // archive and readers never observe a truncated cache file.
    let lock_file = open_lock_file(&cache_dir.join(".vivarium-cache.lock"))?;
    lock_file.lock_exclusive()?;

    let cached_path = cache_dir.join(&file_name);
    if cached_path.is_file() {
        if let Some(expected) = &expected_sha {
            if let Ok(actual) = sha256_file(&cached_path) {
                if actual.eq_ignore_ascii_case(expected) {
                    let _ = FileExt::unlock(&lock_file);
                    return Ok((cached_path, fmt, expected_sha));
                }
            }
            // Evict corrupted cache entries before attempting a fresh download.
            let _ = fs::remove_file(&cached_path);
        } else {
            let _ = FileExt::unlock(&lock_file);
            return Ok((cached_path, fmt, None));
        }
    }

    if options.offline {
        let _ = FileExt::unlock(&lock_file);
        return Err(ProvisionError::Download {
            url,
            message: format!(
                "offline mode enabled and archive '{}' is not cached",
                cached_path.display()
            ),
        });
    }

    // Download into a unique `.part-*` file and verify its digest before renaming into place.
    let tmp_path = cache_dir.join(format!("{file_name}.part-{}", next_unique_token()));
    let dl_res = download_to_file(&url, &tmp_path);
    if let Err(e) = dl_res {
        let _ = fs::remove_file(&tmp_path);
        let _ = FileExt::unlock(&lock_file);
        return Err(e);
    }

    if let Some(expected) = &expected_sha {
        let actual = sha256_file(&tmp_path)?;
        if !actual.eq_ignore_ascii_case(expected) {
            let _ = fs::remove_file(&tmp_path);
            let _ = FileExt::unlock(&lock_file);
            return Err(ProvisionError::ChecksumMismatch {
                path: url,
                expected: expected.to_ascii_lowercase(),
                actual,
            });
        }
    }

    fs::rename(&tmp_path, &cached_path)?;
    let _ = FileExt::unlock(&lock_file);
    Ok((cached_path, fmt, expected_sha))
}

/// Streams an HTTPS response body from `url` directly into `dest`, rejecting any redirect
/// that downgrades off `https://` and enforcing timeouts and size caps.
fn download_to_file(url: &str, dest: &Path) -> Result<(), ProvisionError> {
    /// Maximum HTTP redirect hops followed manually while enforcing HTTPS-only targets.
    const MAX_REDIRECTS: usize = 5;
    let agent = ureq::AgentBuilder::new()
        .redirects(0)
        .timeout_connect(Duration::from_secs(30))
        .timeout_read(Duration::from_secs(120))
        .build();
    let mut current = url::Url::parse(url).map_err(|e| ProvisionError::Download {
        url: url.to_string(),
        message: format!("invalid URL: {e}"),
    })?;
    let resp = {
        let mut hops = 0usize;
        loop {
            if current.scheme() != "https" {
                return Err(ProvisionError::Download {
                    url: current.to_string(),
                    message: "refusing non-HTTPS download or redirect target".to_string(),
                });
            }
            let r = agent
                .get(current.as_str())
                .call()
                .map_err(|e| ProvisionError::Download {
                    url: current.to_string(),
                    message: e.to_string(),
                })?;
            if matches!(r.status(), 301 | 302 | 303 | 307 | 308) {
                hops += 1;
                if hops > MAX_REDIRECTS {
                    return Err(ProvisionError::Download {
                        url: current.to_string(),
                        message: format!("exceeded maximum redirect limit ({MAX_REDIRECTS})"),
                    });
                }
                let loc = r
                    .header("location")
                    .ok_or_else(|| ProvisionError::Download {
                        url: current.to_string(),
                        message: "redirect response missing Location header".to_string(),
                    })?;
                current = current.join(loc).map_err(|e| ProvisionError::Download {
                    url: current.to_string(),
                    message: format!("invalid redirect Location '{loc}': {e}"),
                })?;
                continue;
            }
            break r;
        }
    };
    if let Some(len) = resp
        .header("content-length")
        .and_then(|s| s.trim().parse::<u64>().ok())
    {
        if len > MAX_DOWNLOAD_BYTES {
            return Err(ProvisionError::Download {
                url: url.to_string(),
                message: format!(
                    "content-length {len} bytes exceeds MAX_DOWNLOAD_BYTES ({MAX_DOWNLOAD_BYTES})"
                ),
            });
        }
    }
    let mut reader = resp.into_reader();
    let mut out = File::create(dest)?;
    let mut buf = [0u8; 65536];
    let mut written = 0u64;
    loop {
        let n = reader
            .read(&mut buf)
            .map_err(|e| ProvisionError::Download {
                url: url.to_string(),
                message: e.to_string(),
            })?;
        if n == 0 {
            break;
        }
        written = written.saturating_add(n as u64);
        if written > MAX_DOWNLOAD_BYTES {
            return Err(ProvisionError::Download {
                url: url.to_string(),
                message: format!(
                    "downloaded size exceeded MAX_DOWNLOAD_BYTES ({MAX_DOWNLOAD_BYTES})"
                ),
            });
        }
        out.write_all(&buf[..n])?;
    }
    out.flush()?;
    Ok(())
}

/// Installs requested packages and requirements files using the staged interpreter's `pip`.
///
/// Refuses cross-RID installation because native wheels and build hooks must execute on the
/// target host platform.
fn install_packages(
    python_exe: &Path,
    target_rid: &str,
    options: &BundleOptions,
) -> Result<(), ProvisionError> {
    let host_rid = detect_host_rid()?;
    if !host_rid.eq_ignore_ascii_case(target_rid) {
        return Err(ProvisionError::PipInstall(format!(
            "cannot install packages for target RID '{target_rid}' on build host '{host_rid}'"
        )));
    }

    let mut cmd = Command::new(python_exe);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        /// Win32 `CREATE_NO_WINDOW` flag preventing transient console windows when provisioning from a GUI host.
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        // Suppress `conhost.exe` window creation when `ensure_bundle` runs `python -m pip` inside a GUI app.
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    cmd.args(["-m", "pip", "install", "--no-warn-script-location"]);
    if options.offline {
        cmd.arg("--no-index");
    }
    if let Some(wh) = &options.wheelhouse {
        cmd.arg("--find-links").arg(wh);
    }
    if let Some(req) = &options.requirements {
        cmd.arg("-r").arg(req);
    }
    for pkg in &options.packages {
        cmd.arg(pkg);
    }
    // Isolate the staged interpreter from host PYTHONHOME and user site-packages so installed
    // dependencies stay self-contained inside the bundle.
    cmd.env_remove("PYTHONHOME")
        .env("PYTHONNOUSERSITE", "1")
        .env("PIP_DISABLE_PIP_VERSION_CHECK", "1")
        .env("PYTHONUTF8", "1");

    let output = cmd.output()?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        let stdout = String::from_utf8_lossy(&output.stdout);
        let detail = if stderr.trim().is_empty() {
            stdout.trim()
        } else {
            stderr.trim()
        };
        return Err(ProvisionError::PipInstall(format!(
            "pip install failed (exit {:?}): {detail}",
            output.status.code()
        )));
    }
    Ok(())
}

/// Computes the lowercase hexadecimal SHA-256 digest of a file on disk.
///
/// # Errors
///
/// Returns [`ProvisionError::Io`] if opening or reading `path` fails.
pub fn sha256_file(path: &Path) -> Result<String, ProvisionError> {
    let mut file = File::open(path)?;
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 65536];
    loop {
        let n = file.read(&mut buf)?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    let digest = hasher.finalize();
    /// Lowercase ASCII hex alphabet used to format the 32-byte SHA-256 digest without allocations.
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(64);
    for b in digest {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0x0f) as usize] as char);
    }
    Ok(out)
}

/// Returns the platform-standard per-user archive cache directory.
fn default_cache_dir() -> PathBuf {
    #[cfg(windows)]
    {
        std::env::var_os("LOCALAPPDATA")
            .map(PathBuf::from)
            .unwrap_or_else(std::env::temp_dir)
            .join("Vivarium")
            .join("python-cache")
    }
    #[cfg(target_os = "macos")]
    {
        std::env::var_os("HOME")
            .map(PathBuf::from)
            .unwrap_or_else(std::env::temp_dir)
            .join("Library")
            .join("Caches")
            .join("Vivarium")
            .join("python-cache")
    }
    #[cfg(all(unix, not(target_os = "macos")))]
    {
        std::env::var_os("XDG_CACHE_HOME")
            .filter(|v| !v.is_empty())
            .map(PathBuf::from)
            .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cache")))
            .unwrap_or_else(std::env::temp_dir)
            .join("vivarium")
            .join("python-cache")
    }
}
