#include "vivarium/shared_memory.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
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

        thread_local std::optional<std::string> g_ambient_owner_session_id;

    }  // namespace

    MemoryLease::LeasePin::~LeasePin()
    {
        if (lease_ != nullptr)
        {
            lease_->release_ref();
            lease_ = nullptr;
        }
    }

    MemoryLease::LeasePin::LeasePin(LeasePin&& other) noexcept : lease_(other.lease_)
    {
        other.lease_ = nullptr;
    }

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

    void* MemoryLease::LeasePin::data() const
    {
        if (lease_ == nullptr)
        {
            throw SharedMemoryException("LeasePin is already released.");
        }
        return lease_->base_ptr_;
    }

    std::size_t MemoryLease::LeasePin::size_bytes() const
    {
        if (lease_ == nullptr)
        {
            throw SharedMemoryException("LeasePin is already released.");
        }
        return static_cast<std::size_t>(lease_->descriptor_.byte_length);
    }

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

    MemoryLease::~MemoryLease()
    {
        dispose();
    }

    MemoryLease::LeasePin MemoryLease::pin()
    {
        if (!try_add_ref())
        {
            throw SharedMemoryException("Shared-memory lease '" + descriptor_.lease_id + "' is already disposed.");
        }
        return LeasePin(this);
    }

    void MemoryLease::flush()
    {
        if (!try_add_ref())
        {
            throw SharedMemoryException("Shared-memory lease '" + descriptor_.lease_id + "' is already disposed.");
        }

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

    void MemoryLease::dispose() noexcept
    {
        if (disposed_.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        release_ref();
    }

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
                if (disposed_.load(std::memory_order_acquire))
                {
                    release_ref();
                    return false;
                }
                return true;
            }
        }
    }

    void MemoryLease::release_ref() noexcept
    {
        if (ref_count_.fetch_sub(1, std::memory_order_acq_rel) != 1)
        {
            return;
        }

#ifdef _WIN32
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

    SharedMemoryArena::ScopedSessionOwner::ScopedSessionOwner(std::string_view session_id) :
        previous_(g_ambient_owner_session_id)
    {
        g_ambient_owner_session_id = std::string(session_id);
    }

    SharedMemoryArena::ScopedSessionOwner::~ScopedSessionOwner()
    {
        g_ambient_owner_session_id = std::move(previous_);
    }

    SharedMemoryArena::SharedMemoryArena(const std::string& backing_directory, bool prefer_windows_named_mappings) :
        prefer_windows_named_mappings_(prefer_windows_named_mappings),
        backing_directory_(resolve_backing_directory(backing_directory))
    {
#ifdef _WIN32
        std::filesystem::create_directories(internal::path_from_utf8(backing_directory_));
#else
        const bool use_existing_custom = !backing_directory.empty() && std::filesystem::exists(backing_directory_);
        if (!use_existing_custom)
        {
            internal::ensure_secure_directory(backing_directory_);
        }
#endif
    }

    SharedMemoryArena::~SharedMemoryArena()
    {
        dispose();
    }

    std::size_t SharedMemoryArena::active_lease_count() const
    {
        std::scoped_lock lock(mutex_);
        return leases_.size();
    }

    std::string SharedMemoryArena::resolve_backing_directory(std::string_view custom_dir)
    {
        if (!custom_dir.empty())
        {
            return std::string(custom_dir);
        }
#ifdef __linux__
        if (std::filesystem::exists("/dev/shm"))
        {
            return "/dev/shm/vivarium-" + internal::current_username();
        }
#endif
#ifndef _WIN32
        std::string xdg = internal::get_env_utf8("XDG_RUNTIME_DIR");
        if (!xdg.empty() && std::filesystem::exists(xdg))
        {
            return internal::path_to_utf8(std::filesystem::path(xdg) / "vivarium-shm");
        }
#endif
        return internal::path_to_utf8(
            std::filesystem::temp_directory_path()
            / internal::path_from_utf8("vivarium-shm-" + internal::current_username())
        );
    }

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

        const std::int64_t byte_length = TensorRef::compute_byte_length(dtype, shape);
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

        std::optional<std::string> effective_owner =
            owner_session_id.has_value() ? std::move(owner_session_id) : g_ambient_owner_session_id;

        auto lease = std::shared_ptr<MemoryLease>(new MemoryLease(
            std::move(descriptor), std::move(effective_owner), base_ptr, static_cast<std::size_t>(map_capacity),
            mapping_handle, file_handle, posix_fd, std::move(backing_file)
        ));

        {
            std::scoped_lock lock(mutex_);
            if (disposed_.load(std::memory_order_acquire))
            {
                lease->dispose();
                throw SharedMemoryException("SharedMemoryArena is already disposed.");
            }
            leases_.emplace(lease_id, lease);
        }
        return lease;
    }

    std::shared_ptr<MemoryLease> SharedMemoryArena::try_get_lease(std::string_view lease_id) const
    {
        std::scoped_lock lock(mutex_);
        auto it = leases_.find(std::string(lease_id));
        return it != leases_.end() ? it->second : nullptr;
    }

    bool SharedMemoryArena::release(std::string_view lease_id)
    {
        std::shared_ptr<MemoryLease> removed;
        {
            std::scoped_lock lock(mutex_);
            auto it = leases_.find(std::string(lease_id));
            if (it == leases_.end())
            {
                return false;
            }
            removed = std::move(it->second);
            leases_.erase(it);
        }
        removed->dispose();
        return true;
    }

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
            std::scoped_lock lock(mutex_);
            auto it = leases_.find(std::string(lease_id));
            if (it == leases_.end())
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
            leases_.erase(it);
        }
        removed->dispose();
        return true;
    }

    std::size_t SharedMemoryArena::release_session_leases(std::string_view session_id)
    {
        std::vector<std::shared_ptr<MemoryLease>> to_dispose;
        {
            std::scoped_lock lock(mutex_);
            for (auto it = leases_.begin(); it != leases_.end();)
            {
                if (it->second->owner_session_id().has_value() && *it->second->owner_session_id() == session_id)
                {
                    to_dispose.push_back(std::move(it->second));
                    it = leases_.erase(it);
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
                std::scoped_lock lock(mutex_);
                to_dispose.reserve(leases_.size());
                for (auto& [_, lease] : leases_)
                {
                    to_dispose.push_back(std::move(lease));
                }
                leases_.clear();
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
