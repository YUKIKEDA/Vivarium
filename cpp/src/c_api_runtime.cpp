/// @file c_api_runtime.cpp
/// @brief C ABI error diagnostics, cancellation, session discovery, SDK emission, Python locator, and script runner.

#include "vivarium/sdk_emitter.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "c_api_internal.hpp"

namespace vivarium::c_api_internal
{

    namespace
    {
        /// @brief Thread-local last error message string.
        thread_local std::string g_last_error_message;
        /// @brief Thread-local last JSON-RPC error code.
        thread_local int32_t g_last_rpc_error_code = 0;
        /// @brief Thread-local last structured JSON-RPC `error.data` (or searched locations JSON array).
        thread_local std::optional<std::string> g_last_rpc_error_data_json;
    }  // namespace

    /// @brief Clears the calling thread's last C ABI error diagnostics.
    void clear_last_error() noexcept
    {
        g_last_error_message.clear();
        g_last_rpc_error_code = 0;
        g_last_rpc_error_data_json.reset();
    }

    /// @brief Records a C ABI error message on the calling thread.
    /// @param[in] message Human-readable diagnostic message.
    /// @param[in] rpc_code Optional wire JSON-RPC error code.
    /// @param[in] rpc_error_data_json Optional serialized JSON `error.data` payload.
    void set_last_error(
        std::string_view message, int32_t rpc_code, std::optional<std::string> rpc_error_data_json
    ) noexcept
    {
        try
        {
            g_last_error_message.assign(message.data(), message.size());
            g_last_rpc_error_code = rpc_code;
            g_last_rpc_error_data_json = std::move(rpc_error_data_json);
        }
        catch (...)
        {
            // Clear the message buffer on OOM while still preserving the wire RPC error code.
            g_last_error_message.clear();
            g_last_rpc_error_code = rpc_code;
            g_last_rpc_error_data_json.reset();
        }
    }

    /// @brief Returns the calling thread's last error message pointer.
    /// @return Null-terminated UTF-8 string.
    const char* last_error_message() noexcept
    {
        return g_last_error_message.c_str();
    }

    /// @brief Returns the calling thread's last JSON-RPC error code.
    /// @return Wire error code, or `0` when unset.
    int32_t last_rpc_error_code() noexcept
    {
        return g_last_rpc_error_code;
    }

    /// @brief Returns the calling thread's last structured JSON-RPC `error.data` JSON string, or `nullptr`.
    /// @return Null-terminated UTF-8 JSON pointer, or `nullptr`.
    const char* last_rpc_error_data_json() noexcept
    {
        return g_last_rpc_error_data_json.has_value() ? g_last_rpc_error_data_json->c_str() : nullptr;
    }

