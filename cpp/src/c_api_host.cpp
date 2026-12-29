/// @file c_api_host.cpp
/// @brief C ABI wrappers around `VivariumHost`, async callback latches, transactions, and custom byte streams.

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>

#include "c_api_internal.hpp"
#include "lsp_frame.hpp"

using namespace vivarium::c_api_internal;

namespace
{

    /// @brief Thread-safe single-shot latch bridging async foreign callbacks onto C++ worker threads.
    struct AsyncLatch
    {
        /// @brief Mutex guarding completion state.
        std::mutex mutex;
        /// @brief Condition variable signaled once the foreign callback completes.
        std::condition_variable cv;
        /// @brief True once @ref complete has been called.
        bool done = false;
        /// @brief Reported `vivarium_c_callback_outcome_t` status.
        int32_t outcome = VIVARIUM_C_OUTCOME_INTERNAL_ERROR;
        /// @brief Optional raw JSON result payload returned by RPC dispatch.
        std::optional<vivarium::JsonValue> result_value;
        /// @brief Optional opaque transaction handle returned by `on_tx_begin_async`.
        void* tx_handle = nullptr;
        /// @brief Wire JSON-RPC error code when @ref outcome is `VIVARIUM_C_OUTCOME_RPC_ERROR`.
        int32_t rpc_error_code = 0;
        /// @brief Optional human-readable error message.
        std::string error_message;
        /// @brief Optional validated raw JSON `error.data` payload.
        std::optional<vivarium::JsonValue> error_data;

