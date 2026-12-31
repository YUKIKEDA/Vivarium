//! Cryptographic token helpers, path-segment sanitization, and OS IPC security primitives.
//!
//! On Windows, restricts Named Pipes and shared-memory mappings to the current user SID via an
//! explicit DACL. On Unix, enforces non-symlink `0o700` directories owned by `geteuid()` and safe
//! socket-only unlinking.

use std::path::Path;

use crate::error::CoreError;

/// Generates a 256-bit random lowercase hex authentication token.
pub fn generate_token_hex() -> Result<String, CoreError> {
    let mut bytes = [0u8; 32];
    getrandom::getrandom(&mut bytes)
        .map_err(|e| CoreError::Io(std::io::Error::other(format!("getrandom failed: {e}"))))?;
    Ok(to_hex(&bytes))
}

/// Generates a 128-bit random lowercase hex capability identifier.
pub fn generate_capability_id() -> Result<String, CoreError> {
    let mut bytes = [0u8; 16];
    getrandom::getrandom(&mut bytes)
        .map_err(|e| CoreError::Io(std::io::Error::other(format!("getrandom failed: {e}"))))?;
    Ok(to_hex(&bytes))
}

/// Constant-time comparison of two authentication tokens.
pub fn constant_time_eq(expected: &str, actual: &str) -> bool {
    if expected.is_empty() || actual.is_empty() {
        return false;
    }
    let a = expected.as_bytes();
    let b = actual.as_bytes();
    let max_len = a.len().max(b.len());
    let mut diff = a.len() ^ b.len();
    for i in 0..max_len {
        let ba = a.get(i).copied().unwrap_or(0);
        let bb = b.get(i).copied().unwrap_or(0);
        // Volatile read prevents dead-store/branch short-circuit optimizations.
        let xor = usize::from(ba ^ bb);
        // SAFETY: `&diff` points to a live, aligned, initialized local `usize` on the stack.
        diff = unsafe { std::ptr::read_volatile(&diff) } | xor;
    }
    diff == 0
}

/// Returns the current OS username sanitized for directory names.
pub fn current_username() -> String {
    #[cfg(windows)]
    {
        std::env::var("USERNAME")
            .ok()
            .filter(|s| !s.is_empty())
            .map(|s| sanitize_segment(&s))
            .unwrap_or_else(|| "user".to_string())
    }
    #[cfg(unix)]
    {
        std::env::var("USER")
            .ok()
            .filter(|s| !s.is_empty())
            .map(|s| sanitize_segment(&s))
            // SAFETY: `geteuid` takes no pointers, has no preconditions, and never fails.
            .unwrap_or_else(|| format!("uid-{}", unsafe { libc::geteuid() }))
    }
}

/// Replaces characters unsafe for path segments with `_`.
pub fn sanitize_segment(raw: &str) -> String {
    raw.chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.') {
                c
            } else {
                '_'
            }
        })
        .collect()
}

/// Encodes raw bytes as lowercase hexadecimal text.
pub fn to_hex(bytes: &[u8]) -> String {
    /// Lowercase ASCII hexadecimal lookup table indexed by 4-bit nibble.
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0x0f) as usize] as char);
    }
    out
}

/// Windows DACL security helpers restricting IPC pipes and mappings to the current user SID.
#[cfg(windows)]
pub mod win {
    use std::ptr;

    use windows_sys::Win32::Foundation::{CloseHandle, GENERIC_ALL, HANDLE};
    use windows_sys::Win32::Security::Authorization::TRUSTEE_IS_SID;
    use windows_sys::Win32::Security::{
        AddAccessAllowedAceEx, GetLengthSid, GetTokenInformation, InitializeAcl,
        InitializeSecurityDescriptor, IsValidSid, SetSecurityDescriptorDacl, TokenUser,
        ACL_REVISION, SECURITY_ATTRIBUTES, SECURITY_DESCRIPTOR, TOKEN_QUERY, TOKEN_USER,
    };
    use windows_sys::Win32::System::Threading::{GetCurrentProcess, OpenProcessToken};

