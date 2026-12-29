/// @file supervision.cpp
/// @brief Implements Python interpreter resolution and supervised plugin script execution.
/// @details Provides deterministic interpreter discovery with Windows Store alias filtering,
/// line-buffered stdout/stderr capture with truncation limits, and tree-wide child termination
/// using Windows Job Objects or POSIX process groups.

#include "vivarium/supervision.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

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
#    include <csignal>
#    include <fcntl.h>
#    include <poll.h>
#    include <spawn.h>
#    include <sys/stat.h>
#    include <sys/wait.h>
#    include <unistd.h>
#    ifdef __APPLE__
#        include <crt_externs.h>
#    endif
#endif

namespace vivarium
{

    namespace
    {

        /// @brief Sentinel file indicating a bundled Python runtime is still being provisioned.
        constexpr std::string_view provisioning_marker = ".vivarium-provisioning";
        /// @brief Suffix appended to captured stdout/stderr once the character limit is exceeded.
        constexpr std::string_view truncation_marker = "... [output truncated]\n";

#ifdef _WIN32
        /// @brief Converts ASCII uppercase characters in @p s to lowercase.
        /// @param[in] s Input string view to normalize.
        /// @return Copy of @p s with ASCII letters lowercased.
        std::string to_lower_ascii(std::string_view s)
        {
            std::string out;
            out.reserve(s.size());
            for (char c : s)
            {
                out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
            return out;
        }
#endif

        /// @brief Returns a copy of @p s with leading and trailing ASCII whitespace removed.
        /// @param[in] s Input string view to trim.
        /// @return Trimmed substring copy.
        std::string trim_copy(std::string_view s)
        {
            std::size_t b = 0;
            while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
            {
                ++b;
            }
            std::size_t e = s.size();
            while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
            {
                --e;
            }
            return std::string(s.substr(b, e - b));
        }

#ifdef _WIN32
        /// @brief Checks whether a path points inside the Windows Store app execution alias directory.
        /// @param[in] path Candidate filesystem path in UTF-8.
        /// @return True if the normalized path contains @c \\microsoft\\windowsapps\\.
        bool is_windows_apps_path(std::string_view path)
        {
            std::string normalized = to_lower_ascii(path);
            std::ranges::replace(normalized, '/', '\\');
            return normalized.find("\\microsoft\\windowsapps\\") != std::string::npos;
        }
#endif

        /// @brief Lists expected bundled Python executable locations under an application base directory.
        /// @param[in] base_dir Application root directory containing the optional @c python subdirectory.
        /// @return Ordered candidate executable paths for the current platform.
        std::vector<std::filesystem::path> get_bundled_candidates(const std::filesystem::path& base_dir)
        {
#ifdef _WIN32
            return {base_dir / "python" / "python.exe"};
#else
            return {base_dir / "python" / "bin" / "python3", base_dir / "python" / "bin" / "python"};
#endif
        }

        /// @brief Lists expected Python executable locations inside a virtual environment root.
        /// @param[in] venv_dir Virtual environment root directory (for example from @c VIRTUAL_ENV).
        /// @return Ordered candidate executable paths for the current platform.
        std::vector<std::filesystem::path> get_venv_candidates(const std::filesystem::path& venv_dir)
        {
#ifdef _WIN32
            return {venv_dir / "Scripts" / "python.exe"};
#else
            return {venv_dir / "bin" / "python3", venv_dir / "bin" / "python"};
#endif
        }

        /// @brief Validates that @p candidate refers to a usable, non-alias Python executable.
        /// @details On Windows, filters out Microsoft Store @c WindowsApps aliases (including reparse
        /// points whose resolved target lies in @c WindowsApps) and zero-byte stub files. On POSIX,
        /// requires a regular file with execute permission.
        /// @param[in] candidate Candidate interpreter path to check.
        /// @param[out] out_full_path Receives the absolute UTF-8 path when validation succeeds.
        /// @return True if @p candidate is a usable executable; false otherwise.
        bool try_validate_executable(const std::filesystem::path& candidate, std::string& out_full_path)
        {
            std::error_code ec;
            const std::filesystem::path abs_path = std::filesystem::absolute(candidate, ec);
            if (ec)
            {
                return false;
            }
            const std::string utf8_path = internal::path_to_utf8(abs_path);

#ifdef _WIN32
            // Reject Microsoft Store execution aliases that launch the Store UI instead of Python.
            if (is_windows_apps_path(utf8_path))
            {
                return false;
            }
            const DWORD attrs = GetFileAttributesW(abs_path.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
            {
                return false;
            }
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                // Follow symlinks/app-exec reparse points to verify size and target path.
                HANDLE h = CreateFileW(
                    abs_path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr
                );
                if (h == INVALID_HANDLE_VALUE)
                {
                    return false;
                }
                LARGE_INTEGER size{};
                const BOOL got_size = GetFileSizeEx(h, &size);
                std::wstring final_buf(MAX_PATH, L'\0');
                DWORD final_len = GetFinalPathNameByHandleW(
                    h, final_buf.data(), static_cast<DWORD>(final_buf.size()), FILE_NAME_NORMALIZED
                );
                if (final_len >= final_buf.size())
                {
                    final_buf.resize(final_len + 1);
                    final_len = GetFinalPathNameByHandleW(
                        h, final_buf.data(), static_cast<DWORD>(final_buf.size()), FILE_NAME_NORMALIZED
                    );
                }
                CloseHandle(h);
                if (!got_size || size.QuadPart == 0)
                {
                    return false;
                }
                if (final_len > 0)
                {
                    final_buf.resize(final_len);
                    // Reject shims whose resolved target lives inside WindowsApps.
                    if (is_windows_apps_path(internal::wide_to_utf8(final_buf)))
                    {
                        return false;
                    }
                }
            }
            else
            {
                const auto fsize = std::filesystem::file_size(abs_path, ec);
                if (ec || fsize == 0)
                {
                    return false;
                }
            }
            out_full_path = utf8_path;
            return true;
#else
            struct stat st{};
            if (::stat(abs_path.c_str(), &st) != 0)
            {
                return false;
            }
            if (!S_ISREG(st.st_mode))
            {
                return false;
            }
            if (::access(abs_path.c_str(), X_OK) != 0)
            {
                return false;
            }
            out_full_path = utf8_path;
            return true;
#endif
        }

        /// @brief Resolves a Python interpreter using deterministic priority order.
        /// @details Checks (1) @p preferred_path exclusively when specified, (2) bundled app-directory
        /// Python unless a provisioning marker is present, (3) @c VIRTUAL_ENV, and (4) @c PATH.
        /// @param[in] preferred_path Optional explicit interpreter path; skips fallback probing if non-empty.
        /// @param[in] app_base_dir Optional application directory override for locating bundled Python.
        /// @param[in] virtual_env_override Optional `VIRTUAL_ENV` override (`std::nullopt` reads process env).
        /// @param[in] path_override Optional `PATH` override (`std::nullopt` reads process env).
        /// @param[in,out] searched Optional output vector recording every probed path for diagnostics.
        /// @return Resolved interpreter metadata, or @c std::nullopt if no usable candidate is found.
        std::optional<PythonResolution> try_resolve_core(
            std::string_view preferred_path,
            std::string_view app_base_dir,
            const std::optional<std::string>& virtual_env_override,
            const std::optional<std::string>& path_override,
            std::vector<std::string>* searched
        )
        {
            const std::string trimmed_pref = trim_copy(preferred_path);
            if (!trimmed_pref.empty())
            {
                if (searched != nullptr)
                {
                    searched->push_back(trimmed_pref);
                }
                std::string validated;
                if (try_validate_executable(internal::path_from_utf8(trimmed_pref), validated))
                {
                    return PythonResolution{std::move(validated), PythonSource::ExplicitPath};
                }
                // Do not fall back to another interpreter when the caller explicitly requested one.
                return std::nullopt;
            }

            const std::filesystem::path base_dir = app_base_dir.empty()
                ? internal::path_from_utf8(internal::current_executable_directory())
                : internal::path_from_utf8(app_base_dir);

            std::error_code ec;
            const auto marker = base_dir / "python" / provisioning_marker;
            // Skip the bundled runtime while provisioning is still in progress.
            if (!std::filesystem::exists(marker, ec))
            {
                for (const auto& candidate : get_bundled_candidates(base_dir))
                {
                    if (searched != nullptr)
                    {
                        searched->push_back(internal::path_to_utf8(candidate));
                    }
                    std::string validated;
                    if (try_validate_executable(candidate, validated))
                    {
                        return PythonResolution{std::move(validated), PythonSource::BundledAppDirectory};
                    }
                }
            }

            const std::string venv = trim_copy(
                virtual_env_override.has_value() ? *virtual_env_override : internal::get_env_utf8("VIRTUAL_ENV")
            );
            if (!venv.empty())
            {
                for (const auto& candidate : get_venv_candidates(internal::path_from_utf8(venv)))
                {
                    if (searched != nullptr)
                    {
                        searched->push_back(internal::path_to_utf8(candidate));
                    }
                    std::string validated;
                    if (try_validate_executable(candidate, validated))
                    {
                        return PythonResolution{std::move(validated), PythonSource::ActiveVirtualEnv};
                    }
                }
            }

            const std::string path_env = path_override.has_value() ? *path_override : internal::get_env_utf8("PATH");
            if (!path_env.empty())
            {
#ifdef _WIN32
                constexpr char path_sep = ';';
                const std::vector<std::string_view> exe_names = {"python.exe"};
#else
                constexpr char path_sep = ':';
                const std::vector<std::string_view> exe_names = {"python3", "python"};
#endif
                std::vector<std::string> dirs;
                std::size_t pos = 0;
                while (pos <= path_env.size())
                {
                    std::size_t sep = path_env.find(path_sep, pos);
                    std::string raw = trim_copy(
                        sep == std::string::npos ? std::string_view(path_env).substr(pos)
                                                 : std::string_view(path_env).substr(pos, sep - pos)
                    );
                    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"')
                    {
                        raw = raw.substr(1, raw.size() - 2);
                    }
                    if (!raw.empty())
                    {
                        dirs.push_back(std::move(raw));
                    }
                    if (sep == std::string::npos)
                    {
                        break;
                    }
                    pos = sep + 1;
                }

                for (std::string_view exe_name : exe_names)
                {
                    for (const std::string& dir : dirs)
                    {
                        const auto candidate = internal::path_from_utf8(dir) / internal::path_from_utf8(exe_name);
                        if (searched != nullptr)
                        {
                            searched->push_back(internal::path_to_utf8(candidate));
                        }
                        std::string validated;
                        if (try_validate_executable(candidate, validated))
                        {
                            return PythonResolution{std::move(validated), PythonSource::SystemPath};
                        }
                    }
                }
            }

            return std::nullopt;
        }

        /// @brief Splits raw pipe bytes into newline-delimited lines, captures bounded text, and streams callbacks.
        /// @details Strips @c '\\r' characters, appends @ref truncation_marker once @ref max_chars_ is reached,
        /// and continues forwarding individual lines to @ref on_output_ even after captured storage is truncated.
        class LineAccumulator
        {
        public:
            /// @brief Constructs a line accumulator for either stdout or stderr.
            /// @param[in] is_error True for stderr, false for stdout.
            /// @param[in] max_chars Maximum number of characters retained in the buffered output string.
            /// @param[in] on_output Optional callback invoked for each completed line.
            LineAccumulator(
                bool is_error, std::size_t max_chars, const std::function<void(const ProcessOutput&)>& on_output
            ) :
                is_error_(is_error),
                max_chars_(max_chars),
                on_output_(on_output)
            {
            }

            /// @brief Appends a raw byte chunk from a child pipe and flushes any completed lines.
            /// @param[in] data Pointer to the raw byte buffer.
            /// @param[in] len Number of valid bytes starting at @p data.
            void push_chunk(const char* data, std::size_t len)
            {
                const std::size_t max_line_bytes = std::max<std::size_t>(max_chars_, std::size_t{4u} * 1024u * 1024u);
                for (std::size_t i = 0; i < len; ++i)
                {
                    const char c = data[i];
                    if (c == '\r')
                    {
                        continue;
                    }
                    if (c == '\n')
                    {
                        flush_line();
                        continue;
                    }
                    // Discard unbounded newline-free output once capture is truncated and no live sink is attached.
                    if (truncated_ && !on_output_)
                    {
                        continue;
                    }
                    current_line_.push_back(c);
                    if (current_line_.size() >= max_line_bytes)
                    {
                        flush_line();
                    }
                }
            }

            /// @brief Flushes any trailing partial line remaining when the pipe reaches EOF.
            void finish()
            {
                if (!current_line_.empty())
                {
                    flush_line();
                }
            }

            /// @brief Returns a thread-safe snapshot of the captured output text.
            /// @return Accumulated text, possibly ending with @ref truncation_marker.
            std::string str()
            {
                std::scoped_lock lock(mutex_);
                return text_;
            }

        private:
            /// @brief Commits @ref current_line_ to the bounded buffer, invokes @ref on_output_, and clears it.
            void flush_line()
            {
                if (!truncated_)
                {
                    std::scoped_lock lock(mutex_);
                    if (text_.size() >= max_chars_)
                    {
                        text_.append(truncation_marker);
                        truncated_ = true;
                    }
                    else
                    {
                        const std::size_t remaining = max_chars_ - text_.size();
                        if (current_line_.size() + 1 <= remaining)
                        {
                            text_.append(current_line_);
                            text_.push_back('\n');
                        }
                        else
                        {
                            text_.append(current_line_.data(), remaining);
                            text_.push_back('\n');
                            text_.append(truncation_marker);
                            truncated_ = true;
                        }
                    }
                }
                // Invoke the user callback outside mutex_ to prevent deadlocks if it reads state or logs.
                if (on_output_)
                {
                    on_output_(ProcessOutput{is_error_, current_line_});
                }
                current_line_.clear();
            }

            /// @brief Indicates whether this accumulator tracks stderr (@c true) or stdout (@c false).
            bool is_error_;
            /// @brief Maximum character budget retained in @ref text_ before truncation.
            std::size_t max_chars_;
            /// @brief Optional streaming callback invoked for every completed line.
            const std::function<void(const ProcessOutput&)>& on_output_;
            /// @brief Protects @ref text_ for concurrent reads from @ref str().
            std::mutex mutex_;
            /// @brief Captured output buffer returned in @ref ProcessResult.
            std::string text_;
            /// @brief In-progress line awaiting a newline or EOF flush.
            std::string current_line_;
            /// @brief True once @ref text_ has hit @ref max_chars_ and appended @ref truncation_marker.
            bool truncated_ = false;
        };

#ifdef _WIN32
        /// @brief Quotes a single command-line argument according to Windows CRT @c CommandLineToArgvW rules.
        /// @param[in] arg Wide-character argument string.
        /// @return Properly escaped and quoted argument suitable for @c CreateProcessW.
        std::wstring quote_win32_arg(const std::wstring& arg)
        {
            if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
            {
                return arg;
            }
            std::wstring out;
            out.push_back(L'"');
            for (std::size_t i = 0;; ++i)
            {
                std::size_t backslashes = 0;
                while (i < arg.size() && arg[i] == L'\\')
                {
                    ++i;
                    ++backslashes;
                }
                // Escape backslashes only when followed by a quote or the closing delimiter.
                if (i == arg.size())
                {
                    out.append(backslashes * 2, L'\\');
                    break;
                }
                if (arg[i] == L'"')
                {
                    out.append(backslashes * 2 + 1, L'\\');
                    out.push_back(L'"');
                }
                else
                {
                    out.append(backslashes, L'\\');
                    out.push_back(arg[i]);
                }
            }
            out.push_back(L'"');
            return out;
        }

        /// @brief Case-insensitive comparator for Windows environment variable names.
        struct WideEnvLess
        {
            /// @brief Compares two wide-character environment keys using @c _wcsicmp.
            /// @param[in] a Left-hand environment variable name.
            /// @param[in] b Right-hand environment variable name.
            /// @return True if @p a sorts strictly before @p b ignoring ASCII/locale case.
            bool operator()(const std::wstring& a, const std::wstring& b) const noexcept
            {
                return _wcsicmp(a.c_str(), b.c_str()) < 0;
            }
        };

        /// @brief Constructs a double-null-terminated Unicode environment block for a child Python process.
        /// @details Copies the current environment, isolates bundled Python runtimes by clearing @c PYTHONHOME
        /// and setting @c PYTHONNOUSERSITE=1, injects IPC endpoint/token variables, enables unbuffered UTF-8 I/O,
        /// and prepends @c options.sdk_directory to @c PYTHONPATH when configured.
        /// @param[in] options Launch options supplying env prefix, endpoint, token, and SDK directory.
        /// @param[in] is_bundled True when launching the bundled app-directory Python interpreter.
        /// @param[in] disable_bytecode True to set @c PYTHONDONTWRITEBYTECODE=1 in the child environment.
        /// @return Contiguous UTF-16 buffer formatted for @c CreateProcessW with @c CREATE_UNICODE_ENVIRONMENT.
        std::vector<wchar_t> build_windows_env_block(
            const ScriptRunOptions& options, bool is_bundled, bool disable_bytecode
        )
        {
            std::map<std::wstring, std::wstring, WideEnvLess> env_map;
            LPWCH raw = GetEnvironmentStringsW();
            if (raw != nullptr)
            {
                const wchar_t* p = raw;
                while (*p != L'\0')
                {
                    std::wstring entry(p);
                    // Start searching at index 1 to preserve Windows per-drive hidden vars like "=C:".
                    const std::size_t eq = entry.find(L'=', 1);
                    if (eq != std::wstring::npos)
                    {
                        env_map[entry.substr(0, eq)] = entry.substr(eq + 1);
                    }
                    p += entry.size() + 1;
                }
                FreeEnvironmentStringsW(raw);
            }

            for (const auto& [k, v_opt] : options.environment_overrides)
            {
                if (k.empty())
                {
                    continue;
                }
                const std::wstring key_w = internal::utf8_to_wide(k);
                if (v_opt.has_value())
                {
                    env_map[key_w] = internal::utf8_to_wide(*v_opt);
                }
                else
                {
                    env_map.erase(key_w);
                }
            }

            if (is_bundled)
            {
                // Isolate the embedded interpreter from any host-level Python installation or user site-packages.
                env_map.erase(L"PYTHONHOME");
                env_map[L"PYTHONNOUSERSITE"] = L"1";
            }
            if (!options.env_prefix.empty() && !options.endpoint.empty())
            {
                env_map[internal::utf8_to_wide(options.env_prefix + "_PIPE")] =
                    internal::utf8_to_wide(options.endpoint);
                env_map[internal::utf8_to_wide(options.env_prefix + "_TOKEN")] =
                    internal::utf8_to_wide(options.auth_token);
            }
            if (disable_bytecode)
            {
                env_map[L"PYTHONDONTWRITEBYTECODE"] = L"1";
            }
            env_map[L"PYTHONUNBUFFERED"] = L"1";
            env_map[L"PYTHONUTF8"] = L"1";

            if (!options.sdk_directory.empty())
            {
                const std::wstring sdk_w = internal::utf8_to_wide(options.sdk_directory);
                auto it = env_map.find(L"PYTHONPATH");
                if (it == env_map.end() || it->second.empty())
                {
                    env_map[L"PYTHONPATH"] = sdk_w;
                }
                else
                {
                    env_map[L"PYTHONPATH"] = sdk_w + L";" + it->second;
                }
            }

            std::vector<wchar_t> block;
            for (const auto& [k, v] : env_map)
            {
                block.insert(block.end(), k.begin(), k.end());
                block.push_back(L'=');
                block.insert(block.end(), v.begin(), v.end());
                block.push_back(L'\0');
            }
            block.push_back(L'\0');
            return block;
        }
#endif

    }  // namespace