        /// @brief Blocks until the foreign completion callback signals completion.
        void wait()
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this] { return done; });
        }
    };

    /// @brief Completion trampoline for `vivarium_dispatch_async_fn`.
    /// @param[in] ctx Pointer to the stack- or heap-owned @ref AsyncLatch.
    /// @param[in] outcome Callback outcome code.
    /// @param[in] result_json UTF-8 JSON result bytes when present.
    /// @param[in] result_len Length in bytes of @p result_json.
    /// @param[in] rpc_error_code JSON-RPC error code for RPC errors.
    /// @param[in] error_message Optional UTF-8 error message.
    /// @param[in] error_data_json Optional UTF-8 JSON `error.data` payload.
    /// @param[in] error_data_len Length in bytes of @p error_data_json.
    void on_dispatch_complete(
        void* ctx,
        int32_t outcome,
        const uint8_t* result_json,
        size_t result_len,
        int32_t rpc_error_code,
        const char* error_message,
        const uint8_t* error_data_json,
        size_t error_data_len
    )
    {
        auto* latch = static_cast<AsyncLatch*>(ctx);
        {
            std::scoped_lock lock(latch->mutex);
            // Ignore duplicate completion calls so late callbacks cannot overwrite the settled outcome.
            if (latch->done)
            {
                return;
            }
            latch->outcome = outcome;
            latch->rpc_error_code = rpc_error_code;
            latch->error_message = error_message != nullptr ? std::string(error_message) : std::string{};
            try
            {
                if (outcome == VIVARIUM_C_OUTCOME_OK_VALUE)
                {
                    latch->result_value = raw_json_or_nullopt(result_json, result_len);
                }
                latch->error_data = raw_json_or_nullopt(error_data_json, error_data_len);
            }
            catch (const std::exception& ex)
            {
                latch->outcome = VIVARIUM_C_OUTCOME_INTERNAL_ERROR;
                latch->error_message = ex.what();
                latch->result_value.reset();
                latch->error_data.reset();
            }
            latch->done = true;
        }
        latch->cv.notify_all();
    }

    /// @brief Completion trampoline for `vivarium_tx_begin_async_fn`.
    /// @param[in] ctx Pointer to @ref AsyncLatch.
    /// @param[in] outcome Callback outcome code.
    /// @param[in] tx_handle Opaque host transaction handle.
    /// @param[in] rpc_error_code JSON-RPC error code for RPC errors.
    /// @param[in] error_message Optional UTF-8 error message.
    /// @param[in] error_data_json Optional UTF-8 JSON `error.data` payload.
    /// @param[in] error_data_len Length in bytes of @p error_data_json.
    void on_tx_begin_complete(
        void* ctx,
        int32_t outcome,
        void* tx_handle,
        int32_t rpc_error_code,
        const char* error_message,
        const uint8_t* error_data_json,
        size_t error_data_len
    )
    {
        auto* latch = static_cast<AsyncLatch*>(ctx);
        {
            std::scoped_lock lock(latch->mutex);
            // Ignore duplicate completion calls so late callbacks cannot overwrite the settled outcome.
            if (latch->done)
            {
                return;
            }
            latch->outcome = outcome;
            latch->tx_handle = tx_handle;
            latch->rpc_error_code = rpc_error_code;
            latch->error_message = error_message != nullptr ? std::string(error_message) : std::string{};
            try
            {
                latch->error_data = raw_json_or_nullopt(error_data_json, error_data_len);
            }
            catch (const std::exception& ex)
            {
                latch->outcome = VIVARIUM_C_OUTCOME_INTERNAL_ERROR;
                latch->error_message = ex.what();
                latch->error_data.reset();
            }
            latch->done = true;
        }
        latch->cv.notify_all();
    }

    /// @brief Completion trampoline for commit and dispose transaction callbacks.
    /// @param[in] ctx Pointer to @ref AsyncLatch.
    /// @param[in] outcome Callback outcome code.
    /// @param[in] rpc_error_code JSON-RPC error code for RPC errors.
    /// @param[in] error_message Optional UTF-8 error message.
    /// @param[in] error_data_json Optional UTF-8 JSON `error.data` payload.
    /// @param[in] error_data_len Length in bytes of @p error_data_json.
    void on_tx_end_complete(
        void* ctx,
        int32_t outcome,
        int32_t rpc_error_code,
        const char* error_message,
        const uint8_t* error_data_json,
        size_t error_data_len
    )
    {
        auto* latch = static_cast<AsyncLatch*>(ctx);
        {
            std::scoped_lock lock(latch->mutex);
            // Ignore duplicate completion calls so late callbacks cannot overwrite the settled outcome.
            if (latch->done)
            {
                return;
            }
            latch->outcome = outcome;
            latch->rpc_error_code = rpc_error_code;
            latch->error_message = error_message != nullptr ? std::string(error_message) : std::string{};
            try
            {
                latch->error_data = raw_json_or_nullopt(error_data_json, error_data_len);
            }
            catch (const std::exception& ex)
            {
                latch->outcome = VIVARIUM_C_OUTCOME_INTERNAL_ERROR;
                latch->error_message = ex.what();
                latch->error_data.reset();
            }
            latch->done = true;
        }
        latch->cv.notify_all();
    }

    /// @brief Transaction scope forwarding commit and destructor disposal to foreign C ABI callbacks.
    class CallbackTransactionScope final : public vivarium::ITransactionScope
    {
    public:
        /// @brief Constructs a scope wrapping an opaque host transaction handle.
        /// @param[in] callbacks Host callback table containing commit and dispose callbacks.
        /// @param[in] tx_handle Opaque handle returned by `on_tx_begin_async`.
        CallbackTransactionScope(vivarium_host_callbacks_t callbacks, void* tx_handle) :
            callbacks_(callbacks),
            tx_handle_(tx_handle)
        {
        }

        /// @brief Disposes the host transaction scope asynchronously and waits for completion.
        ~CallbackTransactionScope() override
        {
            if (tx_handle_ == nullptr || callbacks_.on_tx_dispose_async == nullptr)
            {
                return;
            }
            try
            {
                AsyncLatch latch;
                callbacks_.on_tx_dispose_async(callbacks_.user_data, tx_handle_, on_tx_end_complete, &latch);
                latch.wait();
                tx_handle_ = nullptr;
            }
            catch (...)
            {
            }
        }

        /// @brief Commits the host transaction scope and propagates structured RPC errors including `error.data`.
        /// @param[in] ct Request-scoped cancellation token.
        void commit(const vivarium::CancellationToken& ct) override
        {
            if (tx_handle_ == nullptr || callbacks_.on_tx_commit_async == nullptr)
            {
                return;
            }
            vivarium_cancel_token tok{ct};
            AsyncLatch latch;
            callbacks_.on_tx_commit_async(callbacks_.user_data, tx_handle_, &tok, on_tx_end_complete, &latch);
            latch.wait();
            if (latch.outcome != VIVARIUM_C_OUTCOME_OK_VOID && latch.outcome != VIVARIUM_C_OUTCOME_OK_VALUE)
            {
                throw_for_callback_outcome(latch.outcome, latch.rpc_error_code, latch.error_message, latch.error_data);
            }
        }

    private:
        /// @brief Copied callback table valid for the host's lifetime.
        vivarium_host_callbacks_t callbacks_;
        /// @brief Opaque foreign transaction handle cleared after disposal.
        void* tx_handle_ = nullptr;
    };

    /// @brief Adapter exposing caller-provided stream callbacks as a `vivarium::internal::IByteStream`.
    class CallbackByteStream final : public vivarium::internal::IByteStream
    {
    public:
        /// @brief Constructs a stream wrapper from foreign read/write/close callbacks.
        /// @param[in] user_data Opaque stream context pointer.
        /// @param[in] read_fn Read callback returning byte count or `0` on EOF/cancel.
        /// @param[in] write_fn Write callback returning `0` on success or non-zero on failure.
        /// @param[in] close_fn Optional abort/close callback invoked on host stop or handshake timeout.
        CallbackByteStream(
            void* user_data,
            vivarium_stream_read_fn read_fn,
            vivarium_stream_write_fn write_fn,
            vivarium_stream_close_fn close_fn
        ) :
            user_data_(user_data),
            read_fn_(read_fn),
            write_fn_(write_fn),
            close_fn_(close_fn)
        {
        }

        /// @brief Reads up to @p max_bytes from the foreign stream callback.
        /// @param[out] buf Destination byte buffer.
        /// @param[in] max_bytes Maximum byte count to read.
        /// @return Bytes read, or `0` on EOF, cancellation, or error.
        std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) override
        {
            return read_fn_(user_data_, buf, max_bytes);
        }

        /// @brief Writes all bytes starting at @p buf via the foreign write callback.
        /// @param[in] buf Source byte buffer.
        /// @param[in] len Byte count to transmit.
        void write_all(const std::uint8_t* buf, std::size_t len) override
        {
            if (write_fn_(user_data_, buf, len) != 0)
            {
                throw std::runtime_error("Foreign stream write callback failed.");
            }
        }

        /// @brief Signals the foreign stream to abort any blocked read/write immediately.
        void abort() noexcept override { close(); }

        /// @brief Invokes the optional foreign close/abort callback once.
        void close() noexcept override
        {
            // Ensure the foreign close callback runs at most once across abort() and teardown.
            if (closed_.exchange(true, std::memory_order_acq_rel))
            {
                return;
            }
            if (close_fn_ != nullptr)
            {
                try
                {
                    close_fn_(user_data_);
                }
                catch (...)
                {
                }
            }
        }

    private:
        /// @brief Caller-supplied opaque stream context.
        void* user_data_;
        /// @brief Read callback.
        vivarium_stream_read_fn read_fn_;
        /// @brief Write callback.
        vivarium_stream_write_fn write_fn_;
        /// @brief Optional close/abort callback.
        vivarium_stream_close_fn close_fn_;
        /// @brief One-shot latch ensuring @ref close_fn_ executes at most once.
        std::atomic<bool> closed_{false};
    };

    /// @brief Copies a host string field into a newly allocated C string buffer.
    /// @tparam Getter Callable returning `const std::string&` for a `const vivarium::VivariumHost&`.
    /// @param[in] host Host handle.
    /// @param[out] out_str Receives heap-allocated UTF-8 copy.
    /// @param[in] getter Member accessor returning the requested string.
    /// @return `VIVARIUM_C_OK` on success, or an error status.
    template <typename Getter>
    int32_t get_host_string(const vivarium_host_t* host, char** out_str, Getter&& getter) noexcept
    {
        return c_api_guard(
            [&]() -> int32_t
        {
            if (host == nullptr || host->host == nullptr || out_str == nullptr)
            {
                set_last_error("host and out_str must not be null.");
                return VIVARIUM_C_ERR_INVALID_ARGUMENT;
            }
            *out_str = dup_c_string(getter(*host->host));
            return VIVARIUM_C_OK;
        }
        );
    }

}  // namespace

