/// @file shared_memory.cpp
/// @brief Implementation of cross-platform shared-memory arenas and reference-pinned leases.
/// @details Supports Windows named file mappings (with current-user DACLs), file-backed Win32
///          mappings, and POSIX /dev/shm or temp-directory mmap allocations with deterministic cleanup.
#include "vivarium/shared_memory.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>

#include "platform_security.hpp"
#include "utf8_path.hpp"

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#else
#    include <cerrno>
#    include <fcntl.h>
#    include <sys/mman.h>
#    include <sys/stat.h>
#    include <unistd.h>
#endif

namespace vivarium
{

    namespace
    {

        /// @brief Thread-local ambient RPC session ID automatically attached to new allocations.
        thread_local std::optional<std::string> g_ambient_owner_session_id;

    }  // namespace

    /// @brief Releases the held lease reference when this pin leaves scope.
    MemoryLease::LeasePin::~LeasePin()
    {
        if (lease_ != nullptr)
        {
            lease_->release_ref();
            lease_ = nullptr;
        }
    }

    /// @brief Move-constructs a lease pin by transferring ownership of the reference.
    /// @param[in] other Source pin whose lease pointer is cleared.
    MemoryLease::LeasePin::LeasePin(LeasePin&& other) noexcept : lease_(other.lease_)
    {
        other.lease_ = nullptr;
    }

    /// @brief Move-assigns a lease pin, releasing any previously held reference first.
    /// @param[in] other Source pin whose lease pointer is cleared.
    /// @return Reference to this pin.
    MemoryLease::LeasePin& MemoryLease::LeasePin::operator=(LeasePin&& other) noexcept
    {
        if (this != &other)
        {
            if (lease_ != nullptr)
            {
                lease_->release_ref();
            }
            lease_ = other.lease_;
            other.lease_ = nullptr;
        }
        return *this;
    }

    /// @brief Returns the base pointer of the pinned shared-memory mapping.
    /// @return Writable pointer to the mapped region.
    /// @throws SharedMemoryException If this pin has already been moved from or released.
    void* MemoryLease::LeasePin::data() const
    {
        if (lease_ == nullptr)
        {
            throw SharedMemoryException("LeasePin is already released.");
        }
        return lease_->base_ptr_;
    }

    /// @brief Returns the logical tensor byte length of the pinned lease.
    /// @return Byte length from the lease's TensorRef descriptor.
    /// @throws SharedMemoryException If this pin has already been moved from or released.
    std::size_t MemoryLease::LeasePin::size_bytes() const
    {
        if (lease_ == nullptr)
        {
            throw SharedMemoryException("LeasePin is already released.");
        }
        return static_cast<std::size_t>(lease_->descriptor_.byte_length);
    }

    /// @brief Returns a byte span covering the logical tensor payload.
    /// @return Mutable span of @c std::byte, or an empty span for zero-byte tensors.
    /// @throws SharedMemoryException If this pin has already been moved from or released.
    std::span<std::byte> MemoryLease::LeasePin::byte_span() const
    {
        if (lease_ == nullptr)
        {
            throw SharedMemoryException("LeasePin is already released.");
        }
        const std::size_t len = static_cast<std::size_t>(lease_->descriptor_.byte_length);
        if (len == 0)
        {
            return {};
        }
        return std::span<std::byte>(reinterpret_cast<std::byte*>(lease_->base_ptr_), len);
    }

    /// @brief Constructs a lease owning the given OS shared-memory handles and mapped view.
    /// @param[in] descriptor Tensor metadata exposed to clients.
    /// @param[in] owner_session_id Optional session ID owning this lease for disconnect cleanup.
    /// @param[in] base_ptr Mapped virtual address of the shared-memory region.
    /// @param[in] map_capacity Actual mapped byte capacity (at least 64 bytes).
    /// @param[in] os_mapping_handle Win32 section handle (unused on POSIX).
    /// @param[in] os_file_handle Win32 backing file handle, if file-backed (unused on POSIX).
    /// @param[in] posix_fd POSIX backing file descriptor (unused on Windows).
    /// @param[in] backing_file_path Filesystem path to remove on final teardown, if file-backed.
    MemoryLease::MemoryLease(
        TensorRef descriptor,
        std::optional<std::string> owner_session_id,
        void* base_ptr,
        std::size_t map_capacity,
        void* os_mapping_handle,
        void* os_file_handle,
        int posix_fd,
        std::string backing_file_path
    ) :
        descriptor_(std::move(descriptor)),
        owner_session_id_(std::move(owner_session_id)),
        base_ptr_(base_ptr),
        map_capacity_(map_capacity),
#ifdef _WIN32
        os_mapping_handle_(os_mapping_handle),
        os_file_handle_(os_file_handle),
#else
        posix_fd_(posix_fd),
#endif
        backing_file_path_(std::move(backing_file_path))
    {
#ifdef _WIN32
        (void)posix_fd;
#else
        (void)os_mapping_handle;
        (void)os_file_handle;
#endif
    }

