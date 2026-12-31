//! CPython interpreter discovery and asynchronous supervised script process management.
//!
//! Launches guest scripts inside isolated OS process groups (Unix) or kill-on-close Job Objects
//! (Windows) so timeouts, cancellations, and host shutdown terminate the entire child tree.

use std::collections::HashMap;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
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
    let Ok(meta) = std::fs::metadata(path) else {
        return false;
    };
    let valid_file = meta.is_file() && meta.len() > 0;
    #[cfg(unix)]
    let valid_file = valid_file && {
        use std::os::unix::fs::PermissionsExt;
        (meta.permissions().mode() & 0o111) != 0
    };
    valid_file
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
    /// Signaled immediately when the child exits, is cancelled, or times out.
    exit_signal: Arc<(Mutex<Option<i32>>, Condvar)>,
    /// Unix PID matching its dedicated process group ID (`process_group(0)`).
    #[cfg(unix)]
    child_pid: u32,
    /// Windows child PID used as fallback if Job Object attachment hit `ERROR_ACCESS_DENIED`.
    #[cfg(windows)]
    child_pid: u32,
    /// Owned Win32 Job Object `HANDLE` stored as `usize` for `Send + Sync`; `0` if restricted.
    #[cfg(windows)]
    job_handle: usize,
}

