//! Per-user host session discovery registry and stale-session garbage collection.
//!
//! Each live host atomically publishes a JSON descriptor containing its endpoint and auth
//! token inside an owner-only directory so external IDE or notebook clients can attach.

use std::fs;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

use crate::error::CoreError;
use crate::security;

/// Metadata written to disk so external IDE or Jupyter clients can discover a live host.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SessionInfo {
    /// Wire handshake version advertised by the host (matches [`crate::PROTOCOL_VERSION`]).
    pub protocol_version: String,
    /// Unique identifier for this host instance.
    pub instance_id: String,
    /// Schema package name (`snake_case`).
    pub package_name: String,
    /// Display title shown in external session pickers.
    pub window_title: String,
    /// OS process ID owning the IPC endpoint.
    pub pid: u32,
    /// Monotonic/OS process creation timestamp used to detect recycled PIDs.
    pub process_start_time: u64,
    /// Local Named Pipe or Unix Domain Socket path.
    pub endpoint: String,
    /// 256-bit authentication token required for `rpc.handshake`.
    pub auth_token: String,
}

/// Resolves the canonical per-user session discovery directory.
pub fn get_session_directory(
    app_folder: &str,
    override_base_dir: Option<&Path>,
    xdg_runtime_dir: Option<&str>,
) -> Result<PathBuf, CoreError> {
    if app_folder.trim().is_empty() {
        return Err(CoreError::InvalidArgument(
            "app_folder must not be empty".to_string(),
        ));
    }
    let safe_folder = security::sanitize_segment(app_folder);
    if let Some(base) = override_base_dir {
        return Ok(base.join("sessions").join(safe_folder));
    }
    #[cfg(windows)]
    {
        let _ = xdg_runtime_dir;
        // Prefer LOCALAPPDATA so session files stay scoped to the interactive user profile.
        let base = std::env::var_os("LOCALAPPDATA")
            .map(PathBuf::from)
            .unwrap_or_else(std::env::temp_dir);
        Ok(base.join("Vivarium").join("sessions").join(safe_folder))
    }
    #[cfg(unix)]
    {
        let base = crate::transport::resolve_unix_runtime_dir(xdg_runtime_dir)?;
        Ok(base.join("sessions").join(safe_folder))
    }
}

/// Atomically registers a session JSON file and purges stale entries from the directory.
pub fn register_session(
    app_folder: &str,
    info: &SessionInfo,
    override_base_dir: Option<&Path>,
    xdg_runtime_dir: Option<&str>,
) -> Result<PathBuf, CoreError> {
    let dir = get_session_directory(app_folder, override_base_dir, xdg_runtime_dir)?;
    security::ensure_private_directory(&dir)?;
    let _ = purge_stale_sessions(&dir);

    let file_name = format!(
        "session-{}-{}.json",
        info.pid,
        security::sanitize_segment(&info.instance_id)
    );
    let final_path = dir.join(file_name);
    // Write to a sibling temp file and rename atomically so readers never observe truncated JSON.
    let tmp_path = dir.join(format!(
        ".tmp-{}-{}.json",
        info.pid,
        security::generate_capability_id()?
    ));
    let json = serde_json::to_vec_pretty(info)?;
    #[cfg(unix)]
    {
        use std::io::Write;
        use std::os::unix::fs::OpenOptionsExt;
        // Create the temp file directly with `0o600` because it embeds the bearer `auth_token`.
        let mut file = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&tmp_path)?;
        file.write_all(&json)?;
        file.sync_all()?;
    }
    #[cfg(not(unix))]
    {
        fs::write(&tmp_path, &json)?;
    }
    fs::rename(&tmp_path, &final_path)?;
    Ok(final_path)
}

/// Removes a session JSON file if present.
pub fn unregister_session(path: &Path) {
    let _ = fs::remove_file(path);
}

/// Lists live Vivarium session descriptors under `dir`, optionally filtered by `package_name`.
///
/// Entries whose PID has exited or been recycled (via `process_start_time`) are excluded.
pub fn list_live_sessions(
    dir: &Path,
    package_filter: Option<&str>,
) -> Result<Vec<SessionInfo>, CoreError> {
    if !dir.exists() {
        return Ok(Vec::new());
    }
    let mut sessions = Vec::new();
    for entry in fs::read_dir(dir)? {
        let entry = entry?;
        let Ok(ft) = entry.file_type() else {
            continue;
        };
        if !ft.is_file() {
            continue;
        }
        let file_name = entry.file_name().to_string_lossy().into_owned();
        if !file_name.starts_with("session-") || !file_name.ends_with(".json") {
            continue;
        }
        let Some(info) = fs::read_to_string(entry.path())
            .ok()
            .and_then(|text| serde_json::from_str::<SessionInfo>(&text).ok())
        else {
            continue;
        };
        if info.instance_id.is_empty() || info.package_name.is_empty() {
            continue;
        }
        if let Some(pkg) = package_filter {
            if info.package_name != pkg {
                continue;
            }
        }
        if !is_process_alive(info.pid) {
            continue;
        }
        // Reject entries whose PID was recycled by comparing recorded start timestamps.
        if let (recorded, Some(actual)) = (info.process_start_time, process_start_time(info.pid)) {
            if recorded > 0 && recorded != actual {
                continue;
            }
        }
        sessions.push(info);
    }
    sessions.sort_by(|a, b| {
        (&a.package_name, a.pid, &a.instance_id).cmp(&(&b.package_name, b.pid, &b.instance_id))
    });
    Ok(sessions)
}

