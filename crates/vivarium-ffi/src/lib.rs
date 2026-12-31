//! Pure C99 Poll ABI boundary (`vivarium_ffi`).
//!
//! Exports forward-only functions matching `include/vivarium_ffi.h` with zero reverse callbacks.
//!
//! # Ownership, lifetime, and safety model
//! - **Host and pin handles**: Opaque heap-allocated wrappers returned via out-parameters and
//!   owned by the caller until destroyed with [`vivarium_host_destroy`] or
//!   [`vivarium_shm_pin_destroy`].
//! - **Strings and event buffers**: Borrowed input pointers are valid only for the duration of
//!   the call. Output strings are owned `CString` allocations released with
//!   [`vivarium_string_free`]; event buffers are released with [`vivarium_event_free`].
//!   [`vivarium_last_error_message`] returns a borrowed pointer into thread-local storage that
//!   remains valid only until the next `vivarium_ffi` call on the same thread.
//! - **DLPack tensors**: Exported managed tensors embed an internal refcounted pin keeping the
//!   mapped buffer alive even if the lease is released early; callers release ownership by
//!   invoking the tensor's `deleter` callback exactly once.
//! - **Panic boundary**: Every `extern "C"` entry point runs inside `catch_unwind` so Rust
//!   panics never unwind across the C ABI boundary (which is undefined behavior); panics are
//!   recorded in `LAST_ERROR` and converted to `StatusCode::Internal` (or null for pointer
//!   returns).

#![warn(missing_docs, rustdoc::broken_intra_doc_links)]
#![cfg_attr(not(test), deny(clippy::unwrap_used))]

use std::cell::RefCell;
use std::ffi::{c_char, c_void, CStr, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::PathBuf;
use std::ptr;
use std::time::Duration;

use vivarium_core::{
    resolve_python, CoreError, DType, DlManagedTensor, EventKind, Host, HostConfig, HostEvent,
    ScriptOptions, ShmPin, StatusCode, TensorRef,
};

thread_local! {
    /// Per-thread NUL-terminated error message populated by the most recent failing FFI call.
    static LAST_ERROR: RefCell<Option<CString>> = const { RefCell::new(None) };
}

/// Replaces the current thread's borrowed error string, sanitizing interior NUL bytes.
fn set_last_error(msg: impl Into<String>) {
    // Replace embedded NULs with spaces so `CString::new` preserves the full diagnostic text.
    let raw = msg.into().replace('\0', " ");
    LAST_ERROR.with(|cell| {
        *cell.borrow_mut() = CString::new(raw).ok();
    });
}

/// Clears the current thread's last-error slot at the start of every status-returning call.
fn clear_last_error() {
    LAST_ERROR.with(|cell| {
        *cell.borrow_mut() = None;
    });
}

/// Extracts a human-readable string from a `catch_unwind` panic payload.
fn panic_payload_message(payload: Box<dyn std::any::Any + Send>) -> String {
    if let Some(s) = payload.downcast_ref::<&str>() {
        (*s).to_string()
    } else if let Some(s) = payload.downcast_ref::<String>() {
        s.clone()
    } else {
        "unknown panic".to_string()
    }
}

/// Executes a status-returning FFI body inside `catch_unwind` to prevent unwinding into C callers.
fn ffi_catch_status(f: impl FnOnce() -> i32) -> i32 {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(rc) => rc,
        Err(payload) => {
            let msg = panic_payload_message(payload);
            // Guard `set_last_error` as well so a secondary panic cannot abort across `extern "C"`.
            let _ = catch_unwind(AssertUnwindSafe(|| {
                set_last_error(format!("FFI panic: {msg}"));
            }));
            StatusCode::Internal as i32
        }
    }
}

/// Executes a void FFI body inside `catch_unwind`, absorbing panics at the ABI boundary.
fn ffi_catch_void(f: impl FnOnce()) {
    let _ = catch_unwind(AssertUnwindSafe(f));
}

/// Executes a pointer-returning FFI body inside `catch_unwind`, returning null on panic.
fn ffi_catch_ptr<T>(f: impl FnOnce() -> *const T) -> *const T {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or(ptr::null())
}

/// Records a [`CoreError`] message in `LAST_ERROR` and returns its C ABI status code.
fn map_err(err: CoreError) -> i32 {
    set_last_error(err.to_string());
    err.status_code() as i32
}

/// Reads an optional borrowed NUL-terminated UTF-8 C string into an owned `String`.
///
/// # Safety
///
/// If `ptr` is non-null, it must point to a valid, readable NUL-terminated byte sequence for the
/// duration of the call.
unsafe fn read_c_str_opt(ptr: *const c_char) -> Result<Option<String>, i32> {
    if ptr.is_null() {
        return Ok(None);
    }
    // SAFETY: Caller guarantees non-null `ptr` points to a readable NUL-terminated C string.
    match unsafe { CStr::from_ptr(ptr) }.to_str() {
        Ok(s) => Ok(Some(s.to_string())),
        Err(_) => {
            set_last_error("input C string is not valid UTF-8");
            Err(StatusCode::InvalidArgument as i32)
        }
    }
}

/// Reads a required borrowed NUL-terminated UTF-8 C string, failing if `ptr` is null.
///
/// # Safety
///
/// If `ptr` is non-null, it must point to a valid, readable NUL-terminated byte sequence for the
/// duration of the call.
unsafe fn read_c_str_req(ptr: *const c_char, name: &str) -> Result<String, i32> {
    // SAFETY: Forwards the caller's validity contract for `ptr` to `read_c_str_opt`.
    match unsafe { read_c_str_opt(ptr) }? {
        Some(s) => Ok(s),
        None => {
            set_last_error(format!("required argument '{name}' is null"));
            Err(StatusCode::InvalidArgument as i32)
        }
    }
}

/// Borrows a caller-supplied byte buffer as a Rust slice, rejecting null with non-zero `len`.
///
/// # Safety
///
/// When `len > 0` and `ptr` is non-null, `ptr` must be valid for reads of `len` contiguous bytes
/// for lifetime `'a` and must not be mutated concurrently.
unsafe fn read_bytes_checked<'a>(ptr: *const u8, len: usize, name: &str) -> Result<&'a [u8], i32> {
    // Short-circuit empty buffers before dereferencing so callers may pass `(NULL, 0)`.
    if len == 0 {
        return Ok(&[]);
    }
    if ptr.is_null() {
        set_last_error(format!(
            "argument '{name}' is null with non-zero length {len}"
        ));
        return Err(StatusCode::InvalidArgument as i32);
    }
    // SAFETY: Caller guarantees `ptr` is valid for reads of `len` bytes for lifetime `'a`.
    Ok(unsafe { std::slice::from_raw_parts(ptr, len) })
}

