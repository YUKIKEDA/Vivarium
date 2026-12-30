/**
 * @file vivarium_ffi.h
 * @brief Pure C99 Poll ABI for Vivarium v2 (`vivarium_ffi`).
 *
 * All host-facing calls are forward-only with zero reverse function-pointer callbacks.
 * GUI event loops can integrate via the OS-waitable handle returned by
 * `vivarium_host_get_wakeup_handle` (Win32 Event `HANDLE` on Windows, readable pipe `fd` on Unix).
 */

#ifndef VIVARIUM_FFI_H
#define VIVARIUM_FFI_H

#include <stddef.h>
#include <stdint.h>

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

typedef enum vivarium_status {
    VIVARIUM_OK = 0,
    VIVARIUM_ERR_INVALID_ARGUMENT = 1,
    VIVARIUM_ERR_INVALID_STATE = 2,
    VIVARIUM_ERR_UNAUTHORIZED = 3,
    VIVARIUM_ERR_NOT_FOUND = 4,
    VIVARIUM_ERR_SHARED_MEMORY = 5,
    VIVARIUM_ERR_PYTHON_NOT_FOUND = 6,
    VIVARIUM_ERR_IO = 7,
    VIVARIUM_ERR_INTERNAL = 8
} vivarium_status_t;

typedef enum vivarium_event_kind {
    VIVARIUM_EVENT_NONE = 0,
    VIVARIUM_EVENT_REQUEST = 1,
    VIVARIUM_EVENT_CANCEL = 2,
    VIVARIUM_EVENT_TX_BEGIN = 3,
    VIVARIUM_EVENT_TX_COMMIT = 4,
    VIVARIUM_EVENT_TX_ROLLBACK = 5,
    VIVARIUM_EVENT_SESSION_CLOSED = 6,
    VIVARIUM_EVENT_SCRIPT_OUTPUT = 7,
    VIVARIUM_EVENT_SCRIPT_EXIT = 8
} vivarium_event_kind_t;

typedef struct vivarium_host vivarium_host_t;
typedef struct vivarium_shm_pin vivarium_shm_pin_t;

typedef struct vivarium_dl_device {
    int32_t device_type;
    int32_t device_id;
} vivarium_dl_device_t;

typedef struct vivarium_dl_data_type {
    uint8_t code;
    uint8_t bits;
    uint16_t lanes;
} vivarium_dl_data_type_t;

typedef struct vivarium_dl_tensor {
    void* data;
    vivarium_dl_device_t device;
    int32_t ndim;
    vivarium_dl_data_type_t dtype;
    int64_t* shape;
    int64_t* strides;
    uint64_t byte_offset;
} vivarium_dl_tensor_t;

typedef struct vivarium_dl_managed_tensor {
    vivarium_dl_tensor_t dl_tensor;
    void* manager_ctx;
    void (*deleter)(struct vivarium_dl_managed_tensor* self);
} vivarium_dl_managed_tensor_t;

typedef struct vivarium_host_config {
    const char* schema_json;
    const char* custom_endpoint;
    const char* custom_auth_token;
    const char* window_title;
    int32_t enable_session_discovery;
    const char* session_discovery_base_dir;
    const char* shared_memory_dir;
    const char* xdg_runtime_dir;
    size_t max_frame_bytes;
    size_t max_concurrent_sessions;
    size_t max_shm_bytes_per_session;
    size_t max_total_shm_bytes;
    int64_t interactive_tx_timeout_ms;
    int64_t handshake_timeout_ms;
} vivarium_host_config_t;

typedef struct vivarium_event {
    int32_t kind;
    uint64_t req_id;
    uint64_t tx_id;
    uint64_t session_id;
    uint64_t proc_id;
    uint8_t is_query;
    uint8_t is_stderr;
    uint8_t timed_out;
    uint8_t cancelled;
    int32_t exit_code;
    char* text_utf8;
    uint8_t* payload_ptr;
    size_t payload_len;
} vivarium_event_t;

typedef struct vivarium_script_options {
    const char* script_path;
    const char* python_executable;
    const char* app_base_directory;
    const char* sdk_directory;
    const char* const* args;
    size_t arg_count;
    const char* const* env_keys;
    const char* const* env_values;
    size_t env_count;
    int64_t timeout_ms;
    size_t max_captured_output_bytes;
} vivarium_script_options_t;

