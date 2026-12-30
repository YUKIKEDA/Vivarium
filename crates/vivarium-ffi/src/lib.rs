//! Pure C99 Poll ABI boundary (`vivarium_ffi`).
//!
//! Exports forward-only functions matching `include/vivarium_ffi.h` with zero reverse callbacks.

#![allow(clippy::missing_safety_doc)]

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
    static LAST_ERROR: RefCell<Option<CString>> = const { RefCell::new(None) };
}

fn set_last_error(msg: impl Into<String>) {
    let raw = msg.into().replace('\0', " ");
    LAST_ERROR.with(|cell| {
        *cell.borrow_mut() = CString::new(raw).ok();
    });
}

fn clear_last_error() {
    LAST_ERROR.with(|cell| {
        *cell.borrow_mut() = None;
    });
}

fn panic_payload_message(payload: Box<dyn std::any::Any + Send>) -> String {
    if let Some(s) = payload.downcast_ref::<&str>() {
        (*s).to_string()
    } else if let Some(s) = payload.downcast_ref::<String>() {
        s.clone()
    } else {
        "unknown panic".to_string()
    }
}

fn ffi_catch_status(f: impl FnOnce() -> i32) -> i32 {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(rc) => rc,
        Err(payload) => {
            let msg = panic_payload_message(payload);
            let _ = catch_unwind(AssertUnwindSafe(|| {
                set_last_error(format!("FFI panic: {msg}"));
            }));
            StatusCode::Internal as i32
        }
    }
}

fn ffi_catch_void(f: impl FnOnce()) {
    let _ = catch_unwind(AssertUnwindSafe(f));
}

fn ffi_catch_ptr<T>(f: impl FnOnce() -> *const T) -> *const T {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or(ptr::null())
}

fn map_err(err: CoreError) -> i32 {
    set_last_error(err.to_string());
    err.status_code() as i32
}

unsafe fn read_c_str_opt(ptr: *const c_char) -> Result<Option<String>, i32> {
    if ptr.is_null() {
        return Ok(None);
    }
    match unsafe { CStr::from_ptr(ptr) }.to_str() {
        Ok(s) => Ok(Some(s.to_string())),
        Err(_) => {
            set_last_error("input C string is not valid UTF-8");
            Err(StatusCode::InvalidArgument as i32)
        }
    }
}

unsafe fn read_c_str_req(ptr: *const c_char, name: &str) -> Result<String, i32> {
    match unsafe { read_c_str_opt(ptr) }? {
        Some(s) => Ok(s),
        None => {
            set_last_error(format!("required argument '{name}' is null"));
            Err(StatusCode::InvalidArgument as i32)
        }
    }
}

unsafe fn read_bytes_checked<'a>(ptr: *const u8, len: usize, name: &str) -> Result<&'a [u8], i32> {
    if len == 0 {
        return Ok(&[]);
    }
    if ptr.is_null() {
        set_last_error(format!(
            "argument '{name}' is null with non-zero length {len}"
        ));
        return Err(StatusCode::InvalidArgument as i32);
    }
    Ok(unsafe { std::slice::from_raw_parts(ptr, len) })
}

fn write_c_string(out: *mut *mut c_char, value: &str) -> Result<(), i32> {
    if out.is_null() {
        set_last_error("output string pointer is null");
        return Err(StatusCode::InvalidArgument as i32);
    }
    let cs = CString::new(value.replace('\0', "")).map_err(|_| {
        set_last_error("string conversion failed");
        StatusCode::Internal as i32
    })?;
    unsafe {
        *out = cs.into_raw();
    }
    Ok(())
}

/// Opaque host handle exposed across the C99 ABI.
pub struct VivariumHostHandle {
    host: Host,
}

/// Opaque refcounted shared-memory pin handle exposed across the C99 ABI.
pub struct VivariumShmPinHandle {
    _pin: ShmPin,
}

#[repr(C)]
pub struct VivariumHostConfigC {
    pub schema_json: *const c_char,
    pub custom_endpoint: *const c_char,
    pub custom_auth_token: *const c_char,
    pub window_title: *const c_char,
    pub enable_session_discovery: i32,
    pub session_discovery_base_dir: *const c_char,
    pub shared_memory_dir: *const c_char,
    pub xdg_runtime_dir: *const c_char,
    pub max_frame_bytes: usize,
    pub max_concurrent_sessions: usize,
    pub max_shm_bytes_per_session: usize,
    pub max_total_shm_bytes: usize,
    pub interactive_tx_timeout_ms: i64,
    pub handshake_timeout_ms: i64,
}

