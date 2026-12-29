/// @file c_api.cpp
/// @brief Implementation of the pure C11 ABI exported by the `vivarium_core` shared library.
/// @details Wraps the C++20 runtime (`VivariumHost`, `SharedMemoryArena`, `SessionRegistry`,
/// `ProcessSupervisor`, and embedded SDK emitter) behind opaque handles and exception-safe
/// status codes with thread-local error diagnostics.

#include "vivarium/c_api.h"

#include "vivarium/contract.hpp"
#include "vivarium/discovery.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/host.hpp"
#include "vivarium/json.hpp"
#include "vivarium/sdk_emitter.hpp"
#include "vivarium/shared_memory.hpp"
#include "vivarium/supervision.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "lsp_frame.hpp"
#include "platform_security.hpp"

// NOLINTBEGIN(readability-identifier-naming)
/// @brief Opaque C ABI wrapper around `vivarium::CancellationSource`.
struct vivarium_cancel_source
{
    /// @brief Underlying C++ cancellation source.
    vivarium::CancellationSource source;
    /// @brief Cached token wrapper returned as a borrowed pointer by `vivarium_cancel_source_token`.
    std::unique_ptr<vivarium_cancel_token> token_wrapper;
};

/// @brief Opaque C ABI wrapper around `vivarium::CancellationToken`.
struct vivarium_cancel_token
{
    /// @brief Underlying cooperative cancellation token value.
    vivarium::CancellationToken token;
};

/// @brief Opaque C ABI wrapper around an owned or borrowed `vivarium::SharedMemoryArena`.
struct vivarium_shm_arena
{
    /// @brief Owned arena storage when created via `vivarium_shm_arena_create`; null when borrowed.
    std::unique_ptr<vivarium::SharedMemoryArena> owned;
    /// @brief Non-owning pointer to the active arena instance.
    vivarium::SharedMemoryArena* ptr = nullptr;
};

/// @brief Opaque C ABI wrapper holding a `std::shared_ptr<vivarium::MemoryLease>`.
struct vivarium_shm_lease
{
    /// @brief Shared ownership keeping the C++ lease object alive until the handle is destroyed.
    std::shared_ptr<vivarium::MemoryLease> lease;
};

/// @brief Opaque C ABI wrapper holding a move-only `vivarium::MemoryLease::LeasePin`.
struct vivarium_shm_pin
{
    /// @brief Active pin preventing concurrent unmapping of the backing region.
    vivarium::MemoryLease::LeasePin pin;
};

/// @brief Opaque C ABI wrapper owning a `vivarium::VivariumHost` and its borrowed arena handle.
struct vivarium_host
{
    /// @brief Underlying C++ host runtime instance.
    std::unique_ptr<vivarium::VivariumHost> host;
    /// @brief Borrowed C ABI handle wrapping `host->shared_memory()`.
    vivarium_shm_arena shm_arena_wrapper;
};

// NOLINTEND(readability-identifier-naming)

namespace
{

    /// @brief Thread-local error message buffer returned by `vivarium_c_last_error_message`.
    thread_local std::string g_last_error_message;
    /// @brief Thread-local JSON-RPC error code returned by `vivarium_c_last_rpc_error_code`.
    thread_local int32_t g_last_rpc_error_code = 0;

    /// @brief Clears the calling thread's stored error message and RPC error code.
    void clear_last_error() noexcept
    {
        g_last_error_message.clear();
        g_last_rpc_error_code = 0;
    }

    /// @brief Stores @p message and optional @p rpc_code in thread-local error slots.
    /// @param[in] message Diagnostic error description.
    /// @param[in] rpc_code JSON-RPC wire error code, or `0` for non-RPC errors.
    void set_last_error(std::string_view message, int32_t rpc_code = 0) noexcept
    {
        try
        {
            g_last_error_message.assign(message.data(), message.size());
        }
        catch (...)
        {
            g_last_error_message.clear();
        }
        g_last_rpc_error_code = rpc_code;
    }

