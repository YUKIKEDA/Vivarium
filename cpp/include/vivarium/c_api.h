/// @file c_api.h
/// @brief Pure C11 ABI exposing the shared Vivarium runtime core to non-C++ host languages.
/// @details Provides opaque handles and exception-safe functions for host lifecycle management,
/// asynchronous RPC/transaction callbacks, cooperative cancellation, zero-copy shared-memory arenas,
/// session discovery, Python SDK code generation, and supervised script execution.

#pragma once

#include <stddef.h>
#include <stdint.h>

/// @cond INTERNAL
#ifdef _WIN32
#    ifdef VIVARIUM_CORE_BUILD_SHARED
#        define VIVARIUM_C_API __declspec(dllexport)
#    elif defined(VIVARIUM_CORE_STATIC)
#        define VIVARIUM_C_API
#    else
#        define VIVARIUM_C_API __declspec(dllimport)
#    endif
#elif defined(__GNUC__) || defined(__clang__)
#    define VIVARIUM_C_API __attribute__((visibility("default")))
#else
#    define VIVARIUM_C_API
#endif

#ifdef __cplusplus
extern "C"
{
#endif
    // NOLINTBEGIN(modernize-use-using,performance-enum-size,readability-identifier-naming,modernize-deprecated-headers,modernize-redundant-void-arg)
    /// @endcond

    /// @brief Status codes returned by `vivarium_core` C ABI functions.
    typedef enum vivarium_c_status
    {
        /// @brief Operation completed successfully.
        VIVARIUM_C_OK = 0,
        /// @brief A caller-supplied argument was null, empty, or out of range.
        VIVARIUM_C_ERR_INVALID_ARGUMENT = 1,
        /// @brief The target arena, lease, pin, or host object has already been disposed.
        VIVARIUM_C_ERR_OBJECT_DISPOSED = 2,
        /// @brief The requested operation is invalid in the object's current lifecycle state.
        VIVARIUM_C_ERR_INVALID_OPERATION = 3,
        /// @brief A POSIX directory ownership, symlink, or permission security check failed.
        VIVARIUM_C_ERR_UNAUTHORIZED_ACCESS = 4,
        /// @brief No usable CPython interpreter could be resolved.
        VIVARIUM_C_ERR_PYTHON_NOT_FOUND = 5,
        /// @brief A structured JSON-RPC or Vivarium domain exception occurred.
        VIVARIUM_C_ERR_RPC = 6,
        /// @brief An unexpected internal or OS error occurred.
        VIVARIUM_C_ERR_INTERNAL = 7
    } vivarium_c_status_t;

    /// @brief Outcome codes reported by host language bindings to async completion callbacks.
    typedef enum vivarium_c_callback_outcome
    {
        /// @brief Callback succeeded and produced a UTF-8 JSON result payload.
        VIVARIUM_C_OUTCOME_OK_VALUE = 0,
        /// @brief Callback succeeded with no result payload (void command / JSON `null`).
        VIVARIUM_C_OUTCOME_OK_VOID = 1,
        /// @brief Callback was cancelled cooperatively.
        VIVARIUM_C_OUTCOME_CANCELLED = 2,
        /// @brief Callback failed with a structured JSON-RPC error code and optional `error.data`.
        VIVARIUM_C_OUTCOME_RPC_ERROR = 3,
        /// @brief Callback failed with an unhandled host exception mapped to internal error (`-32603`).
        VIVARIUM_C_OUTCOME_INTERNAL_ERROR = 4
    } vivarium_c_callback_outcome_t;

    /// @brief Opaque handle to a cooperative cancellation source.
    typedef struct vivarium_cancel_source vivarium_cancel_source_t;
    /// @brief Opaque handle to a read-only cooperative cancellation token.
    typedef struct vivarium_cancel_token vivarium_cancel_token_t;
    /// @brief Opaque handle to a shared-memory tensor arena.
    typedef struct vivarium_shm_arena vivarium_shm_arena_t;
    /// @brief Opaque handle referencing a single shared-memory tensor lease.
    typedef struct vivarium_shm_lease vivarium_shm_lease_t;
    /// @brief Opaque RAII-style handle pinning a shared-memory lease against concurrent unmapping.
    typedef struct vivarium_shm_pin vivarium_shm_pin_t;
    /// @brief Opaque handle to a Vivarium RPC host instance.
    typedef struct vivarium_host vivarium_host_t;

    /// @brief Callback invoked when a `vivarium_cancel_token_t` transitions to cancelled.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    typedef void (*vivarium_cancel_callback_fn)(void* user_data);

    /// @brief Callback invoked when a shared-memory allocation exceeds a configured quota.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] message UTF-8 human-readable quota diagnostic message.
    /// @param[in] owner_session_id Owning session ID, or `NULL` for host-global allocations.
    typedef void (*vivarium_shm_quota_fn)(void* user_data, const char* message, const char* owner_session_id);

    /// @brief Callback invoked for each stdout/stderr line emitted by a supervised Python script.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] is_error Non-zero when @p line originated from stderr; zero for stdout.
    /// @param[in] line Null-terminated UTF-8 output line without trailing newline.
    typedef void (*vivarium_process_output_fn)(void* user_data, int32_t is_error, const char* line);

    /// @brief Completion callback invoked by language bindings after finishing an async RPC dispatch.
    /// @param[in] complete_ctx Opaque completion latch pointer supplied to `on_dispatch_async`.
    /// @param[in] outcome One of the `vivarium_c_callback_outcome_t` values.
    /// @param[in] result_json UTF-8 JSON result bytes when @p outcome is `VIVARIUM_C_OUTCOME_OK_VALUE`.
    /// @param[in] result_len Length in bytes of @p result_json.
    /// @param[in] rpc_error_code JSON-RPC error code when @p outcome is `VIVARIUM_C_OUTCOME_RPC_ERROR`.
    /// @param[in] error_message Optional UTF-8 error message for failure outcomes.
    /// @param[in] error_data_json Optional UTF-8 JSON payload for `error.data`.
    /// @param[in] error_data_len Length in bytes of @p error_data_json.
    typedef void (*vivarium_dispatch_complete_fn)(
        void* complete_ctx,
        int32_t outcome,
        const uint8_t* result_json,
        size_t result_len,
        int32_t rpc_error_code,
        const char* error_message,
        const uint8_t* error_data_json,
        size_t error_data_len
    );

    /// @brief Completion callback invoked by language bindings after opening a transaction scope.
    /// @param[in] complete_ctx Opaque completion latch pointer supplied to `on_tx_begin_async`.
    /// @param[in] outcome One of the `vivarium_c_callback_outcome_t` values.
    /// @param[in] tx_handle Opaque host transaction handle passed back to commit and dispose callbacks.
    /// @param[in] rpc_error_code JSON-RPC error code when @p outcome is `VIVARIUM_C_OUTCOME_RPC_ERROR`.
    /// @param[in] error_message Optional UTF-8 error message for failure outcomes.
    /// @param[in] error_data_json Optional UTF-8 JSON payload for `error.data`.
    /// @param[in] error_data_len Length in bytes of @p error_data_json.
    typedef void (*vivarium_tx_begin_complete_fn)(
        void* complete_ctx,
        int32_t outcome,
        void* tx_handle,
        int32_t rpc_error_code,
        const char* error_message,
        const uint8_t* error_data_json,
        size_t error_data_len
    );

    /// @brief Completion callback invoked by language bindings after committing or disposing a transaction scope.
    /// @param[in] complete_ctx Opaque completion latch pointer supplied to commit/dispose callbacks.
    /// @param[in] outcome One of the `vivarium_c_callback_outcome_t` values.
    /// @param[in] rpc_error_code JSON-RPC error code when @p outcome is `VIVARIUM_C_OUTCOME_RPC_ERROR`.
    /// @param[in] error_message Optional UTF-8 error message for failure outcomes.
    /// @param[in] error_data_json Optional UTF-8 JSON payload for `error.data`.
    /// @param[in] error_data_len Length in bytes of @p error_data_json.
    typedef void (*vivarium_tx_end_complete_fn)(
        void* complete_ctx,
        int32_t outcome,
        int32_t rpc_error_code,
        const char* error_message,
        const uint8_t* error_data_json,
        size_t error_data_len
    );

    /// @brief Callback classifying whether an RPC method name is a read-only query.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] method Null-terminated UTF-8 RPC method name.
    /// @return Non-zero for read-only queries; zero for commands or unknown methods.
    typedef int32_t (*vivarium_is_query_fn)(void* user_data, const char* method);

    /// @brief Callback asynchronously dispatching an RPC method to the host language runtime.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] session_id Active RPC session ID, or `NULL` when unavailable.
    /// @param[in] method Null-terminated UTF-8 RPC method name.
    /// @param[in] params_json UTF-8 JSON params bytes, or `NULL` when absent.
    /// @param[in] params_len Length in bytes of @p params_json.
    /// @param[in] cancel_token Request-scoped cancellation token valid until @p complete is called.
    /// @param[in] complete Mandatory completion callback invoked once execution finishes.
    /// @param[in] complete_ctx Opaque pointer forwarded verbatim to @p complete.
    typedef void (*vivarium_dispatch_async_fn)(
        void* user_data,
        const char* session_id,
        const char* method,
        const uint8_t* params_json,
        size_t params_len,
        const vivarium_cancel_token_t* cancel_token,
        vivarium_dispatch_complete_fn complete,
        void* complete_ctx
    );

    /// @brief Callback asynchronously opening a host-side transaction scope.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] label Null-terminated UTF-8 transaction label.
    /// @param[in] cancel_token Cancellation token valid until @p complete is called.
    /// @param[in] complete Mandatory completion callback invoked once the scope is created or fails.
    /// @param[in] complete_ctx Opaque pointer forwarded verbatim to @p complete.
    typedef void (*vivarium_tx_begin_async_fn)(
        void* user_data,
        const char* label,
        const vivarium_cancel_token_t* cancel_token,
        vivarium_tx_begin_complete_fn complete,
        void* complete_ctx
    );

    /// @brief Callback asynchronously committing an open host transaction scope.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] tx_handle Opaque handle returned earlier by `on_tx_begin_async`.
    /// @param[in] cancel_token Cancellation token valid until @p complete is called.
    /// @param[in] complete Mandatory completion callback invoked once commit completes.
    /// @param[in] complete_ctx Opaque pointer forwarded verbatim to @p complete.
    typedef void (*vivarium_tx_commit_async_fn)(
        void* user_data,
        void* tx_handle,
        const vivarium_cancel_token_t* cancel_token,
        vivarium_tx_end_complete_fn complete,
        void* complete_ctx
    );

    /// @brief Callback asynchronously rolling back and disposing a host transaction scope.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] tx_handle Opaque handle returned earlier by `on_tx_begin_async`.
    /// @param[in] complete Mandatory completion callback invoked once disposal completes.
    /// @param[in] complete_ctx Opaque pointer forwarded verbatim to @p complete.
    typedef void (*vivarium_tx_dispose_async_fn)(
        void* user_data, void* tx_handle, vivarium_tx_end_complete_fn complete, void* complete_ctx
    );

    /// @brief Callback receiving zero-dependency diagnostic events emitted by the host.
    /// @param[in] user_data Caller-supplied opaque context pointer.
    /// @param[in] severity Numeric `DiagnosticSeverity` value.
    /// @param[in] category Numeric `DiagnosticCategory` value.
    /// @param[in] message Null-terminated UTF-8 diagnostic message.
    /// @param[in] session_id Associated RPC session ID, or `NULL`.
    typedef void (*vivarium_diagnostic_fn)(
        void* user_data, int32_t severity, int32_t category, const char* message, const char* session_id
    );

    /// @brief Stream read callback backing `vivarium_host_run_stream_session`.
    /// @param[in] stream_user_data Caller-supplied stream context pointer.
    /// @param[out] buffer Destination byte buffer receiving read bytes.
    /// @param[in] max_bytes Maximum number of bytes to read into @p buffer.
    /// @return Number of bytes read, or `0` on EOF, cancellation, or error.
    typedef size_t (*vivarium_stream_read_fn)(void* stream_user_data, uint8_t* buffer, size_t max_bytes);

    /// @brief Stream write callback backing `vivarium_host_run_stream_session`.
    /// @param[in] stream_user_data Caller-supplied stream context pointer.
    /// @param[in] buffer Source byte buffer to transmit completely.
    /// @param[in] length Number of bytes to write from @p buffer.
    /// @return `0` on success, or non-zero on I/O failure.
    typedef int32_t (*vivarium_stream_write_fn)(void* stream_user_data, const uint8_t* buffer, size_t length);

    /// @brief Stream close/abort callback invoked when the host stops an active stream session.
    /// @param[in] stream_user_data Caller-supplied stream context pointer.
    typedef void (*vivarium_stream_close_fn)(void* stream_user_data);

    /// @brief Metadata snapshot describing an allocated `vivarium_shm_lease_t`.
    /// @details Allocated by `vivarium_shm_lease_get_info` and released by `vivarium_shm_lease_info_free`.
    typedef struct vivarium_shm_lease_info
    {
        /// @brief Unique lease identifier string.
        char* lease_id;
        /// @brief Mapping mechanism (`"file"` or `"win_named"`).
        char* map_kind;
        /// @brief Filesystem path or Windows named mapping identifier.
        char* map_path;
        /// @brief Canonical dtype string (for example `"f64"` or `"u8"`).
        char* dtype;
        /// @brief Owning RPC session ID, or `NULL` for host-global leases.
        char* owner_session_id;
        /// @brief Byte offset within the backing mapping.
        int64_t offset_bytes;
        /// @brief Logical payload length in bytes.
        int64_t byte_length;
        /// @brief Row-major tensor dimension array with @ref shape_rank entries.
        int32_t* shape;
        /// @brief Number of dimensions stored in @ref shape.
        size_t shape_rank;
        /// @brief Non-zero if Python clients must treat the buffer as read-only.
        int32_t read_only;
    } vivarium_shm_lease_info_t;

    /// @brief Launch configuration passed to `vivarium_run_script`.
    typedef struct vivarium_script_options
    {
        /// @brief Environment variable prefix for IPC handoff (`<prefix>_PIPE`, `<prefix>_TOKEN`).
        const char* env_prefix;
        /// @brief Active host IPC endpoint path.
        const char* endpoint;
        /// @brief Active host authentication token.
        const char* auth_token;
        /// @brief Filesystem path to the Python script to execute.
        const char* script_path;
        /// @brief Optional explicit Python interpreter path, or `NULL` to auto-resolve.
        const char* python_executable;
        /// @brief Optional application base directory used to locate and isolate bundled Python runtimes.
        const char* app_base_directory;
        /// @brief Optional generated Python SDK directory prepended to `PYTHONPATH`.
        const char* sdk_directory;
        /// @brief Optional array of environment variable names to override before isolation.
        const char* const* env_keys;
        /// @brief Optional array of environment variable values (`NULL` entry removes the variable).
        const char* const* env_values;
        /// @brief Number of entries in @ref env_keys and @ref env_values.
        size_t env_count;
        /// @brief Array of null-terminated UTF-8 command-line arguments forwarded to the script.
        const char* const* arguments;
        /// @brief Number of entries in @ref arguments.
        size_t argument_count;
        /// @brief Hard execution timeout in milliseconds (`<= 0` disables timeout).
        int64_t timeout_ms;
        /// @brief Maximum characters captured per stdout/stderr stream (`0` uses default 1,048,576).
        size_t max_captured_output_chars;
        /// @brief Post-termination wait/drain timeout in milliseconds (`<= 0` uses default 3,000 ms).
        int64_t post_kill_wait_timeout_ms;
        /// @brief Optional callback invoked per output line.
        vivarium_process_output_fn on_output;
        /// @brief Opaque pointer passed to @ref on_output.
        void* on_output_user_data;
    } vivarium_script_options_t;

    /// @brief Final result populated by `vivarium_run_script`.
    /// @details Release heap-allocated strings with `vivarium_process_result_free`.
    typedef struct vivarium_process_result
    {
        /// @brief Process exit code, or `-1` if the process did not exit normally.
        int32_t exit_code;
        /// @brief Non-zero if execution timed out and was terminated.
        int32_t timed_out;
        /// @brief Non-zero if execution was cancelled cooperatively.
        int32_t was_cancelled;
        /// @brief Captured UTF-8 stdout text.
        char* stdout_text;
        /// @brief Captured UTF-8 stderr text.
        char* stderr_text;
    } vivarium_process_result_t;

    /// @brief Host construction configuration passed to `vivarium_host_create`.
    typedef struct vivarium_host_config
    {
        /// @brief Non-empty logical package name.
        const char* package_name;
        /// @brief Optional environment variable prefix (defaults to uppercased @ref package_name).
        const char* env_prefix;
        /// @brief Optional session discovery folder name (defaults to @ref package_name).
        const char* app_folder_name;
        /// @brief Serialized UTF-8 `vivarium.schema.json` document.
        const char* schema_json;
        /// @brief Optional custom Named Pipe or Unix socket endpoint path.
        const char* custom_endpoint;
        /// @brief Optional explicit authentication token; random 256-bit token when `NULL`/empty.
        const char* custom_auth_token;
        /// @brief Optional window title published in session discovery metadata.
        const char* window_title;
        /// @brief Non-zero to write and clean up session discovery JSON metadata on disk.
        int32_t enable_session_discovery;
        /// @brief Optional override base directory for session discovery files.
        const char* session_discovery_base_directory;
        /// @brief Optional override directory for file-backed shared-memory buffers.
        const char* shared_memory_directory;
        /// @brief Optional Unix `XDG_RUNTIME_DIR` override (`NULL` reads env, `""` forces `/tmp` fallback).
        const char* xdg_runtime_dir;
        /// @brief Maximum accepted RPC frame length in bytes (`0` uses default 64 MiB).
        size_t max_frame_bytes;
        /// @brief Maximum queued in-flight requests per session (`0` uses default 128).
        size_t max_pending_requests_per_session;
        /// @brief Interactive transaction idle timeout in milliseconds (`<= 0` disables timeout).
        int64_t interactive_transaction_timeout_ms;
        /// @brief Maximum concurrent authenticated client sessions (`0` disables limit).
        size_t max_concurrent_sessions;
        /// @brief Maximum active shared-memory bytes per session (`0` disables limit).
        size_t max_shared_memory_bytes_per_session;
        /// @brief Maximum active shared-memory bytes across the host arena (`0` disables limit).
        size_t max_total_shared_memory_bytes;
        /// @brief Handshake authentication timeout in milliseconds (`<= 0` disables timeout).
        int64_t handshake_timeout_ms;
    } vivarium_host_config_t;

    /// @brief Callback table bridging `vivarium_host_t` to a host language runtime.
    typedef struct vivarium_host_callbacks
    {
        /// @brief Caller-supplied opaque context pointer passed to every callback.
        void* user_data;
        /// @brief Optional callback classifying read-only query methods.
        vivarium_is_query_fn on_is_query;
        /// @brief Required callback asynchronously dispatching RPC methods.
        vivarium_dispatch_async_fn on_dispatch_async;
        /// @brief Optional callback asynchronously opening transaction scopes.
        vivarium_tx_begin_async_fn on_tx_begin_async;
        /// @brief Optional callback asynchronously committing transaction scopes.
        vivarium_tx_commit_async_fn on_tx_commit_async;
        /// @brief Optional callback asynchronously rolling back and disposing transaction scopes.
        vivarium_tx_dispose_async_fn on_tx_dispose_async;
        /// @brief Optional callback receiving diagnostic events.
        vivarium_diagnostic_fn on_diagnostic;
    } vivarium_host_callbacks_t;

    /// @brief Returns the calling thread's last C ABI error message as null-terminated UTF-8.
    /// @return Pointer valid until the next `vivarium_core` call on the same thread.
    VIVARIUM_C_API const char* vivarium_c_last_error_message(void);

    /// @brief Returns the calling thread's last JSON-RPC error code when status was `VIVARIUM_C_ERR_RPC`.
    /// @return Wire error code (for example `-32002` or `-32601`), or `0` when unset.
    VIVARIUM_C_API int32_t vivarium_c_last_rpc_error_code(void);

    /// @brief Returns the calling thread's last structured JSON-RPC `error.data` payload, or `NULL` when absent.
    /// @details Also carries a JSON array of searched candidate paths when status was
    /// `VIVARIUM_C_ERR_PYTHON_NOT_FOUND`.
    /// @return Pointer valid until the next `vivarium_core` call on the same thread, or `NULL`.
    VIVARIUM_C_API const char* vivarium_c_last_rpc_error_data_json(void);

    /// @brief Frees a UTF-8 string allocated by `vivarium_core`.
    /// @param[in] str String pointer returned by a `vivarium_core` function, or `NULL`.
    VIVARIUM_C_API void vivarium_c_string_free(char* str);

    /// @brief Creates a new uncancelled cooperative cancellation source.
    /// @param[out] out_source Receives the newly allocated cancellation source handle.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_cancel_source_create(vivarium_cancel_source_t** out_source);

    /// @brief Requests cancellation on @p source and fires registered callbacks once.
    /// @param[in,out] source Cancellation source handle; `NULL` is ignored.
    VIVARIUM_C_API void vivarium_cancel_source_cancel(vivarium_cancel_source_t* source);

    /// @brief Returns a borrowed cancellation token handle observing @p source.
    /// @param[in] source Cancellation source handle whose lifetime must outlive the returned token.
    /// @return Borrowed token handle, or `NULL` if @p source is `NULL`.
    VIVARIUM_C_API const vivarium_cancel_token_t* vivarium_cancel_source_token(const vivarium_cancel_source_t* source);

    /// @brief Destroys a cancellation source handle.
    /// @param[in] source Cancellation source handle to destroy, or `NULL`.
    VIVARIUM_C_API void vivarium_cancel_source_destroy(vivarium_cancel_source_t* source);

    /// @brief Checks whether @p token has been cancelled.
    /// @param[in] token Cancellation token handle, or `NULL` (treated as non-cancellable).
    /// @return Non-zero if cancelled; zero otherwise.
    VIVARIUM_C_API int32_t vivarium_cancel_token_is_cancelled(const vivarium_cancel_token_t* token);

    /// @brief Registers a callback on @p token invoked immediately if cancelled or when cancellation occurs.
    /// @param[in] token Cancellation token handle.
    /// @param[in] callback Callback function to invoke.
    /// @param[in] user_data Opaque context pointer passed to @p callback.
    /// @param[out] out_reg_id Receives a non-zero registration ID, or `0` if fired inline or non-cancellable.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_cancel_token_register(
        const vivarium_cancel_token_t* token,
        vivarium_cancel_callback_fn callback,
        void* user_data,
        uint64_t* out_reg_id
    );

    /// @brief Unregisters a callback previously queued via `vivarium_cancel_token_register`.
    /// @param[in] token Cancellation token handle.
    /// @param[in] reg_id Registration identifier; `0` is ignored.
    VIVARIUM_C_API void vivarium_cancel_token_unregister(const vivarium_cancel_token_t* token, uint64_t reg_id);

    /// @brief Creates an owning standalone shared-memory arena.
    /// @param[in] backing_directory Optional directory for file-backed mappings, or `NULL` for default.
    /// @param[in] xdg_runtime_dir Optional Unix `XDG_RUNTIME_DIR` override (`NULL` reads env, `""` forces fallback).
    /// @param[in] prefer_windows_named_mappings Non-zero to prefer `Local\` named mappings on Windows.
    /// @param[in] max_bytes_per_session Maximum active bytes per session (`0` disables limit).
    /// @param[in] max_total_bytes Maximum active bytes across the arena (`0` disables limit).
    /// @param[in] on_quota_exceeded Optional callback notified on quota rejection.
    /// @param[in] user_data Opaque context pointer forwarded to @p on_quota_exceeded.
    /// @param[out] out_arena Receives the newly created owning arena handle.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_create(
        const char* backing_directory,
        const char* xdg_runtime_dir,
        int32_t prefer_windows_named_mappings,
        size_t max_bytes_per_session,
        size_t max_total_bytes,
        vivarium_shm_quota_fn on_quota_exceeded,
        void* user_data,
        vivarium_shm_arena_t** out_arena
    );

    /// @brief Marks a shared-memory arena disposed and releases all tracked leases.
    /// @param[in,out] arena Arena handle; `NULL` is ignored.
    VIVARIUM_C_API void vivarium_shm_arena_dispose(vivarium_shm_arena_t* arena);

    /// @brief Destroys an arena handle; disposes the underlying arena only if this handle owns it.
    /// @param[in] arena Arena handle to destroy, or `NULL`.
    VIVARIUM_C_API void vivarium_shm_arena_destroy(vivarium_shm_arena_t* arena);

    /// @brief Returns the number of active leases currently registered in @p arena.
    /// @param[in] arena Arena handle.
    /// @param[out] out_count Receives the active lease count.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_active_lease_count(const vivarium_shm_arena_t* arena, size_t* out_count);

    /// @brief Returns the total logical bytes currently reserved in @p arena.
    /// @param[in] arena Arena handle.
    /// @param[out] out_bytes Receives the total allocated byte count.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_total_allocated_bytes(
        const vivarium_shm_arena_t* arena, size_t* out_bytes
    );

    /// @brief Allocates a zero-initialized shared-memory tensor lease inside @p arena.
    /// @param[in,out] arena Target arena handle.
    /// @param[in] dtype Canonical wire dtype string (for example `"f64"` or `"u8"`).
    /// @param[in] shape_ptr Pointer to @p shape_rank tensor dimension sizes (may be `NULL` when rank is 0).
    /// @param[in] shape_rank Number of dimensions in @p shape_ptr.
    /// @param[in] client_read_only Non-zero to mark the descriptor read-only for clients.
    /// @param[in] owner_session_id Optional owning session ID, or `NULL`.
    /// @param[out] out_lease Receives an owning handle referencing the allocated lease.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_allocate(
        vivarium_shm_arena_t* arena,
        const char* dtype,
        const int32_t* shape_ptr,
        size_t shape_rank,
        int32_t client_read_only,
        const char* owner_session_id,
        vivarium_shm_lease_t** out_lease
    );

    /// @brief Looks up an active lease by ID without removing it from @p arena.
    /// @param[in] arena Target arena handle.
    /// @param[in] lease_id Unique lease identifier string.
    /// @param[out] out_lease Receives a lease handle if found, or `NULL` if absent.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_try_get_lease(
        const vivarium_shm_arena_t* arena, const char* lease_id, vivarium_shm_lease_t** out_lease
    );

    /// @brief Unregisters and disposes a lease by ID inside @p arena.
    /// @param[in,out] arena Target arena handle.
    /// @param[in] lease_id Unique lease identifier string.
    /// @param[out] out_released Receives non-zero if found and released; zero otherwise.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_release(
        vivarium_shm_arena_t* arena, const char* lease_id, int32_t* out_released
    );

    /// @brief Releases a lease on behalf of a specific session, verifying ownership.
    /// @param[in,out] arena Target arena handle.
    /// @param[in] lease_id Unique lease identifier string.
    /// @param[in] session_id Caller session identifier string.
    /// @param[out] out_released Receives non-zero if found and released; zero otherwise.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_release_for_session(
        vivarium_shm_arena_t* arena, const char* lease_id, const char* session_id, int32_t* out_released
    );

    /// @brief Releases all active leases bound to @p session_id.
    /// @param[in,out] arena Target arena handle.
    /// @param[in] session_id Disconnecting session identifier string.
    /// @param[out] out_count Receives the number of released leases.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_arena_release_session_leases(
        vivarium_shm_arena_t* arena, const char* session_id, size_t* out_count
    );

    /// @brief Copies metadata from a shared-memory lease handle into @p out_info.
    /// @param[in] lease Lease handle.
    /// @param[out] out_info Receives heap-allocated metadata fields freed via `vivarium_shm_lease_info_free`.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_shm_lease_get_info(
        const vivarium_shm_lease_t* lease, vivarium_shm_lease_info_t* out_info
    );

    /// @brief Releases heap allocations stored inside a `vivarium_shm_lease_info_t`.
    /// @param[in,out] info Info structure populated by `vivarium_shm_lease_get_info`, or `NULL`.
    VIVARIUM_C_API void vivarium_shm_lease_info_free(vivarium_shm_lease_info_t* info);

    /// @brief Returns the raw base pointer of @p lease if it has not been disposed.
    /// @param[in] lease Lease handle.
    /// @param[out] out_ptr Receives the mapped base pointer.
    /// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
    VIVARIUM_C_API int32_t vivarium_shm_lease_get_base_ptr(const vivarium_shm_lease_t* lease, void** out_ptr);

    /// @brief Checks whether the underlying lease referenced by @p lease has been disposed.
    /// @param[in] lease Lease handle.
    /// @return Non-zero if disposed or null; zero otherwise.
    VIVARIUM_C_API int32_t vivarium_shm_lease_is_disposed(const vivarium_shm_lease_t* lease);

    /// @brief Acquires a reference-counted pin keeping @p lease mapped until `vivarium_shm_pin_destroy`.
    /// @param[in] lease Lease handle.
    /// @param[out] out_pin Receives the newly acquired pin handle.
    /// @param[out] out_ptr Receives the pinned base address.
    /// @param[out] out_byte_length Receives the logical buffer length in bytes.
    /// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
    VIVARIUM_C_API int32_t vivarium_shm_lease_pin(
        const vivarium_shm_lease_t* lease, vivarium_shm_pin_t** out_pin, void** out_ptr, size_t* out_byte_length
    );

    /// @brief Releases a pin acquired via `vivarium_shm_lease_pin`.
    /// @param[in] pin Pin handle to release, or `NULL`.
    VIVARIUM_C_API void vivarium_shm_pin_destroy(vivarium_shm_pin_t* pin);

    /// @brief Flushes modified shared-memory pages for @p lease.
    /// @param[in] lease Lease handle.
    /// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
    VIVARIUM_C_API int32_t vivarium_shm_lease_flush(const vivarium_shm_lease_t* lease);

    /// @brief Marks the underlying lease disposed so it unmaps once all pins are released.
    /// @param[in,out] lease Lease handle; `NULL` is ignored.
    VIVARIUM_C_API void vivarium_shm_lease_dispose(vivarium_shm_lease_t* lease);

    /// @brief Destroys the handle wrapper without disposing the underlying lease inside the arena.
    /// @param[in] lease Lease handle wrapper to free, or `NULL`.
    VIVARIUM_C_API void vivarium_shm_lease_destroy_handle(vivarium_shm_lease_t* lease);

    /// @brief Resolves the canonical per-user session discovery directory.
    /// @param[in] app_folder_name Non-empty application folder name.
    /// @param[in] override_base_dir Optional base directory override, or `NULL`.
    /// @param[in] xdg_runtime_dir Optional Unix `XDG_RUNTIME_DIR` override (`NULL` reads env, `""` forces fallback).
    /// @param[out] out_dir Receives a heap-allocated UTF-8 directory path.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_session_get_directory(
        const char* app_folder_name, const char* override_base_dir, const char* xdg_runtime_dir, char** out_dir
    );

    /// @brief Atomically registers a session discovery JSON file and purges stale entries.
    /// @param[in] app_folder_name Non-empty application folder name.
    /// @param[in] session_info_json Serialized UTF-8 `SessionInfo` JSON object.
    /// @param[in] override_base_dir Optional base directory override, or `NULL`.
    /// @param[in] xdg_runtime_dir Optional Unix `XDG_RUNTIME_DIR` override (`NULL` reads env, `""` forces fallback).
    /// @param[out] out_file_path Receives a heap-allocated UTF-8 path to the written session file.
    /// @return `VIVARIUM_C_OK` on success, `VIVARIUM_C_ERR_UNAUTHORIZED_ACCESS` on POSIX security violation, or an
    /// error status.
    VIVARIUM_C_API int32_t vivarium_session_register(
        const char* app_folder_name,
        const char* session_info_json,
        const char* override_base_dir,
        const char* xdg_runtime_dir,
        char** out_file_path
    );

    /// @brief Removes stale or malformed session JSON files from @p session_directory.
    /// @param[in] session_directory Directory path to scan.
    /// @param[out] out_removed_count Receives the number of removed files.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_session_purge_stale(const char* session_directory, size_t* out_removed_count);

    /// @brief Checks whether the OS process identified by @p pid is currently alive.
    /// @param[in] pid Operating system process identifier.
    /// @return Non-zero if alive; zero otherwise.
    VIVARIUM_C_API int32_t vivarium_session_is_process_alive(int32_t pid);

    /// @brief Emits a Python SDK package from serialized schema JSON using the native C++20 emitter.
    /// @details Runs completely in memory with zero external Python runtime dependency.
    /// @param[in] schema_json Serialized UTF-8 `vivarium.schema.json`.
    /// @param[in] output_directory Destination parent directory path.
    /// @param[out] out_package_dir Receives a heap-allocated UTF-8 path to the generated package directory.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_export_python_sdk_json(
        const char* schema_json, const char* output_directory, char** out_package_dir
    );

    /// @brief Resolves a usable CPython interpreter executable with deterministic priority and Store alias filtering.
    /// @param[in] preferred_path Optional explicit interpreter path, or `NULL` to auto-resolve.
    /// @param[in] app_base_dir Optional application base directory override, or `NULL`.
    /// @param[in] virtual_env_override Optional `VIRTUAL_ENV` override (`NULL` reads process env).
    /// @param[in] path_override Optional `PATH` override (`NULL` reads process env).
    /// @param[out] out_executable_path Receives a heap-allocated UTF-8 path to the resolved interpreter.
    /// @param[out] out_source Receives the numeric `PythonSource` value (`0`=Explicit, `1`=Bundled, `2`=Venv,
    /// `3`=Path).
    /// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_PYTHON_NOT_FOUND` (with searched locations stored in
    /// `vivarium_c_last_rpc_error_data_json()`).
    VIVARIUM_C_API int32_t vivarium_python_resolve(
        const char* preferred_path,
        const char* app_base_dir,
        const char* virtual_env_override,
        const char* path_override,
        char** out_executable_path,
        int32_t* out_source
    );

    /// @brief Checks whether @p candidate_path points to a bundled Python executable under @p app_base_dir.
    /// @param[in] candidate_path Candidate executable path to inspect.
    /// @param[in] app_base_dir Optional application base directory override, or `NULL`.
    /// @return Non-zero when @p candidate_path matches a bundled interpreter layout; zero otherwise.
    VIVARIUM_C_API int32_t vivarium_python_is_bundled_path(const char* candidate_path, const char* app_base_dir);

    /// @brief Executes a supervised Python plugin script and captures bounded output.
    /// @param[in] options Launch, credential, timeout, and streaming callback settings.
    /// @param[in] cancel_token Optional cooperative cancellation token, or `NULL`.
    /// @param[out] out_result Receives exit code, flags, and heap-allocated captured stdout/stderr.
    /// @return `VIVARIUM_C_OK` on success, `VIVARIUM_C_ERR_PYTHON_NOT_FOUND` if unresolved, or an error status.
    VIVARIUM_C_API int32_t vivarium_run_script(
        const vivarium_script_options_t* options,
        const vivarium_cancel_token_t* cancel_token,
        vivarium_process_result_t* out_result
    );

    /// @brief Frees captured stdout/stderr buffers inside @p result.
    /// @param[in,out] result Result structure populated by `vivarium_run_script`, or `NULL`.
    VIVARIUM_C_API void vivarium_process_result_free(vivarium_process_result_t* result);

    /// @brief Creates a `vivarium_host_t` bound to a dynamic callback table.
    /// @param[in] config Host configuration and schema metadata.
    /// @param[in] callbacks Language binding callbacks (must remain valid until `vivarium_host_destroy`).
    /// @param[out] out_host Receives the newly created host handle.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_create(
        const vivarium_host_config_t* config, const vivarium_host_callbacks_t* callbacks, vivarium_host_t** out_host
    );

    /// @brief Starts the local IPC listener and publishes session discovery metadata if enabled.
    /// @param[in,out] host Host handle.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_start(vivarium_host_t* host);

    /// @brief Idempotently stops the host, closes sessions, joins threads, and disposes shared memory.
    /// @param[in,out] host Host handle; `NULL` is ignored.
    VIVARIUM_C_API void vivarium_host_stop(vivarium_host_t* host);

    /// @brief Stops (if running) and destroys a host handle.
    /// @param[in] host Host handle to destroy, or `NULL`.
    VIVARIUM_C_API void vivarium_host_destroy(vivarium_host_t* host);

    /// @brief Returns a borrowed handle to the host's shared-memory arena.
    /// @param[in] host Host handle whose lifetime must outlive the returned arena handle.
    /// @return Borrowed arena handle, or `NULL` if @p host is `NULL`.
    VIVARIUM_C_API vivarium_shm_arena_t* vivarium_host_get_shm_arena(vivarium_host_t* host);

    /// @brief Copies the host's unique instance ID into a heap-allocated UTF-8 string.
    /// @param[in] host Host handle.
    /// @param[out] out_str Receives the allocated UTF-8 string.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_get_instance_id(const vivarium_host_t* host, char** out_str);

    /// @brief Copies the host's authentication token into a heap-allocated UTF-8 string.
    /// @param[in] host Host handle.
    /// @param[out] out_str Receives the allocated UTF-8 string.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_get_auth_token(const vivarium_host_t* host, char** out_str);

    /// @brief Copies the host's active IPC endpoint path into a heap-allocated UTF-8 string (empty before start).
    /// @param[in] host Host handle.
    /// @param[out] out_str Receives the allocated UTF-8 string.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_get_endpoint(const vivarium_host_t* host, char** out_str);

    /// @brief Copies the published session discovery file path into a heap-allocated UTF-8 string.
    /// @param[in] host Host handle.
    /// @param[out] out_str Receives the allocated UTF-8 string (empty when discovery is disabled or unstarted).
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_get_session_file_path(const vivarium_host_t* host, char** out_str);

    /// @brief Broadcasts a pre-serialized JSON event payload (`rpc.event`) to all authenticated sessions.
    /// @param[in,out] host Host handle.
    /// @param[in] topic Non-empty event topic name.
    /// @param[in] payload_utf8 UTF-8 JSON event payload bytes.
    /// @param[in] payload_len Length in bytes of @p payload_utf8.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_publish_event_json(
        vivarium_host_t* host, const char* topic, const uint8_t* payload_utf8, size_t payload_len
    );

    /// @brief Runs a single RPC session over caller-supplied stream read/write/close callbacks.
    /// @param[in,out] host Host handle.
    /// @param[in] stream_user_data Opaque stream context pointer passed to stream callbacks.
    /// @param[in] read_fn Read callback returning byte count read or `0` on EOF/cancel.
    /// @param[in] write_fn Write callback returning `0` on success or non-zero on failure.
    /// @param[in] close_fn Optional close/abort callback invoked when the host stops.
    /// @param[in] require_handshake Non-zero to require `rpc.handshake` authentication first.
    /// @param[in] cancel_token Optional external cancellation token, or `NULL`.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    VIVARIUM_C_API int32_t vivarium_host_run_stream_session(
        vivarium_host_t* host,
        void* stream_user_data,
        vivarium_stream_read_fn read_fn,
        vivarium_stream_write_fn write_fn,
        vivarium_stream_close_fn close_fn,
        int32_t require_handshake,
        const vivarium_cancel_token_t* cancel_token
    );

    /// @cond INTERNAL
    // NOLINTEND(modernize-use-using,performance-enum-size,readability-identifier-naming,modernize-deprecated-headers,modernize-redundant-void-arg)
#ifdef __cplusplus
}
#endif
/// @endcond
