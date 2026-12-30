//! CPython interpreter discovery and asynchronous supervised script process management.
//!
//! Launches guest scripts inside isolated OS process groups (Unix) or kill-on-close Job Objects
//! (Windows) so timeouts, cancellations, and host shutdown terminate the entire child tree.

use std::collections::HashMap;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use crate::error::CoreError;
use crate::event::HostEvent;

/// Origin of a resolved CPython interpreter.
#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PythonSource {
    /// Caller-supplied explicit executable path.
    Explicit = 0,
    /// Portable `python/` runtime colocated beside the host binary.
    Bundled = 1,
    /// Active `VIRTUAL_ENV` virtual environment interpreter.
    Venv = 2,
    /// Interpreter located on `PATH` (skipping Windows Store aliases).
    Path = 3,
}

/// Resolves a usable CPython interpreter with deterministic priority.
///
/// Priority: explicit path -> bundled runtime -> `VIRTUAL_ENV` -> `PATH` (skipping Windows Store stubs).
pub fn resolve_python(
    preferred_path: Option<&Path>,
    app_base_dir: Option<&Path>,
    virtual_env_override: Option<&str>,
    path_override: Option<&str>,
) -> Result<(PathBuf, PythonSource), CoreError> {
    let mut searched = Vec::new();

    if let Some(p) = preferred_path.filter(|p| !p.as_os_str().is_empty()) {
        searched.push(p.display().to_string());
        if is_usable_executable(p) {
            return Ok((p.to_path_buf(), PythonSource::Explicit));
        }
        return Err(CoreError::PythonNotFound(searched));
    }

    let base_dir = app_base_dir.map(Path::to_path_buf).or_else(|| {
        std::env::current_exe()
            .ok()
            .and_then(|p| p.parent().map(Path::to_path_buf))
    });
    if let Some(base) = base_dir {
        for cand in bundled_candidates(&base) {
            searched.push(cand.display().to_string());
            if is_usable_executable(&cand) {
                return Ok((cand, PythonSource::Bundled));
            }
        }
    }

    let venv = virtual_env_override
        .map(str::to_string)
        .or_else(|| std::env::var("VIRTUAL_ENV").ok());
    if let Some(v) = venv.filter(|s| !s.is_empty()) {
        let v_path = PathBuf::from(v);
        for cand in venv_candidates(&v_path) {
            searched.push(cand.display().to_string());
            if is_usable_executable(&cand) {
                return Ok((cand, PythonSource::Venv));
            }
        }
    }

    let path_var = path_override
        .map(std::ffi::OsString::from)
        .or_else(|| std::env::var_os("PATH"));
    if let Some(pv) = path_var {
        for dir in std::env::split_paths(&pv) {
            for name in path_exe_names() {
                let cand = dir.join(name);
                if is_windows_store_alias(&cand) {
                    continue;
                }
                searched.push(cand.display().to_string());
                if is_usable_executable(&cand) {
                    return Ok((cand, PythonSource::Path));
                }
            }
        }
    }

    Err(CoreError::PythonNotFound(searched))
}

/// Returns candidate interpreter paths for a portable runtime colocated beside the host binary.
fn bundled_candidates(base: &Path) -> Vec<PathBuf> {
    #[cfg(windows)]
    {
        vec![base.join("python").join("python.exe")]
    }
    #[cfg(unix)]
    {
        vec![
            base.join("python").join("bin").join("python3"),
            base.join("python").join("bin").join("python"),
        ]
    }
}

/// Returns candidate interpreter paths inside a `VIRTUAL_ENV` directory.
fn venv_candidates(venv: &Path) -> Vec<PathBuf> {
    #[cfg(windows)]
    {
        vec![venv.join("Scripts").join("python.exe")]
    }
    #[cfg(unix)]
    {
        vec![
            venv.join("bin").join("python3"),
            venv.join("bin").join("python"),
        ]
    }
}

/// Returns OS-conventional CPython executable filenames checked on `PATH`.
fn path_exe_names() -> &'static [&'static str] {
    #[cfg(windows)]
    {
        &["python.exe", "python3.exe"]
    }
    #[cfg(unix)]
    {
        &["python3", "python"]
    }
}