/// Allocates an owned UTF-8 `CString` (stripping interior NULs) and stores it in `*out`.
fn write_c_string(out: *mut *mut c_char, value: &str) -> Result<(), i32> {
    if out.is_null() {
        set_last_error("output string pointer is null");
        return Err(StatusCode::InvalidArgument as i32);
    }
    let cs = CString::new(value.replace('\0', "")).map_err(|_| {
        set_last_error("string conversion failed");
        StatusCode::Internal as i32
    })?;
    // SAFETY: Caller guarantees a non-null `out` is aligned and writable for one `*mut c_char`.
    // Ownership transfers to the C caller, which frees it via `vivarium_string_free`.
    unsafe {
        *out = cs.into_raw();
    }
    Ok(())
}

/// Opaque host handle exposed across the C99 ABI.
pub struct VivariumHostHandle {
    /// Owned [`Host`] instance managed by `vivarium_host_create` / `vivarium_host_destroy`.
    host: Host,
}

/// Opaque refcounted shared-memory pin handle exposed across the C99 ABI.
pub struct VivariumShmPinHandle {
    /// Owned [`ShmPin`] guard keeping the backing mapping alive until `vivarium_shm_pin_destroy`.
    _pin: ShmPin,
}

/// C ABI mirror of `vivarium_host_config_t` passed to [`vivarium_host_create`].
#[repr(C)]
pub struct VivariumHostConfigC {
    /// Required NUL-terminated UTF-8 normalized `SchemaIr` JSON string.
    pub schema_json: *const c_char,
    /// Optional explicit IPC endpoint path (`NULL` generates a unique endpoint).
    pub custom_endpoint: *const c_char,
    /// Optional explicit authentication token (`NULL` generates 256-bit random hex).
    pub custom_auth_token: *const c_char,
    /// Optional window title emitted in session discovery metadata.
    pub window_title: *const c_char,
    /// Non-zero to register live session discovery metadata on disk.
    pub enable_session_discovery: i32,
    /// Optional directory override for session discovery JSON files.
    pub session_discovery_base_dir: *const c_char,
    /// Optional directory override for file-backed shared-memory buffers.
    pub shared_memory_dir: *const c_char,
    /// Optional override for Unix `XDG_RUNTIME_DIR`.
    pub xdg_runtime_dir: *const c_char,
    /// Maximum LSP frame payload size in bytes (`0` uses the runtime default).
    pub max_frame_bytes: usize,
    /// Maximum simultaneous authenticated sessions (`0` means unlimited).
    pub max_concurrent_sessions: usize,
    /// Maximum shared-memory bytes per session (`0` means unlimited).
    pub max_shm_bytes_per_session: usize,
    /// Maximum total shared-memory bytes globally (`0` means unlimited).
    pub max_total_shm_bytes: usize,
    /// Idle timeout (ms) before rolling back an interactive transaction (`0` disables).
    pub interactive_tx_timeout_ms: i64,
    /// Timeout (ms) before evicting an unauthenticated socket (`0` disables).
    pub handshake_timeout_ms: i64,
}

/// C ABI mirror of `vivarium_event_t` populated by [`vivarium_host_wait_event`].
#[repr(C)]
pub struct VivariumEventC {
    /// Event discriminant matching `vivarium_event_kind_t`.
    pub kind: i32,
    /// Request token passed back to reply or progress calls.
    pub req_id: u64,
    /// Active transaction identifier, or `0` outside a transaction.
    pub tx_id: u64,
    /// Originating guest session identifier.
    pub session_id: u64,
    /// Supervised Python process ID for script events.
    pub proc_id: u64,
    /// Non-zero when a request targets a schema-declared read-only query.
    pub is_query: u8,
    /// Non-zero when a script output line originated from stderr.
    pub is_stderr: u8,
    /// Non-zero when a script exited due to timeout.
    pub timed_out: u8,
    /// Non-zero when a script was killed via [`vivarium_host_kill_script`].
    pub cancelled: u8,
    /// Process exit code for script exit events.
    pub exit_code: i32,
    /// Owned UTF-8 string released by [`vivarium_event_free`].
    pub text_utf8: *mut c_char,
    /// Owned UTF-8 JSON payload bytes released by [`vivarium_event_free`].
    pub payload_ptr: *mut u8,
    /// Byte length of `payload_ptr`.
    pub payload_len: usize,
}

impl Default for VivariumEventC {
    fn default() -> Self {
        Self {
            kind: EventKind::None as i32,
            req_id: 0,
            tx_id: 0,
            session_id: 0,
            proc_id: 0,
            is_query: 0,
            is_stderr: 0,
            timed_out: 0,
            cancelled: 0,
            exit_code: 0,
            text_utf8: ptr::null_mut(),
            payload_ptr: ptr::null_mut(),
            payload_len: 0,
        }
    }
}

/// C ABI mirror of `vivarium_script_options_t` passed to [`vivarium_host_spawn_script`].
#[repr(C)]
pub struct VivariumScriptOptionsC {
    /// Required NUL-terminated UTF-8 path to the Python script.
    pub script_path: *const c_char,
    /// Optional explicit Python interpreter path.
    pub python_executable: *const c_char,
    /// Optional host base directory checked for a bundled `python/` runtime.
    pub app_base_directory: *const c_char,
    /// Optional generated Python SDK directory prepended to `PYTHONPATH`.
    pub sdk_directory: *const c_char,
    /// Optional array of `arg_count` NUL-terminated UTF-8 arguments.
    pub args: *const *const c_char,
    /// Number of entries in `args`.
    pub arg_count: usize,
    /// Optional array of `env_count` NUL-terminated UTF-8 variable names.
    pub env_keys: *const *const c_char,
    /// Optional array of `env_count` NUL-terminated UTF-8 variable values.
    pub env_values: *const *const c_char,
    /// Number of entries in `env_keys` and `env_values`.
    pub env_count: usize,
    /// Optional execution timeout in milliseconds (`0` disables).
    pub timeout_ms: i64,
    /// Optional stdout/stderr capture byte limit (`0` uses runtime default).
    pub max_captured_output_bytes: usize,
}

