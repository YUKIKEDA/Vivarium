/// @file platform_security.cpp
/// @brief Implementation of constant-time token comparison and platform-specific security utilities.
/// @details Implements Win32 current-user DACL construction and POSIX symlink-safe 0700 directory
///          hardening, username resolution, and executable path lookup.
#include "platform_security.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>

#include "utf8_path.hpp"

#ifdef _WIN32
#    include <sddl.h>
#else
#    include <climits>
#    include <fcntl.h>
#    include <pwd.h>
#    include <sys/stat.h>
#    include <unistd.h>
#    ifdef __APPLE__
#        include <mach-o/dyld.h>
#    endif
#endif

namespace vivarium::internal
{

    /// @brief Compares two authentication tokens in constant time.
    /// @param[in] expected Expected secret token.
    /// @param[in] actual Caller-supplied candidate token.
    /// @return True if both tokens are non-empty and identical.
    bool constant_time_token_equals(std::string_view expected, std::string_view actual) noexcept
    {
        if (expected.empty() || actual.empty())
        {
            return false;
        }
        // Fold length mismatch and every byte XOR across max(len) into a volatile accumulator
        // so the loop does not short-circuit on the first differing byte.
        const std::size_t max_len = expected.size() > actual.size() ? expected.size() : actual.size();
        volatile unsigned char diff = static_cast<unsigned char>(expected.size() != actual.size() ? 1 : 0);
        for (std::size_t i = 0; i < max_len; ++i)
        {
            const unsigned char a = i < expected.size() ? static_cast<unsigned char>(expected[i]) : 0;
            const unsigned char b = i < actual.size() ? static_cast<unsigned char>(actual[i]) : 0;
            diff = static_cast<unsigned char>(diff | static_cast<unsigned char>(a ^ b));
        }
        return diff == 0;
    }

    /// @brief Resolves the current OS username as UTF-8.
    /// @return Username string or a fallback label if lookup fails.
    std::string current_username()
    {
#ifdef _WIN32
        std::string user = get_env_utf8("USERNAME");
        return user.empty() ? std::string("user") : user;
#else
        std::string user = get_env_utf8("USER");
        if (!user.empty())
        {
            return user;
        }
        // Fall back to thread-safe passwd lookup by effective UID when USER is unset.
        struct passwd pwd{};
        struct passwd* result = nullptr;
        long buf_size = ::sysconf(_SC_GETPW_R_SIZE_MAX);
        if (buf_size <= 0)
        {
            buf_size = 16384;
        }
        std::vector<char> buf(static_cast<std::size_t>(buf_size));
        if (::getpwuid_r(::geteuid(), &pwd, buf.data(), buf.size(), &result) == 0 && result != nullptr
            && result->pw_name != nullptr)
        {
            return std::string(result->pw_name);
        }
        return "uid-" + std::to_string(::geteuid());
#endif
    }