    /// @brief Translates the currently active C++ exception into a C ABI status code.
    /// @return Mapped `vivarium_c_status_t` value.
    int32_t capture_exception() noexcept
    {
        try
        {
            throw;
        }
        catch (const vivarium::internal::SecurityViolationException& ex)
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_UNAUTHORIZED_ACCESS;
        }
        catch (const vivarium::PythonNotFoundException& ex)
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_PYTHON_NOT_FOUND;
        }
        catch (const vivarium::RpcException& ex)
        {
            set_last_error(ex.what(), ex.error_code());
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
            set_last_error("Unknown native exception.");
            return VIVARIUM_C_ERR_INTERNAL;
        }
    }

    /// @brief Duplicates a UTF-8 string view into a `std::malloc`-allocated null-terminated buffer.
    /// @param[in] s Input UTF-8 string view.
    /// @return Heap-allocated C string freed via `vivarium_c_string_free`.
    /// @throws std::bad_alloc If memory allocation fails.
    char* alloc_c_string(std::string_view s)
    {
        char* out = static_cast<char*>(std::malloc(s.size() + 1));
        if (out == nullptr)
        {
            throw std::bad_alloc();
        }
        if (!s.empty())
        {
            std::memcpy(out, s.data(), s.size());
        }
        out[s.size()] = '\0';
        return out;
    }

    /// @brief Converts an optional C string pointer to a `std::string` (empty when null).
    /// @param[in] s Null-terminated C string or `NULL`.
    /// @return Copy of @p s, or empty string.
    std::string to_std_string(const char* s)
    {
        return s != nullptr ? std::string(s) : std::string();
    }

    /// @brief Converts an optional C string pointer to a `std::optional<std::string>`.
    /// @param[in] s Null-terminated C string or `NULL`.
    /// @return Populated optional when @p s is non-null and non-empty; otherwise `std::nullopt`.
    std::optional<std::string> to_optional_non_empty(const char* s)
    {
        if (s == nullptr || s[0] == '\0')
        {
            return std::nullopt;
        }
        return std::string(s);
    }

    /// @brief Synchronization latch bridging an async C callback back onto a C++ worker thread.
    /// @tparam TResult Value stored upon callback completion.
    template <typename TResult> struct AsyncLatch
    {
        /// @brief Mutex protecting `done` and `result`.
        std::mutex mutex;
        /// @brief Condition variable signaled when the callback completes.
        std::condition_variable cv;
        /// @brief True once `complete()` has been invoked.
        bool done = false;
        /// @brief Result payload recorded by the completion callback.
        TResult result{};

        /// @brief Blocks until the paired async completion callback signals completion.
        /// @return Reference to the completed @ref result payload.
        TResult& wait()
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this] { return done; });
            return result;
        }
    };

    /// @brief Outcome payload captured by `vivarium_dispatch_complete_fn`.
    struct DispatchCompletion
    {
        /// @brief One of `vivarium_c_callback_outcome_t`.
        int32_t outcome = VIVARIUM_C_OUTCOME_INTERNAL_ERROR;
        /// @brief Raw UTF-8 JSON result bytes when `outcome == VIVARIUM_C_OUTCOME_OK_VALUE`.
        std::string result_json;
        /// @brief JSON-RPC error code when `outcome == VIVARIUM_C_OUTCOME_RPC_ERROR`.
        int32_t rpc_error_code = vivarium::error_codes::internal_error;
        /// @brief Error description for failure outcomes.
        std::string error_message;
        /// @brief Optional raw UTF-8 JSON payload for `error.data`.
        std::string error_data_json;
    };

    /// @brief Outcome payload captured by `vivarium_tx_begin_complete_fn`.
    struct TxBeginCompletion
    {
        /// @brief One of `vivarium_c_callback_outcome_t`.
        int32_t outcome = VIVARIUM_C_OUTCOME_INTERNAL_ERROR;
        /// @brief Opaque foreign transaction handle returned by the host language.
        void* tx_handle = nullptr;
        /// @brief JSON-RPC error code for RPC errors.
        int32_t rpc_error_code = vivarium::error_codes::internal_error;
        /// @brief Error description for failure outcomes.
        std::string error_message;
    };

    /// @brief Outcome payload captured by `vivarium_tx_end_complete_fn`.
    struct TxEndCompletion
    {
        /// @brief One of `vivarium_c_callback_outcome_t`.
        int32_t outcome = VIVARIUM_C_OUTCOME_OK_VOID;
        /// @brief JSON-RPC error code for RPC errors.
        int32_t rpc_error_code = vivarium::error_codes::internal_error;
        /// @brief Error description for failure outcomes.
        std::string error_message;
    };

    /// @brief C ABI trampoline completing an `AsyncLatch<DispatchCompletion>`.
    /// @param[in] complete_ctx Pointer to `AsyncLatch<DispatchCompletion>`.
    /// @param[in] outcome Callback outcome code.
    /// @param[in] result_json Optional UTF-8 JSON result bytes.
    /// @param[in] result_len Length of @p result_json in bytes.
    /// @param[in] rpc_error_code JSON-RPC error code for RPC error outcomes.
    /// @param[in] error_message Optional UTF-8 error message.
    /// @param[in] error_data_json Optional UTF-8 JSON `error.data` bytes.
    /// @param[in] error_data_len Length of @p error_data_json in bytes.
    void on_dispatch_complete_trampoline(
        void* complete_ctx,
        int32_t outcome,
        const uint8_t* result_json,
        size_t result_len,
        int32_t rpc_error_code,
        const char* error_message,
        const uint8_t* error_data_json,
        size_t error_data_len
    )
    {
        auto* latch = static_cast<AsyncLatch<DispatchCompletion>*>(complete_ctx);
        if (latch == nullptr)
        {
            return;
        }
        {
            std::scoped_lock lock(latch->mutex);
            latch->result.outcome = outcome;
            latch->result.rpc_error_code = rpc_error_code;
            if (result_json != nullptr && result_len > 0)
            {
                latch->result.result_json.assign(reinterpret_cast<const char*>(result_json), result_len);
            }
            if (error_message != nullptr)
            {
                latch->result.error_message = error_message;
            }
            if (error_data_json != nullptr && error_data_len > 0)
            {
                latch->result.error_data_json.assign(reinterpret_cast<const char*>(error_data_json), error_data_len);
            }
            latch->done = true;
        }
        latch->cv.notify_one();
    }

    /// @brief C ABI trampoline completing an `AsyncLatch<TxBeginCompletion>`.
    /// @param[in] complete_ctx Pointer to `AsyncLatch<TxBeginCompletion>`.
    /// @param[in] outcome Callback outcome code.
    /// @param[in] tx_handle Opaque host transaction handle.
    /// @param[in] rpc_error_code JSON-RPC error code for RPC error outcomes.
    /// @param[in] error_message Optional UTF-8 error message.
    void on_tx_begin_complete_trampoline(
        void* complete_ctx, int32_t outcome, void* tx_handle, int32_t rpc_error_code, const char* error_message
    )
    {
        auto* latch = static_cast<AsyncLatch<TxBeginCompletion>*>(complete_ctx);
        if (latch == nullptr)
        {
            return;
        }
        {
            std::scoped_lock lock(latch->mutex);
            latch->result.outcome = outcome;
            latch->result.tx_handle = tx_handle;
            latch->result.rpc_error_code = rpc_error_code;
            if (error_message != nullptr)
            {
                latch->result.error_message = error_message;
            }
            latch->done = true;
        }
        latch->cv.notify_one();
    }

    /// @brief C ABI trampoline completing an `AsyncLatch<TxEndCompletion>`.
    /// @param[in] complete_ctx Pointer to `AsyncLatch<TxEndCompletion>`.
    /// @param[in] outcome Callback outcome code.
    /// @param[in] rpc_error_code JSON-RPC error code for RPC error outcomes.
    /// @param[in] error_message Optional UTF-8 error message.
    void on_tx_end_complete_trampoline(
        void* complete_ctx, int32_t outcome, int32_t rpc_error_code, const char* error_message
    )
    {
        auto* latch = static_cast<AsyncLatch<TxEndCompletion>*>(complete_ctx);
        if (latch == nullptr)
        {
            return;
        }
        {
            std::scoped_lock lock(latch->mutex);
            latch->result.outcome = outcome;
            latch->result.rpc_error_code = rpc_error_code;
            if (error_message != nullptr)
            {
                latch->result.error_message = error_message;
            }
            latch->done = true;
        }
        latch->cv.notify_one();
    }

    /// @brief Parses optional UTF-8 JSON error data without allowing parse errors to mask the original RPC error.
    /// @param[in] raw_json Raw UTF-8 JSON bytes or empty string.
    /// @return Parsed `JsonValue`, or `std::nullopt` when empty or invalid.
    std::optional<vivarium::JsonValue> try_parse_error_data(std::string_view raw_json) noexcept
    {
        if (raw_json.empty())
        {
            return std::nullopt;
        }
        try
        {
            // Swallow JSON parse errors here so callers always receive the original RPC error code and message.
            return vivarium::parse_json(raw_json);
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    /// @brief `ITransactionScope` forwarding commit and rollback/dispose calls to C ABI callbacks.
    class CallbackTransactionScope final : public vivarium::ITransactionScope
    {
    public:
        /// @brief Constructs a callback-backed transaction scope taking ownership of @p tx_handle.
        /// @param[in] callbacks Host language callback table.
        /// @param[in] tx_handle Opaque handle returned by `on_tx_begin_async`.
        CallbackTransactionScope(vivarium_host_callbacks_t callbacks, void* tx_handle) :
            callbacks_(callbacks),
            tx_handle_(tx_handle)
        {
        }

        /// @brief Disposes the foreign transaction handle through `on_tx_dispose_async`.
        ~CallbackTransactionScope() override
        {
            if (tx_handle_ == nullptr || callbacks_.on_tx_dispose_async == nullptr)
            {
                return;
            }
            try
            {
                AsyncLatch<TxEndCompletion> latch;
                callbacks_.on_tx_dispose_async(callbacks_.user_data, tx_handle_, on_tx_end_complete_trampoline, &latch);
                (void)latch.wait();
            }
            catch (...)
            {
                // Destructor must not allow exceptions to escape.
            }
            tx_handle_ = nullptr;
        }

        /// @brief Commits the foreign transaction scope via `on_tx_commit_async`.
        /// @param[in] ct Request-scoped cancellation token.
        void commit(const vivarium::CancellationToken& ct) override
        {
            if (tx_handle_ == nullptr || callbacks_.on_tx_commit_async == nullptr)
            {
                return;
            }
            vivarium_cancel_token token_wrap{ct};
            AsyncLatch<TxEndCompletion> latch;
            callbacks_.on_tx_commit_async(
                callbacks_.user_data, tx_handle_, &token_wrap, on_tx_end_complete_trampoline, &latch
            );
            const TxEndCompletion& res = latch.wait();
            if (res.outcome == VIVARIUM_C_OUTCOME_CANCELLED)
            {
                throw vivarium::OperationCancelledException(
                    res.error_message.empty() ? "Operation was cancelled." : res.error_message
                );
            }
            if (res.outcome == VIVARIUM_C_OUTCOME_RPC_ERROR)
            {
                throw vivarium::RpcException(res.rpc_error_code, res.error_message);
            }
            if (res.outcome != VIVARIUM_C_OUTCOME_OK_VALUE && res.outcome != VIVARIUM_C_OUTCOME_OK_VOID)
            {
                throw std::runtime_error(res.error_message.empty() ? "Transaction commit failed." : res.error_message);
            }
        }

    private:
        /// @brief Copied callback table used to commit and dispose @ref tx_handle_.
        vivarium_host_callbacks_t callbacks_;
        /// @brief Opaque foreign transaction handle (null once disposed).
        void* tx_handle_ = nullptr;
    };

    /// @brief `IByteStream` adapter forwarding read/write/close operations to C ABI callbacks.
    class CallbackByteStream final : public vivarium::internal::IByteStream
    {
    public:
        /// @brief Constructs a stream adapter around caller-provided C callbacks.
        /// @param[in] user_data Opaque stream context pointer.
        /// @param[in] read_fn Read callback.
        /// @param[in] write_fn Write callback.
        /// @param[in] close_fn Optional close/abort callback.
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
        /// @param[out] buf Destination buffer.
        /// @param[in] max_bytes Maximum number of bytes to read.
        /// @return Number of bytes read, or `0` on EOF/cancel.
        std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) override
        {
            if (read_fn_ == nullptr || max_bytes == 0)
            {
                return 0;
            }
            return read_fn_(user_data_, buf, max_bytes);
        }

        /// @brief Writes all @p len bytes to the foreign stream callback.
        /// @param[in] buf Source byte buffer.
        /// @param[in] len Number of bytes to write.
        /// @throws std::runtime_error When the foreign callback reports a non-zero error code.
        void write_all(const std::uint8_t* buf, std::size_t len) override
        {
            if (write_fn_ == nullptr)
            {
                throw std::runtime_error("Stream write callback is null.");
            }
            if (len == 0)
            {
                return;
            }
            if (write_fn_(user_data_, buf, len) != 0)
            {
                throw std::runtime_error("Stream write callback failed.");
            }
        }

        /// @brief Invokes the optional foreign close callback to abort blocked reads on shutdown.
        void close() noexcept override
        {
            if (close_fn_ != nullptr)
            {
                try
                {
                    close_fn_(user_data_);
                }
                catch (...)
                {
                    // close() must remain noexcept.
                }
            }
        }

    private:
        /// @brief Opaque caller-owned stream context pointer.
        void* user_data_;
        /// @brief Read callback invoked by `LspFrameReader`.
        vivarium_stream_read_fn read_fn_;
        /// @brief Write callback invoked by `write_lsp_frame`.
        vivarium_stream_write_fn write_fn_;
        /// @brief Optional close/cancel callback invoked by `VivariumHost::stop()`.
        vivarium_stream_close_fn close_fn_;
    };

}  // namespace

