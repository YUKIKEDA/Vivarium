//! Cross-platform local IPC streams built on overlapped Windows Named Pipes and Unix Domain Sockets.
//!
//! Splits each accepted or connected transport into independent reader, writer, and abort
//! handles so a host shutdown or authentication timeout can deterministically unblock reader
//! threads without busy-polling.

use std::io::{self, Read, Write};
#[cfg(unix)]
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;

use crate::error::CoreError;
use crate::security;

/// Full-duplex IPC stream reader half.
pub enum StreamReader {
    /// Unix Domain Socket read half.
    #[cfg(unix)]
    Unix(std::os::unix::net::UnixStream),
    /// Windows overlapped Named Pipe read half.
    #[cfg(windows)]
    WinPipe(Arc<WinPipeInner>),
}

impl Read for StreamReader {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        match self {
            #[cfg(unix)]
            Self::Unix(s) => s.read(buf),
            #[cfg(windows)]
            Self::WinPipe(p) => p.read_overlapped(buf),
        }
    }
}

impl StreamReader {
    /// Briefly waits for the peer to finish reading queued outbound bytes and close its side.
    ///
    /// Prevents immediate teardown from discarding a final error frame (such as `UNAUTHORIZED`)
    /// before the client reads it from the IPC buffer.
    pub fn drain_before_close(&mut self, timeout: std::time::Duration) {
        match self {
            #[cfg(windows)]
            Self::WinPipe(p) => p.drain_before_close(timeout),
            #[cfg(unix)]
            Self::Unix(s) => {
                let deadline = std::time::Instant::now() + timeout;
                let mut buf = [0u8; 512];
                let mut discarded = 0usize;
                let _ = s.set_read_timeout(Some(timeout));
                while discarded < 65_536 {
                    let Some(rem) = deadline.checked_duration_since(std::time::Instant::now())
                    else {
                        break;
                    };
                    if rem.is_zero() || s.set_read_timeout(Some(rem)).is_err() {
                        break;
                    }
                    match s.read(&mut buf) {
                        Ok(0) | Err(_) => break,
                        Ok(n) => discarded += n,
                    }
                }
            }
        }
    }
}

/// Full-duplex IPC stream writer half.
pub enum StreamWriter {
    /// Unix Domain Socket write half.
    #[cfg(unix)]
    Unix(std::os::unix::net::UnixStream),
    /// Windows overlapped Named Pipe write half.
    #[cfg(windows)]
    WinPipe(Arc<WinPipeInner>),
}

impl Write for StreamWriter {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        match self {
            #[cfg(unix)]
            Self::Unix(s) => s.write(buf),
            #[cfg(windows)]
            Self::WinPipe(p) => p.write_overlapped(buf),
        }
    }

    fn flush(&mut self) -> io::Result<()> {
        match self {
            #[cfg(unix)]
            Self::Unix(s) => s.flush(),
            #[cfg(windows)]
            Self::WinPipe(_) => Ok(()),
        }
    }
}

/// Shutdown handle used to unblock a reader thread waiting on an active IPC stream.
#[derive(Clone)]
pub struct StreamAbort {
    /// Cloned Unix socket descriptor shut down with `Shutdown::Both` to wake blocked reads.
    #[cfg(unix)]
    stream: Arc<std::os::unix::net::UnixStream>,
    /// Shared overlapped Named Pipe state signaled via `cancel_event` and `CancelIoEx`.
    #[cfg(windows)]
    pipe: Arc<WinPipeInner>,
}

impl StreamAbort {
    /// Signals shutdown to unblock pending reads and writes on the paired stream.
    pub fn abort(&self) {
        #[cfg(unix)]
        {
            let _ = self.stream.shutdown(std::net::Shutdown::Both);
        }
        #[cfg(windows)]
        {
            self.pipe.abort();
        }
    }
}

/// Accepted full-duplex IPC connection split into independent reader, writer, and abort handles.
pub struct SplitStream {
    /// Read half owned by the session reader thread.
    pub reader: StreamReader,
    /// Write half guarded by the session mutex.
    pub writer: StreamWriter,
    /// Handle used to unblock reads during shutdown or timeout eviction.
    pub abort: StreamAbort,
}

