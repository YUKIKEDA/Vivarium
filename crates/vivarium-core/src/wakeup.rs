use std::time::Duration;

use crate::error::CoreError;

/// Cross-platform OS-waitable wakeup handle signaling when the host event queue is non-empty.
///
/// - On Windows, exposes a manual-reset Win32 Event `HANDLE`.
/// - On Unix (Linux & macOS), exposes the read end of a non-blocking self-pipe `fd`.
pub struct WakeupSignal {
    #[cfg(windows)]
    handle: usize,
    #[cfg(unix)]
    read_fd: i32,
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
            let h = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if h.is_null() {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
            Ok(Self { handle: h as usize })
        }
        #[cfg(unix)]
        {
            let mut fds = [0i32; 2];
            if unsafe { libc::pipe(fds.as_mut_ptr()) } != 0 {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
            for fd in fds {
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
        unsafe {
            let _ = windows_sys::Win32::System::Threading::SetEvent(
                self.handle as windows_sys::Win32::Foundation::HANDLE,
            );
        }
        #[cfg(unix)]
        unsafe {
            let byte: u8 = 1;
            let _ = libc::write(self.write_fd, (&byte as *const u8).cast(), 1);
        }
    }

    /// Clears the signal when the protected queue becomes empty.
    pub fn clear(&self) {
        #[cfg(windows)]
        unsafe {
            let _ = windows_sys::Win32::System::Threading::ResetEvent(
                self.handle as windows_sys::Win32::Foundation::HANDLE,
            );
        }
        #[cfg(unix)]
        unsafe {
            let mut buf = [0u8; 64];
            loop {
                let n = libc::read(self.read_fd, buf.as_mut_ptr().cast(), buf.len());
                if n <= 0 {
                    break;
                }
            }
        }
    }

    /// Blocks until the signal is set or `timeout` elapses. Returns `true` if signaled.
    pub fn wait(&self, timeout: Option<Duration>) -> bool {
        #[cfg(windows)]
        unsafe {
            use windows_sys::Win32::Foundation::WAIT_OBJECT_0;
            use windows_sys::Win32::System::Threading::{WaitForSingleObject, INFINITE};
            let ms = timeout
                .map(|d| d.as_millis().min(u32::MAX as u128 - 1) as u32)
                .unwrap_or(INFINITE);
            WaitForSingleObject(self.handle as windows_sys::Win32::Foundation::HANDLE, ms)
                == WAIT_OBJECT_0
        }
        #[cfg(unix)]
        unsafe {
            let timeout_ms = timeout
                .map(|d| d.as_millis().min(i32::MAX as u128) as i32)
                .unwrap_or(-1);
            let mut pfd = libc::pollfd {
                fd: self.read_fd,
                events: libc::POLLIN,
                revents: 0,
            };
            let rc = libc::poll(&mut pfd, 1, timeout_ms);
            rc > 0 && (pfd.revents & libc::POLLIN) != 0
        }
    }
}

impl Drop for WakeupSignal {
    fn drop(&mut self) {
        #[cfg(windows)]
        unsafe {
            let _ = windows_sys::Win32::Foundation::CloseHandle(
                self.handle as windows_sys::Win32::Foundation::HANDLE,
            );
        }
        #[cfg(unix)]
        unsafe {
            let _ = libc::close(self.read_fd);
            let _ = libc::close(self.write_fd);
        }
    }
}
