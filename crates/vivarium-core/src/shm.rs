use std::collections::HashMap;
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

struct DlPackContext {
    _pin: ShmPin,
    _shape: Box<[i64]>,
    _strides: Box<[i64]>,
}

unsafe extern "C" fn dlpack_deleter(managed: *mut DlManagedTensor) {
    if managed.is_null() {
        return;
    }
    unsafe {
        let ctx_ptr = (*managed).manager_ctx.cast::<DlPackContext>();
        if !ctx_ptr.is_null() {
            drop(Box::from_raw(ctx_ptr));
        }
        drop(Box::from_raw(managed));
    }
}

struct MappedRegion {
    ptr: *mut u8,
    mapped_len: usize,
    logical_len: usize,
    #[cfg(windows)]
    mapping_handle: usize,
    #[cfg(unix)]
    file_path: Option<PathBuf>,
}

unsafe impl Send for MappedRegion {}
unsafe impl Sync for MappedRegion {}

impl MappedRegion {
    fn allocate(
        lease_id: &str,
        byte_len: usize,
        shm_dir: Option<&PathBuf>,
    ) -> Result<(Self, String, String), CoreError> {
        let mapped_len = byte_len.max(1);
        #[cfg(windows)]
        {
            let _ = shm_dir;
            use windows_sys::Win32::Foundation::{CloseHandle, INVALID_HANDLE_VALUE};
            use windows_sys::Win32::System::Memory::{
                CreateFileMappingW, MapViewOfFile, FILE_MAP_ALL_ACCESS, PAGE_READWRITE,
            };
            let sa = security::win::CurrentUserSecurityAttributes::new()?;
            let name = format!(r"Local\vivarium_shm_{}_{lease_id}", std::process::id());
            let wide = crate::transport::to_wide_null(&name);
            let hi = ((mapped_len as u64) >> 32) as u32;
            let lo = (mapped_len as u64) as u32;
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
            let view = unsafe { MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, mapped_len) };
            if view.Value.is_null() {
                let err = std::io::Error::last_os_error();
                unsafe {
                    let _ = CloseHandle(handle);
                }
                return Err(CoreError::SharedMemory(format!(
                    "MapViewOfFile failed: {err}"
                )));
            }
            let ptr = view.Value.cast::<u8>();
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
            let path = dir.join(format!("shm_{}_{lease_id}.bin", std::process::id()));
            let c_path = CString::new(path.as_os_str().as_bytes())
                .map_err(|_| CoreError::SharedMemory("SHM path contains NUL".to_string()))?;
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
            if unsafe { libc::ftruncate(fd, mapped_len as libc::off_t) } != 0 {
                let err = std::io::Error::last_os_error();
                unsafe {
                    libc::close(fd);
                    libc::unlink(c_path.as_ptr());
                }
                return Err(CoreError::SharedMemory(format!("ftruncate failed: {err}")));
            }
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
            unsafe {
                libc::close(fd);
            }
            if ptr == libc::MAP_FAILED {
                let err = std::io::Error::last_os_error();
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

    fn flush(&self) -> Result<(), CoreError> {
        #[cfg(windows)]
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
        unsafe {
            use windows_sys::Win32::Foundation::{CloseHandle, HANDLE};
            use windows_sys::Win32::System::Memory::{UnmapViewOfFile, MEMORY_MAPPED_VIEW_ADDRESS};
            let _ = UnmapViewOfFile(MEMORY_MAPPED_VIEW_ADDRESS {
                Value: self.ptr.cast(),
            });
            let _ = CloseHandle(self.mapping_handle as HANDLE);
        }
        #[cfg(unix)]
        unsafe {
            let _ = libc::munmap(self.ptr.cast(), self.mapped_len);
            if let Some(path) = self.file_path.take() {
                let _ = std::fs::remove_file(path);
            }
        }
    }
}

#[cfg(unix)]
fn default_unix_shm_dir() -> Result<PathBuf, CoreError> {
    #[cfg(target_os = "linux")]
    {
        let uid = unsafe { libc::geteuid() };
        let dev_shm = PathBuf::from("/dev/shm");
        if dev_shm.is_dir() {
            let dir = dev_shm.join(format!("vivarium-{uid}"));
            if security::unix::ensure_secure_dir_0700(&dir).is_ok() {
                return Ok(dir);
            }
        }
    }
    let base = crate::transport::resolve_unix_runtime_dir(None)?;
    let dir = base.join("shm");
    security::unix::ensure_secure_dir_0700(&dir)?;
    Ok(dir)
}

/// Refcounted pin keeping a shared-memory mapping alive even after arena release/disconnect.
#[derive(Clone)]
pub struct ShmPin {
    region: Arc<MappedRegion>,
    lease_id: String,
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
        unsafe { std::slice::from_raw_parts(self.region.ptr, self.region.logical_len) }
    }

    /// Returns a mutable slice view of the pinned mapping.
    ///
    /// # Safety
    ///
    /// Caller must ensure exclusive access while the slice is alive.
    #[allow(clippy::mut_from_ref)]
    pub unsafe fn as_mut_slice(&self) -> &mut [u8] {
        unsafe { std::slice::from_raw_parts_mut(self.region.ptr, self.region.logical_len) }
    }

    /// Flushes dirty pages back to the OS mapping where applicable.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::Io`] if flushing the backing file mapping fails.
    pub fn flush(&self) -> Result<(), CoreError> {
        self.region.flush()
    }
}

struct LeaseEntry {
    region: Arc<MappedRegion>,
    owner_session: Option<u64>,
    read_only: bool,
}

struct ArenaInner {
    leases: HashMap<String, LeaseEntry>,
    session_bytes: HashMap<u64, usize>,
    total_bytes: usize,
}

/// Thread-safe shared-memory arena enforcing per-session ownership, quotas, and Pin lifetime.
pub struct ShmArena {
    shm_dir: Option<PathBuf>,
    max_bytes_per_session: usize,
    max_total_bytes: usize,
    inner: Mutex<ArenaInner>,
}

impl ShmArena {
    /// Creates a new arena with optional directory override and byte quotas (`0` = unlimited).
    pub fn new(
        shm_dir: Option<PathBuf>,
        max_bytes_per_session: usize,
        max_total_bytes: usize,
    ) -> Self {
        Self {
            shm_dir,
            max_bytes_per_session,
            max_total_bytes,
            inner: Mutex::new(ArenaInner {
                leases: HashMap::new(),
                session_bytes: HashMap::new(),
                total_bytes: 0,
            }),
        }
    }