/// Purges stale Vivarium session JSON files belonging to dead processes.
pub fn purge_stale_sessions(dir: &Path) -> Result<usize, CoreError> {
    if !dir.exists() {
        return Ok(0);
    }
    let mut removed = 0usize;
    for entry in fs::read_dir(dir)? {
        let entry = entry?;
        let Ok(ft) = entry.file_type() else {
            continue;
        };
        if !ft.is_file() {
            continue;
        }
        let file_name = entry.file_name().to_string_lossy().into_owned();
        // Only inspect finalized `session-*.json` files so unrelated user JSON and in-flight
        // `.tmp-*` registration files are never deleted.
        if !file_name.starts_with("session-") || !file_name.ends_with(".json") {
            continue;
        }
        let path = entry.path();
        let stale = match fs::read_to_string(&path)
            .ok()
            .and_then(|text| serde_json::from_str::<SessionInfo>(&text).ok())
        {
            Some(info) => {
                if info.instance_id.is_empty() || info.package_name.is_empty() {
                    false
                } else if !is_process_alive(info.pid) {
                    true
                } else {
                    // Guard against OS PID reuse by comparing the recorded creation token.
                    match (info.process_start_time, process_start_time(info.pid)) {
                        (recorded, Some(actual)) if recorded > 0 => recorded != actual,
                        _ => false,
                    }
                }
            }
            None => false,
        };
        if stale && fs::remove_file(&path).is_ok() {
            removed += 1;
        }
    }
    Ok(removed)
}

/// Returns whether the OS process identified by `pid` is currently alive.
pub fn is_process_alive(pid: u32) -> bool {
    if pid == 0 {
        return false;
    }
    #[cfg(windows)]
    // SAFETY: `OpenProcess` returns either null or a valid handle closed unconditionally before
    // returning; `exit_code` is properly initialized and outlives `GetExitCodeProcess`.
    unsafe {
        use windows_sys::Win32::Foundation::{CloseHandle, STILL_ACTIVE};
        use windows_sys::Win32::System::Threading::{
            GetExitCodeProcess, OpenProcess, PROCESS_QUERY_LIMITED_INFORMATION,
        };
        let handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pid);
        if handle.is_null() {
            return false;
        }
        let mut exit_code = 0u32;
        let ok = GetExitCodeProcess(handle, &mut exit_code);
        let _ = CloseHandle(handle);
        // `STILL_ACTIVE` (259) distinguishes live processes from already-terminated handles.
        ok != 0 && exit_code == STILL_ACTIVE as u32
    }
    #[cfg(unix)]
    // SAFETY: Signal `0` performs only existence/permission checks without delivering a signal.
    unsafe {
        let rc = libc::kill(pid as libc::pid_t, 0);
        if rc == 0 {
            return true;
        }
        // `EPERM` means the process exists but is owned by another user.
        std::io::Error::last_os_error().raw_os_error() == Some(libc::EPERM)
    }
}

/// Returns a monotonic/OS process start timestamp token used to detect PID reuse.
pub fn process_start_time(pid: u32) -> Option<u64> {
    if pid == 0 {
        return None;
    }
    #[cfg(windows)]
    // SAFETY: `FILETIME` is a plain-old-data struct valid when zeroed; the opened process handle
    // is non-null when passed to `GetProcessTimes` and closed before returning.
    unsafe {
        use windows_sys::Win32::Foundation::{CloseHandle, FILETIME};
        use windows_sys::Win32::System::Threading::{
            GetProcessTimes, OpenProcess, PROCESS_QUERY_LIMITED_INFORMATION,
        };
        let handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pid);
        if handle.is_null() {
            return None;
        }
        let mut creation: FILETIME = std::mem::zeroed();
        let mut exit: FILETIME = std::mem::zeroed();
        let mut kernel: FILETIME = std::mem::zeroed();
        let mut user: FILETIME = std::mem::zeroed();
        let ok = GetProcessTimes(handle, &mut creation, &mut exit, &mut kernel, &mut user);
        let _ = CloseHandle(handle);
        if ok == 0 {
            return None;
        }
        Some((u64::from(creation.dwHighDateTime) << 32) | u64::from(creation.dwLowDateTime))
    }
    #[cfg(target_os = "linux")]
    {
        let stat = fs::read_to_string(format!("/proc/{pid}/stat")).ok()?;
        // Search from the right because `comm` inside parentheses may contain spaces or ')'.
        let rparen = stat.rfind(')')?;
        let rest = stat.get(rparen + 2..)?;
        let fields: Vec<&str> = rest.split_whitespace().collect();
        // Field 22 (index 19 after comm + space) is starttime in clock ticks.
        fields.get(19)?.parse::<u64>().ok()
    }
    #[cfg(target_os = "macos")]
    {
        let pid_i32 = i32::try_from(pid).ok()?;
        let size = libc::c_int::try_from(std::mem::size_of::<libc::proc_bsdinfo>()).ok()?;
        // SAFETY: `proc_bsdinfo` is a C POD struct valid when zeroed and `size` matches its byte length.
        unsafe {
            let mut info: libc::proc_bsdinfo = std::mem::zeroed();
            let ret = libc::proc_pidinfo(
                pid_i32,
                libc::PROC_PIDTBSDINFO,
                0,
                (&mut info as *mut libc::proc_bsdinfo).cast(),
                size,
            );
            if ret < size {
                return None;
            }
            let ticks = info
                .pbi_start_tvsec
                .saturating_mul(1_000_000)
                .saturating_add(info.pbi_start_tvusec);
            (ticks > 0).then_some(ticks)
        }
    }
    #[cfg(all(unix, not(any(target_os = "linux", target_os = "macos"))))]
    {
        let _ = pid;
        None
    }
}