/// Detects Microsoft Store app-execution aliases on Windows, which open the Store instead of Python.
fn is_windows_store_alias(path: &Path) -> bool {
    #[cfg(windows)]
    {
        let s = path.to_string_lossy().to_ascii_lowercase();
        s.contains(r"\microsoft\windowsapps\")
    }
    #[cfg(not(windows))]
    {
        let _ = path;
        false
    }
}

/// Returns `true` if `path` exists as a non-empty regular file and is not a Windows Store stub.
fn is_usable_executable(path: &Path) -> bool {
    if is_windows_store_alias(path) {
        return false;
    }
    // Check `len() > 0` because Windows Store reparse-point aliases can report zero bytes.
    match std::fs::metadata(path) {
        Ok(meta) => {
            if !meta.is_file() || meta.len() == 0 {
                return false;
            }
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                if (meta.permissions().mode() & 0o111) == 0 {
                    return false;
                }
            }
            true
        }
        Err(_) => false,
    }
}

/// Launch configuration for an asynchronous supervised Python script.
#[derive(Debug, Clone)]
pub struct ScriptOptions {
    /// Path to the Python entry script to execute.
    pub script_path: PathBuf,
    /// Optional explicit interpreter path overriding automatic resolution.
    pub python_executable: Option<PathBuf>,
    /// Optional host base directory checked for a bundled `python/` runtime.
    pub app_base_directory: Option<PathBuf>,
    /// Optional generated Python SDK directory prepended to `PYTHONPATH`.
    pub sdk_directory: Option<PathBuf>,
    /// Command-line arguments forwarded to the script.
    pub args: Vec<String>,
    /// Extra environment variable overrides (`None` removes a variable).
    pub env_overrides: Vec<(String, Option<String>)>,
    /// Optional wall-clock execution timeout in milliseconds (`0` disables).
    pub timeout_ms: i64,
    /// Maximum stdout/stderr bytes captured per stream (`0` disables truncation).
    pub max_captured_output_bytes: usize,
}

impl ScriptOptions {
    /// Creates launch options for `script_path` with a 1 MiB output capture cap.
    pub fn new(script_path: impl Into<PathBuf>) -> Self {
        Self {
            script_path: script_path.into(),
            python_executable: None,
            app_base_directory: None,
            sdk_directory: None,
            args: Vec::new(),
            env_overrides: Vec::new(),
            timeout_ms: 0,
            max_captured_output_bytes: 1_048_576,
        }
    }
}

/// Control handle for an active supervised script process tree.
struct RunningScript {
    /// Set to `true` when [`ScriptSupervisor::kill`] or `kill_all` requests termination.
    cancelled: Arc<AtomicBool>,
    /// Serializes `kill_tree` against `waitpid` reaping so Unix never signals a reused PID.
    reap_guard: Mutex<bool>,
    /// Unix PID matching its dedicated process group ID (`process_group(0)`).
    #[cfg(unix)]
    child_pid: u32,
    /// Owned Win32 Job Object `HANDLE` stored as `usize` for `Send + Sync`; `0` if attachment failed.
    #[cfg(windows)]
    job_handle: usize,
}

impl RunningScript {
    /// Signals the script process tree while holding `reap_guard` to prevent PID-reuse races.
    fn kill_tree_unlocked(&self) {
        #[cfg(windows)]
        // SAFETY: Non-zero `job_handle` is a valid Job Object owned by `self` until `Drop`.
        unsafe {
            use windows_sys::Win32::Foundation::HANDLE;
            use windows_sys::Win32::System::JobObjects::TerminateJobObject;
            if self.job_handle != 0 {
                let _ = TerminateJobObject(self.job_handle as HANDLE, 1);
            }
        }
        #[cfg(unix)]
        // SAFETY: Caller holds `reap_guard` with `*reap_guard == false`, so `waitpid` has not
        // yet reaped the child and its PID/PGID cannot have been recycled.
        unsafe {
            let _ = libc::kill(-(self.child_pid as libc::pid_t), libc::SIGKILL);
            let _ = libc::kill(self.child_pid as libc::pid_t, libc::SIGKILL);
        }
    }

    /// Forcibly terminates the script process and any descendant processes it spawned.
    fn kill_tree(&self) {
        let reaped = self.reap_guard.lock().unwrap();
        if *reaped {
            return;
        }
        self.kill_tree_unlocked();
    }
}

#[cfg(windows)]
impl Drop for RunningScript {
    fn drop(&mut self) {
        if self.job_handle != 0 {
            // SAFETY: `self` exclusively owns the Job Object handle and is being dropped.
            unsafe {
                let _ = windows_sys::Win32::Foundation::CloseHandle(
                    self.job_handle as windows_sys::Win32::Foundation::HANDLE,
                );
            }
        }
    }
}

