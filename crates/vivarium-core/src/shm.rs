//! Shared-memory arena, pinned buffer views, and in-process DLPack export.
//!
//! Host and guest processes exchange zero-copy buffers described by [`BlobRef`] and
//! [`TensorRef`]. On Windows, each region is a pagefile-backed named file mapping guarded by
//! a current-user DACL (`Local\vivarium_shm_<pid>_<lease_id>`); on Unix, each region is an
//! `O_CREAT | O_EXCL | O_NOFOLLOW` file (`0o600`) inside a `0o700` directory, mapped with
//! `MAP_SHARED` and unlinked when dropped.
//!
//! [`ShmArena`] tracks per-session ownership and byte quotas, while [`ShmPin`] holds an
//! `Arc` to the underlying `MappedRegion` so active host pointers and exported
//! [`DlManagedTensor`]s stay valid even after a lease is released or a session disconnects.

use std::collections::{HashMap, HashSet, VecDeque};
use std::ffi::c_void;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};

use serde::{Deserialize, Serialize};

use crate::error::CoreError;
use crate::security;

/// DLPack-aligned tensor scalar data types.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum DType {
    /// 1-byte boolean (`kDLBool`, 8 bits).
    Bool,
    /// Signed 8-bit integer (`kDLInt`, 8 bits).
    I8,
    /// Signed 16-bit integer (`kDLInt`, 16 bits).
    I16,
    /// Signed 32-bit integer (`kDLInt`, 32 bits).
    I32,
    /// Signed 64-bit integer (`kDLInt`, 64 bits).
    I64,
    /// Unsigned 8-bit integer (`kDLUInt`, 8 bits).
    U8,
    /// Unsigned 16-bit integer (`kDLUInt`, 16 bits).
    U16,
    /// Unsigned 32-bit integer (`kDLUInt`, 32 bits).
    U32,
    /// Unsigned 64-bit integer (`kDLUInt`, 64 bits).
    U64,
    /// IEEE 754 binary16 float (`kDLFloat`, 16 bits).
    F16,
    /// Brain floating-point 16 (`kDLBfloat`, 16 bits).
    Bf16,
    /// IEEE 754 binary32 float (`kDLFloat`, 32 bits).
    F32,
    /// IEEE 754 binary64 float (`kDLFloat`, 64 bits).
    F64,
}