#[repr(C)]
pub struct VivariumEventC {
    pub kind: i32,
    pub req_id: u64,
    pub tx_id: u64,
    pub session_id: u64,
    pub proc_id: u64,
    pub is_query: u8,
    pub is_stderr: u8,
    pub timed_out: u8,
    pub cancelled: u8,
    pub exit_code: i32,
    pub text_utf8: *mut c_char,
    pub payload_ptr: *mut u8,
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

#[repr(C)]
pub struct VivariumScriptOptionsC {
    pub script_path: *const c_char,
    pub python_executable: *const c_char,
    pub app_base_directory: *const c_char,
    pub sdk_directory: *const c_char,
    pub args: *const *const c_char,
    pub arg_count: usize,
    pub env_keys: *const *const c_char,
    pub env_values: *const *const c_char,
    pub env_count: usize,
    pub timeout_ms: i64,
    pub max_captured_output_bytes: usize,
}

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

fn alloc_c_string(s: &str) -> *mut c_char {
    CString::new(s.replace('\0', ""))
        .map(CString::into_raw)
        .unwrap_or(ptr::null_mut())
}

fn alloc_bytes(bytes: Vec<u8>) -> (*mut u8, usize) {
    if bytes.is_empty() {
        return (ptr::null_mut(), 0);
    }
    let mut boxed = bytes.into_boxed_slice();
    let len = boxed.len();
    let ptr = boxed.as_mut_ptr();
    std::mem::forget(boxed);
    (ptr, len)
}

#[no_mangle]
pub extern "C" fn vivarium_last_error_message() -> *const c_char {
    ffi_catch_ptr(|| {
        LAST_ERROR.with(|cell| match cell.borrow().as_ref() {
            Some(cs) => cs.as_ptr(),
            None => ptr::null(),
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_string_free(str_ptr: *mut c_char) {
    ffi_catch_void(|| {
        if !str_ptr.is_null() {
            unsafe {
                drop(CString::from_raw(str_ptr));
            }
        }
    });
}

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
        let cfg = unsafe { &*config };
        let schema_json = match unsafe { read_c_str_req(cfg.schema_json, "schema_json") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        let mut host_cfg = HostConfig::new(schema_json);
        macro_rules! opt_str {
            ($field:expr) => {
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
                unsafe {
                    *out_host = Box::into_raw(Box::new(VivariumHostHandle { host }));
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_start(host: *mut VivariumHostHandle) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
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

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_stop(host: *mut VivariumHostHandle) {
    ffi_catch_void(|| {
        if let Some(h) = unsafe { host.as_ref() } {
            h.host.stop();
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_destroy(host: *mut VivariumHostHandle) {
    ffi_catch_void(|| {
        if !host.is_null() {
            unsafe {
                let boxed = Box::from_raw(host);
                boxed.host.stop();
                drop(boxed);
            }
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_endpoint(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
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

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_auth_token(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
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

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_instance_id(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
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

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_get_session_file_path(
    host: *const VivariumHostHandle,
    out_str: *mut *mut c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        unsafe {
            *out_os_handle = h.host.wakeup_handle();
        }
        StatusCode::Ok as i32
    })
}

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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let timeout = if timeout_ms < 0 {
            None
        } else {
            Some(Duration::from_millis(timeout_ms as u64))
        };
        let out = unsafe { &mut *out_event };
        match h.host.wait_event(timeout) {
            Some(ev) => fill_event_c(ev, out),
            None => *out = VivariumEventC::default(),
        }
        StatusCode::Ok as i32
    })
}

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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let out = unsafe { &mut *out_event };
        match h.host.try_pop_event() {
            Some(ev) => fill_event_c(ev, out),
            None => *out = VivariumEventC::default(),
        }
        StatusCode::Ok as i32
    })
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_event_free(event: *mut VivariumEventC) {
    ffi_catch_void(|| {
        let Some(ev) = (unsafe { event.as_mut() }) else {
            return;
        };
        if !ev.text_utf8.is_null() {
            unsafe {
                drop(CString::from_raw(ev.text_utf8));
            }
        }
        if !ev.payload_ptr.is_null() && ev.payload_len > 0 {
            unsafe {
                let slice = ptr::slice_from_raw_parts_mut(ev.payload_ptr, ev.payload_len);
                drop(Box::from_raw(slice));
            }
        }
        *ev = VivariumEventC::default();
    });
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_reply_ok(
    host: *mut VivariumHostHandle,
    req_id: u64,
    json_ptr: *const u8,
    json_len: usize,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let msg = match unsafe { read_c_str_opt(message_utf8) } {
            Ok(v) => v.unwrap_or_default(),
            Err(rc) => return rc,
        };
        let data = if data_json_len == 0 {
            None
        } else {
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

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_report_progress(
    host: *mut VivariumHostHandle,
    req_id: u64,
    progress: f64,
    message_utf8: *const c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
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

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_publish_event(
    host: *mut VivariumHostHandle,
    topic_utf8: *const c_char,
    json_ptr: *const u8,
    json_len: usize,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let topic = match unsafe { read_c_str_req(topic_utf8, "topic_utf8") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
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
                    Err(e) => return map_err(CoreError::Json(e)),
                };
                if let Err(rc) = write_c_string(out_descriptor_json, &json) {
                    return rc;
                }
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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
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
            unsafe { std::slice::from_raw_parts(shape_ptr, rank) }
        };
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
                    Err(e) => return map_err(CoreError::Json(e)),
                };
                if let Err(rc) = write_c_string(out_descriptor_json, &json) {
                    return rc;
                }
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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let lease_id = match unsafe { read_c_str_req(lease_id_utf8, "lease_id_utf8") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        match h.host.shm().pin_lease(&lease_id) {
            Ok(pin) => {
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

#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_release_lease(
    host: *mut VivariumHostHandle,
    lease_id_utf8: *const c_char,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let lease_id = match unsafe { read_c_str_req(lease_id_utf8, "lease_id_utf8") } {
            Ok(s) => s,
            Err(rc) => return rc,
        };
        let _ = h.host.shm().release_lease_by_host(&lease_id);
        StatusCode::Ok as i32
    })
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_shm_pin_destroy(pin: *mut VivariumShmPinHandle) {
    ffi_catch_void(|| {
        if !pin.is_null() {
            unsafe {
                drop(Box::from_raw(pin));
            }
        }
    });
}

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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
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
                unsafe {
                    *out_dlpack = ptr;
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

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
        let pref = match unsafe { read_c_str_opt(preferred_path) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        let base = match unsafe { read_c_str_opt(app_base_dir) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        match resolve_python(pref.as_deref(), base.as_deref(), None, None) {
            Ok((path, source)) => {
                if let Err(rc) = write_c_string(out_executable_path, &path.to_string_lossy()) {
                    return rc;
                }
                unsafe {
                    *out_source = source as i32;
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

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
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let opts = unsafe { &*options };
        let script_path = match unsafe { read_c_str_req(opts.script_path, "script_path") } {
            Ok(s) => PathBuf::from(s),
            Err(rc) => return rc,
        };
        let mut script_opts = ScriptOptions::new(script_path);
        script_opts.python_executable = match unsafe { read_c_str_opt(opts.python_executable) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        script_opts.app_base_directory = match unsafe { read_c_str_opt(opts.app_base_directory) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        script_opts.sdk_directory = match unsafe { read_c_str_opt(opts.sdk_directory) } {
            Ok(v) => v.map(PathBuf::from),
            Err(rc) => return rc,
        };
        script_opts.timeout_ms = opts.timeout_ms;
        script_opts.max_captured_output_bytes = opts.max_captured_output_bytes;

        if opts.arg_count > 0 {
            if opts.args.is_null() {
                set_last_error("args is null with non-zero arg_count");
                return StatusCode::InvalidArgument as i32;
            }
            let raw_args = unsafe { std::slice::from_raw_parts(opts.args, opts.arg_count) };
            for &p in raw_args {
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
            let keys = unsafe { std::slice::from_raw_parts(opts.env_keys, opts.env_count) };
            let vals = unsafe { std::slice::from_raw_parts(opts.env_values, opts.env_count) };
            for i in 0..opts.env_count {
                let k = match unsafe { read_c_str_req(keys[i], "env_keys[i]") } {
                    Ok(s) => s,
                    Err(rc) => return rc,
                };
                let v = match unsafe { read_c_str_opt(vals[i]) } {
                    Ok(s) => s,
                    Err(rc) => return rc,
                };
                script_opts.env_overrides.push((k, v));
            }
        }

        match h.host.spawn_script(&script_opts) {
            Ok(proc_id) => {
                unsafe {
                    *out_proc_id = proc_id;
                }
                StatusCode::Ok as i32
            }
            Err(e) => map_err(e),
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn vivarium_host_kill_script(
    host: *mut VivariumHostHandle,
    proc_id: u64,
) -> i32 {
    ffi_catch_status(|| {
        clear_last_error();
        let Some(h) = (unsafe { host.as_ref() }) else {
            set_last_error("host handle is null");
            return StatusCode::InvalidArgument as i32;
        };
        let _ = h.host.kill_script(proc_id);
        StatusCode::Ok as i32
    })
}

#[cfg(test)]
mod tests {
    use super::*;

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

    #[test]
    fn ffi_catch_status_converts_panic_to_internal_error() {
        let rc = ffi_catch_status(|| -> i32 { panic!("boom") });
        assert_eq!(rc, StatusCode::Internal as i32);
        let msg = unsafe { CStr::from_ptr(vivarium_last_error_message()) }
            .to_str()
            .unwrap()
            .to_string();
        assert!(msg.contains("boom"), "unexpected error message: {msg}");
    }
}
