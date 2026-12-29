/// @file shared_memory.hpp
/// @brief Zero-copy OS shared-memory tensor leases and arena management.
/// @details Provides MemoryLease with reference-counted LeasePin guards that prevent concurrent
///          unmapping, and SharedMemoryArena for allocating, tracking, flushing, and deterministically
///          reclaiming shared-memory regions scoped to RPC sessions.

#pragma once

#include "vivarium/errors.hpp"
#include "vivarium/tensor_ref.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/// @brief Root namespace for the Vivarium C++ IPC runtime and contract library.
namespace vivarium
{

    /// @brief Forward declaration of the shared-memory arena factory and lease registry.
    class SharedMemoryArena;

    /// @brief Pinned OS shared-memory buffer leased to Python clients via TensorRef.
    /// @details Uses an atomic reference count initialized to 1 so active LeasePin instances keep
    ///          the underlying mapping valid even if dispose() is called concurrently.
    class MemoryLease
    {
    public:
        /// @brief Scoped RAII pin keeping the backing shared-memory mapping valid until destroyed.
        class LeasePin
        {
        public:
            /// @brief Constructs an empty, unpinned LeasePin.
            LeasePin() = default;
            /// @brief Releases the held lease reference, allowing teardown if it was the last reference.
            ~LeasePin();

            /// @brief Deleted copy constructor.
            LeasePin(const LeasePin&) = delete;
            /// @brief Deleted copy assignment operator.
            LeasePin& operator=(const LeasePin&) = delete;
            /// @brief Transfers ownership of the pin from another LeasePin.
            /// @param[in,out] other Source pin left empty after the move.
            LeasePin(LeasePin&& other) noexcept;
            /// @brief Releases any currently held pin and transfers ownership from another LeasePin.
            /// @param[in,out] other Source pin left empty after the move.
            /// @return Reference to this LeasePin.
            LeasePin& operator=(LeasePin&& other) noexcept;

            /// @brief Returns the raw base pointer of the pinned shared-memory buffer.
            /// @return Non-null base address of the mapped tensor region.
            /// @throws SharedMemoryException When this pin is empty or already released.
            [[nodiscard]] void* data() const;

            /// @brief Returns the logical byte length of the pinned tensor buffer.
            /// @return Size in bytes from the lease's TensorRef descriptor.
            /// @throws SharedMemoryException When this pin is empty or already released.
            [[nodiscard]] std::size_t size_bytes() const;

            /// @brief Returns a writable byte span covering the tensor payload.
            /// @return Span of std::byte over data() with length size_bytes(), or empty if zero-length.
            /// @throws SharedMemoryException When this pin is empty or already released.
            [[nodiscard]] std::span<std::byte> byte_span() const;

            /// @brief Returns a typed span viewing the pinned tensor buffer as elements of T.
            /// @tparam T Element type to reinterpret the shared-memory region as.
            /// @return Span of T containing size_bytes() / sizeof(T) elements.
            /// @throws SharedMemoryException When this pin is empty or already released.
            template <typename T> [[nodiscard]] std::span<T> span() const
            {
                const std::size_t bytes = size_bytes();
                return std::span<T>(reinterpret_cast<T*>(data()), bytes / sizeof(T));
            }

        private:
            friend class MemoryLease;

            /// @brief Constructs a pin holding an already-acquired reference to lease.
            /// @param[in] lease Pinned lease pointer, or null for an empty pin.
            explicit LeasePin(MemoryLease* lease) noexcept : lease_(lease) {}

            /// @brief Borrowed lease whose reference count is held by this pin, or null when empty.
            MemoryLease* lease_ = nullptr;
        };

        /// @brief Disposes the lease and releases its initial ownership reference.
        ~MemoryLease();

        /// @brief Deleted copy constructor.
        MemoryLease(const MemoryLease&) = delete;
        /// @brief Deleted copy assignment operator.
        MemoryLease& operator=(const MemoryLease&) = delete;

        /// @brief Returns the wire-serializable TensorRef describing this shared-memory region.
        /// @return Const reference to the immutable TensorRef descriptor.
        [[nodiscard]] const TensorRef& descriptor() const noexcept { return descriptor_; }

        /// @brief Returns the owning RPC session ID bound to this lease, if any.
        /// @return Optional session identifier string.
        [[nodiscard]] const std::optional<std::string>& owner_session_id() const noexcept { return owner_session_id_; }