    namespace PythonLocator
    {

        /// @brief Resolves a usable Python interpreter with optional environment overrides.
        /// @param[in] preferred_path Optional explicit interpreter path; disables fallback search when non-empty.
        /// @param[in] app_base_dir Optional application directory override for locating bundled Python.
        /// @param[in] virtual_env_override Optional `VIRTUAL_ENV` override (`std::nullopt` reads process env).
        /// @param[in] path_override Optional `PATH` override (`std::nullopt` reads process env).
        /// @return Validated @ref PythonResolution containing the absolute path and discovery source.
        /// @throws PythonNotFoundException If no valid Python interpreter could be resolved.
        PythonResolution resolve_with_env(
            std::string_view preferred_path,
            std::string_view app_base_dir,
            const std::optional<std::string>& virtual_env_override,
            const std::optional<std::string>& path_override
        )
        {
            std::vector<std::string> searched;
            if (auto res =
                    try_resolve_core(preferred_path, app_base_dir, virtual_env_override, path_override, &searched))
            {
                return *res;
            }
            std::string summary;
            for (std::size_t i = 0; i < searched.size(); ++i)
            {
                if (i > 0)
                {
                    summary.append(", ");
                }
                summary.append(searched[i]);
            }
            if (summary.empty())
            {
                summary = "(none)";
            }
            if (!trim_copy(preferred_path).empty())
            {
                throw PythonNotFoundException(
                    "Specified Python interpreter '" + trim_copy(preferred_path)
                        + "' does not exist or is invalid. Searched: " + summary,
                    std::move(searched)
                );
            }
            throw PythonNotFoundException(
                "No usable Python interpreter was found. Searched: " + summary, std::move(searched)
            );
        }