    /// @brief Disposes the lease, releasing the initial ownership reference.
    MemoryLease::~MemoryLease()
    {
        dispose();
    }

    /// @brief Acquires a scoped reference pin keeping the mapping valid against concurrent dispose().
    /// @return Active LeasePin holding one reference count on this lease.
    /// @throws SharedMemoryException If the lease is already disposed.
    MemoryLease::LeasePin MemoryLease::pin()
    {
        if (!try_add_ref())
        {
            throw SharedMemoryException("Shared-memory lease '" + descriptor_.lease_id + "' is already disposed.");
        }
        return LeasePin(this);
    }

    /// @brief Flushes modified shared-memory pages back to the OS mapping.
    /// @throws SharedMemoryException If the lease is already disposed.
    void MemoryLease::flush()
    {
        if (!try_add_ref())
        {
            throw SharedMemoryException("Shared-memory lease '" + descriptor_.lease_id + "' is already disposed.");
        }

        // Hold a ref across FlushViewOfFile/msync so a concurrent dispose() cannot unmap mid-call.
        struct Guard
        {
            MemoryLease* self;

            ~Guard() { self->release_ref(); }
        } guard{this};

        if (base_ptr_ != nullptr && map_capacity_ > 0)
        {
#ifdef _WIN32
            (void)FlushViewOfFile(base_ptr_, map_capacity_);
#else
            (void)::msync(base_ptr_, map_capacity_, MS_SYNC);
#endif
        }
    }

    /// @brief Marks the lease disposed and releases the initial ownership reference once.
    void MemoryLease::dispose() noexcept
    {
        // Only the first dispose() caller drops the baseline ownership ref created at ref_count_ == 1.
        if (disposed_.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        std::function<void()> cb;
        cb.swap(on_disposed_);
        release_ref();
        if (cb)
        {
            try
            {
                cb();
            }
            catch (...)
            {
            }
        }
    }

    /// @brief Atomically increments @c ref_count_ unless disposal has already begun.
    /// @return True if a pin reference was acquired; false if the lease is disposed.
    bool MemoryLease::try_add_ref() noexcept
    {
        while (true)
        {
            if (disposed_.load(std::memory_order_acquire))
            {
                return false;
            }
            int cur = ref_count_.load(std::memory_order_acquire);
            if (cur <= 0)
            {
                return false;
            }
            if (ref_count_.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel))
            {
                // Re-check disposed_ after winning the CAS to close the race with dispose().
                if (disposed_.load(std::memory_order_acquire))
                {
                    release_ref();
                    return false;
                }
                return true;
            }
        }
    }