    /// Allocates a shared-memory byte buffer and returns its wire descriptor plus an active [`ShmPin`].
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::SharedMemory`] if global or per-session quotas are exceeded or OS mapping fails.
    pub fn alloc_blob(
        &self,
        byte_len: usize,
        client_read_only: bool,
        owner_session: Option<u64>,
    ) -> Result<(BlobRef, ShmPin), CoreError> {
        let mut guard = self.inner.lock().unwrap();
        if self.max_total_bytes > 0
            && guard.total_bytes.saturating_add(byte_len) > self.max_total_bytes
        {
            return Err(CoreError::SharedMemory(format!(
                "total shared-memory quota exceeded (used={}, requested={}, limit={})",
                guard.total_bytes, byte_len, self.max_total_bytes
            )));
        }
        if let Some(sid) = owner_session {
            if self.max_bytes_per_session > 0 {
                let used = guard.session_bytes.get(&sid).copied().unwrap_or(0);
                if used.saturating_add(byte_len) > self.max_bytes_per_session {
                    return Err(CoreError::SharedMemory(format!(
                        "session {sid} shared-memory quota exceeded (used={used}, requested={byte_len}, limit={})",
                        self.max_bytes_per_session
                    )));
                }
            }
        }

        let lease_id = security::generate_capability_id()?;
        let (region, map_kind, map_path) =
            MappedRegion::allocate(&lease_id, byte_len, self.shm_dir.as_ref())?;
        let region = Arc::new(region);

        guard.total_bytes = guard.total_bytes.saturating_add(byte_len);
        if let Some(sid) = owner_session {
            *guard.session_bytes.entry(sid).or_insert(0) += byte_len;
        }
        guard.leases.insert(
            lease_id.clone(),
            LeaseEntry {
                region: Arc::clone(&region),
                owner_session,
                read_only: client_read_only,
            },
        );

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
        let guard = self.inner.lock().unwrap();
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
        let mut guard = self.inner.lock().unwrap();
        remove_lease(&mut guard, lease_id).is_some()
    }

    /// Session-scoped release; rejects releasing a lease owned by another session or host.
    pub fn release_lease_for_session(
        &self,
        lease_id: &str,
        session_id: u64,
    ) -> Result<bool, CoreError> {
        let mut guard = self.inner.lock().unwrap();
        let Some(entry) = guard.leases.get(lease_id) else {
            return Ok(false);
        };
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
        let mut guard = self.inner.lock().unwrap();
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
        self.inner.lock().unwrap().leases.len()
    }

    /// Returns total logical bytes across all active leases.
    pub fn total_allocated_bytes(&self) -> usize {
        self.inner.lock().unwrap().total_bytes
    }

    /// Exports a `TensorRef` as an in-process DLPack `DLManagedTensor`.
    ///
    /// Validates shape rank, stride alignment, non-negativity, and byte bounds against the
    /// backing lease. The returned pointer owns a `ShmPin` and must be freed by invoking its
    /// `deleter`.
    pub fn export_dlpack(&self, tensor_ref: &TensorRef) -> Result<*mut DlManagedTensor, CoreError> {
        let pin = self.pin_lease(&tensor_ref.blob.lease_id)?;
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
        let elem_size = i64::try_from(elem_size_usize).unwrap_or(1);
        for &dim in &tensor_ref.shape {
            if dim < 0 {
                return Err(CoreError::InvalidArgument(format!(
                    "negative tensor dimension {dim}"
                )));
            }
        }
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

fn remove_lease(inner: &mut ArenaInner, lease_id: &str) -> Option<LeaseEntry> {
    let entry = inner.leases.remove(lease_id)?;
    let bytes = entry.region.logical_len;
    inner.total_bytes = inner.total_bytes.saturating_sub(bytes);
    if let Some(sid) = entry.owner_session {
        if let Some(slot) = inner.session_bytes.get_mut(&sid) {
            *slot = slot.saturating_sub(bytes);
            if *slot == 0 {
                inner.session_bytes.remove(&sid);
            }
        }
    }
    Some(entry)
}

/// Computes total byte length and row-major byte strides for a tensor shape.
pub fn compute_tensor_layout(dtype: DType, shape: &[i64]) -> Result<(usize, Vec<i64>), CoreError> {
    let mut elem_count = 1usize;
    for &dim in shape {
        if dim < 0 {
            return Err(CoreError::InvalidArgument(format!(
                "negative tensor dimension {dim}"
            )));
        }
        elem_count = elem_count
            .checked_mul(dim as usize)
            .ok_or_else(|| CoreError::InvalidArgument("tensor shape overflow".to_string()))?;
    }
    let byte_len = elem_count
        .checked_mul(dtype.byte_size())
        .ok_or_else(|| CoreError::InvalidArgument("tensor byte size overflow".to_string()))?;

    let mut strides = vec![0i64; shape.len()];
    let mut running = dtype.byte_size() as i64;
    for i in (0..shape.len()).rev() {
        strides[i] = running;
        running = running
            .checked_mul(shape[i])
            .ok_or_else(|| CoreError::InvalidArgument("tensor stride overflow".to_string()))?;
    }
    Ok((byte_len, strides))
}