/// Generates a default private endpoint path for this host instance.
pub fn default_endpoint(
    package_name: &str,
    instance_id: &str,
    xdg_runtime_dir: Option<&str>,
) -> Result<String, CoreError> {
    let short_id: String = instance_id.chars().take(12).collect();
    #[cfg(windows)]
    {
        let _ = xdg_runtime_dir;
        let safe_pkg = security::sanitize_segment(package_name);
        Ok(format!(
            r"\\.\pipe\vivarium-{safe_pkg}-{}-{short_id}",
            std::process::id()
        ))
    }
    #[cfg(unix)]
    {
        use std::os::unix::ffi::OsStrExt;
        let _ = package_name;
        let dir = resolve_unix_runtime_dir(xdg_runtime_dir)?;
        let candidate = dir.join(format!("v-{}-{short_id}.sock", std::process::id()));
        // Keep sun_path comfortably under macOS's 104-byte limit.
        if candidate.as_os_str().as_bytes().len() <= 96 {
            Ok(candidate.to_string_lossy().into_owned())
        } else {
            // SAFETY: `geteuid` takes no pointers and cannot fail.
            let uid = unsafe { libc::geteuid() };
            let fallback = PathBuf::from(format!("/tmp/viv-{uid}"));
            let safe_dir = match security::unix::ensure_secure_dir_0700(&fallback) {
                Ok(()) => fallback,
                Err(CoreError::Unauthorized(_)) => {
                    let suffix = security::generate_capability_id()?;
                    let alt = PathBuf::from(format!("/tmp/viv-{uid}-{}", &suffix[..8]));
                    security::unix::ensure_secure_dir_0700(&alt)?;
                    alt
                }
                Err(e) => return Err(e),
            };
            Ok(safe_dir
                .join(format!("v-{}-{short_id}.sock", std::process::id()))
                .to_string_lossy()
                .into_owned())
        }
    }
}

/// Resolves a private `0700` runtime directory on Unix.
#[cfg(unix)]
pub fn resolve_unix_runtime_dir(xdg_override: Option<&str>) -> Result<PathBuf, CoreError> {
    // SAFETY: `geteuid` takes no pointers and cannot fail.
    let uid = unsafe { libc::geteuid() };
    let base = match xdg_override {
        Some("") => PathBuf::from(format!("/tmp/vivarium-{uid}")),
        Some(dir) => PathBuf::from(dir).join(format!("vivarium-{uid}")),
        None => std::env::var_os("XDG_RUNTIME_DIR")
            .filter(|v| !v.is_empty())
            .map(|v| PathBuf::from(v).join("vivarium"))
            .unwrap_or_else(|| PathBuf::from(format!("/tmp/vivarium-{uid}"))),
    };
    match security::unix::ensure_secure_dir_0700(&base) {
        Ok(()) => Ok(base),
        Err(CoreError::Unauthorized(_))
            if xdg_override.is_none()
                && std::env::var_os("XDG_RUNTIME_DIR").is_none_or(|v| v.is_empty()) =>
        {
            // Fall back to a randomized owner-only directory when another UID squatted `/tmp/vivarium-{uid}`.
            let suffix = security::generate_capability_id()?;
            let alt = PathBuf::from(format!("/tmp/viv-{uid}-{}", &suffix[..8]));
            security::unix::ensure_secure_dir_0700(&alt)?;
            Ok(alt)
        }
        Err(e) => Err(e),
    }
}

/// Cross-platform local IPC server listener (Named Pipe on Windows, Unix Domain Socket on Unix).
pub struct IpcListener {
    /// Bound Named Pipe name or Unix Domain Socket filesystem path.
    endpoint: String,
    /// Cooperative stop flag checked before/after blocking OS wait calls.
    stopped: Arc<AtomicBool>,
    /// Non-blocking listening socket polled alongside [`Self::stop_pipe_read`] for zero-polling stop.
    #[cfg(unix)]
    listener: std::os::unix::net::UnixListener,
    /// Non-blocking self-pipe read end waking `accept_unix` immediately on [`Self::stop`].
    #[cfg(unix)]
    stop_pipe_read: libc::c_int,
    /// Non-blocking self-pipe write end signaled by [`Self::stop`].
    #[cfg(unix)]
    stop_pipe_write: libc::c_int,
    /// Socket path unlinked on drop to avoid leaving stale filesystem entries behind.
    #[cfg(unix)]
    cleanup_path: Option<PathBuf>,
    /// Current-user DACL kept alive for every Named Pipe instance created by this listener.
    #[cfg(windows)]
    _sa: Arc<security::win::CurrentUserSecurityAttributes>,
    /// Manual-reset Win32 Event `HANDLE` stored as `usize` to wake `WaitForMultipleObjects`.
    #[cfg(windows)]
    stop_event: usize,
    /// Pre-created listening pipe instance kept open between accepts to prevent connect gaps.
    #[cfg(windows)]
    pending_pipe: std::sync::Mutex<Option<usize>>,
}