        /// @brief Resolves a usable Python interpreter or throws with all searched locations.
        /// @param[in] preferred_path Optional explicit interpreter path; disables fallback search when non-empty.
        /// @param[in] app_base_dir Optional application directory override for locating bundled Python.
        /// @return Validated @ref PythonResolution containing the absolute path and discovery source.
        /// @throws PythonNotFoundException If no valid Python interpreter could be resolved.
        PythonResolution resolve(std::string_view preferred_path, std::string_view app_base_dir)
        {
            return resolve_with_env(preferred_path, app_base_dir, std::nullopt, std::nullopt);
        }

        /// @brief Attempts to resolve a usable Python interpreter without throwing on failure.
        /// @param[in] preferred_path Optional explicit interpreter path; disables fallback search when non-empty.
        /// @param[in] app_base_dir Optional application directory override for locating bundled Python.
        /// @return Resolved interpreter metadata, or @c std::nullopt if none was found.
        std::optional<PythonResolution> try_resolve(std::string_view preferred_path, std::string_view app_base_dir)
        {
            return try_resolve_core(preferred_path, app_base_dir, std::nullopt, std::nullopt, nullptr);
        }

        /// @brief Checks whether @p candidate_path matches a bundled interpreter path under @p app_base_dir.
        /// @param[in] candidate_path Interpreter executable path to test.
        /// @param[in] app_base_dir Optional application root override; defaults to the running executable directory.
        /// @return True if the lexically normalized path matches a bundled Python location.
        bool is_bundled_executable_path(std::string_view candidate_path, std::string_view app_base_dir)
        {
            const std::string trimmed = trim_copy(candidate_path);
            if (trimmed.empty())
            {
                return false;
            }
            const std::filesystem::path base_dir = app_base_dir.empty()
                ? internal::path_from_utf8(internal::current_executable_directory())
                : internal::path_from_utf8(app_base_dir);
            std::error_code ec;
            const auto normalized_candidate =
                std::filesystem::absolute(internal::path_from_utf8(trimmed), ec).lexically_normal();
            if (ec)
            {
                return false;
            }
            const std::string cand_utf8 = internal::path_to_utf8(normalized_candidate);
            for (const auto& bundled : get_bundled_candidates(base_dir))
            {
                const auto norm_bundled = std::filesystem::absolute(bundled, ec).lexically_normal();
                if (ec)
                {
                    continue;
                }
                const std::string bundled_utf8 = internal::path_to_utf8(norm_bundled);
#ifdef _WIN32
                if (to_lower_ascii(cand_utf8) == to_lower_ascii(bundled_utf8))
                {
                    return true;
                }
#else
                if (cand_utf8 == bundled_utf8)
                {
                    return true;
                }
#endif
            }
            return false;
        }

    }  // namespace PythonLocator