    /// @brief Decrements @c ref_count_ and unmaps/closes/unlinks OS resources on the final release.
    void MemoryLease::release_ref() noexcept
    {
        if (ref_count_.fetch_sub(1, std::memory_order_acq_rel) != 1)
        {
            return;
        }

#ifdef _WIN32
        // Tear down view -> section handle -> file handle -> backing file in reverse creation order.
        if (base_ptr_ != nullptr)
        {
            (void)UnmapViewOfFile(base_ptr_);
            base_ptr_ = nullptr;
        }
        if (os_mapping_handle_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(os_mapping_handle_));
            os_mapping_handle_ = nullptr;
        }
        if (os_file_handle_ != nullptr && os_file_handle_ != INVALID_HANDLE_VALUE)
        {
            CloseHandle(static_cast<HANDLE>(os_file_handle_));
            os_file_handle_ = nullptr;
        }
        if (!backing_file_path_.empty())
        {
            try
            {
                std::error_code ec;
                std::filesystem::remove(internal::path_from_utf8(backing_file_path_), ec);
            }
            catch (...)
            {
                // Ignore path conversion errors during best-effort teardown.
            }
        }
#else
        if (base_ptr_ != nullptr && map_capacity_ > 0)
        {
            (void)::munmap(base_ptr_, map_capacity_);
            base_ptr_ = nullptr;
        }
        if (posix_fd_ >= 0)
        {
            ::close(posix_fd_);
            posix_fd_ = -1;
        }
        if (!backing_file_path_.empty())
        {
            (void)::unlink(backing_file_path_.c_str());
        }
#endif
    }

    /// @brief Sets @p session_id as the ambient lease owner on the current thread.
    /// @param[in] session_id RPC session identifier to associate with allocations in this scope.
    SharedMemoryArena::ScopedSessionOwner::ScopedSessionOwner(std::string_view session_id) :
        previous_(g_ambient_owner_session_id)
    {
        g_ambient_owner_session_id = std::string(session_id);
    }

    /// @brief Restores the previous thread-local ambient session ID.
    SharedMemoryArena::ScopedSessionOwner::~ScopedSessionOwner()
    {
        g_ambient_owner_session_id = std::move(previous_);
    }

    /// @brief Returns the calling thread's ambient RPC session ID if a scope is active.
    /// @return Copy of the active ambient session identifier, or @c std::nullopt.
    std::optional<std::string> SharedMemoryArena::current_ambient_session_id()
    {
        return g_ambient_owner_session_id;
    }

    /// @brief Constructs a shared-memory arena and prepares its backing directory.
    /// @param[in] backing_directory Optional custom backing directory; empty selects platform defaults.
    /// @param[in] prefer_windows_named_mappings When true on Windows, prefer Local\\ named sections.
    /// @param[in] max_bytes_per_session Maximum active shared-memory bytes allowed per session (0 disables).
    /// @param[in] max_total_bytes Maximum active shared-memory bytes allowed across the arena (0 disables).
    /// @param[in] on_quota_exceeded Optional callback invoked when an allocation exceeds a quota.
    /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
    SharedMemoryArena::SharedMemoryArena(
        const std::string& backing_directory,
        bool prefer_windows_named_mappings,
        std::size_t max_bytes_per_session,
        std::size_t max_total_bytes,
        std::function<void(const std::string&, const std::optional<std::string>&)> on_quota_exceeded,
        const std::optional<std::string>& xdg_runtime_dir_override
    ) :
        prefer_windows_named_mappings_(prefer_windows_named_mappings),
        max_bytes_per_session_(max_bytes_per_session),
        max_total_bytes_(max_total_bytes),
        on_quota_exceeded_(std::move(on_quota_exceeded)),
        backing_directory_(resolve_backing_directory(backing_directory, xdg_runtime_dir_override)),
        state_(std::make_shared<ArenaState>())
    {
#ifdef _WIN32
        std::filesystem::create_directories(internal::path_from_utf8(backing_directory_));
#else
        // Preserve caller-supplied pre-existing directories; harden newly created or default directories to 0700.
        const bool use_existing_custom = !backing_directory.empty() && std::filesystem::exists(backing_directory_);
        if (!use_existing_custom)
        {
            internal::ensure_secure_directory(backing_directory_);
        }
#endif
    }

    /// @brief Disposes the arena and all still-active shared-memory leases.
    SharedMemoryArena::~SharedMemoryArena()
    {
        dispose();
    }

    /// @brief Returns the number of currently registered active leases.
    /// @return Active lease count protected by @c state_->mutex.
    std::size_t SharedMemoryArena::active_lease_count() const
    {
        std::scoped_lock lock(state_->mutex);
        return state_->leases.size();
    }

    /// @brief Returns the total active shared-memory payload bytes tracked by this arena.
    /// @return Sum of logical byte lengths across active leases.
    std::size_t SharedMemoryArena::total_allocated_bytes() const
    {
        std::scoped_lock lock(state_->mutex);
        return state_->total_allocated_bytes;
    }

    /// @brief Reserves quota bytes for an upcoming allocation, throwing on overflow or limit breach.
    /// @param[in] byte_length Payload byte size requested.
    /// @param[in] owner_session_id Optional session ID charged for the allocation.
    void SharedMemoryArena::reserve_quota(std::size_t byte_length, const std::optional<std::string>& owner_session_id)
    {
        if (byte_length == 0)
        {
            return;
        }
        std::string quota_msg;
        {
            std::scoped_lock lock(state_->mutex);
            if (max_total_bytes_ > 0
                && (byte_length > max_total_bytes_ || state_->total_allocated_bytes > max_total_bytes_ - byte_length))
            {
                quota_msg = "Shared-memory allocation of " + std::to_string(byte_length)
                    + " bytes would exceed host quota (" + std::to_string(state_->total_allocated_bytes) + "/"
                    + std::to_string(max_total_bytes_) + " bytes used).";
            }
            else if (owner_session_id.has_value())
            {
                std::size_t used = 0;
                if (auto it = state_->session_allocated_bytes.find(*owner_session_id);
                    it != state_->session_allocated_bytes.end())
                {
                    used = it->second;
                }
                if (max_bytes_per_session_ > 0
                    && (byte_length > max_bytes_per_session_ || used > max_bytes_per_session_ - byte_length))
                {
                    quota_msg = "Shared-memory allocation of " + std::to_string(byte_length)
                        + " bytes would exceed per-session quota (" + std::to_string(used) + "/"
                        + std::to_string(max_bytes_per_session_) + " bytes used for session '" + *owner_session_id
                        + "').";
                }
                else
                {
                    state_->total_allocated_bytes += byte_length;
                    state_->session_allocated_bytes[*owner_session_id] = used + byte_length;
                }
            }
            else
            {
                state_->total_allocated_bytes += byte_length;
            }
        }
        if (!quota_msg.empty())
        {
            if (on_quota_exceeded_)
            {
                try
                {
                    on_quota_exceeded_(quota_msg, owner_session_id);
                }
                catch (...)
                {
                }
            }
            throw SharedMemoryException(quota_msg);
        }
    }

    /// @brief Returns previously reserved quota bytes for a released or failed allocation.
    /// @param[in] byte_length Payload byte size to credit back.
    /// @param[in] owner_session_id Optional session ID associated with the lease.
    void SharedMemoryArena::ArenaState::release_quota_unlocked(
        std::size_t byte_length, const std::optional<std::string>& owner_session_id
    ) noexcept
    {
        if (byte_length == 0)
        {
            return;
        }
        total_allocated_bytes = total_allocated_bytes >= byte_length ? (total_allocated_bytes - byte_length) : 0;
        if (owner_session_id.has_value())
        {
            auto it = session_allocated_bytes.find(*owner_session_id);
            if (it != session_allocated_bytes.end())
            {
                if (it->second <= byte_length)
                {
                    session_allocated_bytes.erase(it);
                }
                else
                {
                    it->second -= byte_length;
                }
            }
        }
    }

    /// @brief Chooses the backing directory for file-backed shared-memory tensors.
    /// @param[in] custom_dir Caller-specified directory, or empty to use platform defaults.
    /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
    /// @return Resolved UTF-8 directory path.
    std::string SharedMemoryArena::resolve_backing_directory(
        std::string_view custom_dir, const std::optional<std::string>& xdg_runtime_dir_override
    )
    {
        if (!custom_dir.empty())
        {
            return std::string(custom_dir);
        }
#ifdef __linux__
        (void)xdg_runtime_dir_override;
        if (std::filesystem::exists("/dev/shm"))
        {
            return "/dev/shm/vivarium-" + internal::current_username();
        }
#endif
#ifndef _WIN32
        const std::string xdg = xdg_runtime_dir_override.has_value() ? *xdg_runtime_dir_override
                                                                     : internal::get_env_utf8("XDG_RUNTIME_DIR");
        if (!xdg.empty() && std::filesystem::exists(xdg) && !std::filesystem::is_symlink(xdg))
        {
            return internal::path_to_utf8(std::filesystem::path(xdg) / "vivarium-shm");
        }
#else
        (void)xdg_runtime_dir_override;
#endif
        return internal::path_to_utf8(
            std::filesystem::temp_directory_path()
            / internal::path_from_utf8("vivarium-shm-" + internal::current_username())
        );
    }

    /// @brief Allocates a zero-initialized shared-memory tensor region and registers its lease.
    /// @param[in] dtype Element dtype name used to compute tensor byte length.
    /// @param[in] shape Tensor dimension sizes.
    /// @param[in] client_read_only Whether the client should map the region read-only.
    /// @param[in] owner_session_id Explicit owning session ID; falls back to the thread-local ambient owner.
    /// @return Shared pointer to the registered MemoryLease.
    /// @throws SharedMemoryException If the arena is disposed or any OS allocation/mapping call fails.
    std::shared_ptr<MemoryLease> SharedMemoryArena::allocate(
        std::string_view dtype,
        const std::vector<std::int32_t>& shape,
        bool client_read_only,
        std::optional<std::string> owner_session_id
    )
    {
        if (disposed_.load(std::memory_order_acquire))
        {
            throw SharedMemoryException("SharedMemoryArena is already disposed.");
        }

        // Enforce a 64-byte minimum mapping so zero-byte tensors still yield a valid OS mapping.
        const std::int64_t byte_length = TensorRef::compute_byte_length(dtype, shape);
        if (byte_length < 0
            || static_cast<std::uint64_t>(byte_length)
                > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
        {
            throw SharedMemoryException("Requested shared-memory buffer exceeds platform address space.");
        }
        const std::size_t quota_bytes = static_cast<std::size_t>(byte_length);
        std::optional<std::string> effective_owner =
            owner_session_id.has_value() ? std::move(owner_session_id) : g_ambient_owner_session_id;
        reserve_quota(quota_bytes, effective_owner);

        // Releases reserved quota if any OS mapping step throws before the lease enters leases.
        struct QuotaGuard
        {
            std::shared_ptr<ArenaState> state;
            std::size_t bytes;
            std::optional<std::string> owner;
            bool active = true;

            ~QuotaGuard()
            {
                if (active)
                {
                    std::scoped_lock lock(state->mutex);
                    state->release_quota_unlocked(bytes, owner);
                }
            }
        } quota_guard{state_, quota_bytes, effective_owner, true};

        const std::uint64_t map_capacity = static_cast<std::uint64_t>(std::max<std::int64_t>(byte_length, 64));
        const std::string lease_id = internal::random_hex_bytes(12);
        const int pid = internal::current_process_id();

        std::string map_kind;
        std::string map_path;
        std::string backing_file;
        void* base_ptr = nullptr;
        void* mapping_handle = nullptr;
        void* file_handle = nullptr;
        int posix_fd = -1;

#ifdef _WIN32
        if (prefer_windows_named_mappings_)
        {
            map_kind = std::string(TensorRef::kind_windows_named);
            map_path = "Local\\vivarium_shm_" + std::to_string(pid) + "_" + lease_id;
            const std::wstring wide_name = internal::utf8_to_wide(map_path);
            // Restrict the named section DACL to the current user SID to block cross-user mapping.
            internal::CurrentUserSecurityAttributes sa;
            const DWORD hi = static_cast<DWORD>(map_capacity >> 32);
            const DWORD lo = static_cast<DWORD>(map_capacity & 0xFFFFFFFFULL);
            HANDLE hmap = CreateFileMappingW(INVALID_HANDLE_VALUE, sa.get(), PAGE_READWRITE, hi, lo, wide_name.c_str());
            if (hmap == nullptr)
            {
                throw SharedMemoryException("CreateFileMappingW failed with error " + std::to_string(GetLastError()));
            }
            if (GetLastError() == ERROR_ALREADY_EXISTS)
            {
                CloseHandle(hmap);
                throw SharedMemoryException("Shared-memory mapping name collision.");
            }
            void* view = MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(map_capacity));
            if (view == nullptr)
            {
                const DWORD err = GetLastError();
                CloseHandle(hmap);
                throw SharedMemoryException("MapViewOfFile failed with error " + std::to_string(err));
            }
            mapping_handle = hmap;
            base_ptr = view;
        }
        else
        {
            map_kind = std::string(TensorRef::kind_file);
            const auto file_path = internal::path_from_utf8(backing_directory_)
                / internal::path_from_utf8("vivarium_shm_" + std::to_string(pid) + "_" + lease_id + ".bin");
            backing_file = internal::path_to_utf8(file_path);
            map_path = backing_file;

            // Create exclusively with FILE_SHARE_DELETE so cleanup can unlink safely after closing handles.
            internal::CurrentUserSecurityAttributes sa;
            HANDLE hfile = CreateFileW(
                file_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                sa.get(), CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr
            );
            if (hfile == INVALID_HANDLE_VALUE)
            {
                throw SharedMemoryException(
                    "CreateFileW failed for shared memory file with error " + std::to_string(GetLastError())
                );
            }
            LARGE_INTEGER size_li{};
            size_li.QuadPart = static_cast<LONGLONG>(map_capacity);
            if (!SetFilePointerEx(hfile, size_li, nullptr, FILE_BEGIN) || !SetEndOfFile(hfile))
            {
                const DWORD err = GetLastError();
                CloseHandle(hfile);
                std::error_code ec;
                std::filesystem::remove(file_path, ec);
                throw SharedMemoryException("Failed to size shared-memory file: " + std::to_string(err));
            }
            const DWORD hi = static_cast<DWORD>(map_capacity >> 32);
            const DWORD lo = static_cast<DWORD>(map_capacity & 0xFFFFFFFFULL);
            HANDLE hmap = CreateFileMappingW(hfile, nullptr, PAGE_READWRITE, hi, lo, nullptr);
            if (hmap == nullptr)
            {
                const DWORD err = GetLastError();
                CloseHandle(hfile);
                std::error_code ec;
                std::filesystem::remove(file_path, ec);
                throw SharedMemoryException("CreateFileMappingW (file) failed: " + std::to_string(err));
            }
            void* view = MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(map_capacity));
            if (view == nullptr)
            {
                const DWORD err = GetLastError();
                CloseHandle(hmap);
                CloseHandle(hfile);
                std::error_code ec;
                std::filesystem::remove(file_path, ec);
                throw SharedMemoryException("MapViewOfFile (file) failed: " + std::to_string(err));
            }
            file_handle = hfile;
            mapping_handle = hmap;
            base_ptr = view;
        }
