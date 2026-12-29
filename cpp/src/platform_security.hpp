/// @file platform_security.hpp
/// @brief Cross-platform token verification, user/executable lookup, and IPC security helpers.
/// @details Declares Windows current-user ACL construction and POSIX owner/permission hardening
///          utilities used by transports and the shared-memory arena.
#pragma once

#include <stdexcept>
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

/// @brief Internal transport, framing, security, and platform utility helpers.
namespace vivarium::internal
{

    /// @brief Exception raised when a directory or socket path violates ownership, symlink, or permission checks.
    class SecurityViolationException final : public std::runtime_error
    {
    public:
        /// @brief Constructs a security violation exception with a diagnostic message.
        /// @param[in] message Human-readable description of the security check failure.
        explicit SecurityViolationException(const std::string& message) : std::runtime_error(message) {}
    };

    /// @brief Compares two authentication tokens in constant time to reduce timing side channels.
    /// @details Returns false immediately if either token is empty; otherwise scans the full maximum
    ///          length accumulating length and byte differences into a volatile accumulator.
    /// @param[in] expected Expected secret token string.
    /// @param[in] actual Caller-supplied candidate token string.
    /// @return True if both tokens are non-empty and byte-for-byte identical.
    bool constant_time_token_equals(std::string_view expected, std::string_view actual) noexcept;

    /// @brief Resolves the current OS username as a UTF-8 string.
    /// @return UTF-8 username, falling back to "user" on Windows or "uid-<euid>" on POSIX.
    std::string current_username();

    /// @brief Resolves the directory containing the currently executing binary as a UTF-8 string.
    /// @return UTF-8 parent directory path, falling back to the current working directory on failure.
    std::string current_executable_directory();

#ifdef _WIN32
    /// @brief RAII wrapper around SECURITY_ATTRIBUTES granting GENERIC_ALL only to the current user SID.
    /// @details Owns backing buffers for the process token user SID, DACL, and SECURITY_DESCRIPTOR so
    ///          the pointer returned by get() remains valid for the lifetime of this object.
    class CurrentUserSecurityAttributes
    {
    public:
        /// @brief Queries the current process token and builds a current-user-only DACL.
        /// @throws std::runtime_error If any Win32 token, ACL, or security descriptor call fails.
        CurrentUserSecurityAttributes();

        /// @brief Destroys the security attribute backing buffers.
        ~CurrentUserSecurityAttributes() = default;

        /// @brief Copy construction is deleted because @c sa_ points into member storage.
        CurrentUserSecurityAttributes(const CurrentUserSecurityAttributes&) = delete;

        /// @brief Copy assignment is deleted because @c sa_ points into member storage.
        CurrentUserSecurityAttributes& operator=(const CurrentUserSecurityAttributes&) = delete;

        /// @brief Returns the initialized SECURITY_ATTRIBUTES pointer for Win32 object creation.
        /// @return Non-null pointer valid while this wrapper remains alive.
        [[nodiscard]] SECURITY_ATTRIBUTES* get() noexcept { return &sa_; }

    private:
        /// @brief Backing buffer storing the queried TOKEN_USER structure and user SID.
        std::vector<unsigned char> token_user_buf_;
        /// @brief Backing buffer storing the initialized ACL with a single ACE.
        std::vector<unsigned char> acl_buf_;
        /// @brief Security descriptor referencing @c acl_buf_.
        SECURITY_DESCRIPTOR sd_{};
        /// @brief Win32 security attributes referencing @c sd_ with handle inheritance disabled.
        SECURITY_ATTRIBUTES sa_{};
    };
#else
    /// @brief Ensures a directory exists, is not a symlink, is owned by geteuid(), and has mode 0700.
    /// @details Rejects symbolic links and foreign-owned directories, creates missing parents with
    ///          mode 0700, applies chmod(0700), and verifies the final permission bits via lstat().
    /// @param[in] path Filesystem directory path to create and harden.
    /// @throws std::invalid_argument If @p path is empty.
    /// @throws std::runtime_error If symlink, type, ownership, creation, chmod, or verification checks fail.
    void ensure_secure_directory(std::string_view path);

    /// @brief Ensures each owned child segment under @p parent_dir exists with mode 0700.
    /// @details Splits each entry on '/' or '\\' and validates every intermediate directory sequentially
    ///          via ensure_secure_directory().
    /// @param[in] parent_dir Pre-existing base directory path (must be non-empty).
    /// @param[in] owned_segments Relative child directory entries owned by Vivarium.
    /// @throws std::invalid_argument If @p parent_dir is empty.
    /// @throws std::runtime_error If any created or inspected child directory fails security validation.
    void ensure_secure_child_directories(std::string_view parent_dir, const std::vector<std::string>& owned_segments);

    /// @brief Attempts fchmod(fd, 0600) prior to bind() on Linux.
    /// @details No-op on non-Linux POSIX targets where fchmod on unbound Unix sockets is unsupported.
    /// @param[in] fd Unbound Unix domain socket file descriptor.
    void try_fchmod_socket_before_bind(int fd) noexcept;

    /// @brief Deletes an existing socket file or broken symlink at @p socket_path if present.
    /// @param[in] socket_path Path to inspect with lstat() and unlink() when present.
    /// @throws std::runtime_error If @p socket_path exists as a regular file, directory, or other non-socket entry.
    void delete_socket_or_broken_symlink_if_exists(std::string_view socket_path);
#endif

}  // namespace vivarium::internal
