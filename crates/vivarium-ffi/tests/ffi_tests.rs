//! Integration tests exercising the C99 `vivarium_ffi` lifecycle, shared-memory pinning,
//! DLPack export lifetime safety, and invalid-argument checks.

use std::ffi::{c_char, c_void, CStr, CString};
use std::ptr;

use vivarium_core::StatusCode;
use vivarium_ffi::{
    vivarium_event_free, vivarium_host_create, vivarium_host_destroy, vivarium_host_get_auth_token,
    vivarium_host_get_endpoint, vivarium_host_get_wakeup_handle, vivarium_host_start,
    vivarium_host_wait_event, vivarium_shm_alloc_tensor, vivarium_shm_export_dlpack,
    vivarium_shm_pin_destroy, vivarium_shm_pin_lease, vivarium_shm_release_lease,
    vivarium_string_free, VivariumEventC, VivariumHostConfigC, VivariumHostHandle,
    VivariumShmPinHandle,
};

/// Copies an owned NUL-terminated UTF-8 string returned by `vivarium_ffi` into a Rust `String`
/// and releases the C allocation via [`vivarium_string_free`].
fn take_c_string(ptr: *mut c_char) -> String {
    assert!(!ptr.is_null());
    // SAFETY: `ptr` is non-null and was just returned by a `vivarium_ffi` output parameter that
    // guarantees a valid NUL-terminated UTF-8 allocation owned by the caller.
    let s = unsafe { CStr::from_ptr(ptr) }.to_str().unwrap().to_string();
    // SAFETY: `ptr` has not been freed yet and originated from `vivarium_ffi`.
    unsafe { vivarium_string_free(ptr) };
    s
}