        /// @brief Acquires a reference pin preventing concurrent dispose() from unmapping the region.
        /// @return Move-only LeasePin keeping the mapping alive until destroyed.
        /// @throws SharedMemoryException When the lease has already been disposed.
        [[nodiscard]] LeasePin pin();

        /// @brief Flushes modified shared-memory pages to the backing mapping or file.
        /// @throws SharedMemoryException When the lease has already been disposed.
        void flush();

        /// @brief Returns whether dispose() has already been called on this lease.
        /// @return True if the lease is disposed; otherwise false.
        [[nodiscard]] bool is_disposed() const noexcept { return disposed_.load(std::memory_order_acquire); }

        /// @brief Marks the lease disposed and unmaps once all active pins are released.
        /// @details Idempotent across concurrent callers. Also notifies the owning arena (if any)
        ///          to remove the entry and reclaim quota when disposed directly.
        void dispose() noexcept;

    private:
        friend class SharedMemoryArena;

        /// @brief Constructs a lease wrapping a newly created OS shared-memory mapping.
        /// @param[in] descriptor Wire descriptor metadata for the tensor buffer.
        /// @param[in] owner_session_id Optional RPC session ID owning this lease.
        /// @param[in] base_ptr Mapped base virtual address.
        /// @param[in] map_capacity Actual mapped region capacity in bytes (at least 64).
        /// @param[in] os_mapping_handle Windows section HANDLE (unused on POSIX).
        /// @param[in] os_file_handle Windows backing file HANDLE when file-backed (unused on POSIX).
        /// @param[in] posix_fd POSIX file descriptor when file-backed (unused on Windows).
        /// @param[in] backing_file_path Filesystem path to unlink on final teardown, or empty for named mappings.
        MemoryLease(
            TensorRef descriptor,
            std::optional<std::string> owner_session_id,
            void* base_ptr,
            std::size_t map_capacity,
            void* os_mapping_handle,
            void* os_file_handle,
            int posix_fd,
            std::string backing_file_path
        );

        /// @brief Atomically increments ref_count_ if the lease has not been disposed.
        /// @return True if a reference was acquired; false if already disposed or torn down.
        bool try_add_ref() noexcept;

        /// @brief Decrements ref_count_ and unmaps/closes OS resources when the count reaches zero.
        void release_ref() noexcept;

        /// @brief Wire-level metadata describing this tensor buffer.
        TensorRef descriptor_;
        /// @brief Optional identifier of the RPC session owning this lease.
        std::optional<std::string> owner_session_id_;
        /// @brief Mapped base pointer of the shared-memory region (null after teardown).
        void* base_ptr_ = nullptr;
        /// @brief Total mapped capacity in bytes.
        std::size_t map_capacity_ = 0;
#ifdef _WIN32
        /// @brief Windows file-mapping section handle (closed when ref_count_ hits 0).
        void* os_mapping_handle_ = nullptr;
        /// @brief Windows backing file handle for file-backed mappings (null for named mappings).
        void* os_file_handle_ = nullptr;
#else
        /// @brief POSIX file descriptor for the backing shared-memory file (-1 after close).
        int posix_fd_ = -1;
#endif
        /// @brief Path to the backing file removed on final teardown, if file-backed.
        std::string backing_file_path_;
        /// @brief Active reference count (1 initial owner reference plus live LeasePin guards).
        std::atomic<int> ref_count_{1};
        /// @brief Atomic flag indicating dispose() has already claimed the initial reference.
        std::atomic<bool> disposed_{false};
        /// @brief Optional one-shot callback notifying the owning arena on direct lease disposal.
        std::function<void()> on_disposed_;
    };

    /// @brief Manages OS shared-memory tensor allocations and deterministic lease cleanup.
    /// @details Thread-safe across allocation, lookup, session-scoped release, and disposal.
    class SharedMemoryArena
    {
    public:
        /// @brief RAII scope associating allocations on the current thread with an RPC session ID.
        class ScopedSessionOwner
        {
        public:
            /// @brief Installs session_id as the calling thread's ambient lease owner.
            /// @param[in] session_id RPC session ID to attach to allocations inside this scope.
            explicit ScopedSessionOwner(std::string_view session_id);
            /// @brief Restores the previous ambient owner session ID on the current thread.
            ~ScopedSessionOwner();

            /// @brief Deleted copy constructor.
            ScopedSessionOwner(const ScopedSessionOwner&) = delete;
            /// @brief Deleted copy assignment operator.
            ScopedSessionOwner& operator=(const ScopedSessionOwner&) = delete;

        private:
            /// @brief Prior thread-local ambient session ID saved for restoration on scope exit.
            std::optional<std::string> previous_;
        };