/// Converts a [`HostEvent`] into the flat C ABI [`VivariumEventC`] struct, transferring ownership
/// of any heap-allocated string or byte buffer to the caller.
fn fill_event_c(ev: HostEvent, out: &mut VivariumEventC) {
    *out = VivariumEventC::default();
    out.kind = ev.kind() as i32;
    match ev {
        HostEvent::Request {
            req_id,
            tx_id,
            session_id,
            is_query,
            method,
            payload_json,
        } => {
            out.req_id = req_id;
            out.tx_id = tx_id;
            out.session_id = session_id;
            out.is_query = u8::from(is_query);
            out.text_utf8 = alloc_c_string(&method);
            let (p, len) = alloc_bytes(payload_json);
            out.payload_ptr = p;
            out.payload_len = len;
        }
        HostEvent::Cancel {
            target_req_id,
            session_id,
        } => {
            out.req_id = target_req_id;
            out.session_id = session_id;
        }
        HostEvent::TxBegin {
            req_id,
            tx_id,
            session_id,
            label,
        } => {
            out.req_id = req_id;
            out.tx_id = tx_id;
            out.session_id = session_id;
            out.text_utf8 = alloc_c_string(&label);
        }
        HostEvent::TxCommit {
            req_id,
            tx_id,
            session_id,
        }
        | HostEvent::TxRollback {
            req_id,
            tx_id,
            session_id,
        } => {
            out.req_id = req_id;
            out.tx_id = tx_id;
            out.session_id = session_id;
        }
        HostEvent::SessionClosed { session_id } => {
            out.session_id = session_id;
        }
        HostEvent::ScriptOutput {
            proc_id,
            is_stderr,
            text,
        } => {
            out.proc_id = proc_id;
            out.is_stderr = u8::from(is_stderr);
            out.text_utf8 = alloc_c_string(&text);
        }
        HostEvent::ScriptExit {
            proc_id,
            exit_code,
            timed_out,
            cancelled,
        } => {
            out.proc_id = proc_id;
            out.exit_code = exit_code;
            out.timed_out = u8::from(timed_out);
            out.cancelled = u8::from(cancelled);
        }
    }
}

/// Allocates a caller-owned NUL-terminated UTF-8 string, returning null on allocation failure.
fn alloc_c_string(s: &str) -> *mut c_char {
    CString::new(s.replace('\0', ""))
        .map(CString::into_raw)
        .unwrap_or(ptr::null_mut())
}

/// Transfers ownership of `bytes` as a raw boxed slice `(ptr, len)` to be freed via
/// `vivarium_event_free`.
fn alloc_bytes(bytes: Vec<u8>) -> (*mut u8, usize) {
    if bytes.is_empty() {
        return (ptr::null_mut(), 0);
    }
    // Convert to a `Box<[u8]>` so capacity matches `len` exactly when reconstructed in
    // `vivarium_event_free` via `Box::from_raw(slice_from_raw_parts_mut(ptr, len))`.
    let mut boxed = bytes.into_boxed_slice();
    let len = boxed.len();
    let ptr = boxed.as_mut_ptr();
    std::mem::forget(boxed);
    (ptr, len)
}

/// Returns the borrowed thread-local error message from the last failed call on this thread.
#[no_mangle]
pub extern "C" fn vivarium_last_error_message() -> *const c_char {
    ffi_catch_ptr(|| {
        LAST_ERROR.with(|cell| match cell.borrow().as_ref() {
            Some(cs) => cs.as_ptr(),
            None => ptr::null(),
        })
    })
}

/// Frees an owned UTF-8 string previously allocated by this library.
///
/// # Safety
///
/// `str_ptr` must be null or a pointer returned by a `vivarium_ffi` output string parameter that
/// has not yet been freed.
#[no_mangle]
pub unsafe extern "C" fn vivarium_string_free(str_ptr: *mut c_char) {
    ffi_catch_void(|| {
        if !str_ptr.is_null() {
            // SAFETY: Caller guarantees `str_ptr` was allocated by `CString::into_raw` inside this
            // library and has not been freed before.
            unsafe {
                drop(CString::from_raw(str_ptr));
            }
        }
    });
}

/// Allocates and configures a host handle without starting its IPC listener.
///
/// # Safety
///
/// `config` and `out_host` must be valid, properly aligned non-null pointers, and all non-null
/// C strings referenced inside `config` must be valid NUL-terminated UTF-8.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_create(
    config: *const VivariumHostConfigC,
    out_host: *mut *mut VivariumHostHandle,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if config.is_null() || out_host.is_null() {
            set_last_error("config or out_host is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `config` is valid and aligned for reading.
        let cfg = unsafe { &*config };
        // SAFETY: Caller guarantees `cfg.schema_json` (if non-null) is valid NUL-terminated UTF-8.
        let schema_json = match unsafe { read_c_str_req(cfg.schema_json, "schema_json") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        let mut host_cfg = HostConfig::new(schema_json);
        // Helper macro avoiding repeated UTF-8 error-return boilerplate for optional config strings.
        macro_rules! opt_str {
            ($field:expr) => {
                // SAFETY: Caller guarantees every non-null string pointer inside `config` is valid
                // NUL-terminated UTF-8 for the duration of `vivarium_host_create`.
                match unsafe { read_c_str_opt($field) } {
                    Ok(v) => v,
                    Err(rc) => return rc,
                }
            };
        }
        host_cfg.custom_endpoint = opt_str!(cfg.custom_endpoint);
        host_cfg.custom_auth_token = opt_str!(cfg.custom_auth_token);
        host_cfg.window_title = opt_str!(cfg.window_title).unwrap_or_default();
        host_cfg.enable_session_discovery = cfg.enable_session_discovery != 0;
        host_cfg.session_discovery_base_dir =
            opt_str!(cfg.session_discovery_base_dir).map(PathBuf::from);
        host_cfg.shared_memory_dir = opt_str!(cfg.shared_memory_dir).map(PathBuf::from);
        host_cfg.xdg_runtime_dir = opt_str!(cfg.xdg_runtime_dir);
        host_cfg.max_frame_bytes = cfg.max_frame_bytes;
        host_cfg.max_concurrent_sessions = cfg.max_concurrent_sessions;
        host_cfg.max_shm_bytes_per_session = cfg.max_shm_bytes_per_session;
        host_cfg.max_total_shm_bytes = cfg.max_total_shm_bytes;
        host_cfg.interactive_tx_timeout_ms = cfg.interactive_tx_timeout_ms;
        host_cfg.handshake_timeout_ms = cfg.handshake_timeout_ms;

        match Host::create(host_cfg) {
            Ok(host) => {
                // SAFETY: `out_host` was checked non-null and caller guarantees it is writable.
                // Handle ownership transfers to the caller until `vivarium_host_destroy`.
                unsafe {
                    *out_host = Box::into_raw(Box::new(VivariumHostHandle { host }));
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

/// Starts the IPC listener and background watcher threads for `host`.
///
/// # Safety
///
/// `host` must be a valid handle returned by [`vivarium_host_create`] that has not been destroyed.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_start(host: *mut VivariumHostHandle) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle from `vivarium_host_create`.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        match h.host.start() {
            Ok(()) => StatusCode::Ok as i32,
            Err(e) => map_err(e),
        }
    })
}

/// Stops accepting connections, wakes waiting pollers, and terminates active scripts.
///
/// # Safety
///
/// `host` must be null or a live handle returned by [`vivarium_host_create`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_stop(host: *mut VivariumHostHandle) {
    ffi_catch_void(|| {
        // SAFETY: Caller guarantees `host` is null or a live handle from `vivarium_host_create`.
        if let Some(h) = unsafe { host.as_ref() } {
            h.host.stop();
        }
    });
}

/// Stops and frees `host`.
///
/// # Safety
///
/// `host` must be null or a live handle returned by [`vivarium_host_create`]. No other thread
/// may concurrently call into `host` while or after this function runs.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_destroy(host: *mut VivariumHostHandle) {
    ffi_catch_void(|| {
        if !host.is_null() {
            // SAFETY: Caller guarantees exclusive ownership of a live handle returned by
            // `vivarium_host_create` with no concurrent callers. Stop before dropping to shut down
            // listener and script threads cleanly.
            unsafe {
                let boxed = Box::from_raw(host);
                boxed.host.stop();
                drop(boxed);
            }
        }
    });
}