/// Verifies host create/start/query, shared-memory tensor allocation/pinning, DLPack export
/// surviving early lease release, event timeout polling, and null-pointer error handling.
#[test]
fn ffi_lifecycle_shm_and_dlpack_roundtrip() {
    let schema_json = serde_json::json!({
        "schemaVersion": "0.1",
        "packageName": "ffi_demo",
        "envPrefix": "FFI_DEMO",
        "appFolder": "ffi_demo",
        "methods": [
            {
                "wireName": "ping",
                "namespace": "",
                "name": "ping",
                "kind": "query",
                "returnType": { "kind": "bool" }
            }
        ]
    })
    .to_string();
    let schema_c = CString::new(schema_json).unwrap();

    let cfg = VivariumHostConfigC {
        schema_json: schema_c.as_ptr(),
        custom_endpoint: ptr::null(),
        custom_auth_token: ptr::null(),
        window_title: ptr::null(),
        enable_session_discovery: 0,
        session_discovery_base_dir: ptr::null(),
        shared_memory_dir: ptr::null(),
        xdg_runtime_dir: ptr::null(),
        max_frame_bytes: 0,
        max_concurrent_sessions: 0,
        max_shm_bytes_per_session: 0,
        max_total_shm_bytes: 0,
        interactive_tx_timeout_ms: 0,
        handshake_timeout_ms: 0,
    };

    let mut host: *mut VivariumHostHandle = ptr::null_mut();
    assert_eq!(
        // SAFETY: `cfg` and `host` are valid aligned stack values, and `schema_c` lives for the call.
        unsafe { vivarium_host_create(&cfg, &mut host) },
        StatusCode::Ok as i32
    );
    assert!(!host.is_null());
    // SAFETY: `host` was just created by `vivarium_host_create` and is still live.
    assert_eq!(unsafe { vivarium_host_start(host) }, StatusCode::Ok as i32);

    let mut ep_ptr: *mut c_char = ptr::null_mut();
    assert_eq!(
        // SAFETY: `host` is live and `ep_ptr` is a valid writable out-parameter.
        unsafe { vivarium_host_get_endpoint(host, &mut ep_ptr) },
        StatusCode::Ok as i32
    );
    assert!(!take_c_string(ep_ptr).is_empty());

    let mut tok_ptr: *mut c_char = ptr::null_mut();
    assert_eq!(
        // SAFETY: `host` is live and `tok_ptr` is a valid writable out-parameter.
        unsafe { vivarium_host_get_auth_token(host, &mut tok_ptr) },
        StatusCode::Ok as i32
    );
    assert!(!take_c_string(tok_ptr).is_empty());

    let mut wakeup: usize = 0;
    assert_eq!(
        // SAFETY: `host` is live and `wakeup` is a valid writable out-parameter.
        unsafe { vivarium_host_get_wakeup_handle(host, &mut wakeup) },
        StatusCode::Ok as i32
    );
    assert_ne!(wakeup, 0);

    // SHM tensor allocation, mutation, pin, DLPack export, and release.
    let dtype = CString::new("f32").unwrap();
    let shape = [2i64, 3i64];
    let mut desc_ptr: *mut c_char = ptr::null_mut();
    let mut pin1: *mut VivariumShmPinHandle = ptr::null_mut();
    let mut data_ptr: *mut c_void = ptr::null_mut();
    let mut byte_len: usize = 0;
    assert_eq!(
        // SAFETY: `host` is live, `dtype` is valid UTF-8, `shape` has length 2, and all out-pointers
        // reference live stack locals.
        unsafe {
            vivarium_shm_alloc_tensor(
                host,
                dtype.as_ptr(),
                shape.as_ptr(),
                shape.len(),
                0,
                0,
                &mut desc_ptr,
                &mut pin1,
                &mut data_ptr,
                &mut byte_len,
            )
        },
        StatusCode::Ok as i32
    );
    assert_eq!(byte_len, 24);
    assert!(!data_ptr.is_null());
    // SAFETY: `pin1` keeps the 24-byte writable mapping alive and aligned for `f32`.
    unsafe {
        std::ptr::write(data_ptr.cast::<f32>(), 7.25);
    }
    let desc_json = take_c_string(desc_ptr);
    let parsed: serde_json::Value = serde_json::from_str(&desc_json).unwrap();
    let lease_id = parsed["blob"]["leaseId"].as_str().unwrap();
    let lease_c = CString::new(lease_id).unwrap();

    let mut pin2: *mut VivariumShmPinHandle = ptr::null_mut();
    let mut data2: *mut c_void = ptr::null_mut();
    let mut len2: usize = 0;
    let mut ro: i32 = -1;
    assert_eq!(
        // SAFETY: `host` is live, `lease_c` is valid NUL-terminated UTF-8, and all out-pointers are valid.
        unsafe {
            vivarium_shm_pin_lease(
                host,
                lease_c.as_ptr(),
                &mut pin2,
                &mut data2,
                &mut len2,
                &mut ro,
            )
        },
        StatusCode::Ok as i32
    );
    assert_eq!(len2, 24);
    assert_eq!(ro, 0);
    // SAFETY: `pin2` pins the same 24-byte mapping initialized with `7.25f32` above.
    assert_eq!(unsafe { std::ptr::read(data2.cast::<f32>()) }, 7.25);

    let desc_c = CString::new(desc_json).unwrap();
    let mut dlpack = ptr::null_mut();
    assert_eq!(
        // SAFETY: `host` is live, `desc_c` is valid UTF-8 JSON, and `dlpack` is writable.
        unsafe { vivarium_shm_export_dlpack(host, desc_c.as_ptr(), &mut dlpack) },
        StatusCode::Ok as i32
    );
    assert!(!dlpack.is_null());

    // Release while pins & DLPack are still live; refcounted backing storage must stay mapped (UAF-safe).
    assert_eq!(
        // SAFETY: `host` is live and `lease_c` is valid NUL-terminated UTF-8.
        unsafe { vivarium_shm_release_lease(host, lease_c.as_ptr()) },
        StatusCode::Ok as i32
    );
    // SAFETY: `dlpack` holds its own internal pin keeping `data` readable until `deleter` runs;
    // `pin2` and `pin1` are each live handles destroyed exactly once after the DLPack deleter.
    unsafe {
        assert_eq!(std::ptr::read((*dlpack).dl_tensor.data.cast::<f32>()), 7.25);
        ((*dlpack).deleter.unwrap())(dlpack);
        vivarium_shm_pin_destroy(pin2);
        vivarium_shm_pin_destroy(pin1);
    }

    let mut ev = VivariumEventC::default();
    assert_eq!(
        // SAFETY: `host` is live and `ev` is an initialized writable event struct.
        unsafe { vivarium_host_wait_event(host, 20, &mut ev) },
        StatusCode::Ok as i32
    );
    assert_eq!(ev.kind, 0);

    // Null pointer with non-zero length/rank must return InvalidArgument rather than dereferencing.
    assert_eq!(
        // SAFETY: `host` is live and `vivarium_shm_alloc_tensor` validates `shape_ptr` against `rank`.
        unsafe {
            vivarium_shm_alloc_tensor(
                host,
                dtype.as_ptr(),
                ptr::null(),
                2,
                0,
                0,
                &mut desc_ptr,
                &mut pin1,
                &mut data_ptr,
                &mut byte_len,
            )
        },
        StatusCode::InvalidArgument as i32
    );
    assert_eq!(
        // SAFETY: `host` is live and `vivarium_host_reply_ok` rejects null `json_ptr` when `json_len > 0`.
        unsafe { vivarium_ffi::vivarium_host_reply_ok(host, 1, ptr::null(), 4) },
        StatusCode::InvalidArgument as i32
    );
    let topic_c = CString::new("demo.ev").unwrap();
    assert_eq!(
        // SAFETY: `host` is live, `topic_c` is valid UTF-8, and null `json_ptr` with non-zero length is checked.
        unsafe {
            vivarium_ffi::vivarium_host_publish_event(host, topic_c.as_ptr(), ptr::null(), 4)
        },
        StatusCode::InvalidArgument as i32
    );

    // SAFETY: `ev` is initialized (empty) and `host` is live with no concurrent callers.
    unsafe {
        vivarium_event_free(&mut ev);
        vivarium_host_destroy(host);
    }
}

