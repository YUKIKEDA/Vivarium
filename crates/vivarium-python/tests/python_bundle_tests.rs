//! Integration tests for `vivarium-python` manifest lookup, `.pth` patching, stamping, and safe
//! archive extraction.

use std::fs::{self, File};
use std::io::Write;
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, Ordering};

use flate2::write::GzEncoder;
use flate2::Compression;
use vivarium_python::manifest::{
    find_entry, normalize_rid, resolve_distribution, resolve_version, DistributionKind, ALL_ENTRIES,
};
use vivarium_python::pth::{
    patch_directory, patch_pth_content, SITECUSTOMIZE_FILE, SITECUSTOMIZE_MARKER,
};
use vivarium_python::{ensure_bundle, sha256_file, BundleOptions, ProvisionError, STAMP_FILE};

/// Creates a clean per-test temporary directory scoped by PID and a monotonic counter.
fn temp_dir(name: &str) -> PathBuf {
    /// Monotonic suffix preventing collisions between tests executing in the same process.
    static COUNTER: AtomicU64 = AtomicU64::new(0);
    let dir = std::env::temp_dir().join(format!(
        "vivarium_py_test_{name}_{}_{}",
        std::process::id(),
        COUNTER.fetch_add(1, Ordering::Relaxed)
    ));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    dir
}

/// Verifies the built-in manifest covers all 16 entries and enforces distribution rules.
#[test]
fn manifest_contains_all_16_entries_and_resolves_defaults() {
    assert_eq!(ALL_ENTRIES.len(), 16);
    assert_eq!(resolve_version(None), "3.14.11");
    assert_eq!(resolve_version(Some("3.15")), "3.15.3");
    assert_eq!(normalize_rid(Some("win10-x64")).unwrap(), "win-x64");
    assert_eq!(
        resolve_distribution(None, "win-x64", false).unwrap(),
        DistributionKind::Embed
    );
    assert_eq!(
        resolve_distribution(None, "win-x64", true).unwrap(),
        DistributionKind::Standalone
    );
    assert!(resolve_distribution(Some("embed"), "linux-x64", false).is_err());
    assert!(find_entry("3.14.11", DistributionKind::Standalone, "linux-x64").is_ok());
}

/// Verifies `python*._pth` files are uncommented with CRLF preserved and `sitecustomize.py` is
/// installed with the Vivarium marker.
#[test]
fn patches_pth_and_writes_sitecustomize_bridge() {
    let dir = temp_dir("pth");
    let pth_path = dir.join("python314._pth");
    fs::write(&pth_path, "python314.zip\r\n.\r\n#import site\r\n").unwrap();

    assert_eq!(patch_directory(&dir).unwrap(), 1);
    let patched = fs::read_to_string(&pth_path).unwrap();
    assert!(patched.contains("\r\nimport site\r\n"));
    let sc = fs::read_to_string(dir.join(SITECUSTOMIZE_FILE)).unwrap();
    assert!(sc.contains(SITECUSTOMIZE_MARKER));
    assert_eq!(patch_pth_content(".\n"), ".\nimport site\n");
    let _ = fs::remove_dir_all(&dir);
}