    /// @brief Captures the currently active C++ exception into thread-local diagnostics and maps it to a status code.
    /// @return Mapped `vivarium_c_status_t` status code.
    int32_t capture_exception() noexcept
    {
        try
        {
            throw;
        }
        catch (const PythonNotFoundException& ex)
        {
            std::optional<std::string> searched_json;
            try
            {
                JsonArray arr;
                arr.reserve(ex.searched_locations().size());
                for (const std::string& s : ex.searched_locations())
                {
                    arr.emplace_back(s);
                }
                searched_json = to_json_string(JsonValue(std::move(arr)));
            }
            catch (...)
            {
            }
            set_last_error(ex.what(), 0, std::move(searched_json));
            return VIVARIUM_C_ERR_PYTHON_NOT_FOUND;
        }
        catch (const internal::SecurityViolationException& ex)
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_UNAUTHORIZED_ACCESS;
        }
        catch (const RpcException& ex)
        {
            std::optional<std::string> data_json;
            const auto& err_data = ex.error_data();
            if (err_data.has_value())
            {
                try
                {
                    data_json = to_json_string(*err_data);
                }
                catch (...)
                {
                }
            }
            set_last_error(ex.what(), ex.error_code(), std::move(data_json));
            return VIVARIUM_C_ERR_RPC;
        }
        catch (const std::invalid_argument& ex)
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        catch (const std::exception& ex)
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_INTERNAL;
        }
        catch (...)
        {
            set_last_error("Unknown native exception in vivarium_core.");
            return VIVARIUM_C_ERR_INTERNAL;
        }
    }

    /// @brief Allocates a heap-owned copy of @p s freed via `vivarium_c_string_free`.
    /// @param[in] s Source UTF-8 string view.
    /// @return Null-terminated heap string, or `nullptr` on allocation failure.
    char* dup_c_string(std::string_view s) noexcept
    {
        auto* buf = static_cast<char*>(std::malloc(s.size() + 1u));
        if (buf == nullptr)
        {
            return nullptr;
        }
        if (!s.empty())
        {
            std::memcpy(buf, s.data(), s.size());
        }
        buf[s.size()] = '\0';
        return buf;
    }

    /// @brief Builds a validated raw `JsonValue` from UTF-8 JSON bytes when present.
    /// @param[in] bytes Optional UTF-8 JSON byte pointer.
    /// @param[in] len Byte count starting at @p bytes.
    /// @return Validated raw `JsonValue`, or `std::nullopt` if absent.
    std::optional<JsonValue> raw_json_or_nullopt(const uint8_t* bytes, size_t len)
    {
        if (bytes == nullptr || len == 0)
        {
            return std::nullopt;
        }
        return JsonValue::from_raw_json(std::string_view(reinterpret_cast<const char*>(bytes), len));
    }

    /// @brief Translates a non-OK async callback outcome into the matching C++ exception.
    /// @param[in] outcome Callback outcome code.
    /// @param[in] rpc_code Wire error code for RPC errors.
    /// @param[in] error_message Optional human-readable message.
    /// @param[in] error_data Optional structured `error.data` JSON value.
    void throw_for_callback_outcome(
        int32_t outcome, int32_t rpc_code, const std::string& error_message, const std::optional<JsonValue>& error_data
    )
    {
        switch (outcome)
        {
            case VIVARIUM_C_OUTCOME_CANCELLED:
                throw OperationCancelledException(error_message.empty() ? "Operation was cancelled." : error_message);
            case VIVARIUM_C_OUTCOME_RPC_ERROR:
                throw RpcException(rpc_code, error_message, error_data);
            default:
                throw std::runtime_error(error_message.empty() ? "Host callback failed." : error_message);
        }
    }

}  // namespace vivarium::c_api_internal

using namespace vivarium::c_api_internal;

/// @brief Returns the calling thread's last C ABI error message.
/// @return Null-terminated UTF-8 string valid until the next `vivarium_core` call on this thread.
extern "C" VIVARIUM_C_API const char* vivarium_c_last_error_message(void)
{
    return last_error_message();
}

/// @brief Returns the calling thread's last JSON-RPC error code.
/// @return Wire error code, or `0` when unset.
extern "C" VIVARIUM_C_API int32_t vivarium_c_last_rpc_error_code(void)
{
    return last_rpc_error_code();
}

/// @brief Returns the calling thread's last structured JSON-RPC `error.data` JSON string, or `NULL`.
/// @return Null-terminated UTF-8 JSON pointer, or `NULL`.
extern "C" VIVARIUM_C_API const char* vivarium_c_last_rpc_error_data_json(void)
{
    return last_rpc_error_data_json();
}

/// @brief Releases a UTF-8 string allocated by `vivarium_core`.
/// @param[in] str String pointer returned by `vivarium_core`, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_c_string_free(char* str)
{
    std::free(str);
}