    /// @brief Resolves the directory containing the currently running executable.
    /// @return UTF-8 parent directory path, or the current working directory if resolution fails.
    std::string current_executable_directory()
    {
#ifdef _WIN32
        // Double the UTF-16 buffer whenever GetModuleFileNameW fills it without terminating.
        std::wstring buf(MAX_PATH, L'\0');
        while (true)
        {
            const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
            if (len == 0)
            {
                return path_to_utf8(std::filesystem::current_path());
            }
            if (len < buf.size())
            {
                buf.resize(static_cast<std::size_t>(len));
                return path_to_utf8(std::filesystem::path(buf).parent_path());
            }
            buf.resize(buf.size() * 2);
        }
#elif defined(__APPLE__)
        uint32_t size = 0;
        (void)::_NSGetExecutablePath(nullptr, &size);
        std::string buf(size, '\0');
        if (::_NSGetExecutablePath(buf.data(), &size) != 0)
        {
            return path_to_utf8(std::filesystem::current_path());
        }
        std::error_code ec;
        auto resolved = std::filesystem::canonical(buf.c_str(), ec);
        if (!ec)
        {
            return path_to_utf8(resolved.parent_path());
        }
        return path_to_utf8(std::filesystem::path(buf.c_str()).parent_path());
#else
        std::vector<char> buf(PATH_MAX);
        const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
        if (n <= 0)
        {
            return path_to_utf8(std::filesystem::current_path());
        }
        buf[static_cast<std::size_t>(n)] = '\0';
        return path_to_utf8(std::filesystem::path(buf.data()).parent_path());
#endif
    }

#ifdef _WIN32
    /// @brief Builds SECURITY_ATTRIBUTES granting GENERIC_ALL exclusively to the current user SID.
    /// @throws std::runtime_error If token query, ACL construction, or descriptor initialization fails.
    CurrentUserSecurityAttributes::CurrentUserSecurityAttributes()
    {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        {
            throw std::runtime_error("OpenProcessToken failed with error " + std::to_string(GetLastError()));
        }

        // First call determines the required buffer size for TOKEN_USER plus the variable-length SID.
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        if (needed == 0)
        {
            const DWORD err = GetLastError();
            CloseHandle(token);
            throw std::runtime_error("GetTokenInformation sizing failed with error " + std::to_string(err));
        }

        token_user_buf_.resize(needed);
        if (!GetTokenInformation(token, TokenUser, token_user_buf_.data(), needed, &needed))
        {
            const DWORD err = GetLastError();
            CloseHandle(token);
            throw std::runtime_error("GetTokenInformation failed with error " + std::to_string(err));
        }
        // Close the process token handle immediately; token_user_buf_ now owns the copied SID bytes.
        CloseHandle(token);

        PSID user_sid = reinterpret_cast<TOKEN_USER*>(token_user_buf_.data())->User.Sid;
        // ACCESS_ALLOWED_ACE includes the first DWORD of SidStart, so subtract sizeof(DWORD).
        const DWORD acl_size =
            static_cast<DWORD>(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + GetLengthSid(user_sid));
        acl_buf_.resize(acl_size);
        PACL acl = reinterpret_cast<PACL>(acl_buf_.data());

        if (!InitializeAcl(acl, acl_size, ACL_REVISION))
        {
            throw std::runtime_error("InitializeAcl failed with error " + std::to_string(GetLastError()));
        }
        if (!AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, user_sid))
        {
            throw std::runtime_error("AddAccessAllowedAce failed with error " + std::to_string(GetLastError()));
        }
        if (!InitializeSecurityDescriptor(&sd_, SECURITY_DESCRIPTOR_REVISION))
        {
            throw std::runtime_error(
                "InitializeSecurityDescriptor failed with error " + std::to_string(GetLastError())
            );
        }
        if (!SetSecurityDescriptorDacl(&sd_, TRUE, acl, FALSE))
        {
            throw std::runtime_error("SetSecurityDescriptorDacl failed with error " + std::to_string(GetLastError()));
        }

        sa_.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa_.lpSecurityDescriptor = &sd_;
        sa_.bInheritHandle = FALSE;
    }