    namespace ProcessSupervisor
    {

        /// @brief Shared child-process runner backing supervised RPC and standalone utility scripts.
        /// @details Uses a Windows Job Object with @c JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE on Windows or a dedicated
        /// POSIX process group (@c POSIX_SPAWN_SETPGROUP) on Linux/macOS so timeouts and cancellations terminate
        /// the full descendant process tree. Drains stdout and stderr pipes on background threads up to
        /// @c options.post_kill_wait_timeout after exit or termination.
        /// @param[in] options Launch parameters, interpreter override, output limits, and callbacks.
        /// @param[in] require_endpoint When `true`, requires non-empty `options.endpoint`.
        /// @param[in] disable_bytecode When `true`, passes `-B` and sets `PYTHONDONTWRITEBYTECODE=1`.
        /// @return Captured output, exit code, and timeout/cancellation flags.
        /// @throws std::invalid_argument If required option fields are empty or non-positive.
        /// @throws PythonNotFoundException If interpreter validation or discovery fails.
        /// @throws std::runtime_error If creating pipes or spawning the child process fails.
        ProcessResult run_script_core(const ScriptRunOptions& options, bool require_endpoint, bool disable_bytecode)
        {
            if (options.script_path.empty())
            {
                throw std::invalid_argument("script_path must not be empty.");
            }
            if (require_endpoint && options.endpoint.empty())
            {
                throw std::invalid_argument("VivariumHost endpoint must not be empty.");
            }
            if (options.max_captured_output_chars == 0)
            {
                throw std::invalid_argument("max_captured_output_chars must be positive.");
            }
            if (options.post_kill_wait_timeout <= std::chrono::milliseconds::zero())
            {
                throw std::invalid_argument("post_kill_wait_timeout must be positive.");
            }

            std::optional<std::string> virtual_env_override;
            std::optional<std::string> path_override;
            for (const auto& [k, v_opt] : options.environment_overrides)
            {
#ifdef _WIN32
                if (to_lower_ascii(k) == "virtual_env")
                {
                    virtual_env_override = v_opt.value_or(std::string{});
                }
                else if (to_lower_ascii(k) == "path")
                {
                    path_override = v_opt.value_or(std::string{});
                }
#else
                if (k == "VIRTUAL_ENV")
                {
                    virtual_env_override = v_opt.value_or(std::string{});
                }
                else if (k == "PATH")
                {
                    path_override = v_opt.value_or(std::string{});
                }
#endif
            }

            // Validate explicit overrides through resolve_with_env so missing paths throw PythonNotFoundException.
            const PythonResolution res = PythonLocator::resolve_with_env(
                trim_copy(options.python_executable), options.app_base_directory, virtual_env_override, path_override
            );
            const std::string exe = res.executable_path;
            const bool is_bundled = (res.source == PythonSource::BundledAppDirectory)
                || PythonLocator::is_bundled_executable_path(exe, options.app_base_directory);

            // Clamp large timeouts to avoid signed 64-bit overflow when computing wait deadlines.
            constexpr std::chrono::milliseconds max_safe_timeout = std::chrono::hours(24 * 365);
            const auto safe_post_kill = std::min(options.post_kill_wait_timeout, max_safe_timeout);
            // Split timeout into bool + duration to avoid GCC 12 -O3 -Wmaybe-uninitialized false positives on optional.
            const bool has_timeout = options.timeout.has_value();
            const std::chrono::milliseconds safe_timeout =
                has_timeout ? std::min(*options.timeout, max_safe_timeout) : std::chrono::milliseconds::zero();

            LineAccumulator stdout_acc(false, options.max_captured_output_chars, options.on_output);
            LineAccumulator stderr_acc(true, options.max_captured_output_chars, options.on_output);
            ProcessResult result;

#ifdef _WIN32
            SECURITY_ATTRIBUTES pipe_sa{};
            pipe_sa.nLength = sizeof(SECURITY_ATTRIBUTES);
            pipe_sa.bInheritHandle = TRUE;

            HANDLE stdout_r = nullptr;
            HANDLE stdout_w = nullptr;
            HANDLE stderr_r = nullptr;
            HANDLE stderr_w = nullptr;
            if (!CreatePipe(&stdout_r, &stdout_w, &pipe_sa, 0) || !CreatePipe(&stderr_r, &stderr_w, &pipe_sa, 0))
            {
                if (stdout_r)
                    CloseHandle(stdout_r);
                if (stdout_w)
                    CloseHandle(stdout_w);
                if (stderr_r)
                    CloseHandle(stderr_r);
                if (stderr_w)
                    CloseHandle(stderr_w);
                throw std::runtime_error("CreatePipe failed for Python subprocess.");
            }
            // Prevent the child from inheriting the read ends so EOF is delivered when all writers close.
            SetHandleInformation(stdout_r, HANDLE_FLAG_INHERIT, 0);
            SetHandleInformation(stderr_r, HANDLE_FLAG_INHERIT, 0);

            // Attach the child to a Job Object so host exit or termination tears down the full process tree.
            HANDLE job = CreateJobObjectW(nullptr, nullptr);
            if (job != nullptr)
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
                jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
            }

