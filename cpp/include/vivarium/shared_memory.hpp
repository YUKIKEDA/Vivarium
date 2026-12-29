#pragma once

#include "vivarium/errors.hpp"
#include "vivarium/tensor_ref.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vivarium
{

    class SharedMemoryArena;

    /// Pinned OS shared-memory buffer leased to Python clients via TensorRef.
    class MemoryLease
    {
    public:
        /// Scoped pin keeping the backing mapping valid until destroyed.
        class LeasePin
        {
        public:
            LeasePin() = default;
            ~LeasePin();

            LeasePin(const LeasePin&) = delete;
            LeasePin& operator=(const LeasePin&) = delete;
            LeasePin(LeasePin&& other) noexcept;
            LeasePin& operator=(LeasePin&& other) noexcept;

            [[nodiscard]] void* data() const;
            [[nodiscard]] std::size_t size_bytes() const;
            [[nodiscard]] std::span<std::byte> byte_span() const;

            template <typename T> [[nodiscard]] std::span<T> span() const
            {
                const std::size_t bytes = size_bytes();
                return std::span<T>(reinterpret_cast<T*>(data()), bytes / sizeof(T));
            }

        private:
            friend class MemoryLease;

            explicit LeasePin(MemoryLease* lease) noexcept : lease_(lease) {}

            MemoryLease* lease_ = nullptr;
        };

        ~MemoryLease();

        MemoryLease(const MemoryLease&) = delete;
        MemoryLease& operator=(const MemoryLease&) = delete;

        [[nodiscard]] const TensorRef& descriptor() const noexcept { return descriptor_; }

        [[nodiscard]] const std::optional<std::string>& owner_session_id() const noexcept { return owner_session_id_; }

        /// Acquires a reference pin preventing concurrent dispose() from unmapping the region.
        [[nodiscard]] LeasePin pin();

        /// Flushes modified shared-memory pages.
        void flush();

        /// Marks the lease disposed and unmaps once all active pins are released.
        void dispose() noexcept;

    private:
        friend class SharedMemoryArena;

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

        bool try_add_ref() noexcept;
        void release_ref() noexcept;

        TensorRef descriptor_;
        std::optional<std::string> owner_session_id_;
        void* base_ptr_ = nullptr;
        std::size_t map_capacity_ = 0;
#ifdef _WIN32
        void* os_mapping_handle_ = nullptr;
        void* os_file_handle_ = nullptr;
#else
        int posix_fd_ = -1;
#endif
        std::string backing_file_path_;
        std::atomic<int> ref_count_{1};
        std::atomic<bool> disposed_{false};
    };

    /// Manages OS shared-memory tensor allocations and deterministic lease cleanup.
    class SharedMemoryArena
    {
    public:
        /// RAII scope associating allocations on the current thread with an RPC session ID.
        class ScopedSessionOwner
        {
        public:
            explicit ScopedSessionOwner(std::string_view session_id);
            ~ScopedSessionOwner();

            ScopedSessionOwner(const ScopedSessionOwner&) = delete;
            ScopedSessionOwner& operator=(const ScopedSessionOwner&) = delete;

        private:
            std::optional<std::string> previous_;
        };

        explicit SharedMemoryArena(
            const std::string& backing_directory = {}, bool prefer_windows_named_mappings = true
        );
        ~SharedMemoryArena();

        SharedMemoryArena(const SharedMemoryArena&) = delete;
        SharedMemoryArena& operator=(const SharedMemoryArena&) = delete;

        [[nodiscard]] std::size_t active_lease_count() const;

        /// Allocates a zero-initialized shared-memory tensor region and registers its lease.
        [[nodiscard]] std::shared_ptr<MemoryLease> allocate(
            std::string_view dtype,
            const std::vector<std::int32_t>& shape,
            bool client_read_only = true,
            std::optional<std::string> owner_session_id = std::nullopt
        );

        /// Allocates a shared-memory tensor and copies source elements into it.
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

        [[nodiscard]] std::shared_ptr<MemoryLease> try_get_lease(std::string_view lease_id) const;

        bool release(std::string_view lease_id);

        /// Releases lease_id for session_id. Throws SharedMemoryException if owned by another session.
        bool release_for_session(std::string_view lease_id, std::string_view session_id);

        /// Releases all leases bound to a disconnected session.
        std::size_t release_session_leases(std::string_view session_id);

        void dispose() noexcept;

    private:
        static std::string resolve_backing_directory(std::string_view custom_dir);

        bool prefer_windows_named_mappings_;
        std::string backing_directory_;
        mutable std::mutex mutex_;
        std::unordered_map<std::string, std::shared_ptr<MemoryLease>> leases_;
        std::atomic<bool> disposed_{false};
    };

}  // namespace vivarium