#else
        (void)prefer_windows_named_mappings_;
        map_kind = std::string(TensorRef::kind_file);
        const auto file_path = std::filesystem::path(backing_directory_)
            / ("vivarium_shm_" + std::to_string(pid) + "_" + lease_id + ".bin");
        backing_file = file_path.string();
        map_path = backing_file;

        // Open exclusively with mode 0600 and O_CLOEXEC so child processes cannot inherit the fd.
        const int fd = ::open(backing_file.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0)
        {
            throw SharedMemoryException(std::string("Failed to create shared-memory file: ") + std::strerror(errno));
        }
        if (::ftruncate(fd, static_cast<off_t>(map_capacity)) != 0)
        {
            const int err = errno;
            ::close(fd);
            (void)::unlink(backing_file.c_str());
            throw SharedMemoryException(std::string("ftruncate failed for shared-memory file: ") + std::strerror(err));
        }
        void* view = ::mmap(nullptr, static_cast<std::size_t>(map_capacity), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (view == MAP_FAILED)
        {
            const int err = errno;
            ::close(fd);
            (void)::unlink(backing_file.c_str());
            throw SharedMemoryException(std::string("mmap failed: ") + std::strerror(err));
        }
        posix_fd = fd;
        base_ptr = view;
#endif

        TensorRef descriptor{
            lease_id, std::move(map_kind), std::move(map_path), 0, byte_length, std::string(dtype), shape,
            client_read_only
        };

        auto lease = std::shared_ptr<MemoryLease>(new MemoryLease(
            std::move(descriptor), std::move(effective_owner), base_ptr, static_cast<std::size_t>(map_capacity),
            mapping_handle, file_handle, posix_fd, std::move(backing_file)
        ));
        // Reclaim arena entry and quota when callers dispose a lease directly without arena.release().
        lease->on_disposed_ = [weak_state = std::weak_ptr<ArenaState>(state_), id = lease_id]() noexcept
        {
            auto locked = weak_state.lock();
            if (!locked)
            {
                return;
            }
            std::shared_ptr<MemoryLease> removed;
            {
                std::scoped_lock lock(locked->mutex);
                auto it = locked->leases.find(id);
                if (it == locked->leases.end())
                {
                    return;
                }
                removed = std::move(it->second);
                locked->leases.erase(it);
                locked->release_quota_unlocked(
                    static_cast<std::size_t>(removed->descriptor().byte_length), removed->owner_session_id()
                );
            }
        };

        {
            // Re-check disposed_ under mutex so an allocation racing with dispose() cannot leak into leases.
            std::scoped_lock lock(state_->mutex);
            if (disposed_.load(std::memory_order_acquire))
            {
                lease->on_disposed_ = nullptr;
                lease->dispose();
                throw SharedMemoryException("SharedMemoryArena is already disposed.");
            }
            state_->leases.emplace(lease_id, lease);
            quota_guard.active = false;
        }
        return lease;
    }

    /// @brief Looks up an active lease by ID without taking ownership away from the arena.
    /// @param[in] lease_id Lease identifier to look up.
    /// @return Shared pointer to the lease, or nullptr if not found.
    std::shared_ptr<MemoryLease> SharedMemoryArena::try_get_lease(std::string_view lease_id) const
    {
        std::scoped_lock lock(state_->mutex);
        auto it = state_->leases.find(std::string(lease_id));
        return it != state_->leases.end() ? it->second : nullptr;
    }

    /// @brief Unregisters and disposes the lease identified by @p lease_id.
    /// @param[in] lease_id Lease identifier to release.
    /// @return True if the lease existed and was disposed; false if unknown.
    bool SharedMemoryArena::release(std::string_view lease_id)
    {
        std::shared_ptr<MemoryLease> removed;
        {
            std::scoped_lock lock(state_->mutex);
            auto it = state_->leases.find(std::string(lease_id));
            if (it == state_->leases.end())
            {
                return false;
            }
            removed = std::move(it->second);
            state_->leases.erase(it);
            state_->release_quota_unlocked(
                static_cast<std::size_t>(removed->descriptor().byte_length), removed->owner_session_id()
            );
        }
        // Dispose outside mutex so unmap/unlink I/O never stalls unrelated lease lookups.
        removed->dispose();
        return true;
    }

    /// @brief Releases @p lease_id only if it is unowned or owned by @p session_id.
    /// @param[in] lease_id Lease identifier to release (must be non-empty).
    /// @param[in] session_id Caller session identifier (must be non-empty).
    /// @return True if the lease existed and was released; false if unknown.
    /// @throws InvalidParamsException If @p lease_id or @p session_id is empty.
    /// @throws SharedMemoryException If @p lease_id belongs to a different session.
    bool SharedMemoryArena::release_for_session(std::string_view lease_id, std::string_view session_id)
    {
        if (lease_id.empty())
        {
            throw InvalidParamsException("leaseId must not be empty.");
        }
        if (session_id.empty())
        {
            throw InvalidParamsException("session_id must not be empty.");
        }

        std::shared_ptr<MemoryLease> removed;
        {
            std::scoped_lock lock(state_->mutex);
            auto it = state_->leases.find(std::string(lease_id));
            if (it == state_->leases.end())
            {
                return false;
            }
            if (it->second->owner_session_id().has_value() && *it->second->owner_session_id() != session_id)
            {
                throw SharedMemoryException(
                    "Shared-memory lease '" + std::string(lease_id) + "' is owned by another session."
                );
            }
            removed = std::move(it->second);
            state_->leases.erase(it);
            state_->release_quota_unlocked(
                static_cast<std::size_t>(removed->descriptor().byte_length), removed->owner_session_id()
            );
        }
        removed->dispose();
        return true;
    }

    /// @brief Releases every active lease bound to @p session_id.
    /// @param[in] session_id Disconnecting RPC session identifier.
    /// @return Number of leases removed and disposed.
    std::size_t SharedMemoryArena::release_session_leases(std::string_view session_id)
    {
        std::vector<std::shared_ptr<MemoryLease>> to_dispose;
        {
            std::scoped_lock lock(state_->mutex);
            for (auto it = state_->leases.begin(); it != state_->leases.end();)
            {
                if (it->second->owner_session_id().has_value() && *it->second->owner_session_id() == session_id)
                {
                    state_->release_quota_unlocked(
                        static_cast<std::size_t>(it->second->descriptor().byte_length), it->second->owner_session_id()
                    );
                    to_dispose.push_back(std::move(it->second));
                    it = state_->leases.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        for (auto& lease : to_dispose)
        {
            lease->dispose();
        }
        return to_dispose.size();
    }

    /// @brief Marks the arena disposed and disposes all remaining active leases outside the lock.
    void SharedMemoryArena::dispose() noexcept
    {
        if (disposed_.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        try
        {
            std::vector<std::shared_ptr<MemoryLease>> to_dispose;
            {
                std::scoped_lock lock(state_->mutex);
                to_dispose.reserve(state_->leases.size());
                for (auto& [_, lease] : state_->leases)
                {
                    to_dispose.push_back(std::move(lease));
                }
                state_->leases.clear();
                state_->total_allocated_bytes = 0;
                state_->session_allocated_bytes.clear();
            }
            for (auto& lease : to_dispose)
            {
                lease->dispose();
            }
        }
        catch (...)
        {
            // Swallow unexpected allocation/lock errors during noexcept arena teardown.
        }
    }

}  // namespace vivarium