            std::wstring cmdline = quote_win32_arg(internal::utf8_to_wide(exe))
                + (disable_bytecode ? L" -B -u " : L" -u ")
                + quote_win32_arg(internal::utf8_to_wide(options.script_path));
            for (const std::string& arg : options.arguments)
            {
                cmdline.push_back(L' ');
                cmdline.append(quote_win32_arg(internal::utf8_to_wide(arg)));
            }
            std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
            cmd_buf.push_back(L'\0');

            std::vector<wchar_t> env_block = build_windows_env_block(options, is_bundled, disable_bytecode);

            // Redirect stdin to NUL and restrict child inheritance strictly to {nul_in, stdout_w, stderr_w}.
            HANDLE nul_in = CreateFileW(
                L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &pipe_sa, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL, nullptr
            );
            if (nul_in == INVALID_HANDLE_VALUE)
            {
                CloseHandle(stdout_r);
                CloseHandle(stdout_w);
                CloseHandle(stderr_r);
                CloseHandle(stderr_w);
                if (job)
                    CloseHandle(job);
                throw std::runtime_error("CreateFileW(NUL) failed for Python subprocess stdin.");
            }

            std::vector<HANDLE> inherit_handles = {nul_in, stdout_w, stderr_w};
            SIZE_T attr_size = 0;
            (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
            std::vector<unsigned char> attr_buf(attr_size);
            auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
            const bool attr_init = InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) != FALSE;
            const bool attr_ok = attr_init
                && UpdateProcThreadAttribute(
                       attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit_handles.data(),
                       inherit_handles.size() * sizeof(HANDLE), nullptr, nullptr
                   ) != FALSE;
            if (!attr_ok)
            {
                if (attr_init)
                    DeleteProcThreadAttributeList(attr_list);
                CloseHandle(nul_in);
                CloseHandle(stdout_r);
                CloseHandle(stdout_w);
                CloseHandle(stderr_r);
                CloseHandle(stderr_w);
                if (job)
                    CloseHandle(job);
                throw std::runtime_error("Failed to initialize restricted handle inheritance attribute list.");
            }