        /// @brief Creates an arena and ensures its backing directory exists with secure permissions.
        /// @param[in] backing_directory Optional custom directory for file-backed mappings; empty selects a platform
        /// default.
        /// @param[in] prefer_windows_named_mappings When true on Windows, allocates Local\\ named section mappings
        /// instead of files.
        /// @param[in] max_bytes_per_session Maximum active shared-memory bytes allowed per session (0 disables).
        /// @param[in] max_total_bytes Maximum active shared-memory bytes allowed across the arena (0 disables).
        /// @param[in] on_quota_exceeded Optional callback invoked when an allocation exceeds a quota.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override (`std::nullopt` reads env,
        /// empty string forces `/tmp/vivarium-<user>` fallback).
        explicit SharedMemoryArena(
            const std::string& backing_directory = {},
            bool prefer_windows_named_mappings = true,
            std::size_t max_bytes_per_session = static_cast<std::size_t>(512) * 1024u * 1024u,
            std::size_t max_total_bytes = static_cast<std::size_t>(1024) * 1024u * 1024u,
            std::function<void(const std::string&, const std::optional<std::string>&)> on_quota_exceeded = {},
            const std::optional<std::string>& xdg_runtime_dir_override = std::nullopt
        );
        /// @brief Disposes the arena and all remaining active leases.
        ~SharedMemoryArena();

        /// @brief Deleted copy constructor.
        SharedMemoryArena(const SharedMemoryArena&) = delete;
        /// @brief Deleted copy assignment operator.
        SharedMemoryArena& operator=(const SharedMemoryArena&) = delete;

        /// @brief Returns the calling thread's ambient RPC session ID, if a ScopedSessionOwner is active.
        /// @return Optional ambient session identifier.
        [[nodiscard]] static std::optional<std::string> current_ambient_session_id();

        /// @brief Returns whether dispose() has already been called on this arena.
        /// @return True if the arena is disposed; otherwise false.
        [[nodiscard]] bool is_disposed() const noexcept { return disposed_.load(std::memory_order_acquire); }

        /// @brief Returns the number of currently registered active leases.
        /// @return Count of leases tracked by this arena.
        [[nodiscard]] std::size_t active_lease_count() const;

        /// @brief Returns the total active shared-memory payload bytes tracked by this arena.
        /// @return Sum of logical byte lengths across active leases.
        [[nodiscard]] std::size_t total_allocated_bytes() const;

        /// @brief Allocates a zero-initialized shared-memory tensor region and registers its lease.
        /// @details Uses owner_session_id when supplied; otherwise inherits the calling thread's ambient
        ///          ScopedSessionOwner ID if active.
        /// @param[in] dtype Wire element dtype string (e.g. "float32").
        /// @param[in] shape Tensor dimension sizes.
        /// @param[in] client_read_only True to advertise the mapping as read-only to the client.
        /// @param[in] owner_session_id Optional explicit owning RPC session ID.
        /// @return Shared pointer to the newly registered MemoryLease.
        /// @throws SharedMemoryException When the arena is disposed or OS mapping creation fails.
        [[nodiscard]] std::shared_ptr<MemoryLease> allocate(
            std::string_view dtype,
            const std::vector<std::int32_t>& shape,
            bool client_read_only = true,
            std::optional<std::string> owner_session_id = std::nullopt
        );

        /// @brief Allocates a shared-memory tensor and copies source elements into it before flushing.
        /// @details Releases the newly allocated lease before rethrowing if element count validation
        ///          or copying fails.
        /// @tparam T Element type of the source span.
        /// @param[in] source Contiguous source elements to copy into shared memory.
        /// @param[in] dtype Wire element dtype string matching T.
        /// @param[in] shape Tensor dimension sizes matching source.size().
        /// @param[in] client_read_only True to advertise the mapping as read-only to the client.
        /// @param[in] owner_session_id Optional explicit owning RPC session ID.
        /// @return Shared pointer to the populated and flushed MemoryLease.
        /// @throws SharedMemoryException When source length mismatches tensor element count, the arena is disposed, or
        /// mapping creation fails.
        template <typename T>
        [[nodiscard]] std::shared_ptr<MemoryLease> create_from_span(
            std::span<const T> source,
            std::string_view dtype,
            const std::vector<std::int32_t>& shape,
            bool client_read_only = true,
            std::optional<std::string> owner_session_id = std::nullopt
        )
        {
            auto lease = allocate(dtype, shape, client_read_only, std::move(owner_session_id));
            try
            {
                auto pin = lease->pin();
                auto dest = pin.template span<T>();
                if (source.size() != dest.size())
                {
                    throw SharedMemoryException("Source span length does not match tensor element count.");
                }
                for (std::size_t i = 0; i < source.size(); ++i)
                {
                    dest[i] = source[i];
                }
                lease->flush();
                return lease;
            }
            catch (...)
            {
                release(lease->descriptor().lease_id);
                throw;
            }
        }