/// Verifies SHA-256 rejection, extraction, Windows `.pth` patching, and stamp-based cache hits
/// for a synthetic local ZIP archive.
#[test]
fn ensures_local_zip_bundle_with_idempotent_stamp_and_checksum() {
    let dir = temp_dir("zip_bundle");
    let archive_path = dir.join("mock-python.zip");
    {
        // Build a minimal archive matching the host platform's expected interpreter path.
        let file = File::create(&archive_path).unwrap();
        let mut zip = zip::ZipWriter::new(file);
        let opts = zip::write::SimpleFileOptions::default();
        let exe_name = if cfg!(windows) {
            "python.exe"
        } else {
            "bin/python3"
        };
        zip.start_file(exe_name, opts).unwrap();
        zip.write_all(b"fake-python").unwrap();
        zip.start_file("LICENSE.txt", opts).unwrap();
        zip.write_all(b"PSF").unwrap();
        if cfg!(windows) {
            zip.start_file("python314._pth", opts).unwrap();
            zip.write_all(b".\n#import site\n").unwrap();
        }
        zip.finish().unwrap();
    }
    let digest = sha256_file(&archive_path).unwrap();
    let out_root = dir.join("out");

    // Wrong checksum must fail.
    let mut bad = BundleOptions::new(&out_root);
    bad.archive_path = Some(archive_path.clone());
    bad.archive_sha256 = Some("0".repeat(64));
    assert!(matches!(
        ensure_bundle(&bad),
        Err(ProvisionError::ChecksumMismatch { .. })
    ));

    // Correct checksum extracts and writes stamp.
    let mut good = BundleOptions::new(&out_root);
    good.archive_path = Some(archive_path);
    good.archive_sha256 = Some(digest);
    let res1 = ensure_bundle(&good).unwrap();
    assert!(!res1.cache_hit);
    assert!(res1.executable_path.is_file());
    assert!(res1.python_dir.join(STAMP_FILE).is_file());
    if cfg!(windows) {
        assert!(res1.python_dir.join(SITECUSTOMIZE_FILE).is_file());
    }

    // Second run hits stamp idempotently.
    let res2 = ensure_bundle(&good).unwrap();
    assert!(res2.cache_hit);
    let _ = fs::remove_dir_all(&dir);
}

/// Verifies `python/` prefix stripping for `.tar.gz` archives and rejects `../` traversal in
/// ZIP entries.
#[test]
fn strips_top_python_prefix_and_rejects_tar_traversal() {
    let dir = temp_dir("tar_bundle");
    let ok_tar = dir.join("ok.tar.gz");
    {
        // Mirror `python-build-standalone`'s top-level `python/` layout with a root LICENSE file.
        let file = File::create(&ok_tar).unwrap();
        let gz = GzEncoder::new(file, Compression::default());
        let mut tar = tar::Builder::new(gz);

        let exe_entry = if cfg!(windows) {
            "python/python.exe"
        } else {
            "python/bin/python3"
        };
        let mut h = tar::Header::new_gnu();
        h.set_size(4);
        h.set_mode(0o755);
        h.set_cksum();
        tar.append_data(&mut h, exe_entry, &b"exec"[..]).unwrap();

        let mut h2 = tar::Header::new_gnu();
        h2.set_size(3);
        h2.set_mode(0o644);
        h2.set_cksum();
        tar.append_data(&mut h2, "python/LICENSE", &b"PSF"[..])
            .unwrap();
        tar.into_inner().unwrap().finish().unwrap();
    }

    let mut opts = BundleOptions::new(dir.join("out"));
    opts.archive_path = Some(ok_tar);
    let res = ensure_bundle(&opts).unwrap();
    assert!(res.executable_path.is_file());

    // Zip-slip rejection.
    let bad_zip = dir.join("evil.zip");
    {
        let file = File::create(&bad_zip).unwrap();
        let mut zip = zip::ZipWriter::new(file);
        zip.start_file("../escape.txt", zip::write::SimpleFileOptions::default())
            .unwrap();
        zip.write_all(b"boom").unwrap();
        zip.finish().unwrap();
    }
    let mut bad_opts = BundleOptions::new(dir.join("out2"));
    bad_opts.archive_path = Some(bad_zip);
    assert!(matches!(
        ensure_bundle(&bad_opts),
        Err(ProvisionError::Extract(_))
    ));
    let _ = fs::remove_dir_all(&dir);
}