impl DType {
    /// Parses a canonical wire dtype name (for example `"f32"` or `"i64"`).
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidArgument`] for unrecognized dtype strings.
    pub fn parse(raw: &str) -> Result<Self, CoreError> {
        match raw {
            "bool" => Ok(Self::Bool),
            "i8" => Ok(Self::I8),
            "i16" => Ok(Self::I16),
            "i32" => Ok(Self::I32),
            "i64" => Ok(Self::I64),
            "u8" => Ok(Self::U8),
            "u16" => Ok(Self::U16),
            "u32" => Ok(Self::U32),
            "u64" => Ok(Self::U64),
            "f16" => Ok(Self::F16),
            "bf16" => Ok(Self::Bf16),
            "f32" => Ok(Self::F32),
            "f64" => Ok(Self::F64),
            other => Err(CoreError::InvalidArgument(format!(
                "unsupported tensor dtype '{other}'"
            ))),
        }
    }

    /// Returns the canonical lowercase wire string for this dtype.
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Bool => "bool",
            Self::I8 => "i8",
            Self::I16 => "i16",
            Self::I32 => "i32",
            Self::I64 => "i64",
            Self::U8 => "u8",
            Self::U16 => "u16",
            Self::U32 => "u32",
            Self::U64 => "u64",
            Self::F16 => "f16",
            Self::Bf16 => "bf16",
            Self::F32 => "f32",
            Self::F64 => "f64",
        }
    }

    /// Returns the size in bytes of one scalar element.
    pub const fn byte_size(self) -> usize {
        match self {
            Self::Bool | Self::I8 | Self::U8 => 1,
            Self::I16 | Self::U16 | Self::F16 | Self::Bf16 => 2,
            Self::I32 | Self::U32 | Self::F32 => 4,
            Self::I64 | Self::U64 | Self::F64 => 8,
        }
    }

    /// Returns DLPack `(type_code, bits)`.
    pub const fn dlpack_code_and_bits(self) -> (u8, u8) {
        // kDLInt=0, kDLUInt=1, kDLFloat=2, kDLBfloat=4, kDLBool=6
        match self {
            Self::I8 => (0, 8),
            Self::I16 => (0, 16),
            Self::I32 => (0, 32),
            Self::I64 => (0, 64),
            Self::U8 => (1, 8),
            Self::U16 => (1, 16),
            Self::U32 => (1, 32),
            Self::U64 => (1, 64),
            Self::F16 => (2, 16),
            Self::F32 => (2, 32),
            Self::F64 => (2, 64),
            Self::Bf16 => (4, 16),
            Self::Bool => (6, 8),
        }
    }
}

/// Wire descriptor for an arbitrary zero-copy shared-memory byte buffer.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct BlobRef {
    /// Unique lease identifier managed by [`ShmArena`].
    pub lease_id: String,
    /// Backing mapping kind (`"win_named"` on Windows, `"file"` on Unix).
    pub map_kind: String,
    /// Windows named-section identifier or Unix backing file path.
    pub map_path: String,
    /// Byte offset from the start of the backing mapping.
    pub offset_bytes: u64,
    /// Logical byte length of the exposed region.
    pub byte_length: u64,
    /// `true` when guests should treat the mapping as read-only.
    pub read_only: bool,
    /// `true` when owned by a guest session (auto-released on disconnect).
    #[serde(default)]
    pub session_owned: bool,
}

/// Wire descriptor for a DLPack-aligned N-dimensional shared-memory tensor.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TensorRef {
    /// Underlying byte buffer descriptor.
    pub blob: BlobRef,
    /// Scalar element type.
    pub dtype: DType,
    /// Row-major dimension extents.
    pub shape: Vec<i64>,
    /// Stride in bytes along each dimension.
    pub byte_strides: Vec<i64>,
}

/// C-compatible DLPack `DLDevice`.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct DlDevice {
    /// DLPack device type code (`1` for CPU).
    pub device_type: i32,
    /// Zero-based device index (`0` for CPU memory).
    pub device_id: i32,
}

/// C-compatible DLPack `DLDataType`.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct DlDataType {
    /// DLPack scalar type code.
    pub code: u8,
    /// Bit width per lane.
    pub bits: u8,
    /// Number of SIMD lanes (`1` for scalar).
    pub lanes: u16,
}

/// C-compatible DLPack `DLTensor`.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct DlTensor {
    /// Base pointer to pinned shared memory.
    pub data: *mut c_void,
    /// Memory device descriptor.
    pub device: DlDevice,
    /// Tensor rank (number of dimensions).
    pub ndim: i32,
    /// Element dtype descriptor.
    pub dtype: DlDataType,
    /// Owned array of `ndim` extents.
    pub shape: *mut i64,
    /// Owned array of `ndim` element strides (not bytes).
    pub strides: *mut i64,
    /// Byte offset relative to `data`.
    pub byte_offset: u64,
}

/// C-compatible DLPack `DLManagedTensor`.
#[repr(C)]
pub struct DlManagedTensor {
    /// Tensor metadata view valid until [`Self::deleter`] runs.
    pub dl_tensor: DlTensor,
    /// Opaque ownership context holding the backing [`ShmPin`].
    pub manager_ctx: *mut c_void,
    /// Release callback freeing the metadata arrays and dropping the [`ShmPin`].
    pub deleter: Option<unsafe extern "C" fn(*mut DlManagedTensor)>,
}

/// Heap-allocated context keeping a DLPack export's backing memory and metadata alive.
struct DlPackContext {
    /// Pin preventing the [`MappedRegion`] from unmapping while the consumer holds the tensor.
    _pin: ShmPin,
    /// Owned copy of the tensor shape extents referenced by [`DlTensor::shape`].
    _shape: Box<[i64]>,
    /// Owned copy of the element-unit strides referenced by [`DlTensor::strides`].
    _strides: Box<[i64]>,
}

/// DLPack release callback invoked by the consumer once it is done reading the tensor.
///
/// Drops [`DlPackContext`] (releasing the [`ShmPin`] and metadata slices) before freeing
/// the outer [`DlManagedTensor`] shell so no field outlives its owning allocation.
unsafe extern "C" fn dlpack_deleter(managed: *mut DlManagedTensor) {
    if managed.is_null() {
        return;
    }
    // SAFETY: The DLPack contract guarantees `managed` was allocated by `Box::into_raw` in
    // `ShmArena::export_dlpack`, its `manager_ctx` (when non-null) came from
    // `Box::into_raw(Box::new(DlPackContext { .. }))`, and this deleter is called at most once.
    unsafe {
        let ctx_ptr = (*managed).manager_ctx.cast::<DlPackContext>();
        if !ctx_ptr.is_null() {
            drop(Box::from_raw(ctx_ptr));
        }
        drop(Box::from_raw(managed));
    }
}

/// OS-backed virtual memory mapping owned by one or more [`ShmPin`] / lease references.
struct MappedRegion {
    /// Base virtual address of the read/write shared mapping in the host process.
    ptr: *mut u8,
    /// Actual OS mapping size in bytes (always `>= 1` because 0-byte mappings are invalid).
    mapped_len: usize,
    /// Logical byte length requested by the caller (may be `0`); used for quotas and bounds checks.
    logical_len: usize,
    /// Raw Win32 section handle returned by `CreateFileMappingW`, closed in [`Drop`].
    #[cfg(windows)]
    mapping_handle: usize,
    /// Backing file path unlinked in [`Drop`] once unmapped (cleared after removal).
    #[cfg(unix)]
    file_path: Option<PathBuf>,
}

// SAFETY: `MappedRegion` owns an OS shared-memory mapping whose address range stays valid
// until `Drop` runs after the final `Arc` reference is released. Moving or sharing the
// descriptor across threads does not alias mutable Rust references on its own; callers
// must uphold synchronization when obtaining slices via `ShmPin::as_slice` / `as_mut_slice`.
unsafe impl Send for MappedRegion {}
// SAFETY: See `Send` impl above; shared access to `MappedRegion` only exposes immutable
// metadata and raw pointer retrieval, requiring `unsafe` to dereference the mapped bytes.
unsafe impl Sync for MappedRegion {}

impl MappedRegion {
    /// Allocates and maps a new zero-initialized shared-memory region for `lease_id`.
    ///
    /// Returns `(region, map_kind, map_path)` where `map_kind` is `"win_named"` on Windows
    /// and `"file"` on Unix.
    fn allocate(
        lease_id: &str,
        byte_len: usize,
        shm_dir: Option<&PathBuf>,
    ) -> Result<(Self, String, String), CoreError> {
        // OS mapping APIs reject zero-length sections/files, so allocate at least one byte
        // while keeping `logical_len` as the caller-visible size for bounds and quota checks.
        let mapped_len = byte_len.max(1);
        #[cfg(windows)]
        {
            let _ = shm_dir;
            use windows_sys::Win32::Foundation::{CloseHandle, INVALID_HANDLE_VALUE};
            use windows_sys::Win32::System::Memory::{
                CreateFileMappingW, MapViewOfFile, FILE_MAP_ALL_ACCESS, PAGE_READWRITE,
            };
            // Restrict the named section to the current user SID to block cross-user access.
            let sa = security::win::CurrentUserSecurityAttributes::new()?;
            let name = format!(r"Local\vivarium_shm_{}_{lease_id}", std::process::id());
            let wide = crate::transport::to_wide_null(&name);
            let hi = ((mapped_len as u64) >> 32) as u32;
            let lo = (mapped_len as u64) as u32;
            // SAFETY: `INVALID_HANDLE_VALUE` requests a pagefile-backed mapping; `sa` and
            // `wide` remain alive and valid for the duration of the Win32 call.
            let handle = unsafe {
                CreateFileMappingW(
                    INVALID_HANDLE_VALUE,
                    sa.as_ptr(),
                    PAGE_READWRITE,
                    hi,
                    lo,
                    wide.as_ptr(),
                )
            };
            if handle.is_null() {
                return Err(CoreError::SharedMemory(format!(
                    "CreateFileMappingW failed: {}",
                    std::io::Error::last_os_error()
                )));
            }
            // SAFETY: `handle` is a valid non-null section handle created with PAGE_READWRITE
            // and size `mapped_len`.
            let view = unsafe { MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, mapped_len) };
            if view.Value.is_null() {
                let err = std::io::Error::last_os_error();
                // SAFETY: `handle` is owned exclusively here and must not leak on error.
                unsafe {
                    let _ = CloseHandle(handle);
                }
                return Err(CoreError::SharedMemory(format!(
                    "MapViewOfFile failed: {err}"
                )));
            }
            let ptr = view.Value.cast::<u8>();
            // Explicitly zero the newly mapped view before returning it to host/guest code.
            // SAFETY: `ptr` is uniquely owned and writable for `mapped_len` bytes.
            unsafe {
                std::ptr::write_bytes(ptr, 0, mapped_len);
            }
            Ok((
                Self {
                    ptr,
                    mapped_len,
                    logical_len: byte_len,
                    mapping_handle: handle as usize,
                },
                "win_named".to_string(),
                name,
            ))
        }
        #[cfg(unix)]
        {
            use std::ffi::CString;
            use std::os::unix::ffi::OsStrExt;
            let dir = match shm_dir {
                Some(d) => {
                    security::unix::ensure_secure_dir_0700(d)?;
                    d.clone()
                }
                None => default_unix_shm_dir()?,
            };
            let start_time = crate::discovery::process_start_time(std::process::id()).unwrap_or(0);
            let path = dir.join(format!(
                "shm_{}_{start_time}_{lease_id}.bin",
                std::process::id()
            ));
            let c_path = CString::new(path.as_os_str().as_bytes())
                .map_err(|_| CoreError::SharedMemory("SHM path contains NUL".to_string()))?;
            let file_len = libc::off_t::try_from(mapped_len).map_err(|_| {
                CoreError::SharedMemory("SHM mapping length overflows off_t".to_string())
            })?;
            // Use O_EXCL | O_NOFOLLOW with 0o600 to prevent symlink traversal and pre-created
            // file hijacking inside the shared-memory directory.
            // SAFETY: `c_path` is a valid NUL-terminated path string.
            let fd = unsafe {
                libc::open(
                    c_path.as_ptr(),
                    libc::O_RDWR | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW,
                    0o600 as libc::c_uint,
                )
            };
            if fd < 0 {
                return Err(CoreError::SharedMemory(format!(
                    "open({}) failed: {}",
                    path.display(),
                    std::io::Error::last_os_error()
                )));
            }
            // Extend the newly created sparse file so `mmap` covers `mapped_len` bytes without
            // causing SIGBUS on access (POSIX also guarantees zero-filled pages).
            // SAFETY: `fd` is a valid open writable file descriptor.
            if unsafe { libc::ftruncate(fd, file_len) } != 0 {
                let err = std::io::Error::last_os_error();
                // SAFETY: `fd` and `c_path` are valid; clean up both on failure.
                unsafe {
                    libc::close(fd);
                    libc::unlink(c_path.as_ptr());
                }
                return Err(CoreError::SharedMemory(format!("ftruncate failed: {err}")));
            }
            // SAFETY: `fd` is backed by a regular file of length `mapped_len`; MAP_SHARED
            // propagates writes to guest processes opening the same backing path.
            let ptr = unsafe {
                libc::mmap(
                    std::ptr::null_mut(),
                    mapped_len,
                    libc::PROT_READ | libc::PROT_WRITE,
                    libc::MAP_SHARED,
                    fd,
                    0,
                )
            };
            // The mapping keeps an internal kernel reference to the inode, so closing `fd`
            // now avoids exhausting descriptor limits for large lease counts.
            // SAFETY: `fd` is open and no longer needed after `mmap`.
            unsafe {
                libc::close(fd);
            }
            if ptr == libc::MAP_FAILED {
                let err = std::io::Error::last_os_error();
                // SAFETY: `c_path` is a valid NUL-terminated path created by this call.
                unsafe {
                    libc::unlink(c_path.as_ptr());
                }
                return Err(CoreError::SharedMemory(format!("mmap failed: {err}")));
            }
            let map_path = path.to_string_lossy().into_owned();
            Ok((
                Self {
                    ptr: ptr.cast::<u8>(),
                    mapped_len,
                    logical_len: byte_len,
                    file_path: Some(path),
                },
                "file".to_string(),
                map_path,
            ))
        }
    }

    /// Synchronously flushes dirty pages in the mapped range to the backing OS object.
    fn flush(&self) -> Result<(), CoreError> {
        #[cfg(windows)]
        // SAFETY: `self.ptr` remains mapped for `self.mapped_len` bytes for all of `&self`.
        unsafe {
            use windows_sys::Win32::System::Memory::FlushViewOfFile;
            if FlushViewOfFile(self.ptr.cast(), self.mapped_len) == 0 {
                return Err(CoreError::SharedMemory(format!(
                    "FlushViewOfFile failed: {}",
                    std::io::Error::last_os_error()
                )));
            }
        }
        #[cfg(unix)]
        // SAFETY: `self.ptr` remains mapped for `self.mapped_len` bytes for all of `&self`.
        unsafe {
            if libc::msync(self.ptr.cast(), self.mapped_len, libc::MS_SYNC) != 0 {
                return Err(CoreError::SharedMemory(format!(
                    "msync failed: {}",
                    std::io::Error::last_os_error()
                )));
            }
        }
        Ok(())
    }
}

impl Drop for MappedRegion {
    fn drop(&mut self) {
        #[cfg(windows)]
        // SAFETY: This is the final owner of the view and section handle; unmapping before
        // closing the handle matches Win32 lifetime requirements.
        unsafe {
            use windows_sys::Win32::Foundation::{CloseHandle, HANDLE};
            use windows_sys::Win32::System::Memory::{UnmapViewOfFile, MEMORY_MAPPED_VIEW_ADDRESS};
            let _ = UnmapViewOfFile(MEMORY_MAPPED_VIEW_ADDRESS {
                Value: self.ptr.cast(),
            });
            let _ = CloseHandle(self.mapping_handle as HANDLE);
        }
        #[cfg(unix)]
        // SAFETY: `self.ptr` is mapped for `self.mapped_len` bytes and no references remain
        // once `Drop` executes. Unlinking removes the directory entry while any guest process
        // that already mapped the inode keeps accessing it until it unmaps.
        unsafe {
            let _ = libc::munmap(self.ptr.cast(), self.mapped_len);
            if let Some(path) = self.file_path.take() {
                let _ = std::fs::remove_file(path);
            }
        }
    }
}

/// Selects and ensures a user-private (`0o700`) directory for Unix file-backed SHM.
///
/// Prefers `/dev/shm/vivarium-<uid>` on Linux for tmpfs backing and falls back to the
/// resolved XDG runtime directory otherwise.
#[cfg(unix)]
fn default_unix_shm_dir() -> Result<PathBuf, CoreError> {
    #[cfg(target_os = "linux")]
    {
        // SAFETY: `geteuid` has no preconditions and always succeeds.
        let uid = unsafe { libc::geteuid() };
        let dev_shm = PathBuf::from("/dev/shm");
        if dev_shm.is_dir() {
            let dir = dev_shm.join(format!("vivarium-{uid}"));
            match security::unix::ensure_secure_dir_0700(&dir) {
                Ok(()) => return Ok(dir),
                Err(CoreError::Unauthorized(_)) => {
                    // Avoid denial-of-service if another local UID pre-created the fixed path.
                    let suffix = security::generate_capability_id()?;
                    let alt = dev_shm.join(format!("viv-{uid}-{}", &suffix[..12]));
                    security::unix::ensure_secure_dir_0700(&alt)?;
                    return Ok(alt);
                }
                Err(_) => {}
            }
        }
    }
    let base = crate::transport::resolve_unix_runtime_dir(None)?;
    let dir = base.join("shm");
    match security::unix::ensure_secure_dir_0700(&dir) {
        Ok(()) => Ok(dir),
        Err(CoreError::Unauthorized(_)) => {
            let suffix = security::generate_capability_id()?;
            let alt = base.join(format!("shm-{}", &suffix[..12]));
            security::unix::ensure_secure_dir_0700(&alt)?;
            Ok(alt)
        }
        Err(e) => Err(e),
    }
}

/// Refcounted pin keeping a shared-memory mapping alive even after arena release/disconnect.
#[derive(Clone)]
pub struct ShmPin {
    /// Shared ownership handle keeping the underlying OS mapping alive until drop.
    region: Arc<MappedRegion>,
    /// Lease identifier corresponding to this mapping.
    lease_id: String,
    /// Mirrors the wire `read_only` hint advertised to guest processes.
    read_only: bool,
}

impl ShmPin {
    /// Returns the lease identifier kept alive by this pin.
    pub fn lease_id(&self) -> &str {
        &self.lease_id
    }

    /// Returns the logical size in bytes of the mapped region.
    pub fn byte_length(&self) -> usize {
        self.region.logical_len
    }

    /// Returns `true` when guests are instructed to map this region read-only.
    pub fn is_read_only(&self) -> bool {
        self.read_only
    }

    /// Returns a raw const pointer to the start of the pinned mapping.
    pub fn as_ptr(&self) -> *const u8 {
        self.region.ptr
    }

    /// Returns a raw mutable pointer to the start of the pinned mapping.
    pub fn as_mut_ptr(&self) -> *mut u8 {
        self.region.ptr
    }

    /// Returns an immutable slice view of the pinned mapping.
    ///
    /// # Safety
    ///
    /// Caller must ensure no concurrent writer mutates the same bytes from another thread or process.
    pub unsafe fn as_slice(&self) -> &[u8] {
        // SAFETY: `self.region` keeps the mapping alive for at least `logical_len` bytes
        // (`logical_len <= mapped_len`), and the caller guarantees no concurrent mutation.
        unsafe { std::slice::from_raw_parts(self.region.ptr, self.region.logical_len) }
    }

    /// Returns a mutable slice view of the pinned mapping.
    ///
    /// # Safety
    ///
    /// Caller must ensure exclusive access while the slice is alive.
    #[allow(clippy::mut_from_ref)]
    pub unsafe fn as_mut_slice(&self) -> &mut [u8] {
        // SAFETY: `self.region` keeps the read/write mapping alive for at least `logical_len`
        // bytes (`logical_len <= mapped_len`), and the caller guarantees exclusive access.
        unsafe { std::slice::from_raw_parts_mut(self.region.ptr, self.region.logical_len) }
    }

    /// Flushes dirty pages back to the OS mapping where applicable.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::SharedMemory`] if flushing the backing OS mapping fails.
    pub fn flush(&self) -> Result<(), CoreError> {
        self.region.flush()
    }
}

