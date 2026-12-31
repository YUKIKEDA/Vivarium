/**
 * Generated from `crates/vivarium-ffi/abi.json` by `tools/generate_ffi_bindings.py`.
 * Do not edit manually.
 * @packageDocumentation
 */

import type koffi from "koffi";

/**
 * Status codes returned by `vivarium_ffi` functions.
 */
export const VivariumStatus = {
  /** Operation completed successfully. */
  Ok: 0,
  /** A caller-supplied argument was null, malformed UTF-8, or out of range. */
  InvalidArgument: 1,
  /** The host is in a state that rejects the requested transition. */
  InvalidState: 2,
  /** Authentication token validation or IPC security check failed. */
  Unauthorized: 3,
  /** The referenced request, lease, or process ID does not exist. */
  NotFound: 4,
  /** Shared-memory allocation, quota, ownership, or DLPack validation failed. */
  SharedMemory: 5,
  /** No usable CPython interpreter could be resolved. */
  PythonNotFound: 6,
  /** Underlying OS filesystem or IPC I/O failed. */
  Io: 7,
  /** Unexpected internal error or panic caught at the C ABI boundary. */
  Internal: 8,
} as const;

/**
 * Event kinds populated in `vivarium_event_t::kind`.
 */
export const VivariumEventKind = {
  /** No event arrived before the wait timeout elapsed. */
  None: 0,
  /** Incoming RPC command or query awaiting `vivarium_host_reply_ok` or `vivarium_host_reply_err`. */
  Request: 1,
  /** Cooperative cancellation request targeting `vivarium_event_t::req_id`. */
  Cancel: 2,
  /** Start of a batch or interactive transaction scope. */
  TxBegin: 3,
  /** Commit of an active transaction scope. */
  TxCommit: 4,
  /** Rollback of an active transaction scope (including idle timeout or disconnect). */
  TxRollback: 5,
  /** Guest session disconnected; session-owned leases are released automatically. */
  SessionClosed: 6,
  /** Single line of stdout or stderr emitted by a supervised Python script. */
  ScriptOutput: 7,
  /** Termination notification for a supervised Python script. */
  ScriptExit: 8,
} as const;

/**
 * Registered `koffi` struct types and raw C99 entry points returned by {@link registerGeneratedFfi}.
 */
