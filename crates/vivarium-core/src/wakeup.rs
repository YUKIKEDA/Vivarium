//! OS-waitable wakeup handle used by host UI/event loops to wait for queued Vivarium events.
//!
//! Backed by a manual-reset Win32 Event on Windows and a non-blocking, close-on-exec self-pipe
//! on Unix so callers can integrate readiness directly into `WaitForMultipleObjects`, `poll`, or
//! `epoll`/`kqueue`.

use std::time::Duration;

use crate::error::CoreError;

/// Cross-platform OS-waitable wakeup handle signaling when the host event queue is non-empty.
///
/// - On Windows, exposes a manual-reset Win32 Event `HANDLE`.
/// - On Unix (Linux & macOS), exposes the read end of a non-blocking self-pipe `fd`.
pub struct WakeupSignal {
    /// Manual-reset Win32 Event `HANDLE` stored as `usize` for `Send + Sync`.
    #[cfg(windows)]
    handle: usize,
    /// Non-blocking read descriptor exposed to callers via [`WakeupSignal::raw_handle`].
    #[cfg(unix)]
    read_fd: i32,
    /// Non-blocking write descriptor written with single wake bytes by [`WakeupSignal::signal`].
    #[cfg(unix)]
    write_fd: i32,
}

impl WakeupSignal {
    /// Creates an OS wakeup primitive initialized to the non-signaled state.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::Io`] if creating the Win32 Event or Unix pipe fails.
    pub fn new() -> Result<Self, CoreError> {
        #[cfg(windows)]
        {
            use windows_sys::Win32::System::Threading::CreateEventW;
            // Manual-reset (`bManualReset = 1`) matches level-triggered readiness: the signal
            // stays set until the host drains the queue and explicitly calls `clear()`.
            // SAFETY: Allocates an unnamed Event handle whose ownership transfers to `Self`.
            let h = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if h.is_null() {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
            Ok(Self { handle: h as usize })
        }
        #[cfg(unix)]
        {
            let mut fds = [0i32; 2];
            #[cfg(target_os = "linux")]
            {
                // Use atomic `pipe2` on Linux so `O_CLOEXEC`/`O_NONBLOCK` have no fork race window.
                // SAFETY: `fds` is a valid writable 2-element array for `pipe2(2)`.
                if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) } != 0
                {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
            }
            #[cfg(not(target_os = "linux"))]
            {
                // SAFETY: `fds` is a valid writable 2-element array for `pipe(2)`.
                if unsafe { libc::pipe(fds.as_mut_ptr()) } != 0 {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
                for fd in fds {
                    // SAFETY: `fd` is a valid open pipe descriptor returned by `pipe(2)`.
                    unsafe {
                        let flags = libc::fcntl(fd, libc::F_GETFL);
                        if flags >= 0 {
                            libc::fcntl(fd, libc::F_SETFL, flags | libc::O_NONBLOCK);
                        }
                        let fd_flags = libc::fcntl(fd, libc::F_GETFD);
                        if fd_flags >= 0 {
                            libc::fcntl(fd, libc::F_SETFD, fd_flags | libc::FD_CLOEXEC);
                        }
                    }
                }
            }
            Ok(Self {
                read_fd: fds[0],
                write_fd: fds[1],
            })
        }
    }

    /// Returns the raw OS handle (`HANDLE` on Windows, read `fd` on Unix).
    pub fn raw_handle(&self) -> usize {
        #[cfg(windows)]
        {
            self.handle
        }
        #[cfg(unix)]
        {
            self.read_fd as usize
        }
    }

    /// Marks the signal readable/set. Safe to call repeatedly.
    pub fn signal(&self) {
        #[cfg(windows)]
        // SAFETY: `self.handle` is a valid Event owned by `self` until `Drop`.
        unsafe {
            let _ = windows_sys::Win32::System::Threading::SetEvent(
                self.handle as windows_sys::Win32::Foundation::HANDLE,
            );
        }
        #[cfg(unix)]
        // SAFETY: `write_fd` is valid and non-blocking; `EAGAIN` when full simply means the
        // pipe is already readable and consumers will wake up.
        unsafe {
            let byte: u8 = 1;
            let _ = libc::write(self.write_fd, (&byte as *const u8).cast(), 1);
        }
    }

    /// Clears the signal when the protected queue becomes empty.
    pub fn clear(&self) {
        #[cfg(windows)]
        // SAFETY: `self.handle` is a valid Event owned by `self` until `Drop`.
        unsafe {
            let _ = windows_sys::Win32::System::Threading::ResetEvent(
                self.handle as windows_sys::Win32::Foundation::HANDLE,
            );
        }
        #[cfg(unix)]
        // Drain all buffered wake bytes until `read` returns `EAGAIN`/`<= 0` so the next `poll` blocks.
        // SAFETY: `read_fd` is valid and non-blocking; `buf` is a live writable stack buffer.
        unsafe {
            let mut buf = [0u8; 64];
            loop {
                let n = libc::read(self.read_fd, buf.as_mut_ptr().cast(), buf.len());
                if n > 0 {
                    continue;
                }
                if n < 0 && std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                break;
            }
        }
    }

    /// Blocks until the signal is set or `timeout` elapses. Returns `true` if signaled.
    pub fn wait(&self, timeout: Option<Duration>) -> bool {
        #[cfg(windows)]
        // SAFETY: `self.handle` is a valid Event owned by `self`.
        unsafe {
            use windows_sys::Win32::Foundation::WAIT_OBJECT_0;
            use windows_sys::Win32::System::Threading::{WaitForSingleObject, INFINITE};
            // Cap finite timeouts at `u32::MAX - 1` so they never accidentally become `INFINITE`.
            let ms = timeout
                .map(|d| d.as_millis().min(u32::MAX as u128 - 1) as u32)
                .unwrap_or(INFINITE);
            WaitForSingleObject(self.handle as windows_sys::Win32::Foundation::HANDLE, ms)
                == WAIT_OBJECT_0
        }
        #[cfg(unix)]
        // SAFETY: `pfd` points to a single initialized `pollfd` covering the live `read_fd`.
        unsafe {
            let deadline = timeout.map(|d| std::time::Instant::now() + d);
            loop {
                let timeout_ms = match deadline {
                    Some(dl) => {
                        let Some(rem) = dl.checked_duration_since(std::time::Instant::now()) else {
                            return false;
                        };
                        rem.as_millis().min(i32::MAX as u128) as i32
                    }
                    None => -1,
                };
                let mut pfd = libc::pollfd {
                    fd: self.read_fd,
                    events: libc::POLLIN,
                    revents: 0,
                };
                let rc = libc::poll(&mut pfd, 1, timeout_ms);
                if rc < 0 && std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                return rc > 0 && (pfd.revents & libc::POLLIN) != 0;
            }
        }
    }
}

impl Drop for WakeupSignal {
    fn drop(&mut self) {
        #[cfg(windows)]
        // SAFETY: Exclusive ownership on drop guarantees no further waits or signals occur.
        unsafe {
            let _ = windows_sys::Win32::Foundation::CloseHandle(
                self.handle as windows_sys::Win32::Foundation::HANDLE,
            );
        }
        #[cfg(unix)]
        // SAFETY: Exclusive ownership on drop guarantees both descriptors are valid and unshared.
        unsafe {
            let _ = libc::close(self.read_fd);
            let _ = libc::close(self.write_fd);
        }
    }
}