/// Arena bookkeeping record for a live shared-memory lease.
struct LeaseEntry {
    /// Refcounted backing mapping kept alive for future [`ShmPin`] acquisitions.
    region: Arc<MappedRegion>,
    /// Owning guest session ID, or `None` for host-owned leases (exempt from session release).
    owner_session: Option<u64>,
    /// Whether guests should treat the exported buffer as read-only.
    read_only: bool,
}

/// Maximum active shared-memory leases permitted for any single guest session.
pub const MAX_LEASES_PER_SESSION: usize = 1024;
/// Maximum active shared-memory leases permitted across an entire [`ShmArena`].
pub const MAX_TOTAL_LEASES: usize = 4096;
/// Maximum disconnected session IDs retained for late-allocation guards.
const MAX_TRACKED_CLOSED_SESSIONS: usize = 4096;

/// Mutable accounting state protected by [`ShmArena::inner`].
struct ArenaInner {
    /// Active leases indexed by capability-random `lease_id`.
    leases: HashMap<String, LeaseEntry>,
    /// Quota bytes charged per owning guest session ID (minimum 1 byte per lease).
    session_bytes: HashMap<u64, usize>,
    /// Active lease count per owning guest session ID.
    session_leases: HashMap<u64, usize>,
    /// Session IDs whose leases were already torn down on disconnect, preventing late insertions.
    closed_sessions: HashSet<u64>,
    /// FIFO eviction queue bounding `closed_sessions` to [`MAX_TRACKED_CLOSED_SESSIONS`].
    closed_sessions_order: VecDeque<u64>,
    /// Sum of quota bytes charged across all active leases (minimum 1 byte per lease).
    total_bytes: usize,
    /// Sum of caller-requested logical bytes across all active leases.
    total_logical_bytes: usize,
}