            STARTUPINFOEXW siex{};
            siex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
            siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            siex.StartupInfo.hStdInput = nul_in;
            siex.StartupInfo.hStdOutput = stdout_w;
            siex.StartupInfo.hStdError = stderr_w;
            siex.lpAttributeList = attr_list;

            PROCESS_INFORMATION pi{};
            // Launch suspended so the child is assigned to the Job Object before it can spawn grandchildren.
            const BOOL started = CreateProcessW(
                internal::utf8_to_wide(exe).c_str(), cmd_buf.data(), nullptr, nullptr, TRUE,
                CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                env_block.data(), nullptr, &siex.StartupInfo, &pi
            );
            DeleteProcThreadAttributeList(attr_list);

            // Close parent-owned write ends and NUL stdin immediately so pipe reads unblock once the child exits.
            CloseHandle(nul_in);
            CloseHandle(stdout_w);
            CloseHandle(stderr_w);

            if (!started)
            {
                const DWORD err = GetLastError();
                CloseHandle(stdout_r);
                CloseHandle(stderr_r);
                if (job)
                    CloseHandle(job);
                throw std::runtime_error("Failed to start Python process '" + exe + "': error " + std::to_string(err));
            }

            if (job != nullptr)
            {
                (void)AssignProcessToJobObject(job, pi.hProcess);
            }
            ResumeThread(pi.hThread);
            CloseHandle(pi.hThread);

            auto pump_handle = [](HANDLE h, LineAccumulator* acc)
            {
                char buf[4096];
                DWORD bytes_read = 0;
                while (ReadFile(h, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0)
                {
                    acc->push_chunk(buf, bytes_read);
                }
                acc->finish();
            };

            std::atomic<bool> stdout_done{false};
            std::atomic<bool> stderr_done{false};
            std::thread stdout_thread([&]
            {
                pump_handle(stdout_r, &stdout_acc);
                stdout_done.store(true, std::memory_order_release);
            });
            std::thread stderr_thread([&]
            {
                pump_handle(stderr_r, &stderr_acc);
                stderr_done.store(true, std::memory_order_release);
            });

            const auto start_tp = std::chrono::steady_clock::now();
            bool terminated = false;
            while (true)
            {
                const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 20);
                if (wait_rc == WAIT_OBJECT_0)
                {
                    break;
                }
                if (options.cancel_token.is_cancelled())
                {
                    result.was_cancelled = true;
                    terminated = true;
                    break;
                }
                if (has_timeout && (std::chrono::steady_clock::now() - start_tp) >= safe_timeout)
                {
                    result.timed_out = true;
                    terminated = true;
                    break;
                }
            }