/// Manages active supervised Python scripts and routes output/exit through a callback sink.
pub struct ScriptSupervisor {
    /// Monotonically increasing identifier source starting at `1` (reserving `0` as invalid).
    next_id: AtomicU64,
    /// Active scripts keyed by `proc_id`; locked only briefly for insert, lookup, and removal.
    running: Arc<Mutex<HashMap<u64, Arc<RunningScript>>>>,
}

impl ScriptSupervisor {
    /// Creates an empty supervisor tracking no running scripts.
    pub fn new() -> Self {
        Self {
            next_id: AtomicU64::new(1),
            running: Arc::new(Mutex::new(HashMap::new())),
        }
    }

    /// Spawns a Python script in its own process group / Job Object and streams events via `emit`.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::PythonNotFound`] if no interpreter resolves, or [`CoreError::Io`] on
    /// spawn failure.
    pub fn spawn<F>(
        &self,
        options: &ScriptOptions,
        env_prefix: &str,
        endpoint: &str,
        auth_token: &str,
        emit: F,
    ) -> Result<u64, CoreError>
    where
        F: Fn(HostEvent) + Send + Sync + 'static,
    {
        let (py_exe, _source) = resolve_python(
            options.python_executable.as_deref(),
            options.app_base_directory.as_deref(),
            None,
            None,
        )?;

        // Run unbuffered (`-u`) so stdout/stderr lines stream promptly into `ScriptOutput` events.
        let mut cmd = Command::new(&py_exe);
        cmd.arg("-u")
            .arg(&options.script_path)
            .args(&options.args)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());

        #[cfg(unix)]
        {
            use std::os::unix::process::CommandExt;
            // Place the child in its own process group so `kill_tree` can signal descendants.
            cmd.process_group(0);
        }

        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            use windows_sys::Win32::System::Threading::CREATE_NO_WINDOW;
            // Suppress transient `conhost.exe` / Windows Terminal window creation when a
            // GUI-subsystem host (WPF, WinUI, Electron, Win32) spawns console `python.exe`.
            cmd.creation_flags(CREATE_NO_WINDOW);
        }

        // Apply caller overrides before mandatory Vivarium isolation and auth vars so callers
        // cannot accidentally override the endpoint, token, or user-site isolation.
        let mut pythonpath_override: Option<Option<std::ffi::OsString>> = None;
        for (k, v) in &options.env_overrides {
            let is_pythonpath = if cfg!(windows) {
                k.eq_ignore_ascii_case("PYTHONPATH")
            } else {
                k == "PYTHONPATH"
            };
            if is_pythonpath {
                pythonpath_override = Some(v.as_ref().map(std::ffi::OsString::from));
            }
            match v {
                Some(val) => {
                    cmd.env(k, val);
                }
                None => {
                    cmd.env_remove(k);
                }
            }
        }

        cmd.env_remove("PYTHONHOME");
        cmd.env("PYTHONNOUSERSITE", "1");
        cmd.env("PYTHONUTF8", "1");
        cmd.env(format!("{env_prefix}_PIPE"), endpoint);
        cmd.env(format!("{env_prefix}_TOKEN"), auth_token);

        if let Some(sdk_dir) = &options.sdk_directory {
            let mut paths = vec![sdk_dir.clone()];
            let base_pythonpath = match pythonpath_override {
                Some(explicit) => explicit,
                None => std::env::var_os("PYTHONPATH"),
            };
            if let Some(existing) = base_pythonpath {
                paths
                    .extend(std::env::split_paths(&existing).filter(|p| !p.as_os_str().is_empty()));
            }
            if let Ok(joined) = std::env::join_paths(paths) {
                cmd.env("PYTHONPATH", joined);
            }
        }

        let mut child = cmd.spawn()?;
        #[cfg(unix)]
        let child_pid = child.id();
        #[cfg(windows)]
        let job_handle = attach_windows_kill_on_close_job(&child);

        let proc_id = self.next_id.fetch_add(1, Ordering::Relaxed);
        let cancelled = Arc::new(AtomicBool::new(false));
        let entry = Arc::new(RunningScript {
            cancelled: Arc::clone(&cancelled),
            reap_guard: Mutex::new(false),
            #[cfg(unix)]
            child_pid,
            #[cfg(windows)]
            job_handle,
        });
        self.running
            .lock()
            .unwrap()
            .insert(proc_id, Arc::clone(&entry));

        let emit = Arc::new(emit);
        let stdout = child.stdout.take();
        let stderr = child.stderr.take();
        // `0` disables total stream truncation, matching `ScriptOptions::max_captured_output_bytes`.
        let max_bytes = options.max_captured_output_bytes;

        let out_thread =
            stdout.map(|s| spawn_pipe_reader(s, proc_id, false, max_bytes, Arc::clone(&emit)));
        let err_thread =
            stderr.map(|s| spawn_pipe_reader(s, proc_id, true, max_bytes, Arc::clone(&emit)));

        let running_map = Arc::clone(&self.running);
        let timeout_ms = options.timeout_ms;
        thread::spawn(move || {
            let exit = wait_child(&mut child, &entry, timeout_ms);
            // Join both pipe readers before emitting `ScriptExit` so callers observe all output
            // lines strictly prior to the termination event.
            if let Some(t) = out_thread {
                let _ = t.join();
            }
            if let Some(t) = err_thread {
                let _ = t.join();
            }
            running_map.lock().unwrap().remove(&proc_id);
            emit(HostEvent::ScriptExit {
                proc_id,
                exit_code: exit.0,
                timed_out: exit.1,
                cancelled: exit.2,
            });
        });

        Ok(proc_id)
    }

    /// Terminates the process tree for `proc_id`; returns `false` if no longer running.
    pub fn kill(&self, proc_id: u64) -> bool {
        let entry = self.running.lock().unwrap().get(&proc_id).cloned();
        if let Some(e) = entry {
            e.cancelled.store(true, Ordering::SeqCst);
            e.kill_tree();
            true
        } else {
            false
        }
    }

    /// Terminates every currently running supervised script process tree.
    pub fn kill_all(&self) {
        let entries: Vec<Arc<RunningScript>> =
            self.running.lock().unwrap().values().cloned().collect();
        for e in entries {
            e.cancelled.store(true, Ordering::SeqCst);
            e.kill_tree();
        }
    }
}