/// Thread-safe shared-memory arena enforcing per-session ownership, quotas, and Pin lifetime.
pub struct ShmArena {
    /// Optional directory override for Unix file-backed mappings.
    shm_dir: Option<PathBuf>,
    /// Per-session logical byte cap (`0` disables the per-session limit).
    max_bytes_per_session: usize,
    /// Global logical byte cap across all active leases (`0` disables the global limit).
    max_total_bytes: usize,
    /// Mutex guarding lease lookup, quota checks, and ownership accounting.
    inner: Mutex<ArenaInner>,
}

impl ShmArena {
    /// Creates a new arena with optional directory override and byte quotas (`0` = unlimited).
    pub fn new(
        shm_dir: Option<PathBuf>,
        max_bytes_per_session: usize,
        max_total_bytes: usize,
    ) -> Self {
        #[cfg(unix)]
        purge_orphan_shm_files(shm_dir.as_deref());
        Self {
            shm_dir,
            max_bytes_per_session,
            max_total_bytes,
            inner: Mutex::new(ArenaInner {
                leases: HashMap::new(),
                session_bytes: HashMap::new(),
                session_leases: HashMap::new(),
                closed_sessions: HashSet::new(),
                closed_sessions_order: VecDeque::new(),
                total_bytes: 0,
                total_logical_bytes: 0,
            }),
        }
    }