    use crate::error::CoreError;

    /// Compile-time reference confirming `TRUSTEE_IS_SID` is imported from `windows-sys`.
    const _UNUSED_CONST: i32 = TRUSTEE_IS_SID;

    /// Owns buffers backing a `SECURITY_ATTRIBUTES` granting `GENERIC_ALL` only to the current user SID.
    pub struct CurrentUserSecurityAttributes {
        /// Backing buffer for `TOKEN_USER` holding the SID referenced by `_acl_buf`.
        _token_user_buf: Vec<u8>,
        /// Backing buffer for the initialized Win32 `ACL`, DWORD-aligned via `Vec<u32>`.
        _acl_buf: Vec<u32>,
        /// Heap-pinned `SECURITY_DESCRIPTOR` pointed to by `sa.lpSecurityDescriptor`.
        _sd: Box<SECURITY_DESCRIPTOR>,
        /// Win32 attributes struct passed directly to `CreateNamedPipeW` / `CreateFileMappingW`.
        sa: SECURITY_ATTRIBUTES,
    }

    // SAFETY: All pointed-to buffers (`_token_user_buf`, `_acl_buf`, `_sd`) are heap-allocated,
    // owned exclusively by this struct, never relocated after construction, and treated as immutable
    // through `as_ptr()`.
    unsafe impl Send for CurrentUserSecurityAttributes {}
    // SAFETY: Same ownership and immutability invariant as `Send`; Win32 reads the descriptor
    // without mutating it.
    unsafe impl Sync for CurrentUserSecurityAttributes {}

    impl CurrentUserSecurityAttributes {
        /// Builds a `SECURITY_ATTRIBUTES` granting `GENERIC_ALL` exclusively to the current user SID.
        ///
        /// # Errors
        ///
        /// Returns [`CoreError::Io`] or [`CoreError::Unauthorized`] if token/SID queries fail.
        pub fn new() -> Result<Self, CoreError> {
            Self::new_with_ace_flags(0)
        }

