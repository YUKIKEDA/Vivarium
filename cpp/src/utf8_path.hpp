/// @file utf8_path.hpp
/// @brief Cross-platform UTF-8 path, environment, PID, and cryptographic random hex helpers.
/// @details Converts strictly between UTF-8 and UTF-16 on Windows and passes UTF-8 directly on
///          POSIX platforms.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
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
// clang-format off
#    include <windows.h>
#    include <bcrypt.h>
// clang-format on
#else
#    include <cerrno>
#    include <fcntl.h>
#    include <unistd.h>
#endif

/// @brief Internal transport, framing, security, and platform utility helpers.
namespace vivarium::internal
{

#ifdef _WIN32
    /// @brief Converts a UTF-8 byte sequence to a UTF-16 std::wstring using Win32 MultiByteToWideChar.
    /// @param[in] utf8 Source UTF-8 string view.
    /// @return Converted UTF-16 string, or an empty string if @p utf8 is empty.
    /// @throws std::runtime_error If @p utf8 contains invalid UTF-8 sequences or conversion fails.
    inline std::wstring utf8_to_wide(std::string_view utf8)
    {
        if (utf8.empty())
        {
            return {};
        }
        const int needed =
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (needed <= 0)
        {
            throw std::runtime_error("Invalid UTF-8 string passed to Windows API.");
        }
        std::wstring result(static_cast<std::size_t>(needed), L'\0');
        const int written = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), result.data(), needed
        );
        if (written != needed)
        {
            throw std::runtime_error("Failed to convert UTF-8 string to UTF-16.");
        }
        return result;
    }

    /// @brief Converts a UTF-16 string view to a UTF-8 std::string using Win32 WideCharToMultiByte.
    /// @param[in] wide Source UTF-16 string view.
    /// @return Converted UTF-8 string, or an empty string if @p wide is empty.
    /// @throws std::runtime_error If @p wide contains invalid UTF-16 surrogates or conversion fails.
    inline std::string wide_to_utf8(std::wstring_view wide)
    {
        if (wide.empty())
        {
            return {};
        }
        const int needed = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr
        );
        if (needed <= 0)
        {
            throw std::runtime_error("Invalid UTF-16 string returned from Windows API.");
        }
        std::string result(static_cast<std::size_t>(needed), '\0');
        const int written = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()), result.data(), needed, nullptr,
            nullptr
        );
        if (written != needed)
        {
            throw std::runtime_error("Failed to convert UTF-16 string to UTF-8.");
        }
        return result;
    }

    /// @brief Constructs a std::filesystem::path from a UTF-8 string.
    /// @param[in] utf8 UTF-8 encoded path string.
    /// @return Native filesystem path converted through UTF-16.
    /// @throws std::runtime_error If @p utf8 contains invalid UTF-8 bytes.
    inline std::filesystem::path path_from_utf8(std::string_view utf8)
    {
        return std::filesystem::path(utf8_to_wide(utf8));
    }

    /// @brief Converts a native std::filesystem::path to a UTF-8 string.
    /// @param[in] path Filesystem path to convert.
    /// @return UTF-8 encoded path string.
    /// @throws std::runtime_error If the path contains invalid UTF-16 code units.
    inline std::string path_to_utf8(const std::filesystem::path& path)
    {
        return wide_to_utf8(path.wstring());
    }

    /// @brief Reads an environment variable by UTF-8 name and returns its value as UTF-8.
    /// @param[in] name Environment variable name in UTF-8.
    /// @return Variable value in UTF-8, or an empty string if unset or unreadable.
    inline std::string get_env_utf8(std::string_view name)
    {
        const std::wstring wide_name = utf8_to_wide(name);
        const DWORD needed = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
        if (needed == 0)
        {
            return {};
        }
        std::wstring buf(static_cast<std::size_t>(needed), L'\0');
        const DWORD written = GetEnvironmentVariableW(wide_name.c_str(), buf.data(), needed);
        if (written == 0)
        {
            return {};
        }
        buf.resize(static_cast<std::size_t>(written));
        return wide_to_utf8(buf);
    }

    /// @brief Returns the current OS process identifier.
    /// @return Current Windows process ID cast to @c int.
    inline int current_process_id() noexcept
    {
        return static_cast<int>(GetCurrentProcessId());
    }

    /// @brief Generates cryptographically random bytes encoded as lowercase hexadecimal.
    /// @param[in] num_bytes Number of random bytes to generate.
    /// @return Lowercase hex string of length @c 2 * num_bytes.
    /// @throws std::runtime_error If BCryptGenRandom fails.
    inline std::string random_hex_bytes(std::size_t num_bytes)
    {
        std::vector<unsigned char> buf(num_bytes);
        if (num_bytes > 0)
        {
            const NTSTATUS status =
                BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            if (status != 0)
            {
                throw std::runtime_error("BCryptGenRandom failed.");
            }
        }
        static constexpr char hex_digits[] = "0123456789abcdef";
        std::string out;
        out.reserve(num_bytes * 2);
        for (unsigned char b : buf)
        {
            out.push_back(hex_digits[(b >> 4u) & 0x0Fu]);
            out.push_back(hex_digits[b & 0x0Fu]);
        }
        return out;
    }
