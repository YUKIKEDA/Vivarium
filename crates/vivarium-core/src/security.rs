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
        AddAccessAllowedAce, GetLengthSid, GetTokenInformation, InitializeAcl,
        InitializeSecurityDescriptor, IsValidSid, SetSecurityDescriptorDacl, TokenUser,
        ACL_REVISION, SECURITY_ATTRIBUTES, SECURITY_DESCRIPTOR, TOKEN_QUERY, TOKEN_USER,
    };
    use windows_sys::Win32::System::Threading::{GetCurrentProcess, OpenProcessToken};

    use crate::error::CoreError;

    const _UNUSED_CONST: i32 = TRUSTEE_IS_SID;

    /// Owns buffers backing a `SECURITY_ATTRIBUTES` granting `GENERIC_ALL` only to the current user SID.
    pub struct CurrentUserSecurityAttributes {
        _token_user_buf: Vec<u8>,
        _acl_buf: Vec<u8>,
        _sd: Box<SECURITY_DESCRIPTOR>,
        sa: SECURITY_ATTRIBUTES,
    }

    // All pointed-to buffers are owned inside this struct and immutable after construction.
    unsafe impl Send for CurrentUserSecurityAttributes {}
    unsafe impl Sync for CurrentUserSecurityAttributes {}

    impl CurrentUserSecurityAttributes {
        /// Builds a `SECURITY_ATTRIBUTES` granting `GENERIC_ALL` exclusively to the current user SID.
        ///
        /// # Errors
        ///
        /// Returns [`CoreError::Io`] or [`CoreError::Unauthorized`] if token/SID queries fail.
        pub fn new() -> Result<Self, CoreError> {
            unsafe {
                let mut token: HANDLE = ptr::null_mut();
                if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) == 0 {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
                struct TokenGuard(HANDLE);
                impl Drop for TokenGuard {
                    fn drop(&mut self) {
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
                // sizeof(ACL) = 8, sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) = 8
                let acl_len = (8usize + 8usize + sid_len as usize + 3) & !3;
                let mut acl_buf = vec![0u8; acl_len];
                let acl_ptr = acl_buf.as_mut_ptr().cast();
                if InitializeAcl(acl_ptr, acl_len as u32, ACL_REVISION) == 0 {
                    return Err(CoreError::Io(std::io::Error::last_os_error()));
                }
                if AddAccessAllowedAce(acl_ptr, ACL_REVISION, GENERIC_ALL, sid) == 0 {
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

        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        let lstat_rc = unsafe { libc::lstat(c_path.as_ptr(), &mut st) };
        if lstat_rc != 0 {
            let err = std::io::Error::last_os_error();
            if err.raw_os_error() != Some(libc::ENOENT) {
                return Err(CoreError::Io(err));
            }
            if let Some(parent) = path.parent() {
                if !parent.as_os_str().is_empty() && !parent.exists() {
                    ensure_secure_dir_0700(parent)?;
                }
            }
            let mkdir_rc = unsafe { libc::mkdir(c_path.as_ptr(), 0o700) };
            if mkdir_rc != 0 {
                let mk_err = std::io::Error::last_os_error();
                if mk_err.raw_os_error() != Some(libc::EEXIST) {
                    return Err(CoreError::Io(mk_err));
                }
            }
            if unsafe { libc::lstat(c_path.as_ptr(), &mut st) } != 0 {
                return Err(CoreError::Io(std::io::Error::last_os_error()));
            }
        }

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
        let euid = unsafe { libc::geteuid() };
        if st.st_uid != euid {
            return Err(CoreError::Unauthorized(format!(
                "directory '{}' is owned by uid {}, expected {euid}",
                path.display(),
                st.st_uid
            )));
        }

        if unsafe { libc::chmod(c_path.as_ptr(), 0o700) } != 0 {
            return Err(CoreError::Io(std::io::Error::last_os_error()));
        }
        if unsafe { libc::lstat(c_path.as_ptr(), &mut st) } != 0 {
            return Err(CoreError::Io(std::io::Error::last_os_error()));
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
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::lstat(c_path.as_ptr(), &mut st) } != 0 {
            let err = std::io::Error::last_os_error();
            if err.raw_os_error() == Some(libc::ENOENT) {
                return Ok(());
            }
            return Err(CoreError::Io(err));
        }
        let ft = st.st_mode & libc::S_IFMT;
        if ft == libc::S_IFSOCK || ft == libc::S_IFLNK {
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

/// Ensures `path` exists with strict owner-only permissions on Unix (standard create on Windows).
pub fn ensure_private_directory(path: &Path) -> Result<(), CoreError> {
    #[cfg(unix)]
    {
        unix::ensure_secure_dir_0700(path)
    }
    #[cfg(windows)]
    {
        std::fs::create_dir_all(path)?;
        Ok(())
    }
}