        /// @brief Looks up an active lease by its lease ID.
        /// @param[in] lease_id Unique identifier of the lease to retrieve.
        /// @return Shared pointer to the lease, or nullptr if not found.
        [[nodiscard]] std::shared_ptr<MemoryLease> try_get_lease(std::string_view lease_id) const;

        /// @brief Unregisters and disposes a lease by its lease ID.
        /// @param[in] lease_id Unique identifier of the lease to release.
        /// @return True if the lease was found and disposed; false otherwise.
        bool release(std::string_view lease_id);

        /// @brief Releases a lease on behalf of a specific RPC session.
        /// @param[in] lease_id Unique identifier of the lease to release.
        /// @param[in] session_id Caller session ID authorized to release the lease.
        /// @return True if the lease was found and disposed; false if no active lease matched.
        /// @throws InvalidParamsException When lease_id or session_id is empty.
        /// @throws SharedMemoryException When the lease is owned by a different session.
        bool release_for_session(std::string_view lease_id, std::string_view session_id);

        /// @brief Releases all active leases bound to a disconnected RPC session.
        /// @param[in] session_id Session identifier whose leases should be disposed.
        /// @return Number of leases released.
        std::size_t release_session_leases(std::string_view session_id);

        /// @brief Marks the arena disposed and releases all tracked leases.
        /// @details Idempotent and noexcept; swallows unexpected errors during teardown.
        void dispose() noexcept;

    private:
        /// @brief Shared mutable lease-table and quota state referenced weakly by live leases.
        struct ArenaState
        {
            /// @brief Mutex protecting `leases`, `total_allocated_bytes`, and `session_allocated_bytes`.
            mutable std::mutex mutex;
            /// @brief Active leases keyed by lease_id.
            std::unordered_map<std::string, std::shared_ptr<MemoryLease>> leases;
            /// @brief Total logical bytes currently reserved across all active leases.
            std::size_t total_allocated_bytes = 0;
            /// @brief Active logical bytes reserved per RPC session ID.
            std::unordered_map<std::string, std::size_t> session_allocated_bytes;

            /// @brief Credits previously reserved quota bytes while holding `mutex`.
            /// @param[in] byte_length Payload byte size to credit back.
            /// @param[in] owner_session_id Optional session ID associated with the lease.
            void release_quota_unlocked(
                std::size_t byte_length, const std::optional<std::string>& owner_session_id
            ) noexcept;
        };

        /// @brief Resolves the backing directory for file-backed shared-memory mappings.
        /// @param[in] custom_dir Caller-supplied directory override, or empty to pick a platform default.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
        /// @return Resolved directory path string.
        static std::string resolve_backing_directory(
            std::string_view custom_dir, const std::optional<std::string>& xdg_runtime_dir_override
        );

        /// @brief Reserves quota bytes for an upcoming allocation, throwing on overflow or limit breach.
        /// @param[in] byte_length Payload byte size requested.
        /// @param[in] owner_session_id Optional session ID charged for the allocation.
        void reserve_quota(std::size_t byte_length, const std::optional<std::string>& owner_session_id);

        /// @brief Whether Windows allocations prefer Local\\ named section mappings over files.
        bool prefer_windows_named_mappings_;
        /// @brief Maximum active bytes permitted per RPC session (0 disables).
        std::size_t max_bytes_per_session_;
        /// @brief Maximum active bytes permitted across the entire arena (0 disables).
        std::size_t max_total_bytes_;
        /// @brief Optional diagnostic callback invoked when an allocation exceeds a quota.
        std::function<void(const std::string&, const std::optional<std::string>&)> on_quota_exceeded_;
        /// @brief Resolved directory path holding file-backed shared-memory files.
        std::string backing_directory_;
        /// @brief Shared mutable lease registry and quota state outliving direct lease dispose callbacks weakly.
        std::shared_ptr<ArenaState> state_;
        /// @brief Atomic flag set once dispose() starts teardown.
        std::atomic<bool> disposed_{false};
    };

}  // namespace vivarium