/// Ensures `output_subdir` rejects traversal/absolute paths, custom `archive_url` requires
/// HTTPS, and archive entries containing NUL bytes are rejected instead of truncated.
#[test]
fn rejects_traversal_subdir_non_https_url_and_nul_entry() {
    let dir = std::env::temp_dir().join(format!("vivarium_py_sec_{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();

    for bad_sub in ["", "../escape", "/abs", "a/../b", "a\\..\\b"] {
        let mut opts = BundleOptions::new(dir.join("out"));
        opts.output_subdir = bad_sub.to_string();
        assert!(
            matches!(ensure_bundle(&opts), Err(ProvisionError::InvalidOption(_))),
            "expected InvalidOption for subdir '{bad_sub}'"
        );
    }

    let mut http_opts = BundleOptions::new(dir.join("out_http"));
    http_opts.archive_url = Some("http://example.com/python.zip".to_string());
    assert!(matches!(
        ensure_bundle(&http_opts),
        Err(ProvisionError::InvalidOption(_))
    ));

    let nul_zip = dir.join("nul.zip");
    {
        let file = File::create(&nul_zip).unwrap();
        let mut zip = zip::ZipWriter::new(file);
        zip.start_file("ok.txt\0../evil", zip::write::SimpleFileOptions::default())
            .unwrap();
        zip.write_all(b"boom").unwrap();
        zip.finish().unwrap();
    }
    let mut nul_opts = BundleOptions::new(dir.join("out_nul"));
    nul_opts.archive_path = Some(nul_zip);
    assert!(matches!(
        ensure_bundle(&nul_opts),
        Err(ProvisionError::Extract(_))
    ));

    let _ = fs::remove_dir_all(&dir);
}

/// Rejects custom `archive_url` without a 64-hex SHA-256 and blocks chained tar symlink escapes
/// as well as regular file extraction through symlinked directories.
#[test]
fn rejects_chained_symlink_tar_and_missing_custom_url_sha() {
    let dir = temp_dir("symlink_sec");

    // Custom HTTPS URL without `archive_sha256` must fail with InvalidOption.
    let mut missing_sha = BundleOptions::new(dir.join("out_nosha"));
    missing_sha.archive_url = Some("https://example.com/python.tar.gz".to_string());
    assert!(matches!(
        ensure_bundle(&missing_sha),
        Err(ProvisionError::InvalidOption(_))
    ));

    // Chained symlink tar: `a/b -> ../c` followed by `a/b/escape -> ../../outside`.
    let chain_tar = dir.join("chain.tar.gz");
    {
        let file = File::create(&chain_tar).unwrap();
        let gz = GzEncoder::new(file, Compression::default());
        let mut tar = tar::Builder::new(gz);

        let mut h1 = tar::Header::new_gnu();
        h1.set_entry_type(tar::EntryType::Symlink);
        h1.set_size(0);
        h1.set_mode(0o777);
        h1.set_cksum();
        tar.append_link(&mut h1, "python/a/b", "../c").unwrap();

        let mut h2 = tar::Header::new_gnu();
        h2.set_entry_type(tar::EntryType::Symlink);
        h2.set_size(0);
        h2.set_mode(0o777);
        h2.set_cksum();
        tar.append_link(&mut h2, "python/a/b/escape", "../../outside")
            .unwrap();
        tar.into_inner().unwrap().finish().unwrap();
    }
    let mut chain_opts = BundleOptions::new(dir.join("out_chain"));
    chain_opts.archive_path = Some(chain_tar);
    assert!(matches!(
        ensure_bundle(&chain_opts),
        Err(ProvisionError::Extract(_))
    ));

    // File write through symlink dir: `a/dir_link -> ..` followed by `a/dir_link/pwn.txt`.
    let dir_link_tar = dir.join("dir_link.tar.gz");
    {
        let file = File::create(&dir_link_tar).unwrap();
        let gz = GzEncoder::new(file, Compression::default());
        let mut tar = tar::Builder::new(gz);

        let mut h1 = tar::Header::new_gnu();
        h1.set_entry_type(tar::EntryType::Symlink);
        h1.set_size(0);
        h1.set_mode(0o777);
        h1.set_cksum();
        tar.append_link(&mut h1, "python/a/dir_link", "..").unwrap();

        let mut h2 = tar::Header::new_gnu();
        h2.set_size(4);
        h2.set_mode(0o644);
        h2.set_cksum();
        tar.append_data(&mut h2, "python/a/dir_link/pwn.txt", &b"evil"[..])
            .unwrap();
        tar.into_inner().unwrap().finish().unwrap();
    }
    let mut dir_opts = BundleOptions::new(dir.join("out_dir_link"));
    dir_opts.archive_path = Some(dir_link_tar);
    assert!(matches!(
        ensure_bundle(&dir_opts),
        Err(ProvisionError::Extract(_))
    ));

    let _ = fs::remove_dir_all(&dir);
}