/// Copies the bound IPC endpoint path into an owned UTF-8 string.
///
/// # Safety
///
/// `host` must be a live handle and `out_str` must be a valid writable pointer. Release the
/// returned string via [`vivarium_string_free`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_endpoint(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        match write_c_string(out_str, &h.host.endpoint()) {
            Ok(()) => StatusCode::Ok as i32,
            Err(rc) => rc,
        }
    })
}

/// Copies the host authentication token into an owned UTF-8 string.
///
/// # Safety
///
/// `host` must be a live handle and `out_str` must be a valid writable pointer. Release the
/// returned string via [`vivarium_string_free`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_auth_token(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        match write_c_string(out_str, h.host.auth_token()) {
            Ok(()) => StatusCode::Ok as i32,
            Err(rc) => rc,
        }
    })
}

/// Copies the unique host instance ID into an owned UTF-8 string.
///
/// # Safety
///
/// `host` must be a live handle and `out_str` must be a valid writable pointer. Release the
/// returned string via [`vivarium_string_free`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_instance_id(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        match write_c_string(out_str, h.host.instance_id()) {
            Ok(()) => StatusCode::Ok as i32,
            Err(rc) => rc,
        }
    })
}

/// Copies the session discovery file path (or `""` if disabled) into an owned UTF-8 string.
///
/// # Safety
///
/// `host` must be a live handle and `out_str` must be a valid writable pointer. Release the
/// returned string via [`vivarium_string_free`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_session_file_path(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let path = h
            .host
            .session_file_path()
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_default();
        match write_c_string(out_str, &path) {
            Ok(()) => StatusCode::Ok as i32,
            Err(rc) => rc,
        }
    })
}

/// Returns the borrowed OS-waitable wakeup handle signaled when the event queue is non-empty.
///
/// # Safety
///
/// `host` must be a live handle and `out_os_handle` must be a valid writable pointer.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_wakeup_handle(
    host: *const VivariumHostHandle,
    out_os_handle: *mut usize,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_os_handle.is_null() {
            set_last_error("out_os_handle is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: `out_os_handle` was checked non-null and caller guarantees it is writable.
        unsafe {
            *out_os_handle = h.host.wakeup_handle();
        }
        StatusCode::Ok as i32
    })
}

/// Blocks up to `timeout_ms` waiting for the next event on `host`.
///
/// # Safety
///
/// `host` must be a live handle and `out_event` must be a valid writable pointer. Free populated
/// event buffers via [`vivarium_event_free`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_wait_event(
    host: *mut VivariumHostHandle,
    timeout_ms: i64,
    out_event: *mut VivariumEventC,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_event.is_null() {
            set_last_error("out_event is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // Negative timeouts mean wait indefinitely until an event arrives or the host stops.
        let timeout = if timeout_ms < 0 {
            None
        } else {
            Some(Duration::from_millis(timeout_ms as u64))
        };
        // SAFETY: `out_event` was checked non-null and caller guarantees exclusive writable access.
        let out = unsafe { &mut *out_event };
        match h.host.wait_event(timeout) {
            Some(ev) => fill_event_c(ev, out),
            None => *out = VivariumEventC::default(),
        }
        StatusCode::Ok as i32
    })
}

/// Pops the next queued event on `host` without blocking.
///
/// # Safety
///
/// `host` must be a live handle and `out_event` must be a valid writable pointer. Free populated
/// event buffers via [`vivarium_event_free`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_try_pop_event(
    host: *mut VivariumHostHandle,
    out_event: *mut VivariumEventC,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_event.is_null() {
            set_last_error("out_event is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: `out_event` was checked non-null and caller guarantees exclusive writable access.
        let out = unsafe { &mut *out_event };
        match h.host.try_pop_event() {
            Some(ev) => fill_event_c(ev, out),
            None => *out = VivariumEventC::default(),
        }
        StatusCode::Ok as i32
    })
}

/// Frees heap buffers owned by `event` and resets its fields to zero/null.
///
/// # Safety
///
/// `event` must be null or point to a [`VivariumEventC`] populated by this library whose buffers
/// have not yet been freed.
#[no_mangle]
pub unsafe extern "C" fn vivarium_event_free(event: *mut VivariumEventC) {
    ffi_catch_void(|| {
        // SAFETY: Caller guarantees `event` is null or exclusively owned and initialized by this library.
        let Some(ev) = (unsafe { event.as_mut() }) else {
            return;
        };
        if !ev.text_utf8.is_null() {
            // SAFETY: `text_utf8` came from `CString::into_raw` in `alloc_c_string` and is freed once.
            unsafe {
                drop(CString::from_raw(ev.text_utf8));
            }
        }
        if !ev.payload_ptr.is_null() && ev.payload_len > 0 {
            // SAFETY: `(payload_ptr, payload_len)` came from `Box<[u8]>` in `alloc_bytes` and is freed once.
            unsafe {
                let slice = ptr::slice_from_raw_parts_mut(ev.payload_ptr, ev.payload_len);
                drop(Box::from_raw(slice));
            }
        }
        *ev = VivariumEventC::default();
    });
}

/// Replies to an in-flight request or transaction callback with a JSON success payload.
///
/// # Safety
///
/// `host` must be a live handle. When `json_len > 0`, `json_ptr` must be valid for reads of
/// `json_len` bytes for the duration of the call.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_reply_ok(
    host: *mut VivariumHostHandle,
    req_id: u64,
    json_ptr: *const u8,
    json_len: usize,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees `json_ptr` is readable for `json_len` bytes when `json_len > 0`.
        let bytes = match unsafe { read_bytes_checked(json_ptr, json_len, "json_ptr") } {
            Ok(b) => b,
            Err(rc) => return rc,
        };
        match h.host.reply_ok(req_id, bytes) {
            Ok(()) => StatusCode::Ok as i32,
            Err(e) => map_err(e),
        }
    })
}