        /// Builds a `SECURITY_ATTRIBUTES` with explicit ACE inheritance flags for the current user SID.
        ///
        /// # Errors
        ///
        /// Returns [`CoreError::Io`] or [`CoreError::Unauthorized`] if token/SID queries fail.
        pub fn new_with_ace_flags(ace_flags: u8) -> Result<Self, CoreError> {
            // SAFETY: Win32 handles returned by `OpenProcessToken` are closed via `TokenGuard`;
            // buffers are sized from `GetTokenInformation`/`GetLengthSid` and 4-byte aligned for
            // `ACL` initialization; `sd` is boxed so its address remains stable inside `sa`.
            unsafe {
                let mut token: HANDLE = ptr::null_mut();
                if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) == 0 {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
                /// RAII wrapper ensuring the process token handle is closed on every exit path.
                struct TokenGuard(
                    /// Owned Win32 token handle returned by `OpenProcessToken`.
                    HANDLE,
                );
                impl Drop for TokenGuard {
                    fn drop(&mut self) {
                        // SAFETY: `self.0` is an open handle exclusively owned by this guard.
                        unsafe {
                            let _ = CloseHandle(self.0);
                        }
                    }
                }
                let _guard = TokenGuard(token);

                let mut needed = 0u32;
                let _ = GetTokenInformation(token, TokenUser, ptr::null_mut(), 0, &mut needed);
                if needed == 0 {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
                let mut token_user_buf = vec![0u8; needed as usize];
                if GetTokenInformation(
                    token,
                    TokenUser,
                    token_user_buf.as_mut_ptr().cast(),
                    needed,
                    &mut needed,
                ) == 0
                {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }

                let token_user = &*token_user_buf.as_ptr().cast::<TOKEN_USER>();
                let sid = token_user.User.Sid;
                if IsValidSid(sid) == 0 {
                    return Err(CoreError::Unauthorized(
                        "process token returned invalid user SID".to_string(),
                    ));
                }
                let sid_len = GetLengthSid(sid);
                // sizeof(ACL) = 8, sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) = 8; round up to DWORD boundary.
                let acl_len = (8usize + 8usize + sid_len as usize + 3) & !3;
                let mut acl_buf = vec![0u32; acl_len / 4];
                let acl_ptr = acl_buf.as_mut_ptr().cast();
                if InitializeAcl(acl_ptr, acl_len as u32, ACL_REVISION) == 0 {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
                if AddAccessAllowedAceEx(
                    acl_ptr,
                    ACL_REVISION,
                    u32::from(ace_flags),
                    GENERIC_ALL,
                    sid,
                ) == 0
                {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }

                let mut sd = Box::new(std::mem::zeroed::<SECURITY_DESCRIPTOR>());
                // SECURITY_DESCRIPTOR_REVISION == 1
                if InitializeSecurityDescriptor(std::ptr::from_mut(sd.as_mut()).cast(), 1) == 0 {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
                if SetSecurityDescriptorDacl(std::ptr::from_mut(sd.as_mut()).cast(), 1, acl_ptr, 0)
                    == 0
                {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }

                let sa = SECURITY_ATTRIBUTES {
                    nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
                    lpSecurityDescriptor: std::ptr::from_mut(sd.as_mut()).cast(),
                    bInheritHandle: 0,
                };

                Ok(Self {
                    _token_user_buf: token_user_buf,
                    _acl_buf: acl_buf,
                    _sd: sd,
                    sa,
                })
            }
        }

        /// Returns a borrowed pointer valid for the lifetime of `self`.
        pub fn as_ptr(&self) -> *const SECURITY_ATTRIBUTES {
            &self.sa
        }

        /// Returns a borrowed pointer to the underlying `SECURITY_DESCRIPTOR`.
        pub fn security_descriptor_ptr(&self) -> *mut std::ffi::c_void {
            self.sa.lpSecurityDescriptor
        }
    }
}

/// Unix filesystem ownership and permission checks (`0o700`, non-symlink).
#[cfg(unix)]
pub mod unix {
    use std::ffi::CString;
    use std::os::unix::ffi::OsStrExt;
    use std::path::Path;

    use crate::error::CoreError;

    /// Ensures `path` exists, is not a symlink, is owned by `geteuid()`, and has mode `0700`.
    pub fn ensure_secure_dir_0700(path: &Path) -> Result<(), CoreError> {
        if path.as_os_str().is_empty() {
            return Err(CoreError::InvalidArgument(
                "directory path must not be empty".to_string(),
            ));
        }

        let c_path = CString::new(path.as_os_str().as_bytes())
            .map_err(|_| CoreError::InvalidArgument("directory path contains NUL".to_string()))?;

        // SAFETY: `libc::stat` is a C POD struct valid when zero-initialized.
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        // SAFETY: `c_path` is NUL-terminated and `st` is a valid writable `libc::stat`.
        let lstat_rc = unsafe { libc::lstat(c_path.as_ptr(), &mut st) };
        if lstat_rc != 0 {
            let err = std::io::Error::last_os_error();
            if err.raw_os_error() != Some(libc::ENOENT) {
                return Err(CoreError::Io(err));
            }
            if let Some(parent) = path.parent() {
                if !parent.as_os_str().is_empty() && !parent.exists() {
                    use std::os::unix::fs::DirBuilderExt;
                    // Create only missing parent directories with 0700 without modifying any
                    // pre-existing parent directory permissions (such as `/tmp` or `/dev/shm`).
                    let mut builder = std::fs::DirBuilder::new();
                    builder.recursive(true).mode(0o700);
                    builder.create(parent)?;
                }
            }
            // SAFETY: `c_path` is a valid NUL-terminated path string.
            let mkdir_rc = unsafe { libc::mkdir(c_path.as_ptr(), 0o700) };
            if mkdir_rc != 0 {
                let mk_err = std::io::Error::last_os_error();
                // Tolerate races where another host instance created the directory concurrently.
                if mk_err.raw_os_error() != Some(libc::EEXIST) {
                    return Err(CoreError::Io(mk_err));
                }
            }
            // SAFETY: `c_path` is NUL-terminated and `st` is a valid writable `libc::stat`.
            if unsafe { libc::lstat(c_path.as_ptr(), &mut st) } != 0 {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
        }

        // Use `lstat` results so symlinks targeting other users' directories are always rejected.
        let file_type = st.st_mode & libc::S_IFMT;
        if file_type == libc::S_IFLNK {
            return Err(CoreError::Unauthorized(format!(
                "refusing symlink directory '{}'",
                path.display()
            )));
        }
        if file_type != libc::S_IFDIR {
            return Err(CoreError::Unauthorized(format!(
                "expected directory at '{}'",
                path.display()
            )));
        }
        // SAFETY: `geteuid` takes no pointers and cannot fail.
        let euid = unsafe { libc::geteuid() };
        if st.st_uid != euid {
            return Err(CoreError::Unauthorized(format!(
                "directory '{}' is owned by uid {}, expected {euid}",
                path.display(),
                st.st_uid
            )));
        }

        // Re-apply 0700 on Vivarium leaf dirs only; refuse to strip sticky bits from shared dirs.
        if (st.st_mode & 0o777) != 0o700 {
            if (st.st_mode & libc::S_ISVTX) != 0 || path == Path::new("/") {
                return Err(CoreError::Unauthorized(format!(
                    "refusing to modify permissions on shared/sticky directory '{}'",
                    path.display()
                )));
            }
            // SAFETY: `c_path` is a valid NUL-terminated path string verified to be an owned leaf dir.
            if unsafe { libc::chmod(c_path.as_ptr(), 0o700) } != 0 {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
            // SAFETY: `c_path` is NUL-terminated and `st` is a valid writable `libc::stat`.
            if unsafe { libc::lstat(c_path.as_ptr(), &mut st) } != 0 {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
        }
        if (st.st_mode & 0o777) != 0o700 {
            return Err(CoreError::Unauthorized(format!(
                "directory '{}' mode is {:o}, expected 0700",
                path.display(),
                st.st_mode & 0o777
            )));
        }
        Ok(())
    }

    /// Removes an existing Unix socket or broken symlink at `path`, rejecting regular files/dirs.
    pub fn delete_socket_or_broken_symlink(path: &Path) -> Result<(), CoreError> {
        let c_path = CString::new(path.as_os_str().as_bytes())
            .map_err(|_| CoreError::InvalidArgument("socket path contains NUL".to_string()))?;
        // SAFETY: `libc::stat` is a C POD struct valid when zero-initialized.
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        // SAFETY: `c_path` is NUL-terminated and `st` is a valid writable `libc::stat`.
        if unsafe { libc::lstat(c_path.as_ptr(), &mut st) } != 0 {
            let err = std::io::Error::last_os_error();
            if err.raw_os_error() == Some(libc::ENOENT) {
                return Ok(());
            }
            return Err(CoreError::Io(err));
        }
        let ft = st.st_mode & libc::S_IFMT;
        if ft == libc::S_IFSOCK || ft == libc::S_IFLNK {
            // SAFETY: `c_path` is a valid NUL-terminated path string verified to be a socket or symlink.
            if unsafe { libc::unlink(c_path.as_ptr()) } != 0 {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
            return Ok(());
        }
        Err(CoreError::Unauthorized(format!(
            "refusing to unlink non-socket path '{}'",
            path.display()
        )))
    }
}

/// Ensures `path` exists with strict owner-only permissions on both Unix and Windows.
pub fn ensure_private_directory(path: &Path) -> Result<(), CoreError> {
    #[cfg(unix)]
    {
        unix::ensure_secure_dir_0700(path)
    }
    #[cfg(windows)]
    {
        use std::os::windows::ffi::OsStrExt;
        use windows_sys::Win32::Foundation::{
            CloseHandle, GetLastError, ERROR_ALREADY_EXISTS, INVALID_HANDLE_VALUE,
        };
        use windows_sys::Win32::Security::{
            SetKernelObjectSecurity, CONTAINER_INHERIT_ACE, DACL_SECURITY_INFORMATION,
            OBJECT_INHERIT_ACE, PROTECTED_DACL_SECURITY_INFORMATION,
        };
        use windows_sys::Win32::Storage::FileSystem::{
            CreateDirectoryW, CreateFileW, GetFileInformationByHandle, BY_HANDLE_FILE_INFORMATION,
            FILE_ATTRIBUTE_DIRECTORY, FILE_ATTRIBUTE_REPARSE_POINT, FILE_FLAG_BACKUP_SEMANTICS,
            FILE_FLAG_OPEN_REPARSE_POINT, FILE_SHARE_DELETE, FILE_SHARE_READ, FILE_SHARE_WRITE,
            OPEN_EXISTING, READ_CONTROL, WRITE_DAC,
        };

        if path.as_os_str().is_empty() {
            return Err(CoreError::InvalidArgument(
                "directory path must not be empty".to_string(),
            ));
        }
        if let Some(parent) = path.parent() {
            if !parent.as_os_str().is_empty() {
                std::fs::create_dir_all(parent)?;
            }
        }
        let sa = win::CurrentUserSecurityAttributes::new_with_ace_flags(
            (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) as u8,
        )?;
        let wide: Vec<u16> = path
            .as_os_str()
            .encode_wide()
            .chain(std::iter::once(0))
            .collect();
        // SAFETY: `wide` is NUL-terminated UTF-16 and `sa` owns a valid security descriptor.
        if unsafe { CreateDirectoryW(wide.as_ptr(), sa.as_ptr()) } == 0 {
            // SAFETY: Reads the calling thread's Win32 error code immediately after failure.
            let err = unsafe { GetLastError() };
            if err != ERROR_ALREADY_EXISTS {
                return Err(CoreError::Io(std::io::Error::from_raw_os_error(err as i32)));
            }
        }
        // Open without following reparse points and apply the protected DACL directly to the
        // verified handle to eliminate path-based symlink TOCTOU races.
        // SAFETY: `wide` is NUL-terminated UTF-16; returned handle is closed unconditionally below.
        let handle = unsafe {
            CreateFileW(
                wide.as_ptr(),
                READ_CONTROL | WRITE_DAC,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                std::ptr::null(),
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                std::ptr::null_mut(),
            )
        };
        if handle == INVALID_HANDLE_VALUE {
            return Err(CoreError::Io(std::io::Error::last_os_error()));
        }
        // SAFETY: `info` is valid when zeroed and `handle` is an open directory handle.
        let mut info: BY_HANDLE_FILE_INFORMATION = unsafe { std::mem::zeroed() };
        // SAFETY: `handle` and `info` are valid for this query.
        let info_ok = unsafe { GetFileInformationByHandle(handle, &mut info) };
        if info_ok == 0 {
            let err = std::io::Error::last_os_error();
            // SAFETY: `handle` is exclusively owned by this function.
            unsafe {
                let _ = CloseHandle(handle);
            }
            return Err(CoreError::Io(err));
        }
        if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0
            || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
        {
            // SAFETY: `handle` is exclusively owned by this function.
            unsafe {
                let _ = CloseHandle(handle);
            }
            return Err(CoreError::Unauthorized(format!(
                "refusing non-directory or reparse-point path '{}'",
                path.display()
            )));
        }
        // SAFETY: `handle` is verified to be a non-reparse directory and `sa` outlives the call.
        let sec_ok = unsafe {
            SetKernelObjectSecurity(
                handle,
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                sa.security_descriptor_ptr(),
            )
        };
        let sec_err = if sec_ok == 0 {
            Some(std::io::Error::last_os_error())
        } else {
            None
        };
        // SAFETY: `handle` is exclusively owned by this function.
        unsafe {
            let _ = CloseHandle(handle);
        }
        if let Some(err) = sec_err {
            return Err(CoreError::Io(err));
        }
        Ok(())
    }
}