/// @brief Creates a new uncancelled cooperative cancellation source.
/// @param[out] out_source Receives the newly allocated source handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_cancel_source_create(vivarium_cancel_source_t** out_source)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (out_source == nullptr)
        {
            set_last_error("out_source must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        auto wrapper = std::make_unique<vivarium_cancel_source>();
        wrapper->token_wrapper =
            std::make_unique<vivarium_cancel_token>(vivarium_cancel_token{wrapper->source.token()});
        *out_source = wrapper.release();
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Cancels @p source and invokes registered callbacks once.
/// @param[in,out] source Cancellation source handle; `NULL` is ignored.
extern "C" VIVARIUM_C_API void vivarium_cancel_source_cancel(vivarium_cancel_source_t* source)
{
    if (source == nullptr)
    {
        return;
    }
    try
    {
        source->source.cancel();
    }
    catch (...)
    {
    }
}

/// @brief Returns the borrowed cancellation token observing @p source.
/// @param[in] source Source handle whose lifetime must outlive the returned token.
/// @return Borrowed token handle, or `NULL` if @p source is `NULL`.
extern "C" VIVARIUM_C_API const vivarium_cancel_token_t* vivarium_cancel_source_token(
    const vivarium_cancel_source_t* source
)
{
    if (source == nullptr || !source->token_wrapper)
    {
        return nullptr;
    }
    return source->token_wrapper.get();
}

/// @brief Destroys a cancellation source handle.
/// @param[in] source Source handle to free, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_cancel_source_destroy(vivarium_cancel_source_t* source)
{
    delete source;
}

/// @brief Returns non-zero if @p token has been cancelled.
/// @param[in] token Token handle, or `NULL`.
/// @return Non-zero if cancelled; zero otherwise.
extern "C" VIVARIUM_C_API int32_t vivarium_cancel_token_is_cancelled(const vivarium_cancel_token_t* token)
{
    return (token != nullptr && token->token.is_cancelled()) ? 1 : 0;
}

/// @brief Registers a callback invoked when @p token transitions to cancelled.
/// @param[in] token Token handle.
/// @param[in] callback Callback function pointer.
/// @param[in] user_data Opaque pointer passed to @p callback.
/// @param[out] out_reg_id Receives the non-zero registration ID, or `0` if fired inline.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_cancel_token_register(
    const vivarium_cancel_token_t* token, vivarium_cancel_callback_fn callback, void* user_data, uint64_t* out_reg_id
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (callback == nullptr || out_reg_id == nullptr)
        {
            set_last_error("callback and out_reg_id must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_reg_id = 0;
        if (token == nullptr)
        {
            return VIVARIUM_C_OK;
        }
        *out_reg_id = token->token.register_callback_token([callback, user_data] { callback(user_data); });
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Unregisters a previously registered callback, waiting if it is currently executing on another thread.
/// @param[in] token Token handle.
/// @param[in] reg_id Registration identifier; `0` is ignored.
extern "C" VIVARIUM_C_API void vivarium_cancel_token_unregister(const vivarium_cancel_token_t* token, uint64_t reg_id)
{
    // Keep cancellation unregister wait semantics intact when tearing down foreign callbacks.
    if (token == nullptr || reg_id == 0)
    {
        return;
    }
    token->token.unregister_callback(reg_id);
}

/// @brief Resolves the canonical per-user session discovery directory.
/// @param[in] app_folder_name Non-empty application folder name.
/// @param[in] override_base_dir Optional base directory override, or `NULL`.
/// @param[in] xdg_runtime_dir Optional Unix `XDG_RUNTIME_DIR` override.
/// @param[out] out_dir Receives a heap-allocated UTF-8 directory path.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_session_get_directory(
    const char* app_folder_name, const char* override_base_dir, const char* xdg_runtime_dir, char** out_dir
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (app_folder_name == nullptr || app_folder_name[0] == '\0' || out_dir == nullptr)
        {
            set_last_error("app_folder_name and out_dir must not be null or empty.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        const std::string dir = vivarium::SessionRegistry::get_session_directory(
            app_folder_name, safe_sv(override_base_dir), to_optional_c_string(xdg_runtime_dir)
        );
        *out_dir = dup_c_string(dir);
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Atomically writes a session discovery JSON file and purges stale entries.
/// @param[in] app_folder_name Non-empty application folder name.
/// @param[in] session_info_json Serialized UTF-8 `SessionInfo` JSON object.
/// @param[in] override_base_dir Optional base directory override, or `NULL`.
/// @param[in] xdg_runtime_dir Optional Unix `XDG_RUNTIME_DIR` override.
/// @param[out] out_file_path Receives a heap-allocated UTF-8 path to the published file.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_session_register(
    const char* app_folder_name,
    const char* session_info_json,
    const char* override_base_dir,
    const char* xdg_runtime_dir,
    char** out_file_path
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (app_folder_name == nullptr || app_folder_name[0] == '\0' || session_info_json == nullptr
            || out_file_path == nullptr)
        {
            set_last_error("app_folder_name, session_info_json, and out_file_path must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        const auto info = vivarium::SessionInfo::from_json(vivarium::parse_json(session_info_json));
        if (!info.has_value())
        {
            set_last_error("session_info_json is missing required SessionInfo fields.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        const std::string path = vivarium::SessionRegistry::register_session(
            app_folder_name, *info, safe_sv(override_base_dir), to_optional_c_string(xdg_runtime_dir)
        );
        *out_file_path = dup_c_string(path);
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Removes stale session discovery JSON files from @p session_directory.
/// @param[in] session_directory Directory path to scan.
/// @param[out] out_removed_count Receives the number of removed files.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_session_purge_stale(const char* session_directory, size_t* out_removed_count)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (out_removed_count == nullptr)
        {
            set_last_error("out_removed_count must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_removed_count = vivarium::SessionRegistry::purge_stale_sessions(safe_sv(session_directory));
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Checks whether the OS process identified by @p pid currently exists.
/// @param[in] pid Operating system process identifier.
/// @return Non-zero when alive; zero otherwise.
extern "C" VIVARIUM_C_API int32_t vivarium_session_is_process_alive(int32_t pid)
{
    return vivarium::SessionRegistry::is_process_alive(pid) ? 1 : 0;
}

/// @brief Emits a Python SDK package from serialized schema JSON using the native C++20 emitter.
/// @param[in] schema_json Serialized UTF-8 `vivarium.schema.json`.
/// @param[in] output_directory Destination parent directory path.
/// @param[out] out_package_dir Receives a heap-allocated UTF-8 path to the emitted package directory.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_export_python_sdk_json(
    const char* schema_json, const char* output_directory, char** out_package_dir
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (schema_json == nullptr || output_directory == nullptr || out_package_dir == nullptr)
        {
            set_last_error("schema_json, output_directory, and out_package_dir must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        const std::string pkg_dir = vivarium::export_python_sdk_from_json(schema_json, output_directory);
        *out_package_dir = dup_c_string(pkg_dir);
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Resolves a usable CPython interpreter executable with optional environment overrides.
/// @param[in] preferred_path Optional explicit interpreter path.
/// @param[in] app_base_dir Optional application base directory override.
/// @param[in] virtual_env_override Optional `VIRTUAL_ENV` override.
/// @param[in] path_override Optional `PATH` override.
/// @param[out] out_executable_path Receives the heap-allocated executable path.
/// @param[out] out_source Receives the numeric `PythonSource` value.
/// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_PYTHON_NOT_FOUND` with searched locations in
/// `vivarium_c_last_rpc_error_data_json()`.
extern "C" VIVARIUM_C_API int32_t vivarium_python_resolve(
    const char* preferred_path,
    const char* app_base_dir,
    const char* virtual_env_override,
    const char* path_override,
    char** out_executable_path,
    int32_t* out_source
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (out_executable_path == nullptr || out_source == nullptr)
        {
            set_last_error("out_executable_path and out_source must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        const vivarium::PythonResolution res = vivarium::PythonLocator::resolve_with_env(
            safe_sv(preferred_path), safe_sv(app_base_dir), to_optional_c_string(virtual_env_override),
            to_optional_c_string(path_override)
        );
        *out_executable_path = dup_c_string(res.executable_path);
        *out_source = static_cast<int32_t>(res.source);
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Checks whether @p candidate_path points to a bundled Python executable under @p app_base_dir.
/// @param[in] candidate_path Candidate executable path to inspect.
/// @param[in] app_base_dir Optional application base directory override.
/// @return Non-zero when bundled; zero otherwise.
extern "C" VIVARIUM_C_API int32_t vivarium_python_is_bundled_path(const char* candidate_path, const char* app_base_dir)
{
    if (candidate_path == nullptr || candidate_path[0] == '\0')
    {
        return 0;
    }
    try
    {
        return vivarium::PythonLocator::is_bundled_executable_path(candidate_path, safe_sv(app_base_dir)) ? 1 : 0;
    }
    catch (...)
    {
        return 0;
    }
}

/// @brief Executes a supervised Python plugin script and captures bounded stdout/stderr output.
/// @param[in] options Launch, credential, timeout, and output callback settings.
/// @param[in] cancel_token Optional cooperative cancellation token.
/// @param[out] out_result Receives exit code, flags, and captured text buffers.
/// @return `VIVARIUM_C_OK` on success, `VIVARIUM_C_ERR_PYTHON_NOT_FOUND` if unresolved, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_run_script(
    const vivarium_script_options_t* options,
    const vivarium_cancel_token_t* cancel_token,
    vivarium_process_result_t* out_result
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (options == nullptr || out_result == nullptr)
        {
            set_last_error("options and out_result must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_result = vivarium_process_result_t{};
        vivarium::ScriptRunOptions cpp_opts;
        cpp_opts.env_prefix = std::string(safe_sv(options->env_prefix));
        cpp_opts.endpoint = std::string(safe_sv(options->endpoint));
        cpp_opts.auth_token = std::string(safe_sv(options->auth_token));
        cpp_opts.script_path = std::string(safe_sv(options->script_path));
        cpp_opts.python_executable = std::string(safe_sv(options->python_executable));
        cpp_opts.app_base_directory = std::string(safe_sv(options->app_base_directory));
        cpp_opts.sdk_directory = std::string(safe_sv(options->sdk_directory));
        if (options->argument_count > 0 && options->arguments != nullptr)
        {
            cpp_opts.arguments.reserve(options->argument_count);
            for (size_t i = 0; i < options->argument_count; ++i)
            {
                cpp_opts.arguments.emplace_back(safe_sv(options->arguments[i]));
            }
        }
        if (options->env_count > 0 && options->env_keys != nullptr)
        {
            cpp_opts.environment_overrides.reserve(options->env_count);
            for (size_t i = 0; i < options->env_count; ++i)
            {
                const char* key = options->env_keys[i];
                if (key == nullptr || key[0] == '\0')
                {
                    continue;
                }
                const char* val = (options->env_values != nullptr) ? options->env_values[i] : nullptr;
                cpp_opts.environment_overrides.emplace_back(std::string(key), to_optional_c_string(val));
            }
        }
        if (options->timeout_ms > 0)
        {
            cpp_opts.timeout = std::chrono::milliseconds(options->timeout_ms);
        }
        if (options->max_captured_output_chars > 0)
        {
            cpp_opts.max_captured_output_chars = options->max_captured_output_chars;
        }
        if (options->post_kill_wait_timeout_ms > 0)
        {
            cpp_opts.post_kill_wait_timeout = std::chrono::milliseconds(options->post_kill_wait_timeout_ms);
        }
        if (options->on_output != nullptr)
        {
            auto cb = options->on_output;
            void* ud = options->on_output_user_data;
            cpp_opts.on_output = [cb, ud](const vivarium::ProcessOutput& out)
            {
                cb(ud, out.is_error ? 1 : 0, out.line.c_str());
            };
        }
        if (cancel_token != nullptr)
        {
            cpp_opts.cancel_token = cancel_token->token;
        }

        const vivarium::ProcessResult res = vivarium::ProcessSupervisor::run_script(cpp_opts);
        out_result->exit_code = res.exit_code;
        out_result->timed_out = res.timed_out ? 1 : 0;
        out_result->was_cancelled = res.was_cancelled ? 1 : 0;
        out_result->stdout_text = dup_c_string(res.stdout_text);
        out_result->stderr_text = dup_c_string(res.stderr_text);
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Frees captured stdout/stderr text buffers stored inside @p result.
/// @param[in,out] result Result structure populated by `vivarium_run_script`, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_process_result_free(vivarium_process_result_t* result)
{
    if (result == nullptr)
    {
        return;
    }
    std::free(result->stdout_text);
    std::free(result->stderr_text);
    result->stdout_text = nullptr;
    result->stderr_text = nullptr;
}