/// @brief Returns the calling thread's last C ABI error message.
/// @return Null-terminated UTF-8 string valid until the next C ABI call on this thread.
extern "C" VIVARIUM_C_API const char* vivarium_c_last_error_message(void)
{
    return g_last_error_message.c_str();
}

/// @brief Returns the calling thread's last JSON-RPC error code.
/// @return Wire error code recorded when the last call returned `VIVARIUM_C_ERR_RPC`.
extern "C" VIVARIUM_C_API int32_t vivarium_c_last_rpc_error_code(void)
{
    return g_last_rpc_error_code;
}

/// @brief Frees a heap-allocated UTF-8 string returned by `vivarium_core`.
/// @param[in] str String pointer allocated via `std::malloc`, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_c_string_free(char* str)
{
    std::free(str);
}

/// @brief Allocates a new uncancelled cooperative cancellation source.
/// @param[out] out_source Receives the newly allocated source handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_cancel_source_create(vivarium_cancel_source_t** out_source)
{
    clear_last_error();
    if (out_source == nullptr)
    {
        set_last_error("out_source must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        auto src = std::make_unique<vivarium_cancel_source>();
        src->token_wrapper = std::make_unique<vivarium_cancel_token>(vivarium_cancel_token{src->source.token()});
        *out_source = src.release();
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Cancels the given cancellation source and invokes registered callbacks once.
/// @param[in,out] source Source handle, or `NULL`.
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

/// @brief Returns a borrowed token pointer observing @p source.
/// @param[in] source Source handle.
/// @return Borrowed token handle, or `NULL` when @p source is `NULL`.
extern "C" VIVARIUM_C_API const vivarium_cancel_token_t* vivarium_cancel_source_token(
    const vivarium_cancel_source_t* source
)
{
    return source != nullptr ? source->token_wrapper.get() : nullptr;
}

/// @brief Destroys a cancellation source handle.
/// @param[in] source Source handle to destroy, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_cancel_source_destroy(vivarium_cancel_source_t* source)
{
    delete source;
}

/// @brief Checks whether @p token has been cancelled.
/// @param[in] token Token handle, or `NULL`.
/// @return `1` if cancelled; `0` otherwise.
extern "C" VIVARIUM_C_API int32_t vivarium_cancel_token_is_cancelled(const vivarium_cancel_token_t* token)
{
    return (token != nullptr && token->token.is_cancelled()) ? 1 : 0;
}

/// @brief Registers a callback on @p token and returns its registration ID.
/// @param[in] token Token handle.
/// @param[in] callback Function invoked on cancellation.
/// @param[in] user_data Opaque context pointer passed to @p callback.
/// @param[out] out_reg_id Receives the non-zero registration ID, or `0` if fired immediately or non-cancellable.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_cancel_token_register(
    const vivarium_cancel_token_t* token, vivarium_cancel_callback_fn callback, void* user_data, uint64_t* out_reg_id
)
{
    clear_last_error();
    if (out_reg_id == nullptr || callback == nullptr)
    {
        set_last_error("callback and out_reg_id must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    *out_reg_id = 0;
    if (token == nullptr)
    {
        return VIVARIUM_C_OK;
    }
    try
    {
        *out_reg_id = token->token.register_callback_token([callback, user_data] { callback(user_data); });
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Removes a callback previously registered via `vivarium_cancel_token_register`.
/// @param[in] token Token handle, or `NULL`.
/// @param[in] reg_id Registration identifier (`0` is ignored).
extern "C" VIVARIUM_C_API void vivarium_cancel_token_unregister(const vivarium_cancel_token_t* token, uint64_t reg_id)
{
    if (token == nullptr || reg_id == 0)
    {
        return;
    }
    token->token.unregister_callback(reg_id);
}

/// @brief Creates a standalone owning shared-memory arena.
/// @param[in] backing_directory Optional directory for file-backed mappings.
/// @param[in] prefer_windows_named_mappings Non-zero to prefer Windows `Local\` named mappings.
/// @param[in] max_bytes_per_session Per-session byte quota (`0` disables).
/// @param[in] max_total_bytes Total arena byte quota (`0` disables).
/// @param[in] on_quota_exceeded Optional quota diagnostic callback.
/// @param[in] user_data Opaque context pointer passed to @p on_quota_exceeded.
/// @param[out] out_arena Receives the owning arena handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_create(
    const char* backing_directory,
    int32_t prefer_windows_named_mappings,
    size_t max_bytes_per_session,
    size_t max_total_bytes,
    vivarium_shm_quota_fn on_quota_exceeded,
    void* user_data,
    vivarium_shm_arena_t** out_arena
)
{
    clear_last_error();
    if (out_arena == nullptr)
    {
        set_last_error("out_arena must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        std::function<void(const std::string&, const std::optional<std::string>&)> quota_cb;
        if (on_quota_exceeded != nullptr)
        {
            quota_cb = [on_quota_exceeded, user_data](const std::string& msg, const std::optional<std::string>& sid)
            {
                on_quota_exceeded(user_data, msg.c_str(), sid.has_value() ? sid->c_str() : nullptr);
            };
        }
        auto wrapper = std::make_unique<vivarium_shm_arena>();
        wrapper->owned = std::make_unique<vivarium::SharedMemoryArena>(
            to_std_string(backing_directory), prefer_windows_named_mappings != 0, max_bytes_per_session,
            max_total_bytes, std::move(quota_cb)
        );
        wrapper->ptr = wrapper->owned.get();
        *out_arena = wrapper.release();
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Marks @p arena disposed and unmaps all active leases.
/// @param[in,out] arena Arena handle, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_arena_dispose(vivarium_shm_arena_t* arena)
{
    if (arena != nullptr && arena->ptr != nullptr)
    {
        arena->ptr->dispose();
    }
}

/// @brief Destroys an arena handle (disposing only when owned).
/// @param[in] arena Arena handle, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_arena_destroy(vivarium_shm_arena_t* arena)
{
    if (arena != nullptr && arena->owned != nullptr)
    {
        // Only dispose owned arenas; borrowed handles belong to their enclosing VivariumHost.
        delete arena;
    }
}

/// @brief Queries the number of active leases in @p arena.
/// @param[in] arena Arena handle.
/// @param[out] out_count Receives the active lease count.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_active_lease_count(
    const vivarium_shm_arena_t* arena, size_t* out_count
)
{
    clear_last_error();
    if (arena == nullptr || arena->ptr == nullptr || out_count == nullptr)
    {
        set_last_error("arena and out_count must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_count = arena->ptr->active_lease_count();
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Queries the total logical bytes allocated in @p arena.
/// @param[in] arena Arena handle.
/// @param[out] out_bytes Receives the total allocated byte count.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_total_allocated_bytes(
    const vivarium_shm_arena_t* arena, size_t* out_bytes
)
{
    clear_last_error();
    if (arena == nullptr || arena->ptr == nullptr || out_bytes == nullptr)
    {
        set_last_error("arena and out_bytes must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_bytes = arena->ptr->total_allocated_bytes();
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Allocates a shared-memory tensor lease inside @p arena.
/// @param[in,out] arena Target arena handle.
/// @param[in] dtype Canonical wire dtype string.
/// @param[in] shape_ptr Dimension sizes array (may be `NULL` when @p shape_rank is 0).
/// @param[in] shape_rank Number of dimensions.
/// @param[in] client_read_only Non-zero for read-only client mappings.
/// @param[in] owner_session_id Optional owning session ID.
/// @param[out] out_lease Receives an owning handle referencing the new lease.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_allocate(
    vivarium_shm_arena_t* arena,
    const char* dtype,
    const int32_t* shape_ptr,
    size_t shape_rank,
    int32_t client_read_only,
    const char* owner_session_id,
    vivarium_shm_lease_t** out_lease
)
{
    clear_last_error();
    if (arena == nullptr || arena->ptr == nullptr || dtype == nullptr || out_lease == nullptr)
    {
        set_last_error("arena, dtype, and out_lease must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    if (shape_rank > 0 && shape_ptr == nullptr)
    {
        set_last_error("shape_ptr must not be null when shape_rank > 0.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    if (arena->ptr->is_disposed())
    {
        set_last_error("SharedMemoryArena is already disposed.");
        return VIVARIUM_C_ERR_OBJECT_DISPOSED;
    }
    try
    {
        std::vector<std::int32_t> shape;
        if (shape_rank > 0)
        {
            shape.assign(shape_ptr, shape_ptr + shape_rank);
        }
        auto lease = arena->ptr->allocate(dtype, shape, client_read_only != 0, to_optional_non_empty(owner_session_id));
        *out_lease = new vivarium_shm_lease{std::move(lease)};
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Looks up an active lease by ID without removing it from @p arena.
/// @param[in] arena Target arena handle.
/// @param[in] lease_id Lease identifier string.
/// @param[out] out_lease Receives the lease handle, or `NULL` when not found.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_try_get_lease(
    const vivarium_shm_arena_t* arena, const char* lease_id, vivarium_shm_lease_t** out_lease
)
{
    clear_last_error();
    if (arena == nullptr || arena->ptr == nullptr || lease_id == nullptr || out_lease == nullptr)
    {
        set_last_error("arena, lease_id, and out_lease must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    *out_lease = nullptr;
    try
    {
        auto lease = arena->ptr->try_get_lease(lease_id);
        if (lease != nullptr)
        {
            *out_lease = new vivarium_shm_lease{std::move(lease)};
        }
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Unregisters and disposes a lease by ID inside @p arena.
/// @param[in,out] arena Target arena handle.
/// @param[in] lease_id Lease identifier string.
/// @param[out] out_released Receives `1` if released, or `0` if not found.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_release(
    vivarium_shm_arena_t* arena, const char* lease_id, int32_t* out_released
)
{
    clear_last_error();
    if (arena == nullptr || arena->ptr == nullptr || lease_id == nullptr || out_released == nullptr)
    {
        set_last_error("arena, lease_id, and out_released must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_released = arena->ptr->release(lease_id) ? 1 : 0;
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Releases a lease on behalf of a specific RPC session.
/// @param[in,out] arena Target arena handle.
/// @param[in] lease_id Lease identifier string.
/// @param[in] session_id Caller session identifier string.
/// @param[out] out_released Receives `1` if released, or `0` if not found.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_release_for_session(
    vivarium_shm_arena_t* arena, const char* lease_id, const char* session_id, int32_t* out_released
)
{
    clear_last_error();
    if (arena == nullptr || arena->ptr == nullptr || lease_id == nullptr || session_id == nullptr
        || out_released == nullptr)
    {
        set_last_error("arena, lease_id, session_id, and out_released must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_released = arena->ptr->release_for_session(lease_id, session_id) ? 1 : 0;
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Releases all active leases owned by @p session_id.
/// @param[in,out] arena Target arena handle.
/// @param[in] session_id Session identifier string.
/// @param[out] out_count Receives the number of released leases.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_release_session_leases(
    vivarium_shm_arena_t* arena, const char* session_id, size_t* out_count
)
{
    clear_last_error();
    if (arena == nullptr || arena->ptr == nullptr || session_id == nullptr || out_count == nullptr)
    {
        set_last_error("arena, session_id, and out_count must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_count = arena->ptr->release_session_leases(session_id);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Copies metadata from @p lease into @p out_info.
/// @param[in] lease Lease handle.
/// @param[out] out_info Destination metadata structure.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_get_info(
    const vivarium_shm_lease_t* lease, vivarium_shm_lease_info_t* out_info
)
{
    clear_last_error();
    if (lease == nullptr || lease->lease == nullptr || out_info == nullptr)
    {
        set_last_error("lease and out_info must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    try
    {
        const auto& desc = lease->lease->descriptor();
        out_info->lease_id = alloc_c_string(desc.lease_id);
        out_info->map_kind = alloc_c_string(desc.map_kind);
        out_info->map_path = alloc_c_string(desc.map_path);
        out_info->dtype = alloc_c_string(desc.dtype);
        if (const auto& owner = lease->lease->owner_session_id(); owner.has_value())
        {
            out_info->owner_session_id = alloc_c_string(*owner);
        }
        out_info->offset_bytes = desc.offset_bytes;
        out_info->byte_length = desc.byte_length;
        out_info->read_only = desc.read_only ? 1 : 0;
        out_info->shape_rank = desc.shape.size();
        if (!desc.shape.empty())
        {
            const std::size_t bytes = desc.shape.size() * sizeof(int32_t);
            out_info->shape = static_cast<int32_t*>(std::malloc(bytes));
            if (out_info->shape == nullptr)
            {
                throw std::bad_alloc();
            }
            std::memcpy(out_info->shape, desc.shape.data(), bytes);
        }
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        vivarium_shm_lease_info_free(out_info);
        return capture_exception();
    }
}

/// @brief Frees heap memory owned by a `vivarium_shm_lease_info_t`.
/// @param[in,out] info Metadata structure to release, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_lease_info_free(vivarium_shm_lease_info_t* info)
{
    if (info == nullptr)
    {
        return;
    }
    std::free(info->lease_id);
    std::free(info->map_kind);
    std::free(info->map_path);
    std::free(info->dtype);
    std::free(info->owner_session_id);
    std::free(info->shape);
    std::memset(info, 0, sizeof(*info));
}

/// @brief Returns the raw base pointer of @p lease after checking disposal state via a short-lived pin.
/// @param[in] lease Lease handle.
/// @param[out] out_ptr Receives the base pointer address.
/// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_get_base_ptr(const vivarium_shm_lease_t* lease, void** out_ptr)
{
    clear_last_error();
    if (lease == nullptr || lease->lease == nullptr || out_ptr == nullptr)
    {
        set_last_error("lease and out_ptr must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        if (lease->lease->is_disposed())
        {
            set_last_error("VivariumMemoryLease is already disposed.");
            return VIVARIUM_C_ERR_OBJECT_DISPOSED;
        }
        // Acquire a temporary pin so a concurrent dispose() cannot race with reading base_ptr.
        auto pin = lease->lease->pin();
        *out_ptr = pin.data();
        return VIVARIUM_C_OK;
    }
    catch (const vivarium::SharedMemoryException& ex)
    {
        if (lease->lease->is_disposed())
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_OBJECT_DISPOSED;
        }
        set_last_error(ex.what(), ex.error_code());
        return VIVARIUM_C_ERR_RPC;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Checks whether the underlying lease is disposed.
/// @param[in] lease Lease handle, or `NULL`.
/// @return `1` if disposed or null; `0` otherwise.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_is_disposed(const vivarium_shm_lease_t* lease)
{
    return (lease == nullptr || lease->lease == nullptr || lease->lease->is_disposed()) ? 1 : 0;
}

/// @brief Pins @p lease against concurrent unmapping.
/// @param[in] lease Lease handle.
/// @param[out] out_pin Receives the newly acquired pin handle.
/// @param[out] out_ptr Receives the pinned base address.
/// @param[out] out_byte_length Receives the logical tensor byte length.
/// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_pin(
    const vivarium_shm_lease_t* lease, vivarium_shm_pin_t** out_pin, void** out_ptr, size_t* out_byte_length
)
{
    clear_last_error();
    if (lease == nullptr || lease->lease == nullptr || out_pin == nullptr || out_ptr == nullptr
        || out_byte_length == nullptr)
    {
        set_last_error("lease, out_pin, out_ptr, and out_byte_length must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        auto pin = lease->lease->pin();
        void* data = pin.data();
        const std::size_t bytes = pin.size_bytes();
        *out_pin = new vivarium_shm_pin{std::move(pin)};
        *out_ptr = data;
        *out_byte_length = bytes;
        return VIVARIUM_C_OK;
    }
    catch (const vivarium::SharedMemoryException& ex)
    {
        if (lease->lease->is_disposed())
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_OBJECT_DISPOSED;
        }
        set_last_error(ex.what(), ex.error_code());
        return VIVARIUM_C_ERR_RPC;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Destroys a pin acquired via `vivarium_shm_lease_pin`.
/// @param[in] pin Pin handle, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_pin_destroy(vivarium_shm_pin_t* pin)
{
    delete pin;
}

/// @brief Flushes modified pages for @p lease.
/// @param[in] lease Lease handle.
/// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_flush(const vivarium_shm_lease_t* lease)
{
    clear_last_error();
    if (lease == nullptr || lease->lease == nullptr)
    {
        set_last_error("lease must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        lease->lease->flush();
        return VIVARIUM_C_OK;
    }
    catch (const vivarium::SharedMemoryException& ex)
    {
        if (lease->lease->is_disposed())
        {
            set_last_error(ex.what());
            return VIVARIUM_C_ERR_OBJECT_DISPOSED;
        }
        set_last_error(ex.what(), ex.error_code());
        return VIVARIUM_C_ERR_RPC;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Disposes the underlying lease referenced by @p lease.
/// @param[in,out] lease Lease handle, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_lease_dispose(vivarium_shm_lease_t* lease)
{
    if (lease != nullptr && lease->lease != nullptr)
    {
        lease->lease->dispose();
    }
}

/// @brief Frees the wrapper handle without disposing the underlying lease.
/// @param[in] lease Lease handle wrapper, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_lease_destroy_handle(vivarium_shm_lease_t* lease)
{
    delete lease;
}

/// @brief Resolves the session discovery directory path.
/// @param[in] app_folder_name Non-empty application folder name.
/// @param[in] override_base_dir Optional base directory override.
/// @param[out] out_dir Receives the allocated UTF-8 directory path.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_session_get_directory(
    const char* app_folder_name, const char* override_base_dir, char** out_dir
)
{
    clear_last_error();
    if (app_folder_name == nullptr || out_dir == nullptr)
    {
        set_last_error("app_folder_name and out_dir must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        // Transfer string ownership to C callers via std::malloc so vivarium_c_string_free can release safely.
        const std::string dir =
            vivarium::SessionRegistry::get_session_directory(app_folder_name, to_std_string(override_base_dir));
        *out_dir = alloc_c_string(dir);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Registers a session discovery JSON file atomically and purges stale entries.
/// @param[in] app_folder_name Non-empty application folder name.
/// @param[in] session_info_json Serialized `SessionInfo` JSON string.
/// @param[in] override_base_dir Optional base directory override.
/// @param[out] out_file_path Receives the allocated UTF-8 path to the written file.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_session_register(
    const char* app_folder_name, const char* session_info_json, const char* override_base_dir, char** out_file_path
)
{
    clear_last_error();
    if (app_folder_name == nullptr || session_info_json == nullptr || out_file_path == nullptr)
    {
        set_last_error("app_folder_name, session_info_json, and out_file_path must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        const vivarium::JsonValue parsed = vivarium::parse_json(session_info_json);
        const auto info = vivarium::SessionInfo::from_json(parsed);
        if (!info.has_value())
        {
            set_last_error("Invalid SessionInfo JSON payload.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        const std::string path =
            vivarium::SessionRegistry::register_session(app_folder_name, *info, to_std_string(override_base_dir));
        *out_file_path = alloc_c_string(path);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Purges stale or malformed session JSON files from @p session_directory.
/// @param[in] session_directory Directory path to inspect.
/// @param[out] out_removed_count Receives the number of removed files.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_session_purge_stale(const char* session_directory, size_t* out_removed_count)
{
    clear_last_error();
    if (session_directory == nullptr || out_removed_count == nullptr)
    {
        set_last_error("session_directory and out_removed_count must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_removed_count = vivarium::SessionRegistry::purge_stale_sessions(session_directory);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Checks whether the OS process identified by @p pid is alive.
/// @param[in] pid Process identifier.
/// @return `1` if alive; `0` otherwise.
extern "C" VIVARIUM_C_API int32_t vivarium_session_is_process_alive(int32_t pid)
{
    return vivarium::SessionRegistry::is_process_alive(pid) ? 1 : 0;
}

/// @brief Emits a Python SDK package from serialized schema JSON.
/// @param[in] schema_json Serialized `vivarium.schema.json`.
/// @param[in] output_directory Destination parent directory.
/// @param[in] python_executable Optional explicit Python executable path.
/// @param[out] out_package_dir Receives the allocated generated package directory path.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_export_python_sdk_json(
    const char* schema_json, const char* output_directory, const char* python_executable, char** out_package_dir
)
{
    clear_last_error();
    if (schema_json == nullptr || output_directory == nullptr || out_package_dir == nullptr)
    {
        set_last_error("schema_json, output_directory, and out_package_dir must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        const std::string pkg_dir =
            vivarium::export_python_sdk_from_json(schema_json, output_directory, to_std_string(python_executable));
        *out_package_dir = alloc_c_string(pkg_dir);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Executes a supervised Python plugin script connected to a host endpoint.
/// @param[in] options Script launch configuration.
/// @param[in] cancel_token Optional cooperative cancellation token.
/// @param[out] out_result Receives exit status and captured stdout/stderr.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_run_script(
    const vivarium_script_options_t* options,
    const vivarium_cancel_token_t* cancel_token,
    vivarium_process_result_t* out_result
)
{
    clear_last_error();
    if (options == nullptr || out_result == nullptr)
    {
        set_last_error("options and out_result must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    std::memset(out_result, 0, sizeof(*out_result));
    out_result->exit_code = -1;
    try
    {
        vivarium::ScriptRunOptions cpp_opts;
        cpp_opts.env_prefix = to_std_string(options->env_prefix);
        cpp_opts.endpoint = to_std_string(options->endpoint);
        cpp_opts.auth_token = to_std_string(options->auth_token);
        cpp_opts.script_path = to_std_string(options->script_path);
        cpp_opts.python_executable = to_std_string(options->python_executable);
        cpp_opts.sdk_directory = to_std_string(options->sdk_directory);
        if (options->argument_count > 0 && options->arguments != nullptr)
        {
            cpp_opts.arguments.reserve(options->argument_count);
            for (std::size_t i = 0; i < options->argument_count; ++i)
            {
                if (options->arguments[i] != nullptr)
                {
                    cpp_opts.arguments.emplace_back(options->arguments[i]);
                }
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
            void* ctx = options->on_output_user_data;
            cpp_opts.on_output = [cb, ctx](const vivarium::ProcessOutput& item)
            {
                cb(ctx, item.is_error ? 1 : 0, item.line.c_str());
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
        out_result->stdout_text = alloc_c_string(res.stdout_text);
        out_result->stderr_text = alloc_c_string(res.stderr_text);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        vivarium_process_result_free(out_result);
        return capture_exception();
    }
}

/// @brief Frees captured output buffers stored in @p result.
/// @param[in,out] result Result structure to release, or `NULL`.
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

/// @brief Creates a `vivarium_host_t` backed by dynamic language callbacks.
/// @param[in] config Host configuration options and schema JSON.
/// @param[in] callbacks Callback table bridging RPC dispatch, transactions, and diagnostics.
/// @param[out] out_host Receives the newly constructed host handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_create(
    const vivarium_host_config_t* config, const vivarium_host_callbacks_t* callbacks, vivarium_host_t** out_host
)
{
    clear_last_error();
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

    try
    {
        const vivarium_host_callbacks_t cb_copy = *callbacks;

        vivarium::Contract::DynamicIsQueryFn is_query_fn;
        if (cb_copy.on_is_query != nullptr)
        {
            is_query_fn = [cb_copy](std::string_view method) -> bool
            {
                const std::string method_str(method);
                return cb_copy.on_is_query(cb_copy.user_data, method_str.c_str()) != 0;
            };
        }

        auto dispatch_fn = [cb_copy](
                               std::string_view method, const std::optional<vivarium::JsonValue>& params_opt,
                               const vivarium::CancellationToken& ct
                           ) -> std::optional<vivarium::JsonValue>
        {
            const std::string method_str(method);
            const std::optional<std::string> session_id = vivarium::SharedMemoryArena::current_ambient_session_id();
            std::string params_json;
            const std::uint8_t* params_ptr = nullptr;
            std::size_t params_len = 0;
            if (params_opt.has_value())
            {
                params_json = vivarium::to_json_string(*params_opt);
                params_ptr = reinterpret_cast<const std::uint8_t*>(params_json.data());
                params_len = params_json.size();
            }

            // Stack-allocated token wrapper remains valid until the completion latch is signaled.
            vivarium_cancel_token token_wrap{ct};
            AsyncLatch<DispatchCompletion> latch;
            cb_copy.on_dispatch_async(
                cb_copy.user_data, session_id.has_value() ? session_id->c_str() : nullptr, method_str.c_str(),
                params_ptr, params_len, &token_wrap, on_dispatch_complete_trampoline, &latch
            );
            const DispatchCompletion& res = latch.wait();

            if (res.outcome == VIVARIUM_C_OUTCOME_OK_VOID)
            {
                return std::nullopt;
            }
            if (res.outcome == VIVARIUM_C_OUTCOME_OK_VALUE)
            {
                if (res.result_json.empty())
                {
                    return std::nullopt;
                }
                return vivarium::parse_json(res.result_json);
            }
            if (res.outcome == VIVARIUM_C_OUTCOME_CANCELLED)
            {
                throw vivarium::OperationCancelledException(
                    res.error_message.empty() ? "Operation was cancelled." : res.error_message
                );
            }
            if (res.outcome == VIVARIUM_C_OUTCOME_RPC_ERROR)
            {
                throw vivarium::RpcException(
                    res.rpc_error_code, res.error_message, try_parse_error_data(res.error_data_json)
                );
            }
            throw std::runtime_error(res.error_message.empty() ? "RPC dispatch failed." : res.error_message);
        };

        vivarium::Contract::BeginTxFn begin_tx_fn;
        if (cb_copy.on_tx_begin_async != nullptr)
        {
            begin_tx_fn = [cb_copy](
                              std::string_view label, const vivarium::CancellationToken& ct
                          ) -> std::unique_ptr<vivarium::ITransactionScope>
            {
                const std::string label_str(label);
                vivarium_cancel_token token_wrap{ct};
                AsyncLatch<TxBeginCompletion> latch;
                cb_copy.on_tx_begin_async(
                    cb_copy.user_data, label_str.c_str(), &token_wrap, on_tx_begin_complete_trampoline, &latch
                );
                const TxBeginCompletion& res = latch.wait();
                if (res.outcome == VIVARIUM_C_OUTCOME_CANCELLED)
                {
                    throw vivarium::OperationCancelledException(
                        res.error_message.empty() ? "Operation was cancelled." : res.error_message
                    );
                }
                if (res.outcome == VIVARIUM_C_OUTCOME_RPC_ERROR)
                {
                    throw vivarium::RpcException(res.rpc_error_code, res.error_message);
                }
                if (res.outcome != VIVARIUM_C_OUTCOME_OK_VALUE && res.outcome != VIVARIUM_C_OUTCOME_OK_VOID)
                {
                    throw std::runtime_error(
                        res.error_message.empty() ? "BeginTransaction failed." : res.error_message
                    );
                }
                if (res.tx_handle == nullptr)
                {
                    return std::make_unique<vivarium::NoOpTransactionScope>();
                }
                return std::make_unique<CallbackTransactionScope>(cb_copy, res.tx_handle);
            };
        }

        vivarium::Contract contract = vivarium::Contract::make_dynamic(
            config->package_name, to_std_string(config->env_prefix), to_std_string(config->app_folder_name),
            to_std_string(config->schema_json), std::move(is_query_fn), std::move(dispatch_fn), std::move(begin_tx_fn)
        );

        vivarium::VivariumHostOptions opts;
        opts.custom_endpoint = to_optional_non_empty(config->custom_endpoint);
        opts.custom_auth_token = to_optional_non_empty(config->custom_auth_token);
        opts.window_title = to_optional_non_empty(config->window_title);
        opts.enable_session_discovery = config->enable_session_discovery != 0;
        opts.session_discovery_base_directory = to_std_string(config->session_discovery_base_directory);
        opts.shared_memory_directory = to_std_string(config->shared_memory_directory);
        // Leave dispatcher_scheduler null so C++ session worker threads do not block on foreign UI loops.
        opts.dispatcher_scheduler = nullptr;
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

        // Populate the borrowed arena wrapper before returning so host->shared_memory() stays tied to host lifetime.
        auto wrapper = std::make_unique<vivarium_host>();
        wrapper->host = std::make_unique<vivarium::VivariumHost>(std::move(contract), std::move(opts));
        wrapper->shm_arena_wrapper.ptr = &wrapper->host->shared_memory();
        *out_host = wrapper.release();
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Starts the IPC listener and optional session discovery registration.
/// @param[in,out] host Host handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_start(vivarium_host_t* host)
{
    clear_last_error();
    if (host == nullptr || host->host == nullptr)
    {
        set_last_error("host must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        host->host->start();
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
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

/// @brief Stops and destroys a host handle.
/// @param[in] host Host handle, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_host_destroy(vivarium_host_t* host)
{
    if (host != nullptr)
    {
        if (host->host != nullptr)
        {
            host->host->stop();
        }
        delete host;
    }
}

/// @brief Returns a borrowed arena handle owned by @p host.
/// @param[in] host Host handle.
/// @return Borrowed arena handle, or `NULL` if @p host is `NULL`.
extern "C" VIVARIUM_C_API vivarium_shm_arena_t* vivarium_host_get_shm_arena(vivarium_host_t* host)
{
    return host != nullptr ? &host->shm_arena_wrapper : nullptr;
}

/// @brief Copies the host's instance ID into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives the allocated string.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_instance_id(const vivarium_host_t* host, char** out_str)
{
    clear_last_error();
    if (host == nullptr || host->host == nullptr || out_str == nullptr)
    {
        set_last_error("host and out_str must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_str = alloc_c_string(host->host->instance_id());
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Copies the host's authentication token into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives the allocated string.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_auth_token(const vivarium_host_t* host, char** out_str)
{
    clear_last_error();
    if (host == nullptr || host->host == nullptr || out_str == nullptr)
    {
        set_last_error("host and out_str must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_str = alloc_c_string(host->host->auth_token());
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Copies the host's IPC endpoint path into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives the allocated string.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_endpoint(const vivarium_host_t* host, char** out_str)
{
    clear_last_error();
    if (host == nullptr || host->host == nullptr || out_str == nullptr)
    {
        set_last_error("host and out_str must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_str = alloc_c_string(host->host->endpoint());
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Copies the host's session discovery file path into a heap-allocated UTF-8 string.
/// @param[in] host Host handle.
/// @param[out] out_str Receives the allocated string.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_get_session_file_path(const vivarium_host_t* host, char** out_str)
{
    clear_last_error();
    if (host == nullptr || host->host == nullptr || out_str == nullptr)
    {
        set_last_error("host and out_str must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        *out_str = alloc_c_string(host->host->session_file_path());
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Broadcasts a pre-serialized JSON event payload to all authenticated sessions.
/// @param[in,out] host Host handle.
/// @param[in] topic Non-empty event topic name.
/// @param[in] payload_utf8 UTF-8 JSON payload bytes.
/// @param[in] payload_len Length in bytes of @p payload_utf8.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_host_publish_event_json(
    vivarium_host_t* host, const char* topic, const uint8_t* payload_utf8, size_t payload_len
)
{
    clear_last_error();
    if (host == nullptr || host->host == nullptr || topic == nullptr || (payload_len > 0 && payload_utf8 == nullptr))
    {
        set_last_error("Invalid arguments to vivarium_host_publish_event_json.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        const std::string_view payload(
            payload_utf8 != nullptr ? reinterpret_cast<const char*>(payload_utf8) : "", payload_len
        );
        host->host->publish_raw_event_json(topic, payload);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}

/// @brief Runs a single RPC session over caller-supplied byte-stream callbacks.
/// @param[in,out] host Host handle.
/// @param[in] stream_user_data Opaque stream context pointer.
/// @param[in] read_fn Stream read callback.
/// @param[in] write_fn Stream write callback.
/// @param[in] close_fn Optional stream close/abort callback.
/// @param[in] require_handshake Non-zero to require `rpc.handshake`.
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
    clear_last_error();
    if (host == nullptr || host->host == nullptr || read_fn == nullptr || write_fn == nullptr)
    {
        set_last_error("host, read_fn, and write_fn must not be null.");
        return VIVARIUM_C_ERR_INVALID_ARGUMENT;
    }
    try
    {
        // Forward host stop() to close_fn so blocked foreign stream reads unwind cleanly.
        auto stream = std::make_shared<CallbackByteStream>(stream_user_data, read_fn, write_fn, close_fn);
        const vivarium::CancellationToken ct =
            cancel_token != nullptr ? cancel_token->token : vivarium::CancellationToken::none();
        host->host->run_stream_session(std::move(stream), require_handshake != 0, ct);
        return VIVARIUM_C_OK;
    }
    catch (...)
    {
        return capture_exception();
    }
}