/// @brief Creates a `vivarium_host_t` bound to a dynamic foreign callback table.
/// @param[in] config Host configuration and schema metadata.
/// @param[in] callbacks Language binding callbacks (must remain valid until `vivarium_host_destroy`).
/// @param[out] out_host Receives the newly created host handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_create(
    const vivarium_host_config_t* config, const vivarium_host_callbacks_t* callbacks, vivarium_host_t** out_host
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (config == nullptr || callbacks == nullptr || out_host == nullptr)
        {
            set_last_error("config, callbacks, and out_host must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        if (config->package_name == nullptr || config->package_name[0] == '\0')
        {
            set_last_error("config->package_name must not be null or empty.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        if (callbacks->on_dispatch_async == nullptr)
        {
            set_last_error("callbacks->on_dispatch_async must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }

        const vivarium_host_callbacks_t cb_copy = *callbacks;
        auto is_query_fn = [cb_copy](std::string_view method) -> bool
        {
            if (cb_copy.on_is_query == nullptr)
            {
                return false;
            }
            const std::string m(method);
            return cb_copy.on_is_query(cb_copy.user_data, m.c_str()) != 0;
        };
        auto dispatch_fn = [cb_copy](
                               std::string_view method, const std::optional<vivarium::JsonValue>& params,
                               const vivarium::CancellationToken& ct
                           ) -> std::optional<vivarium::JsonValue>
        {
            const std::string m(method);
            const std::optional<std::string> sid = vivarium::SharedMemoryArena::current_ambient_session_id();
            std::string params_json;
            if (params.has_value())
            {
                params_json = vivarium::to_json_string(*params);
            }
            vivarium_cancel_token tok{ct};
            AsyncLatch latch;
            cb_copy.on_dispatch_async(
                cb_copy.user_data, sid.has_value() ? sid->c_str() : nullptr, m.c_str(),
                params.has_value() ? reinterpret_cast<const uint8_t*>(params_json.data()) : nullptr, params_json.size(),
                &tok, on_dispatch_complete, &latch
            );
            latch.wait();
            if (latch.outcome == VIVARIUM_C_OUTCOME_OK_VOID)
            {
                return std::nullopt;
            }
            if (latch.outcome == VIVARIUM_C_OUTCOME_OK_VALUE)
            {
                return latch.result_value;
            }
            throw_for_callback_outcome(latch.outcome, latch.rpc_error_code, latch.error_message, latch.error_data);
            return std::nullopt;
        };
        std::function<
            std::unique_ptr<vivarium::ITransactionScope>(std::string_view, const vivarium::CancellationToken&)>
            begin_tx_fn;
        if (cb_copy.on_tx_begin_async != nullptr)
        {
            begin_tx_fn = [cb_copy](
                              std::string_view label, const vivarium::CancellationToken& ct
                          ) -> std::unique_ptr<vivarium::ITransactionScope>
            {
                const std::string lbl(label);
                vivarium_cancel_token tok{ct};
                AsyncLatch latch;
                cb_copy.on_tx_begin_async(cb_copy.user_data, lbl.c_str(), &tok, on_tx_begin_complete, &latch);
                latch.wait();
                if (latch.outcome != VIVARIUM_C_OUTCOME_OK_VOID && latch.outcome != VIVARIUM_C_OUTCOME_OK_VALUE)
                {
                    throw_for_callback_outcome(
                        latch.outcome, latch.rpc_error_code, latch.error_message, latch.error_data
                    );
                }
                if (latch.tx_handle == nullptr)
                {
                    return std::make_unique<vivarium::NoOpTransactionScope>();
                }
                return std::make_unique<CallbackTransactionScope>(cb_copy, latch.tx_handle);
            };
        }

        vivarium::Contract contract = vivarium::Contract::make_dynamic(
            config->package_name, std::string(safe_sv(config->env_prefix)),
            std::string(safe_sv(config->app_folder_name)), std::string(safe_sv(config->schema_json)),
            std::move(is_query_fn), std::move(dispatch_fn), std::move(begin_tx_fn)
        );

        vivarium::VivariumHostOptions opts;
        opts.custom_endpoint = to_optional_non_empty(config->custom_endpoint);
        opts.custom_auth_token = to_optional_non_empty(config->custom_auth_token);
        opts.window_title = to_optional_non_empty(config->window_title);
        opts.enable_session_discovery = config->enable_session_discovery != 0;
        opts.session_discovery_base_directory = std::string(safe_sv(config->session_discovery_base_directory));
        opts.shared_memory_directory = std::string(safe_sv(config->shared_memory_directory));
        opts.xdg_runtime_dir_override = to_optional_c_string(config->xdg_runtime_dir);
        if (config->max_frame_bytes > 0)
        {
            opts.max_frame_bytes = config->max_frame_bytes;
        }
        if (config->max_pending_requests_per_session > 0)
        {
            opts.max_pending_requests_per_session = config->max_pending_requests_per_session;
        }
        if (config->interactive_transaction_timeout_ms > 0)
        {
            opts.interactive_transaction_timeout =
                std::chrono::milliseconds(config->interactive_transaction_timeout_ms);
        }
        else
        {
            opts.interactive_transaction_timeout = std::nullopt;
        }
        opts.max_concurrent_sessions = config->max_concurrent_sessions;
        opts.max_shared_memory_bytes_per_session = config->max_shared_memory_bytes_per_session;
        opts.max_total_shared_memory_bytes = config->max_total_shared_memory_bytes;
        if (config->handshake_timeout_ms > 0)
        {
            opts.handshake_timeout = std::chrono::milliseconds(config->handshake_timeout_ms);
        }
        else
        {
            opts.handshake_timeout = std::nullopt;
        }
        if (cb_copy.on_diagnostic != nullptr)
        {
            opts.on_diagnostic = [cb_copy](const vivarium::DiagnosticEvent& ev)
            {
                cb_copy.on_diagnostic(
                    cb_copy.user_data, static_cast<int32_t>(ev.severity), static_cast<int32_t>(ev.category),
                    ev.message.c_str(), ev.session_id.has_value() ? ev.session_id->c_str() : nullptr
                );
            };
        }

        auto wrapper = std::make_unique<vivarium_host>();
        wrapper->host = std::make_unique<vivarium::VivariumHost>(std::move(contract), std::move(opts));
        wrapper->shm_arena_wrapper.ptr = &wrapper->host->shared_memory();
        *out_host = wrapper.release();
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Starts the IPC listener and optional session discovery registration.
/// @param[in,out] host Host handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_start(vivarium_host_t* host)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (host == nullptr || host->host == nullptr)
        {
            set_last_error("host must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        host->host->start();
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Idempotently stops the host and disposes its active resources.
/// @param[in,out] host Host handle, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_host_stop(vivarium_host_t* host)
{
    if (host != nullptr && host->host != nullptr)
    {
        host->host->stop();
    }
}

/// @brief Stops (if running) and destroys a host handle.
/// @param[in] host Host handle to destroy, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_host_destroy(vivarium_host_t* host)
{
    delete host;
}

/// @brief Returns a borrowed handle to the host's shared-memory arena.
/// @param[in] host Host handle whose lifetime must outlive the returned arena handle.
/// @return Borrowed arena handle, or `NULL` when @p host is `NULL`.
extern "C" VIVARIUM_C_API vivarium_shm_arena_t* vivarium_host_get_shm_arena(vivarium_host_t* host)
{
    return host != nullptr ? &host->shm_arena_wrapper : nullptr;
}

/// @brief Copies the host's unique instance ID into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives heap-allocated UTF-8 copy.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_instance_id(const vivarium_host_t* host, char** out_str)
{
    return get_host_string(host, out_str, [](const vivarium::VivariumHost& h) -> const std::string& {
        return h.instance_id();
    });
}

/// @brief Copies the host's authentication token into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives heap-allocated UTF-8 copy.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_auth_token(const vivarium_host_t* host, char** out_str)
{
    return get_host_string(host, out_str, [](const vivarium::VivariumHost& h) -> const std::string& {
        return h.auth_token();
    });
}

/// @brief Copies the host's active IPC endpoint path into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives heap-allocated UTF-8 copy.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_endpoint(const vivarium_host_t* host, char** out_str)
{
    return get_host_string(host, out_str, [](const vivarium::VivariumHost& h) -> const std::string& {
        return h.endpoint();
    });
}

/// @brief Copies the published session discovery file path into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives heap-allocated UTF-8 copy.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_session_file_path(const vivarium_host_t* host, char** out_str)
{
    return get_host_string(host, out_str, [](const vivarium::VivariumHost& h) -> const std::string& {
        return h.session_file_path();
    });
}

/// @brief Broadcasts a pre-serialized JSON event payload (`rpc.event`) to all authenticated sessions.
/// @param[in,out] host Host handle.
/// @param[in] topic Non-empty event topic name.
/// @param[in] payload_utf8 UTF-8 JSON event payload bytes.
/// @param[in] payload_len Byte count starting at @p payload_utf8.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_publish_event_json(
    vivarium_host_t* host, const char* topic, const uint8_t* payload_utf8, size_t payload_len
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (host == nullptr || host->host == nullptr || topic == nullptr || topic[0] == '\0'
            || (payload_len > 0 && payload_utf8 == nullptr))
        {
            set_last_error("host, topic, and payload_utf8 must be valid.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        const std::string_view payload(
            payload_utf8 != nullptr ? reinterpret_cast<const char*>(payload_utf8) : "", payload_len
        );
        host->host->publish_raw_event_json(topic, payload);
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Runs a single RPC session over caller-supplied stream read/write/close callbacks.
/// @param[in,out] host Host handle.
/// @param[in] stream_user_data Opaque stream context pointer.
/// @param[in] read_fn Read callback returning byte count or `0` on EOF/cancel.
/// @param[in] write_fn Write callback returning `0` on success or non-zero on failure.
/// @param[in] close_fn Optional abort/close callback invoked on host stop or handshake timeout.
/// @param[in] require_handshake Non-zero to require `rpc.handshake` authentication first.
/// @param[in] cancel_token Optional external cancellation token.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_run_stream_session(
    vivarium_host_t* host,
    void* stream_user_data,
    vivarium_stream_read_fn read_fn,
    vivarium_stream_write_fn write_fn,
    vivarium_stream_close_fn close_fn,
    int32_t require_handshake,
    const vivarium_cancel_token_t* cancel_token
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (host == nullptr || host->host == nullptr || read_fn == nullptr || write_fn == nullptr)
        {
            set_last_error("host, read_fn, and write_fn must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        auto stream = std::make_shared<CallbackByteStream>(stream_user_data, read_fn, write_fn, close_fn);
        const vivarium::CancellationToken ct =
            cancel_token != nullptr ? cancel_token->token : vivarium::CancellationToken::none();
        host->host->run_stream_session(std::move(stream), require_handshake != 0, ct);
        return VIVARIUM_C_OK;
    }
    );
}