/* Error reporting & memory cleanup */
VIVARIUM_FFI_API const char* vivarium_last_error_message(void);
VIVARIUM_FFI_API void vivarium_string_free(char* str);

/* Host lifecycle & metadata */
VIVARIUM_FFI_API int32_t vivarium_host_create(
    const vivarium_host_config_t* config,
    vivarium_host_t** out_host
);
VIVARIUM_FFI_API int32_t vivarium_host_start(vivarium_host_t* host);
VIVARIUM_FFI_API void vivarium_host_stop(vivarium_host_t* host);
VIVARIUM_FFI_API void vivarium_host_destroy(vivarium_host_t* host);
VIVARIUM_FFI_API int32_t vivarium_host_get_endpoint(const vivarium_host_t* host, char** out_str);
VIVARIUM_FFI_API int32_t vivarium_host_get_auth_token(const vivarium_host_t* host, char** out_str);
VIVARIUM_FFI_API int32_t vivarium_host_get_instance_id(const vivarium_host_t* host, char** out_str);
VIVARIUM_FFI_API int32_t vivarium_host_get_session_file_path(const vivarium_host_t* host, char** out_str);
VIVARIUM_FFI_API int32_t vivarium_host_get_wakeup_handle(const vivarium_host_t* host, uintptr_t* out_os_handle);

/* Poll event queue & replies */
VIVARIUM_FFI_API int32_t vivarium_host_wait_event(
    vivarium_host_t* host,
    int64_t timeout_ms,
    vivarium_event_t* out_event
);
VIVARIUM_FFI_API int32_t vivarium_host_try_pop_event(
    vivarium_host_t* host,
    vivarium_event_t* out_event
);
VIVARIUM_FFI_API void vivarium_event_free(vivarium_event_t* event);
VIVARIUM_FFI_API int32_t vivarium_host_reply_ok(
    vivarium_host_t* host,
    uint64_t req_id,
    const uint8_t* json_ptr,
    size_t json_len
);
VIVARIUM_FFI_API int32_t vivarium_host_reply_err(
    vivarium_host_t* host,
    uint64_t req_id,
    int32_t rpc_code,
    const char* message_utf8,
    const uint8_t* data_json_ptr,
    size_t data_json_len
);
VIVARIUM_FFI_API int32_t vivarium_host_report_progress(
    vivarium_host_t* host,
    uint64_t req_id,
    double progress,
    const char* message_utf8
);
VIVARIUM_FFI_API int32_t vivarium_host_publish_event(
    vivarium_host_t* host,
    const char* topic_utf8,
    const uint8_t* json_ptr,
    size_t json_len
);

/* Shared memory & DLPack */
VIVARIUM_FFI_API int32_t vivarium_shm_alloc_blob(
    vivarium_host_t* host,
    size_t byte_length,
    int32_t client_read_only,
    uint64_t owner_session_id,
    char** out_descriptor_json,
    vivarium_shm_pin_t** out_pin,
    void** out_ptr
);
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
VIVARIUM_FFI_API int32_t vivarium_shm_pin_lease(
    vivarium_host_t* host,
    const char* lease_id_utf8,
    vivarium_shm_pin_t** out_pin,
    void** out_ptr,
    size_t* out_byte_length,
    int32_t* out_read_only
);
VIVARIUM_FFI_API int32_t vivarium_shm_release_lease(
    vivarium_host_t* host,
    const char* lease_id_utf8
);
VIVARIUM_FFI_API void vivarium_shm_pin_destroy(vivarium_shm_pin_t* pin);
VIVARIUM_FFI_API int32_t vivarium_shm_export_dlpack(
    vivarium_host_t* host,
    const char* tensor_ref_json,
    vivarium_dl_managed_tensor_t** out_dlpack
);

/* Python resolution & async script supervision */
VIVARIUM_FFI_API int32_t vivarium_python_resolve(
    const char* preferred_path,
    const char* app_base_dir,
    char** out_executable_path,
    int32_t* out_source
);
VIVARIUM_FFI_API int32_t vivarium_host_spawn_script(
    vivarium_host_t* host,
    const vivarium_script_options_t* options,
    uint64_t* out_proc_id
);
VIVARIUM_FFI_API int32_t vivarium_host_kill_script(
    vivarium_host_t* host,
    uint64_t proc_id
);

#ifdef __cplusplus
}
#endif

#endif /* VIVARIUM_FFI_H */