impl Default for ScriptSupervisor {
    fn default() -> Self {
        Self::new()
    }
}

/// Maximum bytes buffered for a single line chunk before flushing to `ScriptOutput`.
const MAX_LINE_CHUNK_BYTES: usize = 64 * 1024;

/// Finds the largest byte length `<= buf.len()` that ends on a complete UTF-8 character boundary.
fn utf8_emit_boundary(buf: &[u8]) -> usize {
    match std::str::from_utf8(buf) {
        Ok(_) => buf.len(),
        Err(e) if e.error_len().is_none() => e.valid_up_to(),
        Err(_) => buf.len(),
    }
}

/// Spawns a background thread forwarding lines from stdout/stderr until EOF, enforcing `max_bytes`.
///
/// Uses bounded `fill_buf()`/`consume()` chunking so a single line without `\n` cannot trigger
/// unbounded heap growth before `max_bytes` is checked. `max_bytes == 0` disables total truncation.
fn spawn_pipe_reader<R, F>(
    stream: R,
    proc_id: u64,
    is_stderr: bool,
    max_bytes: usize,
    emit: Arc<F>,
) -> thread::JoinHandle<()>
where
    R: std::io::Read + Send + 'static,
    F: Fn(HostEvent) + Send + Sync + 'static,
{
    thread::spawn(move || {
        let mut reader = BufReader::new(stream);
        let mut total = 0usize;
        let mut line_buf = Vec::new();
        loop {
            let available = match reader.fill_buf() {
                Ok([]) | Err(_) => break,
                Ok(chunk) => chunk,
            };
            // Continue draining the pipe after hitting `max_bytes` without copying so the child
            // never deadlocks on a full OS pipe buffer or dies from SIGPIPE.
            if max_bytes > 0 && total >= max_bytes {
                let n = available.len();
                reader.consume(n);
                continue;
            }
            let stream_rem = if max_bytes == 0 {
                usize::MAX
            } else {
                max_bytes
                    .saturating_sub(total)
                    .saturating_sub(line_buf.len())
            };
            let line_rem = MAX_LINE_CHUNK_BYTES.saturating_sub(line_buf.len());
            let allow = stream_rem.min(line_rem);

            if let Some(nl_idx) = available.iter().position(|&b| b == b'\n') {
                let copy_len = nl_idx.min(allow);
                line_buf.extend_from_slice(&available[..copy_len]);
                reader.consume(nl_idx + 1);
                if line_buf.last() == Some(&b'\r') {
                    line_buf.pop();
                }
                total = total.saturating_add(line_buf.len());
                let text = String::from_utf8_lossy(&line_buf).into_owned();
                line_buf.clear();
                emit(HostEvent::ScriptOutput {
                    proc_id,
                    is_stderr,
                    text,
                });
                continue;
            }

            let avail_len = available.len();
            let take = avail_len.min(allow);
            line_buf.extend_from_slice(&available[..take]);
            reader.consume(take);
            if take < avail_len || line_buf.len() >= MAX_LINE_CHUNK_BYTES {
                let stream_limit_hit =
                    max_bytes > 0 && total.saturating_add(line_buf.len()) >= max_bytes;
                let emit_len = if stream_limit_hit {
                    line_buf.len()
                } else {
                    let b = utf8_emit_boundary(&line_buf);
                    if b == 0 {
                        line_buf.len()
                    } else {
                        b
                    }
                };
                total = total.saturating_add(emit_len);
                let text = String::from_utf8_lossy(&line_buf[..emit_len]).into_owned();
                line_buf.drain(..emit_len);
                emit(HostEvent::ScriptOutput {
                    proc_id,
                    is_stderr,
                    text,
                });
            }
        }
        if !line_buf.is_empty() && (max_bytes == 0 || total < max_bytes) {
            if max_bytes > 0 {
                let rem = max_bytes - total;
                if line_buf.len() > rem {
                    line_buf.truncate(rem);
                }
            }
            while matches!(line_buf.last(), Some(b'\n' | b'\r')) {
                line_buf.pop();
            }
            let text = String::from_utf8_lossy(&line_buf).into_owned();
            emit(HostEvent::ScriptOutput {
                proc_id,
                is_stderr,
                text,
            });
        }
    })
}

