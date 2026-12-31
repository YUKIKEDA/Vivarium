/// @file vivarium_ffi.h
/// @brief Pure C99 Poll ABI exposing the Vivarium runtime core to non-Rust host languages.
/// @details All host-facing calls are forward-only with zero reverse function-pointer callbacks.
/// GUI event loops integrate through the OS-waitable handle returned by
/// `vivarium_host_get_wakeup_handle` (Win32 Event `HANDLE` on Windows, readable pipe `fd` on Unix).
///
/// Generated from `crates/vivarium-ffi/abi.json` by `tools/generate_ffi_bindings.py`.
/// Do not edit manually.
///
/// Ownership rules:
/// - Strings returned in `char** out_str` or `char** out_descriptor_json` are heap-allocated UTF-8 and must be released with `vivarium_string_free`.
/// - Pointer returned by `vivarium_last_error_message` is thread-local and borrowed until the next call on the same thread.
/// - Fields `text_utf8` and `payload_ptr` inside `vivarium_event_t` are owned by the event and must be released with `vivarium_event_free`.
/// - `vivarium_shm_pin_t*` handles keep OS mappings alive until `vivarium_shm_pin_destroy`.
/// - `vivarium_dl_managed_tensor_t*` values must be released by invoking their `deleter` callback.

#ifndef VIVARIUM_FFI_H
#define VIVARIUM_FFI_H

#include <stddef.h>
#include <stdint.h>

/// @cond INTERNAL
#ifdef _WIN32
#    ifdef VIVARIUM_FFI_BUILD_SHARED
#        define VIVARIUM_FFI_API __declspec(dllexport)
#    elif defined(VIVARIUM_FFI_STATIC)
#        define VIVARIUM_FFI_API
#    else
#        define VIVARIUM_FFI_API __declspec(dllimport)
#    endif
#elif defined(__GNUC__) || defined(__clang__)
#    define VIVARIUM_FFI_API __attribute__((visibility("default")))
#else
#    define VIVARIUM_FFI_API
#endif