    /// Allocates a shared-memory byte buffer and returns its wire descriptor plus an active [`ShmPin`].
    ///
    /// Zero-byte allocations still consume one OS page/mapping slot, so quota accounting charges
    /// at least 1 byte and enforces [`MAX_LEASES_PER_SESSION`] / [`MAX_TOTAL_LEASES`].
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::SharedMemory`] if global or per-session quotas/lease caps are exceeded
    /// or OS mapping fails.
    pub fn alloc_blob(
        &self,
        byte_len: usize,
        client_read_only: bool,
        owner_session: Option<u64>,
    ) -> Result<(BlobRef, ShmPin), CoreError> {
        let charged_bytes = byte_len.max(1);
        // Reserve quota bytes and lease count under the lock before slow OS file/mmap calls.
        {
            let mut guard = crate::lock_unpoisoned(&self.inner);
            if let Some(sid) = owner_session {
                if guard.closed_sessions.contains(&sid) {
                    return Err(CoreError::InvalidState(format!(
                        "session {sid} already disconnected"
                    )));
                }
            }
            if guard.leases.len() >= MAX_TOTAL_LEASES {
                return Err(CoreError::SharedMemory(format!(
                    "total shared-memory lease limit exceeded (limit={MAX_TOTAL_LEASES})"
                )));
            }
            let new_total = guard
                .total_bytes
                .checked_add(charged_bytes)
                .ok_or_else(|| {
                    CoreError::SharedMemory("total shared-memory byte count overflow".to_string())
                })?;
            if self.max_total_bytes > 0 && new_total > self.max_total_bytes {
                return Err(CoreError::SharedMemory(format!(
                    "total shared-memory quota exceeded (used={}, requested={charged_bytes}, limit={})",
                    guard.total_bytes, self.max_total_bytes
                )));
            }
            if let Some(sid) = owner_session {
                let lease_count = guard.session_leases.get(&sid).copied().unwrap_or(0);
                if lease_count >= MAX_LEASES_PER_SESSION {
                    return Err(CoreError::SharedMemory(format!(
                        "session {sid} shared-memory lease limit exceeded (limit={MAX_LEASES_PER_SESSION})"
                    )));
                }
                let used = guard.session_bytes.get(&sid).copied().unwrap_or(0);
                let new_used = used.checked_add(charged_bytes).ok_or_else(|| {
                    CoreError::SharedMemory("session shared-memory byte count overflow".to_string())
                })?;
                if self.max_bytes_per_session > 0 && new_used > self.max_bytes_per_session {
                    return Err(CoreError::SharedMemory(format!(
                        "session {sid} shared-memory quota exceeded (used={used}, requested={charged_bytes}, limit={})",
                        self.max_bytes_per_session
                    )));
                }
                guard.session_bytes.insert(sid, new_used);
                guard.session_leases.insert(sid, lease_count + 1);
            }
            guard.total_bytes = new_total;
            guard.total_logical_bytes = guard.total_logical_bytes.saturating_add(byte_len);
        }

        let alloc_res = (|| {
            let lease_id = security::generate_capability_id()?;
            let (region, map_kind, map_path) =
                MappedRegion::allocate(&lease_id, byte_len, self.shm_dir.as_ref())?;
            Ok::<_, CoreError>((lease_id, Arc::new(region), map_kind, map_path))
        })();

        let (lease_id, region, map_kind, map_path) = match alloc_res {
            Ok(v) => v,
            Err(err) => {
                let mut guard = crate::lock_unpoisoned(&self.inner);
                release_quota_reservation(&mut guard, owner_session, byte_len, charged_bytes);
                return Err(err);
            }
        };

        {
            let mut guard = crate::lock_unpoisoned(&self.inner);
            if let Some(sid) = owner_session {
                if guard.closed_sessions.contains(&sid) {
                    release_quota_reservation(&mut guard, owner_session, byte_len, charged_bytes);
                    return Err(CoreError::InvalidState(format!(
                        "session {sid} disconnected during shared-memory allocation"
                    )));
                }
            }
            guard.leases.insert(
                lease_id.clone(),
                LeaseEntry {
                    region: Arc::clone(&region),
                    owner_session,
                    read_only: client_read_only,
                },
            );
        }

        let desc = BlobRef {
            lease_id: lease_id.clone(),
            map_kind,
            map_path,
            offset_bytes: 0,
            byte_length: byte_len as u64,
            read_only: client_read_only,
            session_owned: owner_session.is_some(),
        };
        let pin = ShmPin {
            region,
            lease_id,
            read_only: client_read_only,
        };
        Ok((desc, pin))
    }

    /// Allocates a contiguous row-major tensor in shared memory and returns its descriptor and pin.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidArgument`] on negative dimensions or overflow, or
    /// [`CoreError::SharedMemory`] if arena quotas are exceeded or mapping fails.
    pub fn alloc_tensor(
        &self,
        dtype: DType,
        shape: &[i64],
        client_read_only: bool,
        owner_session: Option<u64>,
    ) -> Result<(TensorRef, ShmPin), CoreError> {
        let (byte_len, byte_strides) = compute_tensor_layout(dtype, shape)?;
        let (blob, pin) = self.alloc_blob(byte_len, client_read_only, owner_session)?;
        Ok((
            TensorRef {
                blob,
                dtype,
                shape: shape.to_vec(),
                byte_strides,
            },
            pin,
        ))
    }

    /// Acquires a new [`ShmPin`] keeping an existing lease mapped until dropped.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::NotFound`] if `lease_id` does not exist or was already released.
    pub fn pin_lease(&self, lease_id: &str) -> Result<ShmPin, CoreError> {
        let guard = crate::lock_unpoisoned(&self.inner);
        let entry = guard
            .leases
            .get(lease_id)
            .ok_or_else(|| CoreError::NotFound(format!("unknown SHM lease '{lease_id}'")))?;
        Ok(ShmPin {
            region: Arc::clone(&entry.region),
            lease_id: lease_id.to_string(),
            read_only: entry.read_only,
        })
    }

    /// Host-side release (bypasses session ownership check).
    pub fn release_lease_by_host(&self, lease_id: &str) -> bool {
        let mut guard = crate::lock_unpoisoned(&self.inner);
        remove_lease(&mut guard, lease_id).is_some()
    }

    /// Session-scoped release; rejects releasing a lease owned by another session or host.
    pub fn release_lease_for_session(
        &self,
        lease_id: &str,
        session_id: u64,
    ) -> Result<bool, CoreError> {
        let mut guard = crate::lock_unpoisoned(&self.inner);
        let Some(entry) = guard.leases.get(lease_id) else {
            return Ok(false);
        };
        // Require an exact session owner match so guests cannot release host-owned (`None`)
        // or another session's leases even if they guess or learn a lease ID.
        if entry.owner_session != Some(session_id) {
            return Err(CoreError::Unauthorized(format!(
                "session {session_id} cannot release lease '{lease_id}' owned by {:?}",
                entry.owner_session
            )));
        }
        Ok(remove_lease(&mut guard, lease_id).is_some())
    }

    /// Releases all leases owned by a disconnecting session and returns how many were removed.
    pub fn release_session_leases(&self, session_id: u64) -> usize {
        let mut guard = crate::lock_unpoisoned(&self.inner);
        if guard.closed_sessions.insert(session_id) {
            guard.closed_sessions_order.push_back(session_id);
            while guard.closed_sessions_order.len() > MAX_TRACKED_CLOSED_SESSIONS {
                if let Some(oldest) = guard.closed_sessions_order.pop_front() {
                    guard.closed_sessions.remove(&oldest);
                }
            }
        }
        let ids: Vec<String> = guard
            .leases
            .iter()
            .filter(|(_, e)| e.owner_session == Some(session_id))
            .map(|(id, _)| id.clone())
            .collect();
        let mut removed = 0usize;
        for id in ids {
            if remove_lease(&mut guard, &id).is_some() {
                removed += 1;
            }
        }
        removed
    }

    /// Returns the number of leases currently tracked by the arena.
    pub fn active_lease_count(&self) -> usize {
        crate::lock_unpoisoned(&self.inner).leases.len()
    }

    /// Returns total logical bytes across all active leases.
    pub fn total_allocated_bytes(&self) -> usize {
        crate::lock_unpoisoned(&self.inner).total_logical_bytes
    }

    /// Exports a `TensorRef` as an in-process DLPack `DLManagedTensor`.
    ///
    /// Validates shape rank, stride alignment, non-negativity, and byte bounds against the
    /// backing lease. The returned pointer owns a `ShmPin` and must be freed by invoking its
    /// `deleter`.
    pub fn export_dlpack(&self, tensor_ref: &TensorRef) -> Result<*mut DlManagedTensor, CoreError> {
        // Pin before checking bounds so the lease cannot be torn down while exporting.
        let pin = self.pin_lease(&tensor_ref.blob.lease_id)?;
        // DLManagedTensor exposes a mutable `data` pointer with no read-only flag.
        if pin.is_read_only() || tensor_ref.blob.read_only {
            return Err(CoreError::SharedMemory(
                "cannot export read-only SHM lease as mutable DLManagedTensor".to_string(),
            ));
        }
        let offset = usize::try_from(tensor_ref.blob.offset_bytes)
            .map_err(|_| CoreError::SharedMemory("offset overflows usize".to_string()))?;
        let length = usize::try_from(tensor_ref.blob.byte_length)
            .map_err(|_| CoreError::SharedMemory("byteLength overflows usize".to_string()))?;
        let end = offset
            .checked_add(length)
            .ok_or_else(|| CoreError::SharedMemory("offset + byteLength overflows".to_string()))?;
        if end > pin.byte_length() {
            return Err(CoreError::SharedMemory(
                "TensorRef slice exceeds backing lease".to_string(),
            ));
        }

        if tensor_ref.byte_strides.len() != tensor_ref.shape.len() {
            return Err(CoreError::InvalidArgument(format!(
                "byteStrides length ({}) does not match shape rank ({})",
                tensor_ref.byte_strides.len(),
                tensor_ref.shape.len()
            )));
        }

        let elem_size_usize = tensor_ref.dtype.byte_size();
        if !offset.is_multiple_of(elem_size_usize) {
            return Err(CoreError::InvalidArgument(format!(
                "tensor byte offset {offset} is not aligned to element size {elem_size_usize}"
            )));
        }
        let aligned_addr = (pin.as_mut_ptr() as usize).wrapping_add(offset);
        if !aligned_addr.is_multiple_of(elem_size_usize) {
            return Err(CoreError::SharedMemory(format!(
                "tensor data pointer is not aligned to element size {elem_size_usize}"
            )));
        }
        let elem_size = i64::try_from(elem_size_usize).unwrap_or(1);
        for &dim in &tensor_ref.shape {
            if dim < 0 {
                return Err(CoreError::InvalidArgument(format!(
                    "negative tensor dimension {dim}"
                )));
            }
        }
        // DLPack encodes strides in elements rather than bytes, so reject unaligned byte
        // strides instead of silently truncating during division.
        let mut elem_strides = Vec::with_capacity(tensor_ref.byte_strides.len());
        for &stride in &tensor_ref.byte_strides {
            if stride < 0 {
                return Err(CoreError::InvalidArgument(format!(
                    "negative tensor byte stride {stride}"
                )));
            }
            if stride % elem_size != 0 {
                return Err(CoreError::InvalidArgument(format!(
                    "tensor byte stride {stride} is not a multiple of element size {elem_size}"
                )));
            }
            elem_strides.push(stride / elem_size);
        }

        // Non-empty tensors must have every addressable element fit inside `blob.byte_length`.
        // Axes with extent <= 1 contribute zero offset along their stride, matching DLPack.
        if !tensor_ref.shape.contains(&0) {
            let max_offset = tensor_ref
                .shape
                .iter()
                .zip(tensor_ref.byte_strides.iter())
                .try_fold(0usize, |acc, (&dim, &stride)| {
                    if dim <= 1 {
                        return Some(acc);
                    }
                    let d = usize::try_from(dim - 1).ok()?;
                    let s = usize::try_from(stride).ok()?;
                    let span = d.checked_mul(s)?;
                    acc.checked_add(span)
                })
                .and_then(|m| m.checked_add(elem_size_usize))
                .ok_or_else(|| {
                    CoreError::SharedMemory("TensorRef shape/stride span overflows".to_string())
                })?;
            if max_offset > length {
                return Err(CoreError::SharedMemory(format!(
                    "TensorRef shape and strides require {max_offset} bytes but blob byteLength is {length}"
                )));
            }
        }

        let (code, bits) = tensor_ref.dtype.dlpack_code_and_bits();

        // Keep shape/strides boxed inside `DlPackContext` so their raw pointers stay valid
        // (and non-dangling for rank >= 1) until `dlpack_deleter` frees the context.
        let mut shape_box = tensor_ref.shape.clone().into_boxed_slice();
        let mut strides_box = elem_strides.into_boxed_slice();
        let shape_ptr = if shape_box.is_empty() {
            std::ptr::null_mut()
        } else {
            shape_box.as_mut_ptr()
        };
        let strides_ptr = if strides_box.is_empty() {
            std::ptr::null_mut()
        } else {
            strides_box.as_mut_ptr()
        };
        // SAFETY: `offset <= end <= pin.byte_length() <= region.mapped_len`, so pointer
        // arithmetic stays within (or at the one-past-end boundary of) the single mapping.
        let data_ptr = unsafe { pin.as_mut_ptr().add(offset) }.cast::<c_void>();

        let ctx = Box::new(DlPackContext {
            _pin: pin,
            _shape: shape_box,
            _strides: strides_box,
        });
        let managed = Box::new(DlManagedTensor {
            dl_tensor: DlTensor {
                data: data_ptr,
                device: DlDevice {
                    device_type: 1, // kDLCPU
                    device_id: 0,
                },
                ndim: i32::try_from(tensor_ref.shape.len())
                    .map_err(|_| CoreError::InvalidArgument("tensor rank too large".to_string()))?,
                dtype: DlDataType {
                    code,
                    bits,
                    lanes: 1,
                },
                shape: shape_ptr,
                strides: strides_ptr,
                byte_offset: 0,
            },
            manager_ctx: Box::into_raw(ctx).cast(),
            deleter: Some(dlpack_deleter),
        });
        Ok(Box::into_raw(managed))
    }
}