impl RunningScript {
    /// Signals the script process tree while holding `reap_guard` to prevent PID-reuse races.
    fn kill_tree_unlocked(&self) {
        #[cfg(windows)]
        // SAFETY: Non-zero `job_handle` is a valid Job Object owned by `self` until `Drop`.
        unsafe {
            use windows_sys::Win32::Foundation::{CloseHandle, HANDLE};
            use windows_sys::Win32::System::JobObjects::TerminateJobObject;
            use windows_sys::Win32::System::Threading::{
                OpenProcess, TerminateProcess, PROCESS_TERMINATE,
            };
            if self.job_handle != 0 {
                let _ = TerminateJobObject(self.job_handle as HANDLE, 1);
            } else {
                let proc = OpenProcess(PROCESS_TERMINATE, 0, self.child_pid);
                if !proc.is_null() {
                    let _ = TerminateProcess(proc, 1);
                    let _ = CloseHandle(proc);
                }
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
        let reaped = crate::lock_unpoisoned(&self.reap_guard);
        if *reaped {
            return;
        }
        self.kill_tree_unlocked();
        self.exit_signal.1.notify_all();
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

/// Request routed to the dedicated Linux spawner thread so `PR_SET_PDEATHSIG` tracks the host.
#[cfg(target_os = "linux")]
struct LinuxSpawnRequest {
    /// Configured Python process command to launch.
    command: Command,
    /// Oneshot channel delivering the spawn result back to the caller.
    reply: std::sync::mpsc::Sender<std::io::Result<Child>>,
}

/// Manages active supervised Python scripts and routes output/exit through a callback sink.
pub struct ScriptSupervisor {
    /// Monotonically increasing identifier source starting at `1` (reserving `0` as invalid).
    next_id: AtomicU64,
    /// Active scripts keyed by `proc_id`; locked only briefly for insert, lookup, and removal.
    running: Arc<Mutex<HashMap<u64, Arc<RunningScript>>>>,
    /// Host-lifetime spawner thread channel keeping Linux `PR_SET_PDEATHSIG` bound to a live thread.
    #[cfg(target_os = "linux")]
    spawner_tx: Option<std::sync::mpsc::Sender<LinuxSpawnRequest>>,
    /// Join handle for the host-lifetime Linux spawner thread.
    #[cfg(target_os = "linux")]
    spawner_thread: Option<thread::JoinHandle<()>>,
}

impl ScriptSupervisor {
    /// Creates an empty supervisor tracking no running scripts.
    pub fn new() -> Self {
        #[cfg(target_os = "linux")]
        let (spawner_tx, spawner_thread) = {
            let (tx, rx) = std::sync::mpsc::channel::<LinuxSpawnRequest>();
            let handle = thread::Builder::new()
                .name("vivarium-spawner".to_string())
                .spawn(move || {
                    while let Ok(mut req) = rx.recv() {
                        let res = req.command.spawn();
                        let _ = req.reply.send(res);
                    }
                })
                .ok();
            let sender = handle.as_ref().map(|_| tx);
            (sender, handle)
        };
        Self {
            next_id: AtomicU64::new(1),
            running: Arc::new(Mutex::new(HashMap::new())),
            #[cfg(target_os = "linux")]
            spawner_tx,
            #[cfg(target_os = "linux")]
            spawner_thread,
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
            #[cfg(target_os = "linux")]
            {
                // SAFETY: `getpid` is async-signal-safe and captures the host PID before `fork`.
                let expected_ppid = unsafe { libc::getpid() };
                // SAFETY: Runs in the child between `fork` and `exec`; only async-signal-safe
                // syscalls (`prctl`, `getppid`, `_exit`) are invoked.
                unsafe {
                    cmd.pre_exec(move || {
                        if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL, 0, 0, 0) != 0 {
                            libc::_exit(1);
                        }
                        // Close the race where the parent exited between `fork` and `prctl`.
                        if libc::getppid() != expected_ppid {
                            libc::_exit(1);
                        }
                        Ok(())
                    });
                }
            }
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

        let mut child = {
            #[cfg(target_os = "linux")]
            {
                if let Some(tx) = &self.spawner_tx {
                    let (rtx, rrx) = std::sync::mpsc::channel();
                    tx.send(LinuxSpawnRequest {
                        command: cmd,
                        reply: rtx,
                    })
                    .map_err(|_| {
                        CoreError::InvalidState("script spawner thread stopped".to_string())
                    })?;
                    rrx.recv().map_err(|_| {
                        CoreError::InvalidState("script spawner thread dropped reply".to_string())
                    })??
                } else {
                    cmd.spawn()?
                }
            }
            #[cfg(not(target_os = "linux"))]
            {
                cmd.spawn()?
            }
        };
        #[cfg(unix)]
        let child_pid = child.id();
        #[cfg(windows)]
        let child_pid = child.id();
        #[cfg(windows)]
        let job_handle = match attach_windows_kill_on_close_job(&child) {
            Ok(h) => h,
            Err(err) => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(CoreError::Io(err));
            }
        };

        let proc_id = self.next_id.fetch_add(1, Ordering::Relaxed);
        let cancelled = Arc::new(AtomicBool::new(false));
        let exit_signal = Arc::new((Mutex::new(None), Condvar::new()));
        let entry = Arc::new(RunningScript {
            cancelled: Arc::clone(&cancelled),
            reap_guard: Mutex::new(false),
            exit_signal,
            #[cfg(unix)]
            child_pid,
            #[cfg(windows)]
            child_pid,
            #[cfg(windows)]
            job_handle,
        });
        crate::lock_unpoisoned(&self.running).insert(proc_id, Arc::clone(&entry));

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
            let exit = wait_child(child, &entry, timeout_ms);
            // Join both pipe readers before emitting `ScriptExit` so callers observe all output
            // lines strictly prior to the termination event.
            if let Some(t) = out_thread {
                let _ = t.join();
            }
            if let Some(t) = err_thread {
                let _ = t.join();
            }
            crate::lock_unpoisoned(&running_map).remove(&proc_id);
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
        let entry = crate::lock_unpoisoned(&self.running).get(&proc_id).cloned();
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
        let entries: Vec<Arc<RunningScript>> = crate::lock_unpoisoned(&self.running)
            .values()
            .cloned()
            .collect();
        for e in entries {
            e.cancelled.store(true, Ordering::SeqCst);
            e.kill_tree();
        }
    }
}

#[cfg(target_os = "linux")]
impl Drop for ScriptSupervisor {
    fn drop(&mut self) {
        drop(self.spawner_tx.take());
        if let Some(h) = self.spawner_thread.take() {
            let _ = h.join();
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
                // If `\n` lies past `line_rem` while `stream_rem` still has room, flush a
                // 64 KiB UTF-8-safe chunk instead of consuming and dropping bytes before `\n`.
                let split_before_newline = nl_idx > line_rem && line_rem < stream_rem;
                if !split_before_newline {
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

/// Waits for `child` without polling until exit, cancellation via `entry`, or `timeout_ms`.
///
/// Returns `(exit_code, timed_out, cancelled)`.
fn wait_child(mut child: Child, entry: &RunningScript, timeout_ms: i64) -> (i32, bool, bool) {
    let deadline = if timeout_ms > 0 {
        Some(Instant::now() + Duration::from_millis(timeout_ms as u64))
    } else {
        None
    };

    let signal = Arc::clone(&entry.exit_signal);
    #[cfg(unix)]
    let child_pid_for_wait = child.id();

    // Wait in a dedicated blocking thread so the monitor wakes immediately via Condvar on
    // exit, cancellation, or timeout instead of polling `try_wait()` every 15ms.
    thread::scope(|scope| {
        let waiter = scope.spawn(move || {
            #[cfg(unix)]
            let status = {
                // SAFETY: `libc::siginfo_t` is a C POD struct valid when zeroed.
                let mut info: libc::siginfo_t = unsafe { std::mem::zeroed() };
                // Block in `waitid(WNOWAIT)` first so the zombie holds its PID without holding
                // `reap_guard` while the child is still running.
                loop {
                    // SAFETY: `child_pid_for_wait` is our unreaped child process ID and `info` is writable.
                    let rc = unsafe {
                        libc::waitid(
                            libc::P_PID,
                            child_pid_for_wait as libc::id_t,
                            &mut info,
                            libc::WEXITED | libc::WNOWAIT,
                        )
                    };
                    if rc == 0
                        || std::io::Error::last_os_error().raw_os_error() != Some(libc::EINTR)
                    {
                        break;
                    }
                }
                // Lock `reap_guard` BEFORE `child.wait()` reaps the zombie and releases the PID,
                // preventing `kill_tree` from ever signaling a recycled PID/PGID.
                let mut reaped = crate::lock_unpoisoned(&entry.reap_guard);
                let status = child.wait();
                *reaped = true;
                status
            };
            #[cfg(not(unix))]
            let status = {
                // Block until exit without holding `reap_guard` so `kill_tree` never deadlocks, then
                // mark `*reaped = true` under `reap_guard` before dropping `child` (which closes the
                // Win32 process HANDLE that pins `child_pid` against OS reuse).
                let status = child.wait();
                let mut reaped = crate::lock_unpoisoned(&entry.reap_guard);
                *reaped = true;
                drop(child);
                status
            };
            let code = status.ok().and_then(|s| s.code()).unwrap_or(-1);
            let mut slot = crate::lock_unpoisoned(&signal.0);
            *slot = Some(code);
            signal.1.notify_all();
        });

        let mut timed_out = false;
        let exit_code = loop {
            let guard = crate::lock_unpoisoned(&entry.exit_signal.0);
            if let Some(code) = *guard {
                break code;
            }
            if entry.cancelled.load(Ordering::SeqCst) {
                drop(guard);
                entry.kill_tree();
                let mut guard = crate::lock_unpoisoned(&entry.exit_signal.0);
                while guard.is_none() {
                    guard = entry
                        .exit_signal
                        .1
                        .wait(guard)
                        .unwrap_or_else(|e| e.into_inner());
                }
                break guard.unwrap_or(-1);
            }
            if let Some(dl) = deadline {
                let now = Instant::now();
                if now >= dl {
                    drop(guard);
                    timed_out = true;
                    entry.kill_tree();
                    let mut guard = crate::lock_unpoisoned(&entry.exit_signal.0);
                    while guard.is_none() {
                        guard = entry
                            .exit_signal
                            .1
                            .wait(guard)
                            .unwrap_or_else(|e| e.into_inner());
                    }
                    break guard.unwrap_or(-1);
                }
                let (next_guard, _) = entry
                    .exit_signal
                    .1
                    .wait_timeout(guard, dl - now)
                    .unwrap_or_else(|e| e.into_inner());
                if let Some(code) = *next_guard {
                    break code;
                }
            } else {
                let next_guard = entry
                    .exit_signal
                    .1
                    .wait(guard)
                    .unwrap_or_else(|e| e.into_inner());
                if let Some(code) = *next_guard {
                    break code;
                }
            }
        };

        let _ = waiter.join();
        (exit_code, timed_out, entry.cancelled.load(Ordering::SeqCst))
    })
}

/// Assigns `child` to a new Windows Job Object configured with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`.
///
/// Tolerates `ERROR_ACCESS_DENIED` on legacy non-nested Job Object environments (returning `Ok(0)`)
/// and propagates all other Win32 errors.
#[cfg(windows)]
fn attach_windows_kill_on_close_job(child: &Child) -> std::io::Result<usize> {
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::Foundation::{CloseHandle, GetLastError, ERROR_ACCESS_DENIED};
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
            return Err(std::io::Error::last_os_error());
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
            let err = std::io::Error::last_os_error();
            let _ = CloseHandle(job);
            return Err(err);
        }
        let proc_handle = child.as_raw_handle();
        if AssignProcessToJobObject(job, proc_handle) == 0 {
            let err_code = GetLastError();
            let _ = CloseHandle(job);
            if err_code == ERROR_ACCESS_DENIED {
                return Ok(0);
            }
            return Err(std::io::Error::from_raw_os_error(err_code as i32));
        }
        Ok(job as usize)
    }
}