/// Verifies `vivarium_python_export_sdk` validates `SchemaIr` JSON (including enum defaults),
/// writes the generated Python guest package, and rejects invalid/null inputs cleanly.
#[test]
fn python_export_sdk_validates_ir_and_writes_package() {
    let schema_json = serde_json::json!({
        "schemaVersion": "0.1",
        "packageName": "ffi_export_demo",
        "envPrefix": "FFI_EXPORT_DEMO",
        "appFolder": "FfiExportDemo",
        "enums": [
            {
                "name": "Mode",
                "summary": "Execution mode.",
                "members": [
                    { "name": "Fast", "value": 0, "summary": "Fast mode." },
                    { "name": "Accurate", "value": 1, "summary": "Accurate mode." }
                ]
            }
        ],
        "structs": [],
        "unions": [],
        "methods": [
            {
                "wireName": "ops.compute",
                "namespace": "ops",
                "name": "compute",
                "kind": "command",
                "summary": "Runs computation.",
                "params": [
                    {
                        "name": "mode",
                        "type": { "kind": "enum", "name": "Mode" },
                        "default": {
                            "kind": "enum_variant",
                            "value": {
                                "enum": "Mode",
                                "member": "Fast",
                                "int_value": 0
                            }
                        }
                    }
                ],
                "returnType": { "kind": "i32" }
            }
        ],
        "events": []
    })
    .to_string();

    let out_dir =
        std::env::temp_dir().join(format!("vivarium_ffi_export_test_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&out_dir);

    let schema_c = CString::new(schema_json).unwrap();
    let out_c = CString::new(out_dir.to_string_lossy().as_ref()).unwrap();

    // Null arguments must return InvalidArgument.
    assert_eq!(
        // SAFETY: Passing null triggers explicit null-argument validation without dereference.
        unsafe { vivarium_ffi::vivarium_python_export_sdk(ptr::null(), out_c.as_ptr()) },
        StatusCode::InvalidArgument as i32
    );
    assert_eq!(
        // SAFETY: Passing null triggers explicit null-argument validation without dereference.
        unsafe { vivarium_ffi::vivarium_python_export_sdk(schema_c.as_ptr(), ptr::null()) },
        StatusCode::InvalidArgument as i32
    );

    // Invalid schema JSON must return InvalidArgument with a diagnostic message.
    let bad_c = CString::new("{\"schemaVersion\":\"9.9\"}").unwrap();
    assert_eq!(
        // SAFETY: Both pointers are valid NUL-terminated UTF-8 strings.
        unsafe { vivarium_ffi::vivarium_python_export_sdk(bad_c.as_ptr(), out_c.as_ptr()) },
        StatusCode::InvalidArgument as i32
    );
    // SAFETY: `vivarium_last_error_message` returns a valid borrowed UTF-8 pointer after failure.
    let err_msg = unsafe { std::ffi::CStr::from_ptr(vivarium_ffi::vivarium_last_error_message()) }
        .to_str()
        .unwrap();
    assert!(
        err_msg.contains("invalid schema IR JSON"),
        "unexpected error: {err_msg}"
    );

    // Valid schema JSON writes the full Python guest SDK package.
    assert_eq!(
        // SAFETY: Both pointers are valid NUL-terminated UTF-8 strings.
        unsafe { vivarium_ffi::vivarium_python_export_sdk(schema_c.as_ptr(), out_c.as_ptr()) },
        StatusCode::Ok as i32
    );
    let pkg_dir = out_dir.join("ffi_export_demo");
    assert!(pkg_dir.join("__init__.py").is_file());
    assert!(pkg_dir.join("_models.py").is_file());
    assert!(pkg_dir.join("_runtime.py").is_file());
    assert!(pkg_dir.join("_shm.py").is_file());
    assert!(pkg_dir.join("py.typed").is_file());
    let models_src = std::fs::read_to_string(pkg_dir.join("_models.py")).unwrap();
    let init_src = std::fs::read_to_string(pkg_dir.join("__init__.py")).unwrap();
    assert!(models_src.contains("class Mode"));
    assert!(init_src.contains("def compute("));

    let _ = std::fs::remove_dir_all(&out_dir);
}