            if (terminated)
            {
                // Prefer terminating the whole Job Object; fall back to TerminateProcess if unavailable.
                if (job != nullptr)
                {
                    (void)TerminateJobObject(job, 1);
                }
                else
                {
                    (void)TerminateProcess(pi.hProcess, 1);
                }
                (void)WaitForSingleObject(pi.hProcess, static_cast<DWORD>(safe_post_kill.count()));
            }

            // Allow reader threads a bounded window to drain buffered output after process exit.
            const auto drain_deadline = std::chrono::steady_clock::now() + safe_post_kill;
            while ((!stdout_done.load(std::memory_order_acquire) || !stderr_done.load(std::memory_order_acquire))
                && std::chrono::steady_clock::now() < drain_deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            // Break stuck blocking ReadFile calls if an orphaned grandchild still holds a pipe write handle.
            if (!stdout_done.load(std::memory_order_acquire) || !stderr_done.load(std::memory_order_acquire))
            {
                (void)CancelSynchronousIo(stdout_thread.native_handle());
                (void)CancelSynchronousIo(stderr_thread.native_handle());
            }

            CloseHandle(stdout_r);
            CloseHandle(stderr_r);
            if (stdout_thread.joinable())
                stdout_thread.join();
            if (stderr_thread.joinable())
                stderr_thread.join();

            DWORD exit_code = 0;
            if (GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code != STILL_ACTIVE)
            {
                result.exit_code = static_cast<int>(exit_code);
            }

            CloseHandle(pi.hProcess);
            if (job != nullptr)
            {
                CloseHandle(job);
            }
#else
            int stdout_pipe[2]{-1, -1};
            int stderr_pipe[2]{-1, -1};
            if (::pipe(stdout_pipe) != 0 || ::pipe(stderr_pipe) != 0)
            {
                if (stdout_pipe[0] >= 0)
                    ::close(stdout_pipe[0]);
                if (stdout_pipe[1] >= 0)
                    ::close(stdout_pipe[1]);
                if (stderr_pipe[0] >= 0)
                    ::close(stderr_pipe[0]);
                if (stderr_pipe[1] >= 0)
                    ::close(stderr_pipe[1]);
                throw std::runtime_error("pipe() failed for Python subprocess.");
            }

            // Mark all pipe fds FD_CLOEXEC so concurrent spawns never inherit sibling pipe write ends.
            for (int fd : {stdout_pipe[0], stdout_pipe[1], stderr_pipe[0], stderr_pipe[1]})
            {
                (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
            }

            posix_spawn_file_actions_t actions;
            posix_spawn_file_actions_init(&actions);
            posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_adddup2(&actions, stdout_pipe[1], STDOUT_FILENO);
            posix_spawn_file_actions_adddup2(&actions, stderr_pipe[1], STDERR_FILENO);
            posix_spawn_file_actions_addclose(&actions, stdout_pipe[0]);
            posix_spawn_file_actions_addclose(&actions, stdout_pipe[1]);
            posix_spawn_file_actions_addclose(&actions, stderr_pipe[0]);
            posix_spawn_file_actions_addclose(&actions, stderr_pipe[1]);

            // Place the child in its own process group (pgid == child_pid) so kill(-child_pid, ...) hits all
            // descendants.
            posix_spawnattr_t attr;
            posix_spawnattr_init(&attr);
            posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
            posix_spawnattr_setpgroup(&attr, 0);

            std::vector<std::string> argv_storage;
            argv_storage.push_back(exe);
            if (disable_bytecode)
            {
                argv_storage.push_back("-B");
            }
            argv_storage.push_back("-u");
            argv_storage.push_back(options.script_path);
            for (const std::string& arg : options.arguments)
            {
                argv_storage.push_back(arg);
            }
            std::vector<char*> argv;
            argv.reserve(argv_storage.size() + 1);
            for (std::string& s : argv_storage)
            {
                argv.push_back(s.data());
            }
            argv.push_back(nullptr);

            std::map<std::string, std::string> env_map;
            char** raw_env =
#    ifdef __APPLE__
                *_NSGetEnviron();
#    else
                environ;
#    endif
            if (raw_env != nullptr)
            {
                for (char** p = raw_env; *p != nullptr; ++p)
                {
                    std::string entry(*p);
                    const std::size_t eq = entry.find('=');
                    if (eq != std::string::npos)
                    {
                        env_map[entry.substr(0, eq)] = entry.substr(eq + 1);
                    }
                }
            }
            for (const auto& [k, v_opt] : options.environment_overrides)
            {
                if (k.empty())
                {
                    continue;
                }
                if (v_opt.has_value())
                {
                    env_map[k] = *v_opt;
                }
                else
                {
                    env_map.erase(k);
                }
            }
            if (is_bundled)
            {
                // Isolate the bundled interpreter from host PYTHONHOME and user site-packages.
                env_map.erase("PYTHONHOME");
                env_map["PYTHONNOUSERSITE"] = "1";
            }
            if (!options.env_prefix.empty() && !options.endpoint.empty())
            {
                env_map[options.env_prefix + "_PIPE"] = options.endpoint;
                env_map[options.env_prefix + "_TOKEN"] = options.auth_token;
            }
            if (disable_bytecode)
            {
                env_map["PYTHONDONTWRITEBYTECODE"] = "1";
            }
            env_map["PYTHONUNBUFFERED"] = "1";
            env_map["PYTHONUTF8"] = "1";
            if (!options.sdk_directory.empty())
            {
                auto it = env_map.find("PYTHONPATH");
                if (it == env_map.end() || it->second.empty())
                {
                    env_map["PYTHONPATH"] = options.sdk_directory;
                }
                else
                {
                    env_map["PYTHONPATH"] = options.sdk_directory + ":" + it->second;
                }
            }

            std::vector<std::string> env_storage;
            env_storage.reserve(env_map.size());
            std::vector<char*> envp;
            envp.reserve(env_map.size() + 1);
            for (const auto& [k, v] : env_map)
            {
                std::string kv;
                kv.reserve(k.size() + 1 + v.size());
                kv.append(k);
                kv.push_back('=');
                kv.append(v);
                env_storage.push_back(std::move(kv));
                envp.push_back(env_storage.back().data());
            }
            envp.push_back(nullptr);

            pid_t child_pid = -1;
            const int spawn_rc = ::posix_spawn(&child_pid, exe.c_str(), &actions, &attr, argv.data(), envp.data());
            posix_spawnattr_destroy(&attr);
            posix_spawn_file_actions_destroy(&actions);
            // Close parent-owned write ends so EOF is delivered as soon as the child closes stdout/stderr.
            ::close(stdout_pipe[1]);
            ::close(stderr_pipe[1]);

            if (spawn_rc != 0)
            {
                ::close(stdout_pipe[0]);
                ::close(stderr_pipe[0]);
                throw std::runtime_error("Failed to spawn Python process '" + exe + "': " + std::strerror(spawn_rc));
            }

            // Use short poll timeouts so reader threads observe stop_flag even if a grandchild holds the pipe open.
            auto pump_fd = [](int fd, LineAccumulator* acc, std::atomic<bool>* stop_flag)
            {
                char buf[4096];
                while (!stop_flag->load(std::memory_order_acquire))
                {
                    struct pollfd pfd{};
                    pfd.fd = fd;
                    pfd.events = POLLIN;
                    const int prc = ::poll(&pfd, 1, 50);
                    if (prc < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        break;
                    }
                    if (prc == 0)
                    {
                        continue;
                    }
                    const ssize_t n = ::read(fd, buf, sizeof(buf));
                    if (n < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        break;
                    }
                    if (n == 0)
                    {
                        break;
                    }
                    acc->push_chunk(buf, static_cast<std::size_t>(n));
                }
                acc->finish();
            };

            std::atomic<bool> stop_pumps{false};
            std::atomic<bool> stdout_done{false};
            std::atomic<bool> stderr_done{false};
            std::thread stdout_thread([&]
            {
                pump_fd(stdout_pipe[0], &stdout_acc, &stop_pumps);
                stdout_done.store(true, std::memory_order_release);
            });
            std::thread stderr_thread([&]
            {
                pump_fd(stderr_pipe[0], &stderr_acc, &stop_pumps);
                stderr_done.store(true, std::memory_order_release);
            });

            const auto start_tp = std::chrono::steady_clock::now();
            int status = 0;
            bool exited = false;
            bool terminated = false;
            while (true)
            {
                const pid_t w = ::waitpid(child_pid, &status, WNOHANG);
                if (w == child_pid)
                {
                    exited = true;
                    break;
                }
                if (w < 0 && errno != EINTR)
                {
                    break;
                }
                if (options.cancel_token.is_cancelled())
                {
                    result.was_cancelled = true;
                    terminated = true;
                    break;
                }
                if (has_timeout && (std::chrono::steady_clock::now() - start_tp) >= safe_timeout)
                {
                    result.timed_out = true;
                    terminated = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }

            if (terminated)
            {
                // Signal the negative PID to kill the entire child process group, then reap with a bounded deadline.
                (void)::kill(-child_pid, SIGKILL);
                const auto kill_deadline = std::chrono::steady_clock::now() + safe_post_kill;
                while (std::chrono::steady_clock::now() < kill_deadline)
                {
                    const pid_t w = ::waitpid(child_pid, &status, WNOHANG);
                    if (w == child_pid)
                    {
                        exited = true;
                        break;
                    }
                    if (w < 0 && errno != EINTR)
                    {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }

            // Allow reader threads to drain remaining buffered output before forcing stop_pumps.
            const auto drain_deadline = std::chrono::steady_clock::now() + safe_post_kill;
            while ((!stdout_done.load(std::memory_order_acquire) || !stderr_done.load(std::memory_order_acquire))
                && std::chrono::steady_clock::now() < drain_deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            stop_pumps.store(true, std::memory_order_release);
            if (stdout_thread.joinable())
                stdout_thread.join();
            if (stderr_thread.joinable())
                stderr_thread.join();
            ::close(stdout_pipe[0]);
            ::close(stderr_pipe[0]);

            if (exited)
            {
                if (WIFEXITED(status))
                {
                    result.exit_code = WEXITSTATUS(status);
                }
                else if (WIFSIGNALED(status))
                {
                    // Follow POSIX shell convention (128 + signal number) for signal-terminated processes.
                    result.exit_code = 128 + WTERMSIG(status);
                }
            }
#endif

            result.stdout_text = stdout_acc.str();
            result.stderr_text = stderr_acc.str();
            return result;
        }

        /// @brief Launches a Python script as a supervised child process connected to an active host endpoint.
        /// @param[in] options Script path, interpreter override, environment settings, timeout, and callbacks.
        /// @return Captured output, exit code, and timeout/cancellation flags.
        ProcessResult run_script(const ScriptRunOptions& options)
        {
            return run_script_core(options, /*require_endpoint=*/true, /*disable_bytecode=*/false);
        }

    }  // namespace ProcessSupervisor

}  // namespace vivarium
