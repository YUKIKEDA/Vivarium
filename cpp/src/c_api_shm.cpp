/// @file c_api_shm.cpp
/// @brief C ABI wrappers around `SharedMemoryArena`, `MemoryLease`, and `LeasePin`.

#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "c_api_internal.hpp"

using namespace vivarium::c_api_internal;

/// @brief Creates an owning standalone shared-memory arena.
/// @param[in] backing_directory Optional directory for file-backed mappings, or `NULL`.
/// @param[in] xdg_runtime_dir Optional Unix `XDG_RUNTIME_DIR` override.
/// @param[in] prefer_windows_named_mappings Non-zero to prefer `Local\` named mappings on Windows.
/// @param[in] max_bytes_per_session Maximum active bytes per session (`0` disables limit).
/// @param[in] max_total_bytes Maximum active bytes across the arena (`0` disables limit).
/// @param[in] on_quota_exceeded Optional callback notified on quota rejection.
/// @param[in] user_data Opaque context pointer forwarded to @p on_quota_exceeded.
/// @param[out] out_arena Receives the newly created owning arena handle.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_create(
    const char* backing_directory,
    const char* xdg_runtime_dir,
    int32_t prefer_windows_named_mappings,
    size_t max_bytes_per_session,
    size_t max_total_bytes,
    vivarium_shm_quota_fn on_quota_exceeded,
    void* user_data,
    vivarium_shm_arena_t** out_arena
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (out_arena == nullptr)
        {
            set_last_error("out_arena must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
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
            std::string(safe_sv(backing_directory)), prefer_windows_named_mappings != 0, max_bytes_per_session,
            max_total_bytes, std::move(quota_cb), to_optional_c_string(xdg_runtime_dir)
        );
        wrapper->ptr = wrapper->owned.get();
        *out_arena = wrapper.release();
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Marks @p arena disposed and releases all tracked leases.
/// @param[in,out] arena Arena handle; `NULL` is ignored.
extern "C" VIVARIUM_C_API void vivarium_shm_arena_dispose(vivarium_shm_arena_t* arena)
{
    if (arena != nullptr && arena->ptr != nullptr)
    {
        arena->ptr->dispose();
    }
}

/// @brief Destroys an arena handle; disposes the underlying arena only if owned.
/// @param[in] arena Arena handle to free, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_arena_destroy(vivarium_shm_arena_t* arena)
{
    delete arena;
}

/// @brief Queries the active lease count tracked by @p arena.
/// @param[in] arena Arena handle.
/// @param[out] out_count Receives the active lease count.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_active_lease_count(
    const vivarium_shm_arena_t* arena, size_t* out_count
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (arena == nullptr || arena->ptr == nullptr || out_count == nullptr)
        {
            set_last_error("arena and out_count must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_count = arena->ptr->active_lease_count();
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Queries the total logical bytes allocated in @p arena.
/// @param[in] arena Arena handle.
/// @param[out] out_bytes Receives the total allocated byte count.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_total_allocated_bytes(
    const vivarium_shm_arena_t* arena, size_t* out_bytes
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (arena == nullptr || arena->ptr == nullptr || out_bytes == nullptr)
        {
            set_last_error("arena and out_bytes must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_bytes = arena->ptr->total_allocated_bytes();
        return VIVARIUM_C_OK;
    }
    );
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
    return c_api_guard(
        [&]() -> int32_t
    {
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
        std::vector<std::int32_t> shape;
        if (shape_rank > 0)
        {
            shape.assign(shape_ptr, shape_ptr + shape_rank);
        }
        auto lease = arena->ptr->allocate(dtype, shape, client_read_only != 0, to_optional_non_empty(owner_session_id));
        *out_lease = new vivarium_shm_lease{std::move(lease)};
        return VIVARIUM_C_OK;
    }
    );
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
    return c_api_guard(
        [&]() -> int32_t
    {
        if (arena == nullptr || arena->ptr == nullptr || lease_id == nullptr || out_lease == nullptr)
        {
            set_last_error("arena, lease_id, and out_lease must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_lease = nullptr;
        auto lease = arena->ptr->try_get_lease(lease_id);
        if (lease != nullptr)
        {
            *out_lease = new vivarium_shm_lease{std::move(lease)};
        }
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Releases and disposes a lease by ID inside @p arena.
/// @param[in,out] arena Target arena handle.
/// @param[in] lease_id Lease identifier string.
/// @param[out] out_released Receives non-zero if found and released; zero otherwise.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_release(
    vivarium_shm_arena_t* arena, const char* lease_id, int32_t* out_released
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (arena == nullptr || arena->ptr == nullptr || lease_id == nullptr || out_released == nullptr)
        {
            set_last_error("arena, lease_id, and out_released must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_released = arena->ptr->release(lease_id) ? 1 : 0;
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Releases a lease on behalf of a specific session, enforcing ownership.
/// @param[in,out] arena Target arena handle.
/// @param[in] lease_id Lease identifier string.
/// @param[in] session_id Caller session identifier string.
/// @param[out] out_released Receives non-zero if found and released; zero otherwise.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_release_for_session(
    vivarium_shm_arena_t* arena, const char* lease_id, const char* session_id, int32_t* out_released
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (arena == nullptr || arena->ptr == nullptr || lease_id == nullptr || session_id == nullptr
            || out_released == nullptr)
        {
            set_last_error("arena, lease_id, session_id, and out_released must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_released = arena->ptr->release_for_session(lease_id, session_id) ? 1 : 0;
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Releases all leases associated with @p session_id.
/// @param[in,out] arena Target arena handle.
/// @param[in] session_id Disconnecting session identifier string.
/// @param[out] out_count Receives the number of released leases.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_arena_release_session_leases(
    vivarium_shm_arena_t* arena, const char* session_id, size_t* out_count
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (arena == nullptr || arena->ptr == nullptr || session_id == nullptr || out_count == nullptr)
        {
            set_last_error("arena, session_id, and out_count must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_count = arena->ptr->release_session_leases(session_id);
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Copies metadata from a lease handle into @p out_info.
/// @param[in] lease Lease handle.
/// @param[out] out_info Receives heap-allocated metadata fields freed via `vivarium_shm_lease_info_free`.
/// @return `VIVARIUM_C_OK` on success, or an error status.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_get_info(
    const vivarium_shm_lease_t* lease, vivarium_shm_lease_info_t* out_info
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (lease == nullptr || lease->lease == nullptr || out_info == nullptr)
        {
            set_last_error("lease and out_info must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        *out_info = vivarium_shm_lease_info_t{};
        const vivarium::TensorRef& desc = lease->lease->descriptor();
        out_info->lease_id = dup_c_string(desc.lease_id);
        out_info->map_kind = dup_c_string(desc.map_kind);
        out_info->map_path = dup_c_string(desc.map_path);
        out_info->dtype = dup_c_string(desc.dtype);
        if (lease->lease->owner_session_id().has_value())
        {
            out_info->owner_session_id = dup_c_string(*lease->lease->owner_session_id());
        }
        out_info->offset_bytes = desc.offset_bytes;
        out_info->byte_length = desc.byte_length;
        out_info->read_only = desc.read_only ? 1 : 0;
        // Copy shape metadata onto a malloc-owned buffer so C callers can free it independently of the arena.
        if (!desc.shape.empty())
        {
            const size_t n = desc.shape.size();
            auto* arr = static_cast<int32_t*>(std::malloc(n * sizeof(int32_t)));
            if (arr != nullptr)
            {
                std::memcpy(arr, desc.shape.data(), n * sizeof(int32_t));
                out_info->shape = arr;
                out_info->shape_rank = n;
            }
        }
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Frees heap allocations stored inside a `vivarium_shm_lease_info_t`.
/// @param[in,out] info Info structure populated by `vivarium_shm_lease_get_info`, or `NULL`.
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
    *info = vivarium_shm_lease_info_t{};
}

/// @brief Returns the raw mapped base pointer of @p lease while not disposed.
/// @param[in] lease Lease handle.
/// @param[out] out_ptr Receives the base pointer.
/// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_get_base_ptr(const vivarium_shm_lease_t* lease, void** out_ptr)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (lease == nullptr || lease->lease == nullptr || out_ptr == nullptr)
        {
            set_last_error("lease and out_ptr must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        if (lease->lease->is_disposed())
        {
            set_last_error("MemoryLease is already disposed.");
            return VIVARIUM_C_ERR_OBJECT_DISPOSED;
        }
        // Acquire a temporary pin to validate the mapping while keeping ownership with the lease.
        const auto pin = lease->lease->pin();
        *out_ptr = pin.data();
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Checks whether the underlying lease referenced by @p lease has been disposed.
/// @param[in] lease Lease handle.
/// @return Non-zero if disposed or null; zero otherwise.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_is_disposed(const vivarium_shm_lease_t* lease)
{
    return (lease == nullptr || lease->lease == nullptr || lease->lease->is_disposed()) ? 1 : 0;
}

/// @brief Acquires a reference-counted pin keeping @p lease mapped until `vivarium_shm_pin_destroy`.
/// @param[in] lease Lease handle.
/// @param[out] out_pin Receives the newly acquired pin handle.
/// @param[out] out_ptr Receives the pinned base pointer.
/// @param[out] out_byte_length Receives the logical buffer length in bytes.
/// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_pin(
    const vivarium_shm_lease_t* lease, vivarium_shm_pin_t** out_pin, void** out_ptr, size_t* out_byte_length
)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (lease == nullptr || lease->lease == nullptr || out_pin == nullptr || out_ptr == nullptr
            || out_byte_length == nullptr)
        {
            set_last_error("lease, out_pin, out_ptr, and out_byte_length must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        if (lease->lease->is_disposed())
        {
            set_last_error("MemoryLease is already disposed.");
            return VIVARIUM_C_ERR_OBJECT_DISPOSED;
        }
        auto pin = lease->lease->pin();
        *out_ptr = pin.data();
        *out_byte_length = pin.size_bytes();
        *out_pin = new vivarium_shm_pin{std::move(pin)};
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Releases a pin acquired via `vivarium_shm_lease_pin`.
/// @param[in] pin Pin handle to destroy, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_pin_destroy(vivarium_shm_pin_t* pin)
{
    delete pin;
}

/// @brief Flushes modified shared-memory pages for @p lease.
/// @param[in] lease Lease handle.
/// @return `VIVARIUM_C_OK` on success, or `VIVARIUM_C_ERR_OBJECT_DISPOSED` if disposed.
extern "C" VIVARIUM_C_API int32_t vivarium_shm_lease_flush(const vivarium_shm_lease_t* lease)
{
    return c_api_guard(
        [&]() -> int32_t
    {
        if (lease == nullptr || lease->lease == nullptr)
        {
            set_last_error("lease must not be null.");
            return VIVARIUM_C_ERR_INVALID_ARGUMENT;
        }
        if (lease->lease->is_disposed())
        {
            set_last_error("MemoryLease is already disposed.");
            return VIVARIUM_C_ERR_OBJECT_DISPOSED;
        }
        lease->lease->flush();
        return VIVARIUM_C_OK;
    }
    );
}

/// @brief Marks the underlying lease disposed so it unmaps once all pins are released and reclaims arena quota.
/// @param[in,out] lease Lease handle; `NULL` is ignored.
extern "C" VIVARIUM_C_API void vivarium_shm_lease_dispose(vivarium_shm_lease_t* lease)
{
    if (lease != nullptr && lease->lease != nullptr)
    {
        lease->lease->dispose();
    }
}

/// @brief Destroys the handle wrapper without disposing the underlying lease inside the arena.
/// @param[in] lease Lease handle wrapper to free, or `NULL`.
extern "C" VIVARIUM_C_API void vivarium_shm_lease_destroy_handle(vivarium_shm_lease_t* lease)
{
    delete lease;
}