#ifdef __cplusplus
extern "C" {
#endif
/// @endcond

/// @brief Status codes returned by `vivarium_ffi` functions.
typedef enum vivarium_status {
    /// @brief Operation completed successfully.
    VIVARIUM_OK = 0,
    /// @brief A caller-supplied argument was null, malformed UTF-8, or out of range.
    VIVARIUM_ERR_INVALID_ARGUMENT = 1,
    /// @brief The host is in a state that rejects the requested transition.
    VIVARIUM_ERR_INVALID_STATE = 2,
    /// @brief Authentication token validation or IPC security check failed.
    VIVARIUM_ERR_UNAUTHORIZED = 3,
    /// @brief The referenced request, lease, or process ID does not exist.
    VIVARIUM_ERR_NOT_FOUND = 4,
    /// @brief Shared-memory allocation, quota, ownership, or DLPack validation failed.
    VIVARIUM_ERR_SHARED_MEMORY = 5,
    /// @brief No usable CPython interpreter could be resolved.
    VIVARIUM_ERR_PYTHON_NOT_FOUND = 6,
    /// @brief Underlying OS filesystem or IPC I/O failed.
    VIVARIUM_ERR_IO = 7,
    /// @brief Unexpected internal error or panic caught at the C ABI boundary.
    VIVARIUM_ERR_INTERNAL = 8
} vivarium_status_t;

/// @brief Event kinds populated in `vivarium_event_t::kind`.
typedef enum vivarium_event_kind {
    /// @brief No event arrived before the wait timeout elapsed.
    VIVARIUM_EVENT_NONE = 0,
    /// @brief Incoming RPC command or query awaiting `vivarium_host_reply_ok` or `vivarium_host_reply_err`.
    VIVARIUM_EVENT_REQUEST = 1,
    /// @brief Cooperative cancellation request targeting `vivarium_event_t::req_id`.
    VIVARIUM_EVENT_CANCEL = 2,
    /// @brief Start of a batch or interactive transaction scope.
    VIVARIUM_EVENT_TX_BEGIN = 3,
    /// @brief Commit of an active transaction scope.
    VIVARIUM_EVENT_TX_COMMIT = 4,
    /// @brief Rollback of an active transaction scope (including idle timeout or disconnect).
    VIVARIUM_EVENT_TX_ROLLBACK = 5,
    /// @brief Guest session disconnected; session-owned leases are released automatically.
    VIVARIUM_EVENT_SESSION_CLOSED = 6,
    /// @brief Single line of stdout or stderr emitted by a supervised Python script.
    VIVARIUM_EVENT_SCRIPT_OUTPUT = 7,
    /// @brief Termination notification for a supervised Python script.
    VIVARIUM_EVENT_SCRIPT_EXIT = 8
} vivarium_event_kind_t;

/// @brief Opaque handle representing a running or configured Vivarium RPC host.
typedef struct vivarium_host vivarium_host_t;
/// @brief Opaque RAII-style handle pinning a shared-memory mapping in memory.
typedef struct vivarium_shm_pin vivarium_shm_pin_t;

/// @brief DLPack device descriptor identifying where tensor memory resides.
typedef struct vivarium_dl_device {
    /// @brief DLPack device type code (`1` for CPU).
    int32_t device_type;
    /// @brief Zero-based device index (`0` for CPU host memory).
    int32_t device_id;
} vivarium_dl_device_t;

/// @brief DLPack element scalar type descriptor.
typedef struct vivarium_dl_data_type {
    /// @brief DLPack type code (`0` signed int, `1` unsigned int, `2` float, `4` bfloat, `6` bool).
    uint8_t code;
    /// @brief Bit width of one scalar lane (for example `32` for `f32`).
    uint8_t bits;
    /// @brief Number of vector lanes (`1` for scalar elements).
    uint16_t lanes;
} vivarium_dl_data_type_t;

/// @brief DLPack tensor view metadata referencing pinned shared memory.
typedef struct vivarium_dl_tensor {
    /// @brief Base pointer to the first tensor element in host memory.
    void* data;
    /// @brief Memory device descriptor.
    vivarium_dl_device_t device;
    /// @brief Number of tensor dimensions (rank).
    int32_t ndim;
    /// @brief Scalar element dtype descriptor.
    vivarium_dl_data_type_t dtype;
    /// @brief Heap array of `ndim` dimension extents owned by the parent managed tensor.
    int64_t* shape;
    /// @brief Heap array of `ndim` element strides (not bytes) owned by the parent managed tensor.
    int64_t* strides;
    /// @brief Starting byte offset relative to `data`.
    uint64_t byte_offset;
} vivarium_dl_tensor_t;

/// @brief Self-owning DLPack managed tensor exported by `vivarium_shm_export_dlpack`.
typedef struct vivarium_dl_managed_tensor {
    /// @brief Tensor view descriptor valid until `deleter` runs.
    vivarium_dl_tensor_t dl_tensor;
    /// @brief Opaque Rust ownership context passed back to `deleter`.
    void* manager_ctx;
    /// @brief Release callback that frees the arrays and unpins the backing shared memory.
    void (*deleter)(struct vivarium_dl_managed_tensor* self);
} vivarium_dl_managed_tensor_t;

/// @brief Configuration parameters passed to `vivarium_host_create`.
typedef struct vivarium_host_config {
    /// @brief Required UTF-8 normalized `SchemaIr` JSON string.
    const char* schema_json;
    /// @brief Optional custom Named Pipe or Unix Domain Socket path; `NULL` generates a unique endpoint.
    const char* custom_endpoint;
    /// @brief Optional explicit authentication token; `NULL` generates a 256-bit random token.
    const char* custom_auth_token;
    /// @brief Optional window title published in session discovery files.
    const char* window_title;
    /// @brief Non-zero to write session discovery metadata for external attach (Jupyter/VS Code).
    int32_t enable_session_discovery;
    /// @brief Optional override directory for session discovery JSON files.
    const char* session_discovery_base_dir;
    /// @brief Optional override directory for file-backed shared-memory mappings.
    const char* shared_memory_dir;
    /// @brief Optional override for Unix `XDG_RUNTIME_DIR` used for socket placement.
    const char* xdg_runtime_dir;
    /// @brief Maximum LSP frame payload size in bytes (`0` uses runtime default).
    size_t max_frame_bytes;
    /// @brief Maximum simultaneous authenticated guest sessions (`0` means unlimited).
    size_t max_concurrent_sessions;
    /// @brief Maximum shared-memory bytes allocated per session (`0` means unlimited / disables quota).
    size_t max_shm_bytes_per_session;
    /// @brief Maximum total shared-memory bytes across the host (`0` means unlimited / disables quota).
    size_t max_total_shm_bytes;
    /// @brief Idle timeout in milliseconds before rolling back an interactive transaction (`0` disables).
    int64_t interactive_tx_timeout_ms;
    /// @brief Timeout in milliseconds before disconnecting an unauthenticated socket (`0` disables).
    int64_t handshake_timeout_ms;
} vivarium_host_config_t;

/// @brief Event payload returned by `vivarium_host_wait_event` or `vivarium_host_try_pop_event`.
typedef struct vivarium_event {
    /// @brief Discriminant matching `vivarium_event_kind_t`.
    int32_t kind;
    /// @brief Request token for RPC replies/cancellation or transaction acks.
    uint64_t req_id;
    /// @brief Active transaction identifier, or `0` outside a transaction.
    uint64_t tx_id;
    /// @brief Originating guest session identifier.
    uint64_t session_id;
    /// @brief Supervised Python process ID for script events.
    uint64_t proc_id;
    /// @brief Non-zero when a `VIVARIUM_EVENT_REQUEST` targets a read-only query method.
    uint8_t is_query;
    /// @brief Non-zero when a `VIVARIUM_EVENT_SCRIPT_OUTPUT` line came from stderr.
    uint8_t is_stderr;
    /// @brief Non-zero when a `VIVARIUM_EVENT_SCRIPT_EXIT` terminated due to timeout.
    uint8_t timed_out;
    /// @brief Non-zero when a `VIVARIUM_EVENT_SCRIPT_EXIT` terminated due to `vivarium_host_kill_script`.
    uint8_t cancelled;
    /// @brief Process exit code for `VIVARIUM_EVENT_SCRIPT_EXIT`.
    int32_t exit_code;
    /// @brief Owned UTF-8 text (method name, topic, tx label, or script line); freed by `vivarium_event_free`.
    char* text_utf8;
    /// @brief Owned raw UTF-8 JSON bytes for request payloads; freed by `vivarium_event_free`.
    uint8_t* payload_ptr;
    /// @brief Length in bytes of `payload_ptr`.
    size_t payload_len;
} vivarium_event_t;

/// @brief Launch configuration passed to `vivarium_host_spawn_script`.
typedef struct vivarium_script_options {
    /// @brief Required UTF-8 path to the Python script file.
    const char* script_path;
    /// @brief Optional explicit Python interpreter path; `NULL` resolves automatically.
    const char* python_executable;
    /// @brief Optional host application base directory searched for bundled Python.
    const char* app_base_directory;
    /// @brief Optional generated Python SDK directory prepended to `PYTHONPATH`.
    const char* sdk_directory;
    /// @brief Optional array of `arg_count` UTF-8 script CLI arguments.
    const char* const* args;
    /// @brief Number of elements in `args`.
    size_t arg_count;
    /// @brief Optional array of `env_count` UTF-8 environment variable names.
    const char* const* env_keys;
    /// @brief Optional array of `env_count` UTF-8 values parallel to `env_keys`.
    const char* const* env_values;
    /// @brief Number of entries in `env_keys` and `env_values`.
    size_t env_count;
    /// @brief Optional wall-clock execution timeout in milliseconds (`0` disables).
    int64_t timeout_ms;
    /// @brief Optional maximum captured stdout/stderr bytes (`0` uses 1 MiB runtime default; `SIZE_MAX` disables truncation).
    size_t max_captured_output_bytes;
} vivarium_script_options_t;

/// @brief Configuration for provisioning an isolated portable CPython bundle (requires feature `python-provisioner`).
typedef struct vivarium_python_bundle_options {
    /// @brief Required destination directory where the bundle subdirectory is created.
    const char* output_dir;
    /// @brief Optional subdirectory name inside `output_dir`; `NULL` uses the default (`"python"`).
    const char* output_subdir;
    /// @brief Optional CPython version string (e.g. `"3.14.11"`); `NULL` uses the default.
    const char* version;
    /// @brief Optional distribution flavor (e.g. `"standalone"` or `"embed"`); `NULL` uses the platform default.
    const char* distribution;
    /// @brief Optional target runtime identifier (e.g. `"win-x64"`); `NULL` detects the host platform.
    const char* rid;
    /// @brief Optional archive cache directory; `NULL` uses the OS user cache directory.
    const char* cache_dir;
    /// @brief Optional local archive path to extract instead of downloading from the network.
    const char* archive_path;
    /// @brief Optional custom download URL overriding the built-in manifest.
    const char* archive_url;
    /// @brief Optional expected SHA-256 hex digest for verifying `archive_path` or `archive_url`.
    const char* archive_sha256;
    /// @brief Optional array of `package_count` UTF-8 pip requirement specifications.
    const char* const* packages;
    /// @brief Number of elements in `packages`.
    size_t package_count;
    /// @brief Optional path to a `requirements.txt` file installed into the bundle.
    const char* requirements_path;
    /// @brief Optional local wheelhouse directory passed via `--find-links` during installation.
    const char* wheelhouse_dir;
    /// @brief Non-zero to disallow network access and require cached or local archives and wheels.
    int32_t offline;
} vivarium_python_bundle_options_t;

/// @brief Returns the thread-local error message from the last failed call on this thread.
/// @return Borrowed UTF-8 string valid until the next FFI call on the same thread, or `NULL` if none.
VIVARIUM_FFI_API const char* vivarium_last_error_message(void);

/// @brief Frees an owned UTF-8 string returned by any `vivarium_ffi` function.
/// @param[in] str String pointer returned by `vivarium_ffi`, or `NULL` (no-op).
VIVARIUM_FFI_API void vivarium_string_free(
    char* str
);

/// @brief Allocates and configures a new Vivarium RPC host without starting its listener.
/// @param[in] config Non-null host configuration; `schema_json` must be valid normalized IR JSON.
/// @param[out] out_host Receives the newly allocated host handle on success. Destroy with `vivarium_host_destroy`.
/// @retval VIVARIUM_OK Host created successfully.
/// @retval VIVARIUM_ERR_INVALID_ARGUMENT `config`, `out_host`, or `schema_json` was null or invalid.
/// @retval VIVARIUM_ERR_INTERNAL An unexpected error or panic occurred.
VIVARIUM_FFI_API int32_t vivarium_host_create(
    const vivarium_host_config_t* config,
    vivarium_host_t** out_host
);

/// @brief Starts the IPC listener and background watcher threads for a host.
/// @param[in] host Non-null host handle created by `vivarium_host_create`.
/// @retval VIVARIUM_OK Listener started.
/// @retval VIVARIUM_ERR_INVALID_STATE Host was already started or stopped.
VIVARIUM_FFI_API int32_t vivarium_host_start(
    vivarium_host_t* host
);

/// @brief Stops accepting connections, wakes waiting pollers, and cancels active scripts.
/// @param[in] host Host handle to stop, or `NULL` (no-op).
VIVARIUM_FFI_API void vivarium_host_stop(
    vivarium_host_t* host
);

/// @brief Stops and frees a host handle. Must not be called while other threads still hold `host`.
/// @param[in] host Host handle returned by `vivarium_host_create`, or `NULL` (no-op).
VIVARIUM_FFI_API void vivarium_host_destroy(
    vivarium_host_t* host
);

/// @brief Copies the active IPC endpoint path (Named Pipe or Unix Domain Socket).
/// @param[in] host Non-null host handle.
/// @param[out] out_str Receives an owned UTF-8 string freed via `vivarium_string_free`.
/// @retval VIVARIUM_OK Endpoint copied to `out_str`.
VIVARIUM_FFI_API int32_t vivarium_host_get_endpoint(
    const vivarium_host_t* host,
    char** out_str
);

/// @brief Copies the 256-bit authentication token required by guest handshakes.
/// @param[in] host Non-null host handle.
/// @param[out] out_str Receives an owned UTF-8 string freed via `vivarium_string_free`.
/// @retval VIVARIUM_OK Token copied to `out_str`.
VIVARIUM_FFI_API int32_t vivarium_host_get_auth_token(
    const vivarium_host_t* host,
    char** out_str
);

/// @brief Copies the unique host instance identifier used in session discovery.
/// @param[in] host Non-null host handle.
/// @param[out] out_str Receives an owned UTF-8 string freed via `vivarium_string_free`.
/// @retval VIVARIUM_OK Instance ID copied to `out_str`.
VIVARIUM_FFI_API int32_t vivarium_host_get_instance_id(
    const vivarium_host_t* host,
    char** out_str
);

/// @brief Copies the session discovery JSON file path, or an empty string when disabled.
/// @param[in] host Non-null host handle.
/// @param[out] out_str Receives an owned UTF-8 string freed via `vivarium_string_free`.
/// @retval VIVARIUM_OK Path copied to `out_str`.
VIVARIUM_FFI_API int32_t vivarium_host_get_session_file_path(
    const vivarium_host_t* host,
    char** out_str
);

/// @brief Returns an OS-waitable handle signaled whenever the poll queue becomes non-empty.
/// @param[in] host Non-null host handle.
/// @param[out] out_os_handle Receives a Win32 `HANDLE` on Windows or a read-end pipe `fd` on Unix (borrowed).
/// @retval VIVARIUM_OK Handle written to `out_os_handle`.
VIVARIUM_FFI_API int32_t vivarium_host_get_wakeup_handle(
    const vivarium_host_t* host,
    uintptr_t* out_os_handle
);

/// @brief Blocks up to `timeout_ms` waiting for the next event from the host poll queue.
/// @param[in] host Non-null host handle.
/// @param[in] timeout_ms Maximum wait time in milliseconds (`< 0` waits indefinitely; `0` returns immediately).
/// @param[out] out_event Receives the dequeued event. Always release non-`NONE` events via `vivarium_event_free`.
/// @retval VIVARIUM_OK Event populated (`kind == VIVARIUM_EVENT_NONE` on timeout).
VIVARIUM_FFI_API int32_t vivarium_host_wait_event(
    vivarium_host_t* host,
    int64_t timeout_ms,
    vivarium_event_t* out_event
);

/// @brief Non-blocking poll for the next queued event.
/// @param[in] host Non-null host handle.
/// @param[out] out_event Receives the dequeued event (`kind == VIVARIUM_EVENT_NONE` when empty).
/// @retval VIVARIUM_OK Event populated.
VIVARIUM_FFI_API int32_t vivarium_host_try_pop_event(
    vivarium_host_t* host,
    vivarium_event_t* out_event
);

/// @brief Frees owned buffers (`text_utf8` and `payload_ptr`) inside a `vivarium_event_t`.
/// @param[in,out] event Event structure to clean up, or `NULL` (no-op). Fields are zeroed after freeing.
VIVARIUM_FFI_API void vivarium_event_free(
    vivarium_event_t* event
);

/// @brief Sends a successful JSON-RPC response for an in-flight request or transaction callback.
/// @param[in] host Non-null host handle. Thread-safe across concurrent handler threads.
/// @param[in] req_id Request identifier from `vivarium_event_t::req_id`.
/// @param[in] json_ptr UTF-8 JSON result bytes (may be `NULL` only when `json_len == 0`).
/// @param[in] json_len Length in bytes of `json_ptr`.
/// @retval VIVARIUM_OK Response queued to the originating guest or batch driver.
VIVARIUM_FFI_API int32_t vivarium_host_reply_ok(
    vivarium_host_t* host,
    uint64_t req_id,
    const uint8_t* json_ptr,
    size_t json_len
);

/// @brief Sends a structured JSON-RPC error response for an in-flight request or transaction callback.
/// @param[in] host Non-null host handle. Thread-safe across concurrent handler threads.
/// @param[in] req_id Request identifier from `vivarium_event_t::req_id`.
/// @param[in] rpc_code JSON-RPC error code (for example `-32002` for typed domain validation errors).
/// @param[in] message_utf8 Non-null UTF-8 error message.
/// @param[in] data_json_ptr Optional UTF-8 JSON bytes for `error.data` (may be `NULL` when `data_json_len == 0`).
/// @param[in] data_json_len Length in bytes of `data_json_ptr`.
/// @retval VIVARIUM_OK Error response queued.
VIVARIUM_FFI_API int32_t vivarium_host_reply_err(
    vivarium_host_t* host,
    uint64_t req_id,
    int32_t rpc_code,
    const char* message_utf8,
    const uint8_t* data_json_ptr,
    size_t data_json_len
);

/// @brief Emits a `$/progress` notification for an active request.
/// @param[in] host Non-null host handle.
/// @param[in] req_id Request identifier from `vivarium_event_t::req_id`.
/// @param[in] progress Completion fraction clamped to `[0.0, 1.0]`.
/// @param[in] message_utf8 Optional human-readable status message, or `NULL`.
/// @retval VIVARIUM_OK Notification emitted.
/// @retval VIVARIUM_ERR_INVALID_ARGUMENT `progress` was NaN or infinite.
/// @retval VIVARIUM_ERR_NOT_FOUND Request already completed or its session disconnected.
VIVARIUM_FFI_API int32_t vivarium_host_report_progress(
    vivarium_host_t* host,
    uint64_t req_id,
    double progress,
    const char* message_utf8
);

/// @brief Broadcasts a JSON-RPC event notification to all authenticated guest sessions.
/// @param[in] host Non-null host handle.
/// @param[in] topic_utf8 Non-null UTF-8 event topic name matching the schema.
/// @param[in] json_ptr UTF-8 JSON payload bytes (may be `NULL` only when `json_len == 0`).
/// @param[in] json_len Length in bytes of `json_ptr`.
/// @retval VIVARIUM_OK Event broadcast queued.
VIVARIUM_FFI_API int32_t vivarium_host_publish_event(
    vivarium_host_t* host,
    const char* topic_utf8,
    const uint8_t* json_ptr,
    size_t json_len
);

/// @brief Allocates a zero-copy shared-memory byte buffer and pins it for the host.
/// @param[in] host Non-null host handle.
/// @param[in] byte_length Requested buffer size in bytes.
/// @param[in] client_read_only Non-zero to mark the `BlobRef` read-only for guests.
/// @param[in] owner_session_id Owning session ID, or `0` for host-owned allocations.
/// @param[out] out_descriptor_json Receives owned `BlobRef` JSON; free with `vivarium_string_free`.
/// @param[out] out_pin Receives an owned pin handle; release with `vivarium_shm_pin_destroy`.
/// @param[out] out_ptr Receives the writable host pointer valid until `out_pin` is destroyed.
/// @retval VIVARIUM_OK Buffer allocated and pinned.
/// @retval VIVARIUM_ERR_SHARED_MEMORY Arena quota exceeded or OS mapping failed.
VIVARIUM_FFI_API int32_t vivarium_shm_alloc_blob(
    vivarium_host_t* host,
    size_t byte_length,
    int32_t client_read_only,
    uint64_t owner_session_id,
    char** out_descriptor_json,
    vivarium_shm_pin_t** out_pin,
    void** out_ptr
);

/// @brief Allocates a DLPack-aligned N-dimensional tensor in shared memory and pins it.
/// @param[in] host Non-null host handle.
/// @param[in] dtype_utf8 Canonical dtype name (for example `"f32"`, `"i64"`, `"u8"`).
/// @param[in] shape_ptr Array of `rank` non-negative extents (may be `NULL` only when `rank == 0`).
/// @param[in] rank Number of dimensions.
/// @param[in] client_read_only Non-zero to mark the descriptor read-only for guests.
/// @param[in] owner_session_id Owning session ID, or `0` for host-owned tensors.
/// @param[out] out_descriptor_json Receives owned `TensorRef` JSON; free with `vivarium_string_free`.
/// @param[out] out_pin Receives an owned pin handle; release with `vivarium_shm_pin_destroy`.
/// @param[out] out_ptr Receives the writable host pointer valid until `out_pin` is destroyed.
/// @param[out] out_byte_length Receives the logical tensor payload size in bytes.
/// @retval VIVARIUM_OK Tensor allocated and pinned.
/// @retval VIVARIUM_ERR_SHARED_MEMORY Invalid shape/dtype, overflow, or quota exceeded.
VIVARIUM_FFI_API int32_t vivarium_shm_alloc_tensor(
    vivarium_host_t* host,
    const char* dtype_utf8,
    const int64_t* shape_ptr,
    size_t rank,
    int32_t client_read_only,
    uint64_t owner_session_id,
    char** out_descriptor_json,
    vivarium_shm_pin_t** out_pin,
    void** out_ptr,
    size_t* out_byte_length
);

/// @brief Pins an existing shared-memory lease by ID so it stays mapped while accessed.
/// @param[in] host Non-null host handle.
/// @param[in] lease_id_utf8 Non-null UTF-8 lease ID from a `BlobRef` or `TensorRef`.
/// @param[out] out_pin Receives an owned pin handle; release with `vivarium_shm_pin_destroy`.
/// @param[out] out_ptr Receives the base pointer valid until `out_pin` is destroyed.
/// @param[out] out_byte_length Receives the mapped region length in bytes.
/// @param[out] out_read_only Receives non-zero when the lease is flagged read-only for clients.
/// @retval VIVARIUM_OK Lease pinned.
/// @retval VIVARIUM_ERR_SHARED_MEMORY Unknown or already-released lease ID.
VIVARIUM_FFI_API int32_t vivarium_shm_pin_lease(
    vivarium_host_t* host,
    const char* lease_id_utf8,
    vivarium_shm_pin_t** out_pin,
    void** out_ptr,
    size_t* out_byte_length,
    int32_t* out_read_only
);

/// @brief Releases a shared-memory lease on behalf of the host (active pins stay valid until destroyed).
/// @param[in] host Non-null host handle.
/// @param[in] lease_id_utf8 Non-null UTF-8 lease identifier to release.
/// @retval VIVARIUM_OK Lease removed or already absent.
VIVARIUM_FFI_API int32_t vivarium_shm_release_lease(
    vivarium_host_t* host,
    const char* lease_id_utf8
);

/// @brief Drops a pin reference obtained from allocation or `vivarium_shm_pin_lease`.
/// @param[in] pin Pin handle to release, or `NULL` (no-op).
VIVARIUM_FFI_API void vivarium_shm_pin_destroy(
    vivarium_shm_pin_t* pin
);

/// @brief Exports a validated `TensorRef` JSON descriptor as a self-owning DLPack managed tensor.
/// @param[in] host Non-null host handle.
/// @param[in] tensor_ref_json Non-null UTF-8 JSON representation of a `TensorRef`.
/// @param[out] out_dlpack Receives a heap-allocated managed tensor; release by invoking its `deleter`.
/// @retval VIVARIUM_OK Managed tensor created with bounds-checked strides.
/// @retval VIVARIUM_ERR_SHARED_MEMORY Invalid lease, negative/misaligned stride, or out-of-bounds descriptor.
VIVARIUM_FFI_API int32_t vivarium_shm_export_dlpack(
    vivarium_host_t* host,
    const char* tensor_ref_json,
    vivarium_dl_managed_tensor_t** out_dlpack
);

/// @brief Resolves a CPython executable using preference, bundled, and system search paths.
/// @param[in] preferred_path Optional explicit interpreter path, or `NULL`.
/// @param[in] app_base_dir Optional host directory checked for a bundled `python/` runtime, or `NULL`.
/// @param[out] out_executable_path Receives an owned UTF-8 path freed via `vivarium_string_free`.
/// @param[out] out_source Receives the `PythonSource` discriminant describing how it was located.
/// @retval VIVARIUM_OK Interpreter located.
/// @retval VIVARIUM_ERR_PYTHON_NOT_FOUND No usable CPython interpreter was found.
VIVARIUM_FFI_API int32_t vivarium_python_resolve(
    const char* preferred_path,
    const char* app_base_dir,
    char** out_executable_path,
    int32_t* out_source
);

/// @brief Spawns a supervised Python script asynchronously with isolated env vars and line streaming.
/// @param[in] host Non-null started host handle.
/// @param[in] options Non-null launch configuration; `script_path` is required.
/// @param[out] out_proc_id Receives the unique process ID emitted in `SCRIPT_OUTPUT` and `SCRIPT_EXIT` events.
/// @retval VIVARIUM_OK Script process spawned.
VIVARIUM_FFI_API int32_t vivarium_host_spawn_script(
    vivarium_host_t* host,
    const vivarium_script_options_t* options,
    uint64_t* out_proc_id
);

/// @brief Terminates a running supervised Python script and its child process tree.
/// @param[in] host Non-null host handle.
/// @param[in] proc_id Process identifier previously returned by `vivarium_host_spawn_script`.
/// @retval VIVARIUM_OK Termination signal sent or process already exited.
VIVARIUM_FFI_API int32_t vivarium_host_kill_script(
    vivarium_host_t* host,
    uint64_t proc_id
);

/// @brief Ensures a portable CPython bundle exists and optionally installs packages into it.
/// @param[in] options Non-null bundle provisioning options; `output_dir` is required.
/// @param[out] out_executable_path Receives an owned UTF-8 path to the bundled Python executable; free with `vivarium_string_free`.
/// @param[out] out_cache_hit Optional pointer receiving `1` if the existing stamped bundle was reused, or `0` if freshly provisioned.
/// @retval VIVARIUM_OK Bundle is ready at `*out_executable_path`.
/// @retval VIVARIUM_ERR_INVALID_ARGUMENT `options`, `out_executable_path`, or `options->output_dir` was null or invalid.
/// @retval VIVARIUM_ERR_INTERNAL Feature `python-provisioner` was not enabled or provisioning failed.
VIVARIUM_FFI_API int32_t vivarium_python_ensure_bundle(
    const vivarium_python_bundle_options_t* options,
    char** out_executable_path,
    int32_t* out_cache_hit
);

/// @brief Exports a generated Python guest SDK package directly from normalized `SchemaIr` JSON.
/// @param[in] schema_json Non-null UTF-8 JSON string conforming to `SchemaIr` (`schemaVersion: "0.1"`).
/// @param[in] out_dir Non-null UTF-8 destination directory where `<package_name>/` is written.
/// @retval VIVARIUM_OK Python guest SDK files were written under `out_dir`.
/// @retval VIVARIUM_ERR_INVALID_ARGUMENT Either pointer was null, invalid UTF-8, or `schema_json` failed validation.
/// @retval VIVARIUM_ERR_IO Creating directories or writing generated files failed.
/// @retval VIVARIUM_ERR_INTERNAL Python SDK generation failed internally.
VIVARIUM_FFI_API int32_t vivarium_python_export_sdk(
    const char* schema_json,
    const char* out_dir
);

/// @cond INTERNAL
#ifdef __cplusplus
}
#endif
/// @endcond

#endif /* VIVARIUM_FFI_H */