/// Replies to an in-flight request or transaction callback with a JSON-RPC error payload.
///
/// # Safety
///
/// `host` must be a live handle, `message_utf8` must be valid NUL-terminated UTF-8, and when
/// `data_json_len > 0`, `data_json_ptr` must be readable for `data_json_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_reply_err(
    host: *mut VivariumHostHandle,
    req_id: u64,
    rpc_code: i32,
    message_utf8: *const c_char,
    data_json_ptr: *const u8,
    data_json_len: usize,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `message_utf8` is valid NUL-terminated UTF-8.
        let msg = match unsafe { read_c_str_opt(message_utf8) } {
            Ok(v) => v.unwrap_or_default(),
            Err(rc) => return rc,
        };
        let data = if data_json_len == 0 {
            None
        } else {
            // SAFETY: Caller guarantees `data_json_ptr` is readable for `data_json_len` bytes.
            match unsafe { read_bytes_checked(data_json_ptr, data_json_len, "data_json_ptr") } {
                Ok(b) => Some(b),
                Err(rc) => return rc,
            }
        };
        match h.host.reply_err(req_id, rpc_code, &msg, data) {
            Ok(()) => StatusCode::Ok as i32,
            Err(e) => map_err(e),
        }
    })
}

/// Emits a `$/progress` notification clamped to `[0.0, 1.0]`.
///
/// # Safety
///
/// `host` must be a live handle and any non-null `message_utf8` must be valid NUL-terminated UTF-8.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_report_progress(
    host: *mut VivariumHostHandle,
    req_id: u64,
    progress: f64,
    message_utf8: *const c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `message_utf8` is valid NUL-terminated UTF-8.
        let msg = match unsafe { read_c_str_opt(message_utf8) } {
            Ok(v) => v,
            Err(rc) => return rc,
        };
        match h.host.report_progress(req_id, progress, msg.as_deref()) {
            Ok(()) => StatusCode::Ok as i32,
            Err(e) => map_err(e),
        }
    })
}

/// Broadcasts a declared event notification to all authenticated guest sessions.
///
/// # Safety
///
/// `host` must be a live handle, `topic_utf8` must be valid NUL-terminated UTF-8, and when
/// `json_len > 0`, `json_ptr` must be readable for `json_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_publish_event(
    host: *mut VivariumHostHandle,
    topic_utf8: *const c_char,
    json_ptr: *const u8,
    json_len: usize,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `topic_utf8` is valid NUL-terminated UTF-8.
        let topic = match unsafe { read_c_str_req(topic_utf8, "topic_utf8") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        // SAFETY: Caller guarantees `json_ptr` is readable for `json_len` bytes when `json_len > 0`.
        let bytes = match unsafe { read_bytes_checked(json_ptr, json_len, "json_ptr") } {
            Ok(b) => b,
            Err(rc) => return rc,
        };
        match h.host.publish_event(&topic, bytes) {
            Ok(()) => StatusCode::Ok as i32,
            Err(e) => map_err(e),
        }
    })
}