impl IpcListener {
    /// Binds a private per-user local IPC endpoint (DACL-restricted pipe or `0o600` socket).
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidArgument`] if `endpoint` is empty, [`CoreError::Unauthorized`]
    /// on Unix permission check failure, or [`CoreError::Io`] on bind failure.
    pub fn bind(endpoint: &str) -> Result<Self, CoreError> {
        if endpoint.trim().is_empty() {
            return Err(CoreError::InvalidArgument(
                "IPC endpoint must not be empty".to_string(),
            ));
        }
        #[cfg(windows)]
        {
            use windows_sys::Win32::System::Threading::CreateEventW;
            let sa = Arc::new(security::win::CurrentUserSecurityAttributes::new()?);
            // SAFETY: Creates an unnamed manual-reset Win32 Event; ownership transfers to `Self`.
            let stop_event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if stop_event.is_null() {
                return Err(CoreError::Io(io::Error::last_os_error()));
            }
            let first_pipe = create_windows_pipe_instance(endpoint, &sa)?;
            Ok(Self {
                endpoint: endpoint.to_string(),
                stopped: Arc::new(AtomicBool::new(false)),
                _sa: sa,
                stop_event: stop_event as usize,
                pending_pipe: std::sync::Mutex::new(Some(first_pipe as usize)),
            })
        }
        #[cfg(unix)]
        {
            use std::os::unix::ffi::OsStrExt;
            let path = PathBuf::from(endpoint);
            let raw_bytes = path.as_os_str().as_bytes();
            let c_path = std::ffi::CString::new(raw_bytes).map_err(|_| {
                CoreError::InvalidArgument("IPC endpoint contains NUL byte".to_string())
            })?;
            // SAFETY: `libc::sockaddr_un` is a C POD struct used only to read `sun_path` capacity.
            let max_sun_path = unsafe {
                let dummy: libc::sockaddr_un = std::mem::zeroed();
                std::mem::size_of_val(&dummy.sun_path)
            };
            if raw_bytes.len() >= max_sun_path {
                return Err(CoreError::InvalidArgument(format!(
                    "Unix socket endpoint length {} exceeds OS sun_path limit ({})",
                    raw_bytes.len(),
                    max_sun_path.saturating_sub(1)
                )));
            }
            if let Some(parent) = path.parent() {
                if !parent.as_os_str().is_empty() {
                    security::unix::ensure_secure_dir_0700(parent)?;
                }
            }
            security::unix::delete_socket_or_broken_symlink(&path)?;
            let listener = std::os::unix::net::UnixListener::bind(&path)?;
            // SAFETY: `c_path` is a valid NUL-terminated path string living through `chmod`.
            if unsafe { libc::chmod(c_path.as_ptr(), 0o600) } != 0 {
                return Err(CoreError::Io(io::Error::last_os_error()));
            }
            listener.set_nonblocking(true)?;
            let (stop_pipe_read, stop_pipe_write) = create_wakeup_pipe()?;
            Ok(Self {
                endpoint: endpoint.to_string(),
                stopped: Arc::new(AtomicBool::new(false)),
                listener,
                stop_pipe_read,
                stop_pipe_write,
                cleanup_path: Some(path),
            })
        }
    }

    /// Returns the bound endpoint path string.
    pub fn endpoint(&self) -> &str {
        &self.endpoint
    }

    /// Blocks until a client connects or `stop()` is called. Returns `Ok(None)` when stopped.
    pub fn accept(&self) -> Result<Option<SplitStream>, CoreError> {
        #[cfg(windows)]
        {
            self.accept_windows()
        }
        #[cfg(unix)]
        {
            self.accept_unix()
        }
    }

    /// Signals the listener to stop accepting and wakes blocked [`IpcListener::accept`] calls.
    pub fn stop(&self) {
        self.stopped.store(true, Ordering::SeqCst);
        #[cfg(unix)]
        // SAFETY: Writing one byte to the live non-blocking self-pipe write end wakes `poll`.
        unsafe {
            let byte: u8 = 1;
            let _ = libc::write(self.stop_pipe_write, (&byte as *const u8).cast(), 1);
        }
        #[cfg(windows)]
        // SAFETY: `stop_event` is a valid Event handle owned by `self` until `Drop`.
        unsafe {
            let _ = windows_sys::Win32::System::Threading::SetEvent(
                self.stop_event as windows_sys::Win32::Foundation::HANDLE,
            );
        }
    }

    /// Blocks on the non-blocking Unix listener and wakeup self-pipe with zero idle polling.
    #[cfg(unix)]
    fn accept_unix(&self) -> Result<Option<SplitStream>, CoreError> {
        use std::os::unix::io::AsRawFd;
        loop {
            if self.stopped.load(Ordering::SeqCst) {
                return Ok(None);
            }
            match self.listener.accept() {
                Ok((stream, _)) => {
                    // Restore blocking mode on accepted client streams used by dedicated reader threads.
                    stream.set_nonblocking(false)?;
                    let write_clone = stream.try_clone()?;
                    let abort_clone = Arc::new(stream.try_clone()?);
                    return Ok(Some(SplitStream {
                        reader: StreamReader::Unix(stream),
                        writer: StreamWriter::Unix(write_clone),
                        abort: StreamAbort {
                            stream: abort_clone,
                        },
                    }));
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    let mut pfds = [
                        libc::pollfd {
                            fd: self.listener.as_raw_fd(),
                            events: libc::POLLIN,
                            revents: 0,
                        },
                        libc::pollfd {
                            fd: self.stop_pipe_read,
                            events: libc::POLLIN,
                            revents: 0,
                        },
                    ];
                    // SAFETY: `pfds` holds two initialized `pollfd` entries for live fds.
                    let rc = unsafe { libc::poll(pfds.as_mut_ptr(), 2, -1) };
                    if rc < 0 && std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR)
                    {
                        continue;
                    }
                }
                Err(e) => {
                    if self.stopped.load(Ordering::SeqCst) {
                        return Ok(None);
                    }
                    return Err(CoreError::Io(e));
                }
            }
        }
    }

    /// Accepts one overlapped Windows Named Pipe client or exits when `stop_event` fires.
    #[cfg(windows)]
    fn accept_windows(&self) -> Result<Option<SplitStream>, CoreError> {
        use windows_sys::Win32::Foundation::{
            CloseHandle, GetLastError, ERROR_IO_PENDING, ERROR_PIPE_CONNECTED, WAIT_OBJECT_0,
        };
        use windows_sys::Win32::System::Pipes::ConnectNamedPipe;
        use windows_sys::Win32::System::Threading::{
            CreateEventW, WaitForMultipleObjects, INFINITE,
        };
        use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};

        if self.stopped.load(Ordering::SeqCst) {
            return Ok(None);
        }

        let pipe = match crate::lock_unpoisoned(&self.pending_pipe).take() {
            Some(h) => h as windows_sys::Win32::Foundation::HANDLE,
            None => create_windows_pipe_instance(&self.endpoint, &self._sa)?,
        };

        // SAFETY: Creates an unnamed manual-reset Event closed before returning from this method.
        let connect_event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
        if connect_event.is_null() {
            // SAFETY: `pipe` is a valid handle owned exclusively by this frame.
            unsafe {
                let _ = CloseHandle(pipe);
            }
            return Err(CoreError::Io(io::Error::last_os_error()));
        }

        // SAFETY: `OVERLAPPED` is a C POD struct valid when zero-initialized.
        let mut overlapped: OVERLAPPED = unsafe { std::mem::zeroed() };
        overlapped.hEvent = connect_event;

        // SAFETY: `pipe` is an overlapped server pipe handle; `overlapped` stays pinned on this
        // stack frame until either completion or synchronous cancellation via `GetOverlappedResult`.
        let connected_now = unsafe { ConnectNamedPipe(pipe, &mut overlapped) };
        if connected_now == 0 {
            // SAFETY: Reads the calling thread's Win32 last-error code set by `ConnectNamedPipe`.
            let err = unsafe { GetLastError() };
            if err == ERROR_IO_PENDING {
                let handles = [
                    connect_event,
                    self.stop_event as windows_sys::Win32::Foundation::HANDLE,
                ];
                // SAFETY: Both event handles remain open for the duration of the wait.
                let wait = unsafe { WaitForMultipleObjects(2, handles.as_ptr(), 0, INFINITE) };
                if wait == WAIT_OBJECT_0 + 1 || self.stopped.load(Ordering::SeqCst) {
                    // Drain cancellation synchronously (`bWait = 1`) before dropping `overlapped`
                    // so the kernel cannot write completion status into reclaimed stack memory.
                    // SAFETY: `pipe`, `overlapped`, and `connect_event` are live and valid.
                    unsafe {
                        let _ = CancelIoEx(pipe, &overlapped);
                        let mut dummy = 0u32;
                        let _ = GetOverlappedResult(pipe, &overlapped, &mut dummy, 1);
                        let _ = CloseHandle(connect_event);
                        let _ = CloseHandle(pipe);
                    }
                    return Ok(None);
                }
                if wait != WAIT_OBJECT_0 {
                    let os_err = io::Error::last_os_error();
                    // SAFETY: Synchronously drain pending I/O before releasing stack `overlapped`.
                    unsafe {
                        let _ = CancelIoEx(pipe, &overlapped);
                        let mut dummy = 0u32;
                        let _ = GetOverlappedResult(pipe, &overlapped, &mut dummy, 1);
                        let _ = CloseHandle(connect_event);
                        let _ = CloseHandle(pipe);
                    }
                    return Err(CoreError::Io(os_err));
                }
                let mut transferred = 0u32;
                // SAFETY: `connect_event` is signaled, so `GetOverlappedResult` completes immediately.
                if unsafe { GetOverlappedResult(pipe, &overlapped, &mut transferred, 0) } == 0 {
                    let os_err = io::Error::last_os_error();
                    // SAFETY: Handles are valid and no longer referenced after failure.
                    unsafe {
                        let _ = CloseHandle(connect_event);
                        let _ = CloseHandle(pipe);
                    }
                    return Err(CoreError::Io(os_err));
                }
            } else if err != ERROR_PIPE_CONNECTED {
                let os_err = io::Error::from_raw_os_error(err as i32);
                // SAFETY: No pending overlapped I/O exists for non-pending error codes.
                unsafe {
                    let _ = CloseHandle(connect_event);
                    let _ = CloseHandle(pipe);
                }
                return Err(CoreError::Io(os_err));
            }
        }
        // SAFETY: `connect_event` is no longer needed once `ConnectNamedPipe` finishes.
        unsafe {
            let _ = CloseHandle(connect_event);
        }

        // Immediately keep another listening pipe instance open so back-to-back connects
        // never see ERROR_FILE_NOT_FOUND between accepts.
        if !self.stopped.load(Ordering::SeqCst) {
            if let Ok(next_pipe) = create_windows_pipe_instance(&self.endpoint, &self._sa) {
                *crate::lock_unpoisoned(&self.pending_pipe) = Some(next_pipe as usize);
            }
        }

        let inner = Arc::new(WinPipeInner::new(pipe, true)?);
        Ok(Some(SplitStream {
            reader: StreamReader::WinPipe(Arc::clone(&inner)),
            writer: StreamWriter::WinPipe(Arc::clone(&inner)),
            abort: StreamAbort { pipe: inner },
        }))
    }
}

impl Drop for IpcListener {
    fn drop(&mut self) {
        self.stop();
        #[cfg(unix)]
        {
            if let Some(path) = self.cleanup_path.take() {
                let _ = std::fs::remove_file(path);
            }
            // SAFETY: `self` exclusively owns both self-pipe descriptors and is being dropped.
            unsafe {
                let _ = libc::close(self.stop_pipe_read);
                let _ = libc::close(self.stop_pipe_write);
            }
        }
        #[cfg(windows)]
        // SAFETY: `self` is being dropped so no other references to `pending_pipe` or `stop_event` exist.
        unsafe {
            if let Some(h) = crate::lock_unpoisoned(&self.pending_pipe).take() {
                let _ = windows_sys::Win32::Foundation::CloseHandle(
                    h as windows_sys::Win32::Foundation::HANDLE,
                );
            }
            let _ = windows_sys::Win32::Foundation::CloseHandle(
                self.stop_event as windows_sys::Win32::Foundation::HANDLE,
            );
        }
    }
}

/// Creates a duplex, byte-mode, overlapped Named Pipe instance restricted to the current user SID.
#[cfg(windows)]
fn create_windows_pipe_instance(
    endpoint: &str,
    sa: &security::win::CurrentUserSecurityAttributes,
) -> Result<windows_sys::Win32::Foundation::HANDLE, CoreError> {
    use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
    use windows_sys::Win32::Storage::FileSystem::{FILE_FLAG_OVERLAPPED, PIPE_ACCESS_DUPLEX};
    use windows_sys::Win32::System::Pipes::{
        CreateNamedPipeW, PIPE_READMODE_BYTE, PIPE_REJECT_REMOTE_CLIENTS, PIPE_TYPE_BYTE,
        PIPE_UNLIMITED_INSTANCES, PIPE_WAIT,
    };

    let wide_name = to_wide_null(endpoint);
    // `PIPE_REJECT_REMOTE_CLIENTS` blocks SMB network clients even if pipe ACLs are loosened.
    // SAFETY: `wide_name` is NUL-terminated UTF-16 and `sa` points to a valid security descriptor.
    let pipe = unsafe {
        CreateNamedPipeW(
            wide_name.as_ptr(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES,
            65536,
            65536,
            0,
            sa.as_ptr(),
        )
    };
    if pipe == INVALID_HANDLE_VALUE {
        return Err(CoreError::Io(io::Error::last_os_error()));
    }
    Ok(pipe)
}

/// Creates a non-blocking, close-on-exec Unix self-pipe for waking `poll` without spinning.
#[cfg(unix)]
fn create_wakeup_pipe() -> Result<(libc::c_int, libc::c_int), CoreError> {
    let mut fds = [0 as libc::c_int; 2];
    #[cfg(target_os = "linux")]
    {
        // Use atomic `pipe2` on Linux so `O_CLOEXEC`/`O_NONBLOCK` have no fork race window.
        // SAFETY: `fds` has room for 2 file descriptors populated by `pipe2(2)`.
        if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) } != 0 {
            return Err(CoreError::Io(io::Error::last_os_error()));
        }
        Ok((fds[0], fds[1]))
    }
    #[cfg(not(target_os = "linux"))]
    {
        // SAFETY: `fds` has room for 2 file descriptors populated by `pipe(2)`.
        if unsafe { libc::pipe(fds.as_mut_ptr()) } != 0 {
            return Err(CoreError::Io(io::Error::last_os_error()));
        }
        for fd in fds {
            // SAFETY: `fd` is a valid open pipe descriptor owned by this function.
            let fl = unsafe { libc::fcntl(fd, libc::F_GETFL) };
            if fl >= 0 {
                // SAFETY: Sets `O_NONBLOCK` on the valid pipe descriptor.
                let _ = unsafe { libc::fcntl(fd, libc::F_SETFL, fl | libc::O_NONBLOCK) };
            }
            // SAFETY: Sets `FD_CLOEXEC` so child processes never inherit the listener wakeup pipe.
            let _ = unsafe { libc::fcntl(fd, libc::F_SETFD, libc::FD_CLOEXEC) };
        }
        Ok((fds[0], fds[1]))
    }
}

/// Connects to an active Vivarium IPC endpoint (used by the Rust client/tests).
pub fn connect_client(endpoint: &str) -> Result<SplitStream, CoreError> {
    #[cfg(unix)]
    {
        let stream = std::os::unix::net::UnixStream::connect(endpoint)?;
        let write_clone = stream.try_clone()?;
        let abort_clone = Arc::new(stream.try_clone()?);
        Ok(SplitStream {
            reader: StreamReader::Unix(stream),
            writer: StreamWriter::Unix(write_clone),
            abort: StreamAbort {
                stream: abort_clone,
            },
        })
    }
    #[cfg(windows)]
    {
        use windows_sys::Win32::Foundation::{
            GetLastError, ERROR_PIPE_BUSY, GENERIC_READ, GENERIC_WRITE, INVALID_HANDLE_VALUE,
        };
        use windows_sys::Win32::Storage::FileSystem::{
            CreateFileW, FILE_FLAG_OVERLAPPED, OPEN_EXISTING,
        };
        use windows_sys::Win32::System::Pipes::WaitNamedPipeW;
        let wide = to_wide_null(endpoint);
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(3);
        let handle = loop {
            // SAFETY: `wide` is a NUL-terminated UTF-16 pipe name; opens an overlapped client handle.
            let h = unsafe {
                CreateFileW(
                    wide.as_ptr(),
                    GENERIC_READ | GENERIC_WRITE,
                    0,
                    std::ptr::null(),
                    OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED,
                    std::ptr::null_mut(),
                )
            };
            if h != INVALID_HANDLE_VALUE {
                break h;
            }
            // SAFETY: Reads the calling thread's Win32 error code from `CreateFileW`.
            let err = unsafe { GetLastError() };
            // Retry briefly on `ERROR_PIPE_BUSY` while the server finishes opening the next instance.
            if err == ERROR_PIPE_BUSY && std::time::Instant::now() < deadline {
                // SAFETY: `wide` is a valid NUL-terminated UTF-16 pipe name.
                unsafe {
                    let _ = WaitNamedPipeW(wide.as_ptr(), 50);
                }
                continue;
            }
            return Err(CoreError::Io(io::Error::from_raw_os_error(err as i32)));
        };
        let inner = Arc::new(WinPipeInner::new(handle, false)?);
        Ok(SplitStream {
            reader: StreamReader::WinPipe(Arc::clone(&inner)),
            writer: StreamWriter::WinPipe(Arc::clone(&inner)),
            abort: StreamAbort { pipe: inner },
        })
    }
}

/// Shared overlapped Windows Named Pipe handle used by [`StreamReader`], [`StreamWriter`], and [`StreamAbort`].
///
/// Separate `read_event` and `write_event` handles allow one reader thread and one writer thread
/// to issue concurrent overlapped operations on the same duplex pipe handle.
#[cfg(windows)]
pub struct WinPipeInner {
    /// Raw Win32 Named Pipe `HANDLE` stored as `usize` for `Send + Sync`.
    handle: usize,
    /// `true` for server-side handles requiring `DisconnectNamedPipe` before close.
    is_server: bool,
    /// Set once `abort()` or `Drop` begins to short-circuit subsequent I/O calls.
    closed: AtomicBool,
    /// Manual-reset Win32 Event waking blocked reads and writes on abort.
    cancel_event: usize,
    /// Manual-reset Win32 Event bound exclusively to `read_overlapped`.
    read_event: usize,
    /// Manual-reset Win32 Event bound exclusively to `write_overlapped`.
    write_event: usize,
}

#[cfg(windows)]
impl WinPipeInner {
    /// Wraps an already-connected overlapped Named Pipe handle with dedicated per-direction events.
    fn new(
        handle: windows_sys::Win32::Foundation::HANDLE,
        is_server: bool,
    ) -> Result<Self, CoreError> {
        use windows_sys::Win32::Foundation::CloseHandle;
        use windows_sys::Win32::System::Threading::CreateEventW;
        // SAFETY: Allocates three manual-reset Win32 Events; any successfully created handles
        // are closed immediately if another allocation fails.
        let cancel_event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
        // SAFETY: Same as `cancel_event` above.
        let read_event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
        // SAFETY: Same as `cancel_event` above.
        let write_event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
        if cancel_event.is_null() || read_event.is_null() || write_event.is_null() {
            // SAFETY: Only non-null handles and the caller-transferred `handle` are closed.
            unsafe {
                if !cancel_event.is_null() {
                    let _ = CloseHandle(cancel_event);
                }
                if !read_event.is_null() {
                    let _ = CloseHandle(read_event);
                }
                if !write_event.is_null() {
                    let _ = CloseHandle(write_event);
                }
                let _ = CloseHandle(handle);
            }
            return Err(CoreError::Io(io::Error::last_os_error()));
        }
        Ok(Self {
            handle: handle as usize,
            is_server,
            closed: AtomicBool::new(false),
            cancel_event: cancel_event as usize,
            read_event: read_event as usize,
            write_event: write_event as usize,
        })
    }

    /// Performs one overlapped read, returning `Ok(0)` on clean pipe break or abort.
    fn read_overlapped(&self, buf: &mut [u8]) -> io::Result<usize> {
        self.read_overlapped_timeout(buf, windows_sys::Win32::System::Threading::INFINITE)
    }

    /// Performs one overlapped read bounded by `timeout_ms`, synchronously cancelling on timeout.
    fn read_overlapped_timeout(&self, buf: &mut [u8], timeout_ms: u32) -> io::Result<usize> {
        use windows_sys::Win32::Foundation::{
            GetLastError, ERROR_BROKEN_PIPE, ERROR_IO_PENDING, ERROR_OPERATION_ABORTED, HANDLE,
            WAIT_OBJECT_0, WAIT_TIMEOUT,
        };
        use windows_sys::Win32::Storage::FileSystem::ReadFile;
        use windows_sys::Win32::System::Threading::{ResetEvent, WaitForMultipleObjects};
        use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};

        if self.closed.load(Ordering::SeqCst) {
            return Ok(0);
        }
        let max_len = buf.len().min(u32::MAX as usize) as u32;
        // SAFETY: `self.handle` and event handles stay alive via `Arc<WinPipeInner>`; `buf` and
        // stack-local `ov` remain valid until `ReadFile` completes or `CancelIoEx` +
        // `GetOverlappedResult(..., 1)` synchronously drains the pending I/O request.
        unsafe {
            let _ = ResetEvent(self.read_event as HANDLE);
            let mut ov: OVERLAPPED = std::mem::zeroed();
            ov.hEvent = self.read_event as HANDLE;
            let mut read = 0u32;
            let ok = ReadFile(
                self.handle as HANDLE,
                buf.as_mut_ptr(),
                max_len,
                &mut read,
                &mut ov,
            );
            if ok != 0 {
                return Ok(read as usize);
            }
            let err = GetLastError();
            if err == ERROR_BROKEN_PIPE || err == ERROR_OPERATION_ABORTED {
                return Ok(0);
            }
            if err != ERROR_IO_PENDING {
                return Err(io::Error::from_raw_os_error(err as i32));
            }
            let handles = [self.read_event as HANDLE, self.cancel_event as HANDLE];
            let wait = WaitForMultipleObjects(2, handles.as_ptr(), 0, timeout_ms);
            if wait == WAIT_TIMEOUT {
                let _ = CancelIoEx(self.handle as HANDLE, &ov);
                let _ = GetOverlappedResult(self.handle as HANDLE, &ov, &mut read, 1);
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "pipe read timed out",
                ));
            }
            if wait == WAIT_OBJECT_0 + 1 || self.closed.load(Ordering::SeqCst) {
                let _ = CancelIoEx(self.handle as HANDLE, &ov);
                let _ = GetOverlappedResult(self.handle as HANDLE, &ov, &mut read, 1);
                return Ok(0);
            }
            if wait != WAIT_OBJECT_0 {
                let err = io::Error::last_os_error();
                let _ = CancelIoEx(self.handle as HANDLE, &ov);
                let _ = GetOverlappedResult(self.handle as HANDLE, &ov, &mut read, 1);
                return Err(err);
            }
            if GetOverlappedResult(self.handle as HANDLE, &ov, &mut read, 0) == 0 {
                let ov_err = GetLastError();
                if ov_err == ERROR_BROKEN_PIPE || ov_err == ERROR_OPERATION_ABORTED {
                    return Ok(0);
                }
                return Err(io::Error::from_raw_os_error(ov_err as i32));
            }
            Ok(read as usize)
        }
    }

    /// Briefly waits for the peer to close its pipe handle before `DisconnectNamedPipe` runs.
    ///
    /// On Windows Named Pipes (`npfs.sys`), calling `DisconnectNamedPipe` drops unread bytes in
    /// the server's outbound buffer, causing clients to observe `ERROR_PIPE_NOT_CONNECTED` (233)
    /// instead of reading the final error response.
    fn drain_before_close(&self, timeout: std::time::Duration) {
        let deadline = std::time::Instant::now() + timeout;
        let mut buf = [0u8; 512];
        let mut discarded = 0usize;
        while !self.closed.load(Ordering::SeqCst) && discarded < 65_536 {
            let Some(rem) = deadline.checked_duration_since(std::time::Instant::now()) else {
                break;
            };
            let rem_ms = rem.as_millis().min(u32::MAX as u128) as u32;
            if rem_ms == 0 {
                break;
            }
            match self.read_overlapped_timeout(&mut buf, rem_ms) {
                Ok(0) | Err(_) => break,
                Ok(n) => discarded += n,
            }
        }
    }

    /// Performs one overlapped write, cancelling synchronously if `abort()` fires mid-transfer.
    fn write_overlapped(&self, buf: &[u8]) -> io::Result<usize> {
        use windows_sys::Win32::Foundation::{
            GetLastError, ERROR_IO_PENDING, HANDLE, WAIT_OBJECT_0,
        };
        use windows_sys::Win32::Storage::FileSystem::WriteFile;
        use windows_sys::Win32::System::Threading::{ResetEvent, WaitForMultipleObjects, INFINITE};
        use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};

        if self.closed.load(Ordering::SeqCst) {
            return Err(io::Error::new(io::ErrorKind::BrokenPipe, "pipe closed"));
        }
        let max_len = buf.len().min(u32::MAX as usize) as u32;
        // SAFETY: `self.handle` and event handles stay alive via `Arc<WinPipeInner>`; `buf` and
        // stack-local `ov` remain valid until `WriteFile` completes or `CancelIoEx` +
        // `GetOverlappedResult(..., 1)` synchronously drains the pending I/O request.
        unsafe {
            let _ = ResetEvent(self.write_event as HANDLE);
            let mut ov: OVERLAPPED = std::mem::zeroed();
            ov.hEvent = self.write_event as HANDLE;
            let mut written = 0u32;
            let ok = WriteFile(
                self.handle as HANDLE,
                buf.as_ptr(),
                max_len,
                &mut written,
                &mut ov,
            );
            if ok != 0 {
                return Ok(written as usize);
            }
            let err = GetLastError();
            if err != ERROR_IO_PENDING {
                return Err(io::Error::from_raw_os_error(err as i32));
            }
            let handles = [self.write_event as HANDLE, self.cancel_event as HANDLE];
            let wait = WaitForMultipleObjects(2, handles.as_ptr(), 0, INFINITE);
            if wait == WAIT_OBJECT_0 + 1 || self.closed.load(Ordering::SeqCst) {
                let _ = CancelIoEx(self.handle as HANDLE, &ov);
                let _ = GetOverlappedResult(self.handle as HANDLE, &ov, &mut written, 1);
                return Err(io::Error::new(io::ErrorKind::BrokenPipe, "pipe aborted"));
            }
            if wait != WAIT_OBJECT_0 {
                let err = io::Error::last_os_error();
                let _ = CancelIoEx(self.handle as HANDLE, &ov);
                let _ = GetOverlappedResult(self.handle as HANDLE, &ov, &mut written, 1);
                return Err(err);
            }
            if GetOverlappedResult(self.handle as HANDLE, &ov, &mut written, 0) == 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(written as usize)
        }
    }

    /// Idempotently marks the pipe closed, sets `cancel_event`, and cancels all pending I/O.
    fn abort(&self) {
        if self.closed.swap(true, Ordering::SeqCst) {
            return;
        }
        // SAFETY: Handles remain open until `Drop`, which only runs after the last `Arc` drops.
        unsafe {
            use windows_sys::Win32::Foundation::HANDLE;
            let _ = windows_sys::Win32::System::Threading::SetEvent(self.cancel_event as HANDLE);
            let _ =
                windows_sys::Win32::System::IO::CancelIoEx(self.handle as HANDLE, std::ptr::null());
        }
    }
}

#[cfg(windows)]
impl Drop for WinPipeInner {
    fn drop(&mut self) {
        self.abort();
        // SAFETY: Exclusive ownership on drop guarantees no concurrent thread accesses these handles.
        unsafe {
            use windows_sys::Win32::Foundation::{CloseHandle, HANDLE};
            if self.is_server {
                let _ =
                    windows_sys::Win32::System::Pipes::DisconnectNamedPipe(self.handle as HANDLE);
            }
            let _ = CloseHandle(self.handle as HANDLE);
            let _ = CloseHandle(self.cancel_event as HANDLE);
            let _ = CloseHandle(self.read_event as HANDLE);
            let _ = CloseHandle(self.write_event as HANDLE);
        }
    }
}

/// Encodes a Rust UTF-8 string as a NUL-terminated UTF-16 buffer for Win32 wide APIs.
#[cfg(windows)]
pub fn to_wide_null(s: &str) -> Vec<u16> {
    use std::os::windows::ffi::OsStrExt;
    std::ffi::OsStr::new(s)
        .encode_wide()
        .chain(std::iter::once(0))
        .collect()
}