/// Removes `lease_id` from `inner` and decrements global and per-session quota counters.
///
/// Prunes the `session_bytes` map entry when a session's usage reaches zero to avoid
/// retaining entries for closed sessions indefinitely.
fn remove_lease(inner: &mut ArenaInner, lease_id: &str) -> Option<LeaseEntry> {
    let entry = inner.leases.remove(lease_id)?;
    let logical_bytes = entry.region.logical_len;
    let charged_bytes = logical_bytes.max(1);
    release_quota_reservation(inner, entry.owner_session, logical_bytes, charged_bytes);
    Some(entry)
}

/// Best-effort startup cleanup removing Unix SHM files left behind by dead host PIDs.
#[cfg(unix)]
fn purge_orphan_shm_files(shm_dir: Option<&std::path::Path>) {
    use std::ffi::CString;
    use std::os::unix::ffi::OsStrExt;
    // SAFETY: `geteuid` takes no pointers and cannot fail.
    let euid = unsafe { libc::geteuid() };
    let mut dirs = Vec::new();
    if let Some(d) = shm_dir {
        dirs.push(d.to_path_buf());
    } else {
        dirs.push(PathBuf::from(format!("/dev/shm/vivarium-{euid}")));
        dirs.push(PathBuf::from(format!("/tmp/vivarium-{euid}/shm")));
    }
    let self_pid = std::process::id();
    for dir in dirs {
        if !dir.is_dir() {
            continue;
        }
        let Ok(c_dir) = CString::new(dir.as_os_str().as_bytes()) else {
            continue;
        };
        // SAFETY: `libc::stat` is valid when zeroed; `c_dir` is NUL-terminated.
        let mut dir_st: libc::stat = unsafe { std::mem::zeroed() };
        // SAFETY: `c_dir` is valid and `dir_st` is writable.
        if unsafe { libc::lstat(c_dir.as_ptr(), &mut dir_st) } != 0
            || (dir_st.st_mode & libc::S_IFMT) != libc::S_IFDIR
            || dir_st.st_uid != euid
        {
            continue;
        }
        let Ok(entries) = std::fs::read_dir(&dir) else {
            continue;
        };
        for entry in entries.flatten() {
            let name = entry.file_name().to_string_lossy().into_owned();
            let Some((pid, recorded_start)) = parse_shm_filename(&name) else {
                continue;
            };
            if pid == self_pid {
                continue;
            }
            if crate::discovery::is_process_alive(pid) {
                let current_start = crate::discovery::process_start_time(pid).unwrap_or(0);
                if recorded_start == 0 || current_start == 0 || recorded_start == current_start {
                    continue;
                }
            }
            let path = entry.path();
            let Ok(c_file) = CString::new(path.as_os_str().as_bytes()) else {
                continue;
            };
            // SAFETY: `libc::stat` is valid when zeroed.
            let mut file_st: libc::stat = unsafe { std::mem::zeroed() };
            // SAFETY: `c_file` is NUL-terminated and `file_st` is writable.
            if unsafe { libc::lstat(c_file.as_ptr(), &mut file_st) } == 0
                && (file_st.st_mode & libc::S_IFMT) == libc::S_IFREG
                && file_st.st_uid == euid
            {
                let _ = std::fs::remove_file(path);
            }
        }
    }
}

