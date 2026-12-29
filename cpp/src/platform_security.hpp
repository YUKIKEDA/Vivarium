#pragma once

#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#endif

namespace vivarium::internal
{

    /// Constant-time comparison for authentication tokens.
    bool constant_time_token_equals(std::string_view expected, std::string_view actual) noexcept;

    /// Resolves the current OS username (UTF-8).
    std::string current_username();

    /// Resolves the directory containing the currently executing binary (UTF-8).
    std::string current_executable_directory();

#ifdef _WIN32
    /// RAII wrapper around SECURITY_ATTRIBUTES granting GENERIC_ALL only to the current user SID.
    class CurrentUserSecurityAttributes
    {
    public:
        CurrentUserSecurityAttributes();
        ~CurrentUserSecurityAttributes() = default;

        CurrentUserSecurityAttributes(const CurrentUserSecurityAttributes&) = delete;
        CurrentUserSecurityAttributes& operator=(const CurrentUserSecurityAttributes&) = delete;

        [[nodiscard]] SECURITY_ATTRIBUTES* get() noexcept { return &sa_; }

    private:
        std::vector<unsigned char> token_user_buf_;
        std::vector<unsigned char> acl_buf_;
        SECURITY_DESCRIPTOR sd_{};
        SECURITY_ATTRIBUTES sa_{};
    };
#else
    /// Ensures path exists, is not a symlink, is owned by geteuid(), and has mode 0700.
    void ensure_secure_directory(std::string_view path);

    /// Ensures each owned child segment under parent_dir exists with mode 0700.
    void ensure_secure_child_directories(std::string_view parent_dir, const std::vector<std::string>& owned_segments);

    /// Attempts fchmod(fd, 0600) prior to bind() on Linux.
    void try_fchmod_socket_before_bind(int fd) noexcept;

    /// Deletes an existing socket file or broken symlink at socket_path.
    void delete_socket_or_broken_symlink_if_exists(std::string_view socket_path);
#endif

}  // namespace vivarium::internal
