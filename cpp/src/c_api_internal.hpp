/// @file c_api_internal.hpp
/// @brief Shared internal opaque handle definitions, thread-local error state, and guard helpers for `vivarium_core`.

#pragma once

#include "vivarium/c_api.h"
#include "vivarium/discovery.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/host.hpp"
#include "vivarium/json.hpp"
#include "vivarium/shared_memory.hpp"
#include "vivarium/supervision.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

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

/// @brief Opaque C ABI wrapper around a `std::shared_ptr<vivarium::MemoryLease>`.
struct vivarium_shm_lease
{
    /// @brief Shared ownership keeping the lease object alive until handle destruction.
    std::shared_ptr<vivarium::MemoryLease> lease;
};

/// @brief Opaque C ABI wrapper around a `vivarium::MemoryLease::LeasePin`.
struct vivarium_shm_pin
{
    /// @brief Active reference-counted pin guarding the mapped pointer.
    vivarium::MemoryLease::LeasePin pin;
};

/// @brief Opaque C ABI wrapper around `vivarium::VivariumHost` and its borrowed shared-memory arena handle.
struct vivarium_host
{
    /// @brief Owned C++ host instance.
    std::unique_ptr<vivarium::VivariumHost> host;
    /// @brief Embedded non-owning wrapper exposing `host->shared_memory()` to C callers.
    vivarium_shm_arena shm_arena_wrapper;
};

// NOLINTEND(readability-identifier-naming)

/// @brief Internal helpers shared across the C ABI implementation translation units.
namespace vivarium::c_api_internal
{

    /// @brief Clears the calling thread's last C ABI error diagnostics.
    void clear_last_error() noexcept;

    /// @brief Records a C ABI error message on the calling thread.
    /// @param[in] message Human-readable diagnostic message.
    /// @param[in] rpc_code Optional wire JSON-RPC error code.
    /// @param[in] rpc_error_data_json Optional serialized JSON `error.data` payload.
    void set_last_error(
        std::string_view message, int32_t rpc_code = 0, std::optional<std::string> rpc_error_data_json = std::nullopt
    ) noexcept;

    /// @brief Returns the calling thread's last error message pointer.
    /// @return Null-terminated UTF-8 string valid until the next C ABI call on this thread.
    [[nodiscard]] const char* last_error_message() noexcept;

    /// @brief Returns the calling thread's last JSON-RPC error code.
    /// @return Wire error code, or `0` when unset.
    [[nodiscard]] int32_t last_rpc_error_code() noexcept;

    /// @brief Returns the calling thread's last structured JSON-RPC `error.data` JSON string, or `nullptr`.
    /// @return Null-terminated UTF-8 JSON pointer valid until the next C ABI call on this thread, or `nullptr`.
    [[nodiscard]] const char* last_rpc_error_data_json() noexcept;

    /// @brief Translates the currently active C++ exception into a C ABI status code and thread-local error state.
    /// @return Mapped `vivarium_c_status_t` status code.
    [[nodiscard]] int32_t capture_exception() noexcept;

    /// @brief Allocates a heap-owned copy of @p s freed via `vivarium_c_string_free`.
    /// @param[in] s Source UTF-8 string view.
    /// @return Null-terminated heap string allocated with `std::malloc`, or `nullptr` on OOM.
    [[nodiscard]] char* dup_c_string(std::string_view s) noexcept;

    /// @brief Converts a nullable C string pointer to `std::optional<std::string>`, preserving empty string `""`.
    /// @param[in] s Source pointer or `NULL`.
    /// @return `std::nullopt` when @p s is `NULL`; otherwise the copied string (including `""`).
    [[nodiscard]] inline std::optional<std::string> to_optional_c_string(const char* s)
    {
        if (s == nullptr)
        {
            return std::nullopt;
        }
        return std::string(s);
    }

    /// @brief Converts a nullable C string pointer to `std::optional<std::string>`, treating empty strings as unset.
    /// @param[in] s Source pointer or `NULL`.
    /// @return Non-empty copied string, or `std::nullopt`.
    [[nodiscard]] inline std::optional<std::string> to_optional_non_empty(const char* s)
    {
        if (s == nullptr || s[0] == '\0')
        {
            return std::nullopt;
        }
        return std::string(s);
    }

    /// @brief Converts a nullable C string pointer to `std::string_view`.
    /// @param[in] s Source pointer or `NULL`.
    /// @return Empty view when @p s is `NULL`; otherwise view spanning @p s.
    [[nodiscard]] inline std::string_view safe_sv(const char* s) noexcept
    {
        return s == nullptr ? std::string_view{} : std::string_view(s);
    }

    /// @brief Builds a `JsonValue` from raw UTF-8 JSON bytes when present, preserving exact numeric lexemes.
    /// @param[in] bytes Optional UTF-8 JSON byte pointer.
    /// @param[in] len Byte count starting at @p bytes.
    /// @return Validated raw `JsonValue`, or `std::nullopt` if absent.
    [[nodiscard]] std::optional<JsonValue> raw_json_or_nullopt(const uint8_t* bytes, size_t len);

    /// @brief Throws an appropriate C++ exception for a non-OK async callback outcome.
    /// @param[in] outcome Callback outcome code (`vivarium_c_callback_outcome_t`).
    /// @param[in] rpc_code JSON-RPC error code when @p outcome is `VIVARIUM_C_OUTCOME_RPC_ERROR`.
    /// @param[in] error_message Optional UTF-8 error message.
    /// @param[in] error_data Optional validated raw JSON `error.data`.
    void throw_for_callback_outcome(
        int32_t outcome, int32_t rpc_code, const std::string& error_message, const std::optional<JsonValue>& error_data
    );

    /// @brief Executes a C ABI body with uniform thread-local error clearing and exception capture.
    /// @tparam Fn Callable returning `int32_t` status code (typically `VIVARIUM_C_OK`).
    /// @param[in] fn Body to invoke.
    /// @return Returned status code, or mapped error status if an exception was thrown.
    template <typename Fn> [[nodiscard]] inline int32_t c_api_guard(Fn&& fn) noexcept
    {
        clear_last_error();
        try
        {
            return std::forward<Fn>(fn)();
        }
        catch (...)
        {
            return capture_exception();
        }
    }

}  // namespace vivarium::c_api_internal