/// Refunds previously reserved logical bytes, quota bytes, and one session lease slot.
fn release_quota_reservation(
    guard: &mut ArenaInner,
    owner_session: Option<u64>,
    logical_bytes: usize,
    charged_bytes: usize,
) {
    guard.total_bytes = guard.total_bytes.saturating_sub(charged_bytes);
    guard.total_logical_bytes = guard.total_logical_bytes.saturating_sub(logical_bytes);
    if let Some(sid) = owner_session {
        if let Some(slot) = guard.session_bytes.get_mut(&sid) {
            *slot = slot.saturating_sub(charged_bytes);
            if *slot == 0 {
                guard.session_bytes.remove(&sid);
            }
        }
        if let Some(count) = guard.session_leases.get_mut(&sid) {
            *count = count.saturating_sub(1);
            if *count == 0 {
                guard.session_leases.remove(&sid);
            }
        }
    }
}

/// Parses `shm_{pid}_{start_time}_{lease_id}.bin` or legacy `shm_{pid}_{lease_id}.bin` filenames.
#[cfg(unix)]
fn parse_shm_filename(name: &str) -> Option<(u32, u64)> {
    let rest = name.strip_prefix("shm_")?.strip_suffix(".bin")?;
    let (pid_str, tail) = rest.split_once('_')?;
    let pid = pid_str.parse::<u32>().ok()?;
    if let Some((start_str, _lease)) = tail.split_once('_') {
        if let Ok(start_time) = start_str.parse::<u64>() {
            return Some((pid, start_time));
        }
    }
    Some((pid, 0))
}