/// Allocates and pins a zero-copy shared-memory byte buffer.
///
/// # Safety
///
/// `host` must be a live handle and `out_descriptor_json`, `out_pin`, and `out_ptr` must be valid
/// writable pointers. Release `out_descriptor_json` via [`vivarium_string_free`] and `out_pin` via
/// [`vivarium_shm_pin_destroy`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_alloc_blob(
    host: *mut VivariumHostHandle,
    byte_length: usize,
    client_read_only: i32,
    owner_session_id: u64,
    out_descriptor_json: *mut *mut c_char,
    out_pin: *mut *mut VivariumShmPinHandle,
    out_ptr: *mut *mut c_void,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_descriptor_json.is_null() || out_pin.is_null() || out_ptr.is_null() {
            set_last_error("output pointer is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // `0` represents a host-owned lease that survives guest session disconnects.
        let owner = if owner_session_id == 0 {
            None
        } else {
            Some(owner_session_id)
        };
        match h
            .host
            .shm()
            .alloc_blob(byte_length, client_read_only != 0, owner)
        {
            Ok((desc, pin)) => {
                let json = match serde_json::to_string(&desc) {
                    Ok(j) => j,
                    Err(e) => {
                        h.host.shm().release_lease_by_host(&desc.lease_id);
                        return map_err(CoreError::Json(e));
                    }
                };
                if let Err(rc) = write_c_string(out_descriptor_json, &json) {
                    h.host.shm().release_lease_by_host(&desc.lease_id);
                    return rc;
                }
                // SAFETY: `out_ptr` and `out_pin` were checked non-null and caller guarantees they
                // are writable. `pin` is boxed and transferred to the caller to keep the mapping
                // valid until `vivarium_shm_pin_destroy`.
                unsafe {
                    *out_ptr = pin.as_mut_ptr().cast();
                    *out_pin = Box::into_raw(Box::new(VivariumShmPinHandle { _pin: pin }));
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

/// Allocates and pins a DLPack-aligned shared-memory tensor.
///
/// # Safety
///
/// `host` must be a live handle, `dtype_utf8` must be valid NUL-terminated UTF-8, `shape_ptr`
/// must be readable for `rank` elements when `rank > 0`, and all `out_*` pointers must be writable.
#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_alloc_tensor(
    host: *mut VivariumHostHandle,
    dtype_utf8: *const c_char,
    shape_ptr: *const i64,
    rank: usize,
    client_read_only: i32,
    owner_session_id: u64,
    out_descriptor_json: *mut *mut c_char,
    out_pin: *mut *mut VivariumShmPinHandle,
    out_ptr: *mut *mut c_void,
    out_byte_length: *mut usize,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_descriptor_json.is_null()
            || out_pin.is_null()
            || out_ptr.is_null()
            || out_byte_length.is_null()
        {
            set_last_error("output pointer is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `dtype_utf8` is valid NUL-terminated UTF-8.
        let dtype_str = match unsafe { read_c_str_req(dtype_utf8, "dtype_utf8") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        let dtype = match DType::parse(&dtype_str) {
            Ok(d) => d,
            Err(e) => return map_err(e),
        };
        if rank > 0 && shape_ptr.is_null() {
            set_last_error(format!("shape_ptr is null with non-zero rank {rank}"));
            return StatusCode::InvalidArgument as i32;
        }
        let shape = if rank == 0 {
            &[][..]
        } else {
            // SAFETY: Caller guarantees `shape_ptr` is valid for reads of `rank` `i64` dimensions.
            unsafe { std::slice::from_raw_parts(shape_ptr, rank) }
        };
        // `0` represents a host-owned tensor lease not tied to any guest session lifetime.
        let owner = if owner_session_id == 0 {
            None
        } else {
            Some(owner_session_id)
        };
        match h
            .host
            .shm()
            .alloc_tensor(dtype, shape, client_read_only != 0, owner)
        {
            Ok((desc, pin)) => {
                let json = match serde_json::to_string(&desc) {
                    Ok(j) => j,
                    Err(e) => {
                        h.host.shm().release_lease_by_host(&desc.blob.lease_id);
                        return map_err(CoreError::Json(e));
                    }
                };
                if let Err(rc) = write_c_string(out_descriptor_json, &json) {
                    h.host.shm().release_lease_by_host(&desc.blob.lease_id);
                    return rc;
                }
                // SAFETY: All output pointers were checked non-null and are caller-writable.
                // Boxing `pin` keeps the mapped memory valid until `vivarium_shm_pin_destroy`.
                unsafe {
                    *out_ptr = pin.as_mut_ptr().cast();
                    *out_byte_length = pin.byte_length();
                    *out_pin = Box::into_raw(Box::new(VivariumShmPinHandle { _pin: pin }));
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

/// Pins an existing shared-memory lease by ID.
///
/// # Safety
///
/// `host` must be a live handle, `lease_id_utf8` must be valid NUL-terminated UTF-8, and all
/// `out_*` pointers must be valid and writable.
#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_pin_lease(
    host: *mut VivariumHostHandle,
    lease_id_utf8: *const c_char,
    out_pin: *mut *mut VivariumShmPinHandle,
    out_ptr: *mut *mut c_void,
    out_byte_length: *mut usize,
    out_read_only: *mut i32,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_pin.is_null()
            || out_ptr.is_null()
            || out_byte_length.is_null()
            || out_read_only.is_null()
        {
            set_last_error("output pointer is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `lease_id_utf8` is valid NUL-terminated UTF-8.
        let lease_id = match unsafe { read_c_str_req(lease_id_utf8, "lease_id_utf8") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        match h.host.shm().pin_lease(&lease_id) {
            Ok(pin) => {
                // SAFETY: All output pointers were checked non-null and are caller-writable.
                // Boxing `pin` holds a refcount preventing premature unmap until destroyed.
                unsafe {
                    *out_ptr = pin.as_mut_ptr().cast();
                    *out_byte_length = pin.byte_length();
                    *out_read_only = i32::from(pin.is_read_only());
                    *out_pin = Box::into_raw(Box::new(VivariumShmPinHandle { _pin: pin }));
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

/// Releases a shared-memory lease on behalf of the host.
///
/// # Safety
///
/// `host` must be a live handle and `lease_id_utf8` must be valid NUL-terminated UTF-8.
#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_release_lease(
    host: *mut VivariumHostHandle,
    lease_id_utf8: *const c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `lease_id_utf8` is valid NUL-terminated UTF-8.
        let lease_id = match unsafe { read_c_str_req(lease_id_utf8, "lease_id_utf8") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        let _ = h.host.shm().release_lease_by_host(&lease_id);
        StatusCode::Ok as i32
    })
}

/// Drops a pin reference returned by shared-memory allocation or pinning calls.
///
/// # Safety
///
/// `pin` must be null or a live handle returned by `vivarium_shm_*` that has not yet been freed.
#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_pin_destroy(pin: *mut VivariumShmPinHandle) {
    ffi_catch_void(|| {
        if !pin.is_null() {
            // SAFETY: Caller guarantees `pin` came from `Box::into_raw` in a `vivarium_shm_*` call
            // and is freed exactly once.
            unsafe {
                drop(Box::from_raw(pin));
            }
        }
    });
}

/// Exports a validated `TensorRef` JSON descriptor as a self-owning DLPack managed tensor.
///
/// # Safety
///
/// `host` must be a live handle, `tensor_ref_json` must be valid NUL-terminated UTF-8, and
/// `out_dlpack` must be writable. Free the returned tensor by calling its `deleter`.
#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_export_dlpack(
    host: *mut VivariumHostHandle,
    tensor_ref_json: *const c_char,
    out_dlpack: *mut *mut DlManagedTensor,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_dlpack.is_null() {
            set_last_error("out_dlpack is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `tensor_ref_json` is valid NUL-terminated UTF-8.
        let json = match unsafe { read_c_str_req(tensor_ref_json, "tensor_ref_json") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        let tensor_ref: TensorRef = match serde_json::from_str(&json) {
            Ok(t) => t,
            Err(e) => return map_err(CoreError::Json(e)),
        };
        match h.host.shm().export_dlpack(&tensor_ref) {
            Ok(ptr) => {
                // SAFETY: `out_dlpack` was checked non-null and is caller-writable. The returned
                // `DlManagedTensor` carries its own refcounted pin and frees itself in `deleter`.
                unsafe {
                    *out_dlpack = ptr;
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

/// Resolves a usable CPython interpreter executable path.
///
/// # Safety
///
/// Any non-null input C string must be valid NUL-terminated UTF-8; `out_executable_path` and
/// `out_source` must be valid writable pointers.
#[no_mangle]
pub unsafe extern "C" fn vivarium_python_resolve(
    preferred_path: *const c_char,
    app_base_dir: *const c_char,
    out_executable_path: *mut *mut c_char,
    out_source: *mut i32,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if out_executable_path.is_null() || out_source.is_null() {
            set_last_error("output pointer is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `preferred_path` is valid NUL-terminated UTF-8.
        let pref = match unsafe { read_c_str_opt(preferred_path) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        // SAFETY: Caller guarantees non-null `app_base_dir` is valid NUL-terminated UTF-8.
        let base = match unsafe { read_c_str_opt(app_base_dir) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        match resolve_python(pref.as_deref(), base.as_deref(), None, None) {
            Ok((path, source)) => {
                if let Err(rc) = write_c_string(out_executable_path, &path.to_string_lossy()) {
                    return rc;
                }
                // SAFETY: `out_source` was checked non-null and caller guarantees it is writable.
                unsafe {
                    *out_source = source as i32;
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

/// Spawns a supervised Python script asynchronously and returns its process ID.
///
/// # Safety
///
/// `host` must be a live started handle, `options` and `out_proc_id` must be valid pointers, and
/// all referenced C strings and pointer arrays inside `options` must be valid for the call.
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_spawn_script(
    host: *mut VivariumHostHandle,
    options: *const VivariumScriptOptionsC,
    out_proc_id: *mut u64,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if options.is_null() || out_proc_id.is_null() {
            set_last_error("options or out_proc_id is null");
            return StatusCode::InvalidArgument as i32;
        }
        // SAFETY: Caller guarantees non-null `host` points to a live started handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        // SAFETY: Caller guarantees non-null `options` is valid and aligned for reading.
        let opts = unsafe { &*options };
        // SAFETY: Caller guarantees `opts.script_path` (if non-null) is valid NUL-terminated UTF-8.
        let script_path = match unsafe { read_c_str_req(opts.script_path, "script_path") } {
            Ok(s) => PathBuf::from(s),
            Err(rc) => return rc,
        };
        let mut script_opts = ScriptOptions::new(script_path);
        // SAFETY: Caller guarantees non-null `opts.python_executable` is valid NUL-terminated UTF-8.
        script_opts.python_executable = match unsafe { read_c_str_opt(opts.python_executable) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        // SAFETY: Caller guarantees non-null `opts.app_base_directory` is valid NUL-terminated UTF-8.
        script_opts.app_base_directory = match unsafe { read_c_str_opt(opts.app_base_directory) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        // SAFETY: Caller guarantees non-null `opts.sdk_directory` is valid NUL-terminated UTF-8.
        script_opts.sdk_directory = match unsafe { read_c_str_opt(opts.sdk_directory) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        script_opts.timeout_ms = opts.timeout_ms;
        // Preserve C ABI contract: 0 keeps ScriptOptions's default 1 MiB cap, and usize::MAX
        // disables truncation (mapped to ScriptOptions's 0 unlimited sentinel).
        if opts.max_captured_output_bytes == usize::MAX {
            script_opts.max_captured_output_bytes = 0;
        } else if opts.max_captured_output_bytes > 0 {
            script_opts.max_captured_output_bytes = opts.max_captured_output_bytes;
        }

        if opts.arg_count > 0 {
            if opts.args.is_null() {
                set_last_error("args is null with non-zero arg_count");
                return StatusCode::InvalidArgument as i32;
            }
            // SAFETY: Caller guarantees `opts.args` holds `opts.arg_count` readable string pointers.
            let raw_args = unsafe { std::slice::from_raw_parts(opts.args, opts.arg_count) };
            for &p in raw_args {
                // SAFETY: Each element of `args` is guaranteed to be valid NUL-terminated UTF-8.
                match unsafe { read_c_str_req(p, "args[i]") } {
                    Ok(s) => script_opts.args.push(s),
                    Err(rc) => return rc,
                }
            }
        }

        if opts.env_count > 0 {
            if opts.env_keys.is_null() || opts.env_values.is_null() {
                set_last_error("env_keys or env_values is null with non-zero env_count");
                return StatusCode::InvalidArgument as i32;
            }
            // SAFETY: Caller guarantees both `env_keys` and `env_values` hold `env_count` pointers.
            let keys = unsafe { std::slice::from_raw_parts(opts.env_keys, opts.env_count) };
            // SAFETY: See above; `env_values` was checked non-null for `env_count` elements.
            let vals = unsafe { std::slice::from_raw_parts(opts.env_values, opts.env_count) };
            for i in 0..opts.env_count {
                // SAFETY: Caller guarantees each env key pointer is valid NUL-terminated UTF-8.
                let k = match unsafe { read_c_str_req(keys[i], "env_keys[i]") } {
                    Ok(s) => s,
                    Err(rc) => return rc,
                };
                // SAFETY: Caller guarantees each non-null env value pointer is valid UTF-8;
                // `NULL` explicitly removes the variable from the child environment.
                let v = match unsafe { read_c_str_opt(vals[i]) } {
                    Ok(s) => s,
                    Err(rc) => return rc,
                };
                script_opts.env_overrides.push((k, v));
            }
        }

        match h.host.spawn_script(&script_opts) {
            Ok(proc_id) => {
                // SAFETY: `out_proc_id` was checked non-null and caller guarantees it is writable.
                unsafe {
                    *out_proc_id = proc_id;
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

/// Terminates a running supervised Python script and its child process tree.
///
/// # Safety
///
/// `host` must be a live handle returned by [`vivarium_host_create`].
#[no_mangle]
pub unsafe extern "C" fn vivarium_host_kill_script(
    host: *mut VivariumHostHandle,
    proc_id: u64,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null `host` points to a live handle.
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let _ = h.host.kill_script(proc_id);
        StatusCode::Ok as i32
    })
}

/// C ABI mirror of `vivarium_python_bundle_options_t` passed to [`vivarium_python_ensure_bundle`].
#[repr(C)]
pub struct VivariumPythonBundleOptionsC {
    /// Required NUL-terminated UTF-8 destination directory for the bundle subdirectory.
    pub output_dir: *const c_char,
    /// Optional subdirectory name inside `output_dir`; `NULL` uses `"python"`.
    pub output_subdir: *const c_char,
    /// Optional CPython version string (for example `"3.14.11"`); `NULL` uses the default.
    pub version: *const c_char,
    /// Optional distribution flavor (`"embed"` or `"standalone"`); `NULL` picks the platform default.
    pub distribution: *const c_char,
    /// Optional target runtime identifier (for example `"win-x64"`); `NULL` detects the host RID.
    pub rid: *const c_char,
    /// Optional archive cache directory override; `NULL` uses the OS user cache directory.
    pub cache_dir: *const c_char,
    /// Optional local archive path to extract instead of downloading.
    pub archive_path: *const c_char,
    /// Optional download URL overriding the built-in manifest.
    pub archive_url: *const c_char,
    /// Optional expected SHA-256 hex digest used to verify the archive.
    pub archive_sha256: *const c_char,
    /// Optional array of `package_count` NUL-terminated UTF-8 pip requirement strings.
    pub packages: *const *const c_char,
    /// Number of entries in `packages`.
    pub package_count: usize,
    /// Optional path to a `requirements.txt` file installed into the bundle.
    pub requirements_path: *const c_char,
    /// Optional local wheelhouse directory passed via `--find-links`.
    pub wheelhouse_dir: *const c_char,
    /// Non-zero to disallow network access during provisioning and package installation.
    pub offline: i32,
}

/// Ensures a portable CPython bundle exists and optionally installs packages into it.
///
/// # Safety
///
/// - `options` must point to a valid, initialized [`VivariumPythonBundleOptionsC`] whose non-null
///   string pointers are valid NUL-terminated UTF-8 strings for the duration of the call.
/// - When `options.package_count > 0`, `options.packages` must point to `package_count` readable
///   non-null NUL-terminated UTF-8 string pointers.
/// - `out_executable_path` must be a valid, aligned writable pointer; on success it receives an
///   owned string that must be freed with [`vivarium_string_free`].
/// - If `out_cache_hit` is non-null, it must be valid for writing a single `i32`.
#[no_mangle]
pub unsafe extern "C" fn vivarium_python_ensure_bundle(
    options: *const VivariumPythonBundleOptionsC,
    out_executable_path: *mut *mut c_char,
    out_cache_hit: *mut i32,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        if options.is_null() || out_executable_path.is_null() {
            set_last_error("options or out_executable_path is null");
            return StatusCode::InvalidArgument as i32;
        }
        #[cfg(not(feature = "python-provisioner"))]
        {
            let _ = out_cache_hit;
            set_last_error("vivarium_ffi was built without 'python-provisioner' feature");
            StatusCode::Internal as i32
        }
        #[cfg(feature = "python-provisioner")]
        {
            // SAFETY: Caller guarantees non-null `options` is valid and aligned for reading.
            let opts = unsafe { &*options };
            // SAFETY: Caller guarantees `opts.output_dir` (if non-null) is valid NUL-terminated UTF-8.
            let output_dir = match unsafe { read_c_str_req(opts.output_dir, "output_dir") } {
                Ok(s) => PathBuf::from(s),
                Err(rc) => return rc,
            };
            let mut req = vivarium_python::BundleOptions::new(output_dir);
            // Helper macro converting optional C string fields to `Option<String>` with early return.
            macro_rules! opt_s {
                ($f:expr) => {
                    // SAFETY: Caller guarantees every non-null string pointer inside `options` is valid
                    // NUL-terminated UTF-8 for the duration of `vivarium_python_ensure_bundle`.
                    match unsafe { read_c_str_opt($f) } {
                        Ok(v) => v,
                        Err(rc) => return rc,
                    }
                };
            }
            if let Some(sub) = opt_s!(opts.output_subdir).filter(|s| !s.is_empty()) {
                req.output_subdir = sub;
            }
            req.version = opt_s!(opts.version);
            req.distribution = opt_s!(opts.distribution);
            req.rid = opt_s!(opts.rid);
            req.cache_dir = opt_s!(opts.cache_dir).map(PathBuf::from);
            req.archive_path = opt_s!(opts.archive_path).map(PathBuf::from);
            req.archive_url = opt_s!(opts.archive_url);
            req.archive_sha256 = opt_s!(opts.archive_sha256);
            req.requirements = opt_s!(opts.requirements_path).map(PathBuf::from);
            req.wheelhouse = opt_s!(opts.wheelhouse_dir).map(PathBuf::from);
            req.offline = opts.offline != 0;
            if opts.package_count > 0 {
                if opts.packages.is_null() {
                    set_last_error("packages is null with non-zero package_count");
                    return StatusCode::InvalidArgument as i32;
                }
                // SAFETY: Caller guarantees `opts.packages` holds `package_count` readable pointers.
                let slice =
                    unsafe { std::slice::from_raw_parts(opts.packages, opts.package_count) };
                for &p in slice {
                    // SAFETY: Each package specifier pointer is guaranteed to be valid UTF-8.
                    match unsafe { read_c_str_req(p, "packages[i]") } {
                        Ok(s) => req.packages.push(s),
                        Err(rc) => return rc,
                    }
                }
            }
            match vivarium_python::ensure_bundle(&req) {
                Ok(res) => {
                    if let Err(rc) =
                        write_c_string(out_executable_path, &res.executable_path.to_string_lossy())
                    {
                        return rc;
                    }
                    if !out_cache_hit.is_null() {
                        // SAFETY: `out_cache_hit` was checked non-null and caller guarantees it is writable.
                        unsafe {
                            *out_cache_hit = i32::from(res.cache_hit);
                        }
                    }
                    StatusCode::Ok as i32
                }
                Err(e) => {
                    set_last_error(e.to_string());
                    StatusCode::Internal as i32
                }
            }
        }
    })
}

/// Exports a Python guest SDK package generated from a validated `SchemaIr` JSON string.
///
/// Uses the Rust Python guest SDK generator (`vivarium_codegen::python`) so every host language
/// emits identical guest packages without duplicating code generation logic.
///
/// # Safety
///
/// - `schema_json` and `out_dir` must be valid, non-null, NUL-terminated UTF-8 strings for the
///   duration of the call.
#[no_mangle]
pub unsafe extern "C" fn vivarium_python_export_sdk(
    schema_json: *const c_char,
    out_dir: *const c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        // SAFETY: Caller guarantees non-null pointers are valid NUL-terminated UTF-8 strings.
        let schema_str = match unsafe { read_c_str_req(schema_json, "schema_json") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        // SAFETY: Caller guarantees non-null pointers are valid NUL-terminated UTF-8 strings.
        let out_dir_str = match unsafe { read_c_str_req(out_dir, "out_dir") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        let ir = match vivarium_schema::SchemaIr::from_json(&schema_str) {
            Ok(ir) => ir,
            Err(e) => {
                set_last_error(format!("invalid schema IR JSON: {e}"));
                return StatusCode::InvalidArgument as i32;
            }
        };
        let files = match vivarium_codegen::python::generate_python_sdk(&ir) {
            Ok(files) => files,
            Err(e) => {
                set_last_error(format!("Python SDK codegen failed: {e}"));
                return StatusCode::Internal as i32;
            }
        };
        let base_dir = std::path::Path::new(&out_dir_str);
        for gf in files {
            let rel = std::path::Path::new(&gf.relative_path);
            // Reject absolute paths or parent traversal segments before touching the filesystem.
            if rel.is_absolute()
                || rel.components().any(|c| {
                    matches!(
                        c,
                        std::path::Component::ParentDir
                            | std::path::Component::RootDir
                            | std::path::Component::Prefix(_)
                    )
                })
            {
                set_last_error(format!(
                    "unsafe relative path emitted by codegen: {}",
                    gf.relative_path
                ));
                return StatusCode::Internal as i32;
            }
            let dest = base_dir.join(rel);
            if let Some(parent) = dest.parent() {
                if let Err(e) = std::fs::create_dir_all(parent) {
                    set_last_error(format!(
                        "failed to create directory '{}': {e}",
                        parent.display()
                    ));
                    return StatusCode::Io as i32;
                }
            }
            if let Err(e) = std::fs::write(&dest, gf.content.as_bytes()) {
                set_last_error(format!("failed to write '{}': {e}", dest.display()));
                return StatusCode::Io as i32;
            }
        }
        StatusCode::Ok as i32
    })
}

/// Unit tests verifying C header parity and panic containment across the ABI boundary.
#[cfg(test)]
mod tests {
    use super::*;

    /// Verifies every exported `extern "C"` symbol in this file is declared in `vivarium_ffi.h`.
    #[test]
    fn header_declares_every_exported_symbol() {
        let header = include_str!("../include/vivarium_ffi.h");
        let self_src = include_str!("lib.rs");
        let mut count = 0usize;
        for line in self_src.lines() {
            let trimmed = line.trim();
            if let Some(rest) = trimmed
                .strip_prefix("pub extern \"C\" fn ")
                .or_else(|| trimmed.strip_prefix("pub unsafe extern \"C\" fn "))
            {
                let name = rest.split('(').next().unwrap();
                assert!(
                    header.contains(name),
                    "exported C ABI symbol '{name}' missing from vivarium_ffi.h"
                );
                count += 1;
            }
        }
        assert!(
            count >= 25,
            "expected at least 25 exported C ABI functions, found {count}"
        );
    }

    /// Verifies panics inside `ffi_catch_status` are captured into `LAST_ERROR` and returned as
    /// `StatusCode::Internal` rather than unwinding across C.
    #[test]
    fn ffi_catch_status_converts_panic_to_internal_error() {
        let rc = ffi_catch_status(|| -> i32 { panic!("boom") });
        assert_eq!(rc, StatusCode::Internal as i32);
        // SAFETY: `ffi_catch_status` just populated `LAST_ERROR` on this thread with a valid
        // NUL-terminated UTF-8 `CString`, and no other FFI call runs on this thread until read.
        let msg = unsafe { CStr::from_ptr(vivarium_last_error_message()) }
            .to_str()
            .unwrap()
            .to_string();
        assert!(msg.contains("boom"), "unexpected error message: {msg}");
    }
}