#else
    /// @brief Constructs a std::filesystem::path from a UTF-8 string.
    /// @param[in] utf8 UTF-8 encoded path string.
    /// @return Native POSIX filesystem path.
    inline std::filesystem::path path_from_utf8(std::string_view utf8)
    {
        return std::filesystem::path(utf8);
    }

    /// @brief Converts a native std::filesystem::path to a UTF-8 string.
    /// @param[in] path Filesystem path to convert.
    /// @return Native POSIX path string.
    inline std::string path_to_utf8(const std::filesystem::path& path)
    {
        return path.string();
    }

    /// @brief Reads an environment variable by name.
    /// @param[in] name Environment variable name.
    /// @return Variable value, or an empty string if unset.
    inline std::string get_env_utf8(std::string_view name)
    {
        const std::string key(name);
        const char* val = std::getenv(key.c_str());
        return val != nullptr ? std::string(val) : std::string{};
    }

    /// @brief Returns the current OS process identifier.
    /// @return Current POSIX process ID cast to @c int.
    inline int current_process_id() noexcept
    {
        return static_cast<int>(::getpid());
    }

    /// @brief Generates cryptographically random bytes from /dev/urandom encoded as lowercase hex.
    /// @param[in] num_bytes Number of random bytes to read.
    /// @return Lowercase hex string of length @c 2 * num_bytes.
    /// @throws std::runtime_error If /dev/urandom cannot be opened or read completely.
    inline std::string random_hex_bytes(std::size_t num_bytes)
    {
        std::vector<unsigned char> buf(num_bytes);
        if (num_bytes > 0)
        {
            const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd < 0)
            {
                throw std::runtime_error("Failed to open /dev/urandom.");
            }
            std::size_t offset = 0;
            while (offset < num_bytes)
            {
                const ssize_t n = ::read(fd, buf.data() + offset, num_bytes - offset);
                if (n < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    ::close(fd);
                    throw std::runtime_error("Failed to read random bytes from /dev/urandom.");
                }
                if (n == 0)
                {
                    ::close(fd);
                    throw std::runtime_error("Unexpected EOF reading /dev/urandom.");
                }
                offset += static_cast<std::size_t>(n);
            }
            ::close(fd);
        }
        static constexpr char hex_digits[] = "0123456789abcdef";
        std::string out;
        out.reserve(num_bytes * 2);
        for (unsigned char b : buf)
        {
            out.push_back(hex_digits[(b >> 4u) & 0x0Fu]);
            out.push_back(hex_digits[b & 0x0Fu]);
        }
        return out;
    }
#endif

}  // namespace vivarium::internal