#else
    namespace
    {

        /// @brief Removes trailing '/' characters from @p p while preserving a root "/".
        /// @param[in] p Input POSIX path.
        /// @return Path copy without redundant trailing slashes.
        std::string trim_trailing_slashes(std::string_view p)
        {
            std::string s(p);
            while (s.size() > 1 && s.back() == '/')
            {
                s.pop_back();
            }
            return s;
        }

        /// @brief Recursively creates missing ancestor directories for @p path with mode 0700.
        /// @param[in] path Child directory path whose parents should exist.
        /// @throws std::runtime_error If mkdir() fails with an error other than EEXIST.
        void create_parent_dirs_0700(const std::string& path)
        {
            const std::filesystem::path fs_path(path);
            const std::filesystem::path parent = fs_path.parent_path();
            if (parent.empty() || parent == fs_path)
            {
                return;
            }
            struct stat st{};
            if (::lstat(parent.c_str(), &st) == 0)
            {
                return;
            }
            create_parent_dirs_0700(parent.string());
            if (::mkdir(parent.c_str(), 0700) != 0 && errno != EEXIST)
            {
                throw std::runtime_error(
                    "Failed to create parent directory '" + parent.string() + "': " + std::strerror(errno)
                );
            }
        }

    }  // namespace

    /// @brief Creates and verifies a private directory owned by geteuid() with mode 0700.
    /// @param[in] path Filesystem directory path to validate or create.
    /// @throws std::invalid_argument If @p path is empty.
    /// @throws std::runtime_error If symlink, type, owner, creation, or mode checks fail.
    void ensure_secure_directory(std::string_view path)
    {
        if (path.empty())
        {
            throw std::invalid_argument("Private directory path must not be empty.");
        }
        const std::string normalized = trim_trailing_slashes(path);

        // Check via lstat before creation so a pre-existing symlink is never traversed.
        struct stat st{};
        if (::lstat(normalized.c_str(), &st) == 0 && S_ISLNK(st.st_mode))
        {
            throw SecurityViolationException(
                "Refusing to use symbolic link '" + normalized + "' as a Vivarium private directory."
            );
        }

        create_parent_dirs_0700(normalized);

        if (::mkdir(normalized.c_str(), 0700) != 0 && errno != EEXIST)
        {
            throw std::runtime_error(
                "Failed to create Vivarium private directory '" + normalized + "': " + std::strerror(errno)
            );
        }

        // Open with O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC and verify/fchmod the fd to avoid lstat->chmod TOCTOU.
        const int dir_fd = ::open(normalized.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir_fd < 0)
        {
            const int open_err = errno;
            if (open_err == ELOOP)
            {
                throw SecurityViolationException(
                    "Refusing to use symbolic link '" + normalized + "' as a Vivarium private directory."
                );
            }
            if (open_err == ENOTDIR)
            {
                if (::lstat(normalized.c_str(), &st) == 0 && S_ISLNK(st.st_mode))
                {
                    throw SecurityViolationException(
                        "Refusing to use symbolic link '" + normalized + "' as a Vivarium private directory."
                    );
                }
                throw SecurityViolationException("Expected '" + normalized + "' to be a directory.");
            }
            throw std::runtime_error(
                "open failed for Vivarium private directory '" + normalized + "': " + std::strerror(open_err)
            );
        }

        struct FdGuard
        {
            int fd;

            ~FdGuard() noexcept
            {
                if (fd >= 0)
                {
                    ::close(fd);
                }
            }
        } fd_guard{dir_fd};

        if (::fstat(dir_fd, &st) != 0)
        {
            throw std::runtime_error(
                "fstat failed for Vivarium private directory '" + normalized + "': " + std::strerror(errno)
            );
        }
        if (!S_ISDIR(st.st_mode))
        {
            throw SecurityViolationException("Expected '" + normalized + "' to be a directory.");
        }
        const uid_t euid = ::geteuid();
        if (st.st_uid != euid)
        {
            throw SecurityViolationException(
                "Vivarium directory '" + normalized + "' is owned by UID " + std::to_string(st.st_uid)
                + ", expected effective UID " + std::to_string(euid) + "."
            );
        }

        // Explicitly clear any group/other bits via fchmod regardless of umask, then confirm 0700 took effect.
        if ((st.st_mode & static_cast<mode_t>(0777U)) != static_cast<mode_t>(0700U))
        {
            if (::fchmod(dir_fd, 0700) != 0)
            {
                throw std::runtime_error(
                    "fchmod(0700) failed for Vivarium directory '" + normalized + "': " + std::strerror(errno)
                );
            }
            if (::fstat(dir_fd, &st) != 0 || (st.st_mode & static_cast<mode_t>(0777U)) != static_cast<mode_t>(0700U))
            {
                throw SecurityViolationException(
                    "Vivarium directory '" + normalized + "' has insecure permissions; expected 0700."
                );
            }
        }
    }

    /// @brief Creates and hardens each owned child directory segment under @p parent_dir.
    /// @param[in] parent_dir Pre-existing base directory path.
    /// @param[in] owned_segments Relative path entries to split and validate sequentially.
    /// @throws std::invalid_argument If @p parent_dir is empty.
    /// @throws std::runtime_error If any segment fails ensure_secure_directory().
    void ensure_secure_child_directories(std::string_view parent_dir, const std::vector<std::string>& owned_segments)
    {
        if (parent_dir.empty())
        {
            throw std::invalid_argument("parent_dir must not be empty.");
        }
        std::filesystem::path current(parent_dir);
        for (const std::string& entry : owned_segments)
        {
            // Split each relative entry on both separator styles to validate one directory level at a time.
            std::size_t pos = 0;
            while (pos < entry.size())
            {
                while (pos < entry.size() && (entry[pos] == '/' || entry[pos] == '\\'))
                {
                    ++pos;
                }
                if (pos >= entry.size())
                {
                    break;
                }
                std::size_t end = entry.find_first_of("/\\", pos);
                if (end == std::string::npos)
                {
                    end = entry.size();
                }
                current /= entry.substr(pos, end - pos);
                ensure_secure_directory(current.string());
                pos = end;
            }
        }
    }

    /// @brief Best-effort fchmod(fd, 0600) prior to bind() on Linux.
    /// @param[in] fd Unbound Unix domain socket file descriptor.
    void try_fchmod_socket_before_bind(int fd) noexcept
    {
#    ifdef __linux__
        const int rc = ::fchmod(fd, 0600);
        (void)rc;
#    else
        (void)fd;
#    endif
    }

    /// @brief Removes an existing socket entry or broken symlink at @p socket_path.
    /// @param[in] socket_path Target socket path checked with lstat().
    /// @throws std::runtime_error If @p socket_path exists as a regular file, directory, or other non-socket entry.
    void delete_socket_or_broken_symlink_if_exists(std::string_view socket_path)
    {
        const std::string path_str(socket_path);
        struct stat st{};
        // Use lstat so a dangling symlink is detected and unlinked, while refusing to delete regular files or dirs.
        if (::lstat(path_str.c_str(), &st) == 0)
        {
            if (!S_ISSOCK(st.st_mode) && !S_ISLNK(st.st_mode))
            {
                throw std::runtime_error(
                    "Refusing to delete non-socket path '" + path_str + "' while preparing Unix domain socket."
                );
            }
            (void)::unlink(path_str.c_str());
        }
    }
#endif

}  // namespace vivarium::internal