/// Computes total byte length and row-major byte strides for a tensor shape.
///
/// # Errors
///
/// Returns [`CoreError::InvalidArgument`] if any dimension is negative or if element count,
/// total byte size, or any stride overflows integer bounds.
pub fn compute_tensor_layout(dtype: DType, shape: &[i64]) -> Result<(usize, Vec<i64>), CoreError> {
    for &dim in shape {
        if dim < 0 {
            return Err(CoreError::InvalidArgument(format!(
                "negative tensor dimension {dim}"
            )));
        }
    }
    let is_empty = shape.contains(&0);
    let byte_len = if is_empty {
        0usize
    } else {
        let mut elem_count = 1usize;
        for &dim in shape {
            let dim_usize = usize::try_from(dim)
                .map_err(|_| CoreError::InvalidArgument("tensor shape overflow".to_string()))?;
            elem_count = elem_count
                .checked_mul(dim_usize)
                .ok_or_else(|| CoreError::InvalidArgument("tensor shape overflow".to_string()))?;
        }
        elem_count
            .checked_mul(dtype.byte_size())
            .ok_or_else(|| CoreError::InvalidArgument("tensor byte size overflow".to_string()))?
    };

    // Compute contiguous C-order (row-major) byte strides from innermost axis outward.
    // Zero-extent outer axes skip overflow errors for inner strides because no element exists.
    let mut strides = vec![0i64; shape.len()];
    let mut running = Some(dtype.byte_size() as i64);
    for i in (0..shape.len()).rev() {
        match running {
            Some(r) => {
                strides[i] = r;
                if i > 0 {
                    running = r.checked_mul(shape[i]);
                    if running.is_none() && !is_empty {
                        return Err(CoreError::InvalidArgument(
                            "tensor stride overflow".to_string(),
                        ));
                    }
                }
            }
            None => {
                strides[i] = 0;
            }
        }
    }
    Ok((byte_len, strides))
}