/// Polls `child` until it exits, is cancelled via `entry`, or exceeds `timeout_ms`.
///
/// Returns `(exit_code, timed_out, cancelled)`.
fn wait_child(child: &mut Child, entry: &RunningScript, timeout_ms: i64) -> (i32, bool, bool) {
    let deadline = if timeout_ms > 0 {
        Some(Instant::now() + Duration::from_millis(timeout_ms as u64))
    } else {
        None
    };
    loop {
        let mut reaped = entry.reap_guard.lock().unwrap();
        match child.try_wait() {
            Ok(Some(status)) => {
                *reaped = true;
                let cancelled = entry.cancelled.load(Ordering::SeqCst);
                let code = status.code().unwrap_or(-1);
                return (code, false, cancelled);
            }
            Ok(None) => {
                if entry.cancelled.load(Ordering::SeqCst) {
                    entry.kill_tree_unlocked();
                    let _ = child.kill();
                    let status = child.wait().ok();
                    *reaped = true;
                    return (status.and_then(|s| s.code()).unwrap_or(-1), false, true);
                }
                if let Some(dl) = deadline {
                    if Instant::now() >= dl {
                        entry.kill_tree_unlocked();
                        let _ = child.kill();
                        let status = child.wait().ok();
                        *reaped = true;
                        return (
                            status.and_then(|s| s.code()).unwrap_or(-1),
                            true,
                            entry.cancelled.load(Ordering::SeqCst),
                        );
                    }
                }
                drop(reaped);
                // 15ms polling balances prompt timeout/cancellation response against idle CPU cost.
                thread::sleep(Duration::from_millis(15));
            }
            Err(_) => {
                *reaped = true;
                return (-1, false, entry.cancelled.load(Ordering::SeqCst));
            }
        }
    }
}

/// Assigns `child` to a new Windows Job Object configured with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`.
///
/// Returns `0` on failure so script execution falls back gracefully without Job Object tracking.
#[cfg(windows)]
fn attach_windows_kill_on_close_job(child: &Child) -> usize {
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::Foundation::CloseHandle;
    use windows_sys::Win32::System::JobObjects::{
        AssignProcessToJobObject, CreateJobObjectW, JobObjectExtendedLimitInformation,
        SetInformationJobObject, JOBOBJECT_EXTENDED_LIMIT_INFORMATION,
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE,
    };

    // SAFETY: `JOBOBJECT_EXTENDED_LIMIT_INFORMATION` is a C POD struct valid when zeroed; `job`
    // is closed on every failure path and otherwise transferred to `RunningScript`; `proc_handle`
    // remains valid for the lifetime of `&Child`.
    unsafe {
        let job = CreateJobObjectW(std::ptr::null(), std::ptr::null());
        if job.is_null() {
            return 0;
        }
        let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if SetInformationJobObject(
            job,
            JobObjectExtendedLimitInformation,
            (&info as *const JOBOBJECT_EXTENDED_LIMIT_INFORMATION).cast(),
            std::mem::size_of::<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>() as u32,
        ) == 0
        {
            let _ = CloseHandle(job);
            return 0;
        }
        let proc_handle = child.as_raw_handle();
        if AssignProcessToJobObject(job, proc_handle) == 0 {
            let _ = CloseHandle(job);
            return 0;
        }
        job as usize
    }
}