export interface GeneratedFfiSymbols {
  /** Registered `koffi` descriptor for `vivarium_event_t`. */
  eventType: koffi.IKoffiCType;
  /** Bound native entry point `vivarium_last_error_message`. */
  lastErrorMessage: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_string_free`. */
  stringFree: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_create`. */
  hostCreate: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_start`. */
  hostStart: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_stop`. */
  hostStop: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_destroy`. */
  hostDestroy: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_get_endpoint`. */
  hostGetEndpoint: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_get_auth_token`. */
  hostGetAuthToken: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_get_instance_id`. */
  hostGetInstanceId: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_get_session_file_path`. */
  hostGetSessionFilePath: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_get_wakeup_handle`. */
  hostGetWakeupHandle: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_wait_event`. */
  hostWaitEvent: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_event_free`. */
  eventFree: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_reply_ok`. */
  hostReplyOk: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_reply_err`. */
  hostReplyErr: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_report_progress`. */
  hostReportProgress: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_publish_event`. */
  hostPublishEvent: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_shm_alloc_blob`. */
  shmAllocBlob: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_shm_alloc_tensor`. */
  shmAllocTensor: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_shm_pin_lease`. */
  shmPinLease: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_shm_release_lease`. */
  shmReleaseLease: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_shm_pin_destroy`. */
  shmPinDestroy: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_python_resolve`. */
  pythonResolve: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_spawn_script`. */
  hostSpawnScript: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_host_kill_script`. */
  hostKillScript: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_python_ensure_bundle`. */
  pythonEnsureBundle: koffi.KoffiFunction;
  /** Bound native entry point `vivarium_python_export_sdk`. */
  pythonExportSdk: koffi.KoffiFunction;
}

/**
 * Registers all C99 structs and entry points from `abi.json` against a loaded `koffi` library.
 *
 * @param koffiMod - Loaded `koffi` runtime module.
 * @param lib - Open `vivarium_ffi` native library handle.
 * @returns Struct descriptor and raw bound native functions.
 */
export function registerGeneratedFfi(koffiMod: typeof koffi, lib: koffi.IKoffiLib): GeneratedFfiSymbols {
  const vivarium_host_config_tType = koffiMod.struct("vivarium_host_config_t", {
    schema_json: "const char*",
    custom_endpoint: "const char*",
    custom_auth_token: "const char*",
    window_title: "const char*",
    enable_session_discovery: "int32",
    session_discovery_base_dir: "const char*",
    shared_memory_dir: "const char*",
    xdg_runtime_dir: "const char*",
    max_frame_bytes: "size_t",
    max_concurrent_sessions: "size_t",
    max_shm_bytes_per_session: "size_t",
    max_total_shm_bytes: "size_t",
    interactive_tx_timeout_ms: "int64",
    handshake_timeout_ms: "int64",
  });
  void vivarium_host_config_tType;
  const vivarium_event_tType = koffiMod.struct("vivarium_event_t", {
    kind: "int32",
    req_id: "uint64",
    tx_id: "uint64",
    session_id: "uint64",
    proc_id: "uint64",
    is_query: "uint8",
    is_stderr: "uint8",
    timed_out: "uint8",
    cancelled: "uint8",
    exit_code: "int32",
    text_utf8: "void*",
    payload_ptr: "void*",
    payload_len: "size_t",
  });
  const vivarium_script_options_tType = koffiMod.struct("vivarium_script_options_t", {
    script_path: "const char*",
    python_executable: "const char*",
    app_base_directory: "const char*",
    sdk_directory: "const char*",
    args: "const char**",
    arg_count: "size_t",
    env_keys: "const char**",
    env_values: "const char**",
    env_count: "size_t",
    timeout_ms: "int64",
    max_captured_output_bytes: "size_t",
  });
  void vivarium_script_options_tType;
  const vivarium_python_bundle_options_tType = koffiMod.struct("vivarium_python_bundle_options_t", {
    output_dir: "const char*",
    output_subdir: "const char*",
    version: "const char*",
    distribution: "const char*",
    rid: "const char*",
    cache_dir: "const char*",
    archive_path: "const char*",
    archive_url: "const char*",
    archive_sha256: "const char*",
    packages: "const char**",
    package_count: "size_t",
    requirements_path: "const char*",
    wheelhouse_dir: "const char*",
    offline: "int32",
  });
  void vivarium_python_bundle_options_tType;
  const lastErrorMessage = lib.func("const char* vivarium_last_error_message()");
  const stringFree = lib.func("void vivarium_string_free(void* str)");
  const hostCreate = lib.func("int32_t vivarium_host_create(const vivarium_host_config_t* config, _Out_ void** out_host)");
  const hostStart = lib.func("int32_t vivarium_host_start(void* host)");
  const hostStop = lib.func("void vivarium_host_stop(void* host)");
  const hostDestroy = lib.func("void vivarium_host_destroy(void* host)");
  const hostGetEndpoint = lib.func("int32_t vivarium_host_get_endpoint(const void* host, _Out_ void** out_str)");
  const hostGetAuthToken = lib.func("int32_t vivarium_host_get_auth_token(const void* host, _Out_ void** out_str)");
  const hostGetInstanceId = lib.func("int32_t vivarium_host_get_instance_id(const void* host, _Out_ void** out_str)");
  const hostGetSessionFilePath = lib.func("int32_t vivarium_host_get_session_file_path(const void* host, _Out_ void** out_str)");
  const hostGetWakeupHandle = lib.func("int32_t vivarium_host_get_wakeup_handle(const void* host, _Out_ uintptr_t* out_os_handle)");
  const hostWaitEvent = lib.func("int32_t vivarium_host_wait_event(void* host, int64 timeout_ms, void* out_event)");
  const eventFree = lib.func("void vivarium_event_free(void* event)");
  const hostReplyOk = lib.func("int32_t vivarium_host_reply_ok(void* host, uint64 req_id, const uint8_t* json_ptr, size_t json_len)");
  const hostReplyErr = lib.func("int32_t vivarium_host_reply_err(void* host, uint64 req_id, int32 rpc_code, const char* message_utf8, const uint8_t* data_json_ptr, size_t data_json_len)");
  const hostReportProgress = lib.func("int32_t vivarium_host_report_progress(void* host, uint64 req_id, double progress, const char* message_utf8)");
  const hostPublishEvent = lib.func("int32_t vivarium_host_publish_event(void* host, const char* topic_utf8, const uint8_t* json_ptr, size_t json_len)");
  const shmAllocBlob = lib.func("int32_t vivarium_shm_alloc_blob(void* host, size_t byte_length, int32 client_read_only, uint64 owner_session_id, _Out_ void** out_descriptor_json, _Out_ void** out_pin, _Out_ void** out_ptr)");
  const shmAllocTensor = lib.func("int32_t vivarium_shm_alloc_tensor(void* host, const char* dtype_utf8, const int64_t* shape_ptr, size_t rank, int32 client_read_only, uint64 owner_session_id, _Out_ void** out_descriptor_json, _Out_ void** out_pin, _Out_ void** out_ptr, _Out_ size_t* out_byte_length)");
  const shmPinLease = lib.func("int32_t vivarium_shm_pin_lease(void* host, const char* lease_id_utf8, _Out_ void** out_pin, _Out_ void** out_ptr, _Out_ size_t* out_byte_length, _Out_ int32* out_read_only)");
  const shmReleaseLease = lib.func("int32_t vivarium_shm_release_lease(void* host, const char* lease_id_utf8)");
  const shmPinDestroy = lib.func("void vivarium_shm_pin_destroy(void* pin)");
  const pythonResolve = lib.func("int32_t vivarium_python_resolve(const char* preferred_path, const char* app_base_dir, _Out_ void** out_executable_path, _Out_ int32* out_source)");
  const hostSpawnScript = lib.func("int32_t vivarium_host_spawn_script(void* host, const vivarium_script_options_t* options, _Out_ uint64* out_proc_id)");
  const hostKillScript = lib.func("int32_t vivarium_host_kill_script(void* host, uint64 proc_id)");
  const pythonEnsureBundle = lib.func("int32_t vivarium_python_ensure_bundle(const vivarium_python_bundle_options_t* options, _Out_ void** out_executable_path, _Out_ int32* out_cache_hit)");
  const pythonExportSdk = lib.func("int32_t vivarium_python_export_sdk(const char* schema_json, const char* out_dir)");
  return {
    eventType: vivarium_event_tType,
    lastErrorMessage,
    stringFree,
    hostCreate,
    hostStart,
    hostStop,
    hostDestroy,
    hostGetEndpoint,
    hostGetAuthToken,
    hostGetInstanceId,
    hostGetSessionFilePath,
    hostGetWakeupHandle,
    hostWaitEvent,
    eventFree,
    hostReplyOk,
    hostReplyErr,
    hostReportProgress,
    hostPublishEvent,
    shmAllocBlob,
    shmAllocTensor,
    shmPinLease,
    shmReleaseLease,
    shmPinDestroy,
    pythonResolve,
    hostSpawnScript,
    hostKillScript,
    pythonEnsureBundle,
    pythonExportSdk,
  };
}
