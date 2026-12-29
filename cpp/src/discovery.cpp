/// @file discovery.cpp
/// @brief Implements local session serialization, PID-reuse verification, stale cleanup, and discovery.
/// @details Persists JSON session descriptors via atomic temporary-file writes and validates live
/// ownership with OS process start-time checks across Windows, Linux, and macOS.

#include "vivarium/discovery.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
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
// clang-format off
#    include <windows.h>
#    include <shlobj.h>
// clang-format on
#else
#    include <cerrno>
#    include <csignal>
#    include <fcntl.h>
#    include <unistd.h>
#    ifdef __APPLE__
#        include <libproc.h>
#        include <sys/proc_info.h>
#    endif
#endif

namespace vivarium
{

    namespace
    {

        /// @brief Grace period (in seconds) allowed between recorded session start and OS process creation time.
        constexpr double pid_reuse_grace_seconds = 5.0;
#ifdef _WIN32
        /// @brief Offset in 100-nanosecond ticks between the Windows FILETIME epoch (1601) and Unix epoch (1970).
        constexpr std::uint64_t windows_epoch_diff_100ns = 116444736000000000ULL;
#endif

        /// @brief Converts a proleptic Gregorian calendar date to days since 1970-01-01.
        /// @details Uses Howard Hinnant's civil-to-days algorithm to avoid locale or timezone effects.
        /// @param[in] y Calendar year.
        /// @param[in] m Month in range [1, 12].
        /// @param[in] d Day of month in range [1, 31].
        /// @return Signed day count relative to the Unix epoch (1970-01-01).
        std::int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept
        {
            // Shift January and February to the end of the preceding year so leap days occur last.
            y -= m <= 2U ? 1 : 0;
            const int era = (y >= 0 ? y : y - 399) / 400;
            const auto yoe = static_cast<unsigned>(y - era * 400);
            const unsigned doy = (153U * (m > 2U ? m - 3U : m + 9U) + 2U) / 5U + d - 1U;
            const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
            return static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
        }

        /// @brief Reads the entire binary contents of a file into a string.
        /// @param[in] path Filesystem path to read.
        /// @return File contents, or an empty string if the file could not be opened.
        std::string read_file_bytes(const std::filesystem::path& path)
        {
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs)
            {
                return {};
            }
            std::ostringstream oss;
            oss << ifs.rdbuf();
            return oss.str();
        }

        /// @brief Parses a fixed-width unsigned ASCII decimal field from a string view.
        /// @param[in] s Source string view.
        /// @param[in] pos Starting character offset within @p s.
        /// @param[in] len Exact number of digits to parse.
        /// @param[out] out Receives the parsed non-negative integer on success.
        /// @return True if all @p len characters are within bounds and are ASCII digits; false otherwise.
        bool parse_fixed_digits(std::string_view s, std::size_t pos, std::size_t len, int& out) noexcept
        {
            if (pos + len > s.size())
            {
                return false;
            }
            int value = 0;
            for (std::size_t i = 0; i < len; ++i)
            {
                const char ch = s[pos + i];
                if (ch < '0' || ch > '9')
                {
                    return false;
                }
                value = value * 10 + (ch - '0');
            }
            out = value;
            return true;
        }

        /// @brief Checks whether a discovered session still corresponds to a live owner process.
        /// @details Guards against PID reuse by comparing the OS process start time against the
        /// recorded session start timestamp plus @ref pid_reuse_grace_seconds, and verifies that
        /// POSIX Unix domain socket endpoints still exist on disk.
        /// @param[in] info Session metadata loaded from disk.
        /// @return True if the owning process and transport endpoint appear live; false otherwise.
        bool is_session_alive(const SessionInfo& info) noexcept
        {
            try
            {
                if (!SessionRegistry::is_process_alive(info.pid))
                {
                    return false;
                }
                // Detect PID reuse: if the current OS process started noticeably after the
                // recorded session timestamp, the original host exited and its PID was recycled.
                const auto started_ts = SessionRegistry::parse_iso8601_utc_seconds(info.started_at_utc);
                if (started_ts.has_value())
                {
                    const auto proc_start = SessionRegistry::get_process_start_time_utc_seconds(info.pid);
                    if (proc_start.has_value() && *proc_start > (*started_ts + pid_reuse_grace_seconds))
                    {
                        return false;
                    }
                }
#ifndef _WIN32
                // On POSIX, require the Unix socket path to exist so stale files without a socket are pruned.
                if (info.transport == "unix_socket")
                {
                    std::error_code ec;
                    if (!std::filesystem::exists(info.endpoint, ec))
                    {
                        return false;
                    }
                }
#endif
                return true;
            }
            catch (...)
            {
                // Treat unexpected OS lookup failures as non-live during discovery cleanup.
                return false;
            }
        }

    }  // namespace

    /// @brief Serializes this session descriptor to a JSON object matching C# and Python discovery schemas.
    /// @return JSON object containing session metadata; omits @c windowTitle when unset.
    JsonValue SessionInfo::to_json() const
    {
        JsonObject obj;
        obj.set("pid", static_cast<std::int64_t>(pid));
        obj.set("instanceId", instance_id);
        obj.set("packageName", package_name);
        obj.set("transport", transport);
        obj.set("endpoint", endpoint);
        obj.set("token", token);
        if (window_title.has_value())
        {
            obj.set("windowTitle", *window_title);
        }
        obj.set("startedAtUtc", started_at_utc);
        return obj;
    }

    /// @brief Deserializes a @ref SessionInfo from a JSON value.
    /// @details Requires @c pid (integer), @c endpoint (string), and @c token (string); optional fields
    /// are populated when present with the expected JSON type.
    /// @param[in] val Parsed JSON value to inspect.
    /// @return Populated @ref SessionInfo if required fields are valid; otherwise @c std::nullopt.
    std::optional<SessionInfo> SessionInfo::from_json(const JsonValue& val)
    {
        if (!val.is_object())
        {
            return std::nullopt;
        }
        const JsonObject& obj = val.as_object();
        const JsonValue* pid_v = obj.find("pid");
        const JsonValue* ep_v = obj.find("endpoint");
        const JsonValue* tok_v = obj.find("token");
        // Reject descriptors missing the minimum fields needed to connect and check liveness.
        if (pid_v == nullptr || !pid_v->is_int64() || ep_v == nullptr || !ep_v->is_string() || tok_v == nullptr
            || !tok_v->is_string())
        {
            return std::nullopt;
        }

        SessionInfo info;
        info.pid = static_cast<int>(pid_v->as_int64());
        if (const JsonValue* v = obj.find("instanceId"); v != nullptr && v->is_string())
        {
            info.instance_id = v->as_string();
        }
        if (const JsonValue* v = obj.find("packageName"); v != nullptr && v->is_string())
        {
            info.package_name = v->as_string();
        }
        if (const JsonValue* v = obj.find("transport"); v != nullptr && v->is_string())
        {
            info.transport = v->as_string();
        }
        info.endpoint = ep_v->as_string();
        info.token = tok_v->as_string();
        if (const JsonValue* v = obj.find("windowTitle"); v != nullptr && v->is_string())
        {
            info.window_title = v->as_string();
        }
        if (const JsonValue* v = obj.find("startedAtUtc"); v != nullptr && v->is_string())
        {
            info.started_at_utc = v->as_string();
        }
        return info;
    }

    namespace SessionRegistry
    {

        /// @brief Computes the directory path where session discovery JSON files are stored.
        /// @details Uses @p override_base_dir when provided; otherwise selects @c LOCALAPPDATA on Windows
        /// (falling back to @c USERPROFILE/AppData/Local) or @c XDG_RUNTIME_DIR / per-user temp directory on POSIX.
        /// @param[in] app_folder_name Application-specific subdirectory name; must be non-empty.
        /// @param[in] override_base_dir Optional base directory overriding the platform default.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
        /// @return UTF-8 path to the @c sessions directory.
        /// @throws std::invalid_argument If @p app_folder_name is empty.
        std::string get_session_directory(
            std::string_view app_folder_name,
            std::string_view override_base_dir,
            const std::optional<std::string>& xdg_runtime_dir_override
        )
        {
            if (app_folder_name.empty())
            {
                throw std::invalid_argument("app_folder_name must not be empty.");
            }
            if (!override_base_dir.empty())
            {
                return internal::path_to_utf8(
                    internal::path_from_utf8(override_base_dir) / internal::path_from_utf8(app_folder_name) / "sessions"
                );
            }
#ifdef _WIN32
            (void)xdg_runtime_dir_override;
            std::string base = internal::get_env_utf8("LOCALAPPDATA");
            if (base.empty())
            {
                std::string profile = internal::get_env_utf8("USERPROFILE");
                base = internal::path_to_utf8(internal::path_from_utf8(profile) / "AppData" / "Local");
            }
            return internal::path_to_utf8(
                internal::path_from_utf8(base) / internal::path_from_utf8(app_folder_name) / "sessions"
            );
#else
            // Prefer a valid rooted XDG_RUNTIME_DIR; otherwise fall back to a hardened per-user directory under temp.
            const std::string xdg = xdg_runtime_dir_override.has_value() ? *xdg_runtime_dir_override
                                                                         : internal::get_env_utf8("XDG_RUNTIME_DIR");
            if (!xdg.empty() && std::filesystem::path(xdg).is_absolute() && std::filesystem::is_directory(xdg)
                && !std::filesystem::is_symlink(xdg))
            {
                return (std::filesystem::path(xdg) / app_folder_name / "sessions").string();
            }
            return (
                std::filesystem::temp_directory_path() / ("vivarium-" + internal::current_username()) / app_folder_name
                / "sessions"
            )
                .string();
#endif
        }

        /// @brief Formats the current UTC system time as an ISO-8601 timestamp with microsecond precision.
        /// @return Timestamp formatted as @c YYYY-MM-DDTHH:MM:SS.ffffffZ.
        std::string format_utc_now_iso8601()
        {
            using namespace std::chrono;
            const auto now = system_clock::now();
            const auto secs = floor<seconds>(now);
            const auto micros = duration_cast<microseconds>(now - secs).count();
            const std::time_t tt = system_clock::to_time_t(secs);
            std::tm utc{};
#ifdef _WIN32
            gmtime_s(&utc, &tt);
#else
            gmtime_r(&tt, &utc);
#endif
            char buf[64];
            std::snprintf(
                buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%06lldZ", utc.tm_year + 1900, utc.tm_mon + 1,
                utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<long long>(micros)
            );
            return std::string(buf);
        }

        /// @brief Parses an ISO-8601 timestamp into UTC seconds since the Unix epoch.
        /// @details Supports optional surrounding spaces/tabs, fractional seconds, trailing @c Z/@c z,
        /// and numeric @c +HH:MM / @c +HHMM timezone offsets.
        /// @param[in] text ISO-8601 timestamp string to parse.
        /// @return UTC Unix epoch timestamp in seconds, or @c std::nullopt if @p text is malformed.
        std::optional<double> parse_iso8601_utc_seconds(std::string_view text)
        {
            while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
            {
                text.remove_prefix(1);
            }
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
            {
                text.remove_suffix(1);
            }
            if (text.size() < 19)
            {
                return std::nullopt;
            }

            int year = 0;
            int month = 0;
            int day = 0;
            int hour = 0;
            int minute = 0;
            int second = 0;
            // Parse the required fixed-width YYYY-MM-DDTHH:MM:SS prefix.
            if (!parse_fixed_digits(text, 0, 4, year) || text[4] != '-' || !parse_fixed_digits(text, 5, 2, month)
                || text[7] != '-' || !parse_fixed_digits(text, 8, 2, day) || text[10] != 'T'
                || !parse_fixed_digits(text, 11, 2, hour) || text[13] != ':' || !parse_fixed_digits(text, 14, 2, minute)
                || text[16] != ':' || !parse_fixed_digits(text, 17, 2, second))
            {
                return std::nullopt;
            }

            std::size_t idx = 19;
            double frac = 0.0;
            if (idx < text.size() && text[idx] == '.')
            {
                ++idx;
                double place = 0.1;
                while (idx < text.size() && text[idx] >= '0' && text[idx] <= '9')
                {
                    frac += static_cast<double>(text[idx] - '0') * place;
                    place *= 0.1;
                    ++idx;
                }
            }

            double tz_offset_secs = 0.0;
            if (idx < text.size())
            {
                if (text[idx] == 'Z' || text[idx] == 'z')
                {
                    tz_offset_secs = 0.0;
                }
                else if (text[idx] == '+' || text[idx] == '-')
                {
                    const double sign = text[idx] == '+' ? 1.0 : -1.0;
                    int tzh = 0;
                    int tzm = 0;
                    const bool has_colon_tz = parse_fixed_digits(text, idx + 1, 2, tzh) && idx + 3 < text.size()
                        && text[idx + 3] == ':' && parse_fixed_digits(text, idx + 4, 2, tzm);
                    const bool has_compact_tz = !has_colon_tz && parse_fixed_digits(text, idx + 1, 2, tzh)
                        && parse_fixed_digits(text, idx + 3, 2, tzm);
                    if (has_colon_tz || has_compact_tz)
                    {
                        tz_offset_secs = sign * (static_cast<double>(tzh) * 3600.0 + static_cast<double>(tzm) * 60.0);
                    }
                }
            }

            // Subtract the timezone offset to normalize local timestamp values back to UTC.
            const std::int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
            const double epoch_secs =
                static_cast<double>(days) * 86400.0 + hour * 3600.0 + minute * 60.0 + second + frac - tz_offset_secs;
            return epoch_secs;
        }

        /// @brief Checks whether a process with the given PID is currently running.
        /// @details Uses @c OpenProcess + @c GetExitCodeProcess on Windows and signal 0 (@c kill(pid, 0))
        /// on POSIX, treating @c EPERM as alive because the process exists under another user.
        /// @param[in] pid OS process identifier to probe.
        /// @return True if @p pid refers to a live process; false otherwise.
        bool is_process_alive(int pid) noexcept
        {
            if (pid <= 0)
            {
                return false;
            }
#ifdef _WIN32
            HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
            if (handle == nullptr)
            {
                return false;
            }
            DWORD exit_code = 0;
            const BOOL ok = GetExitCodeProcess(handle, &exit_code);
            CloseHandle(handle);
            return ok && exit_code == STILL_ACTIVE;
#else
            if (::kill(pid, 0) == 0)
            {
                return true;
            }
            return errno == EPERM;
#endif
        }

        /// @brief Queries the creation time of a running process in UTC seconds since the Unix epoch.
        /// @details Uses @c GetProcessTimes on Windows, @c /proc/<pid>/stat + @c btime on Linux,
        /// and @c proc_pidinfo(PROC_PIDTBSDINFO) on macOS to support PID-reuse detection.
        /// @param[in] pid OS process identifier to query.
        /// @return Process start timestamp in UTC epoch seconds, or @c std::nullopt if unavailable.
        std::optional<double> get_process_start_time_utc_seconds(int pid) noexcept
        {
            if (pid <= 0)
            {
                return std::nullopt;
            }
#ifdef _WIN32
            HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
            if (handle == nullptr)
            {
                return std::nullopt;
            }
            FILETIME creation{};
            FILETIME exit_ft{};
            FILETIME kernel_ft{};
            FILETIME user_ft{};
            const BOOL ok = GetProcessTimes(handle, &creation, &exit_ft, &kernel_ft, &user_ft);
            CloseHandle(handle);
            if (!ok)
            {
                return std::nullopt;
            }
            // Convert FILETIME (100ns ticks since 1601-01-01) to Unix epoch seconds.
            const std::uint64_t ticks = (static_cast<std::uint64_t>(creation.dwHighDateTime) << 32)
                | static_cast<std::uint64_t>(creation.dwLowDateTime);
            if (ticks < windows_epoch_diff_100ns)
            {
                return std::nullopt;
            }
            return static_cast<double>(ticks - windows_epoch_diff_100ns) / 10000000.0;
#elif defined(__linux__)
            try
            {
                const std::string stat_text = read_file_bytes("/proc/" + std::to_string(pid) + "/stat");
                // Anchor after the last ')' because the process comm field may contain spaces or parentheses.
                const std::size_t rparen = stat_text.rfind(')');
                if (rparen == std::string::npos || rparen + 2 >= stat_text.size())
                {
                    return std::nullopt;
                }
                std::istringstream iss(stat_text.substr(rparen + 2));
                std::string field;
                // Field 22 (starttime in clock ticks since boot) is the 20th token after ')'.
                for (int i = 0; i < 20; ++i)
                {
                    if (!(iss >> field))
                    {
                        return std::nullopt;
                    }
                }
                const double start_ticks = std::stod(field);
                const long clk_tck = ::sysconf(_SC_CLK_TCK);
                if (clk_tck <= 0)
                {
                    return std::nullopt;
                }
                std::ifstream proc_stat("/proc/stat");
                std::string line;
                while (std::getline(proc_stat, line))
                {
                    if (line.starts_with("btime "))
                    {
                        const double btime = std::stod(line.substr(6));
                        return btime + (start_ticks / static_cast<double>(clk_tck));
                    }
                }
                return std::nullopt;
            }
            catch (...)
            {
                return std::nullopt;
            }
#elif defined(__APPLE__)
            struct proc_bsdinfo info{};
            const int ret = ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, static_cast<int>(sizeof(info)));
            if (ret != static_cast<int>(sizeof(info)) || info.pbi_start_tvsec == 0)
            {
                return std::nullopt;
            }
            return static_cast<double>(info.pbi_start_tvsec) + (static_cast<double>(info.pbi_start_tvusec) / 1000000.0);
#else
            return std::nullopt;
#endif
        }

        /// @brief Removes malformed or stale @c .json session files from @p session_directory.
        /// @details Files whose JSON fails to parse, fails @ref SessionInfo::from_json, or fails
        /// @ref is_session_alive are deleted. Empty files are skipped to avoid racing concurrent writers.
        /// @param[in] session_directory UTF-8 path to the session registry directory.
        /// @return Number of stale session files removed.
        std::size_t purge_stale_sessions(std::string_view session_directory)
        {
            const std::filesystem::path dir = internal::path_from_utf8(session_directory);
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec))
            {
                return 0;
            }

            std::size_t removed = 0;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
            {
                if (!entry.is_regular_file(ec) || entry.path().extension() != ".json")
                {
                    continue;
                }
                bool should_delete = false;
                try
                {
                    const std::string content = read_file_bytes(entry.path());
                    if (!content.empty())
                    {
                        const JsonValue parsed = parse_json(content);
                        const auto info = SessionInfo::from_json(parsed);
                        if (!info.has_value() || !is_session_alive(*info))
                        {
                            should_delete = true;
                        }
                    }
                }
                catch (const JsonParseException&)
                {
                    should_delete = true;
                }
                catch (...)
                {
                    // Preserve entries when unexpected I/O errors prevent reliable staleness checks.
                    should_delete = false;
                }

                if (should_delete)
                {
                    std::error_code rm_ec;
                    if (std::filesystem::remove(entry.path(), rm_ec))
                    {
                        ++removed;
                    }
                }
            }
            return removed;
        }

        /// @brief Atomically writes a session discovery file into the platform session directory.
        /// @details Ensures directory creation (with secure permissions on POSIX), purges stale
        /// entries, writes JSON to a unique @c .tmp sibling file created exclusively, and replaces
        /// the final @c <pid>_<instance_id>.json path via @c MoveFileExW or POSIX @c rename.
        /// @param[in] app_folder_name Application-specific folder name under the base session directory.
        /// @param[in] info Session metadata to serialize and publish.
        /// @param[in] override_base_dir Optional base directory overriding the platform default.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
        /// @return UTF-8 path to the published session JSON file.
        /// @throws std::invalid_argument If @p app_folder_name is empty.
        /// @throws std::runtime_error If creating, writing, or atomically renaming the temporary file fails.
        std::string register_session(
            std::string_view app_folder_name,
            const SessionInfo& info,
            std::string_view override_base_dir,
            const std::optional<std::string>& xdg_runtime_dir_override
        )
        {
            const std::string dir_str =
                get_session_directory(app_folder_name, override_base_dir, xdg_runtime_dir_override);
            const std::filesystem::path dir = internal::path_from_utf8(dir_str);

#ifdef _WIN32
            std::filesystem::create_directories(dir);
#else
            // Enforce owner-only permissions on session directories created under shared POSIX roots.
            if (!override_base_dir.empty())
            {
                std::filesystem::create_directories(override_base_dir);
                internal::ensure_secure_child_directories(
                    override_base_dir, {std::string(app_folder_name), "sessions"}
                );
            }
            else
            {
                const std::string xdg = xdg_runtime_dir_override.has_value()
                    ? *xdg_runtime_dir_override
                    : internal::get_env_utf8("XDG_RUNTIME_DIR");
                if (!xdg.empty() && std::filesystem::path(xdg).is_absolute() && std::filesystem::is_directory(xdg)
                    && !std::filesystem::is_symlink(xdg))
                {
                    internal::ensure_secure_child_directories(xdg, {std::string(app_folder_name), "sessions"});
                }
                else
                {
                    const std::string tmp_root = std::filesystem::temp_directory_path().string();
                    std::filesystem::create_directories(tmp_root);
                    internal::ensure_secure_child_directories(
                        tmp_root, {"vivarium-" + internal::current_username(), std::string(app_folder_name), "sessions"}
                    );
                }
            }
#endif

            (void)purge_stale_sessions(dir_str);

            const std::string file_name = std::to_string(info.pid) + "_" + info.instance_id + ".json";
            const std::filesystem::path target_path = dir / internal::path_from_utf8(file_name);
            // Write to a randomly suffixed temp file first so readers never observe truncated JSON.
            const std::filesystem::path temp_path =
                dir / internal::path_from_utf8(file_name + "." + internal::random_hex_bytes(8) + ".tmp");

            const std::string json_text = to_json_string(info.to_json());

#ifdef _WIN32
            // CREATE_NEW prevents following or overwriting a pre-existing file at temp_path.
            HANDLE hfile =
                CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hfile == INVALID_HANDLE_VALUE)
            {
                throw std::runtime_error("Failed to create temp session file: " + std::to_string(GetLastError()));
            }
            DWORD written = 0;
            const BOOL ok = WriteFile(hfile, json_text.data(), static_cast<DWORD>(json_text.size()), &written, nullptr);
            CloseHandle(hfile);
            if (!ok || written != json_text.size())
            {
                std::error_code ec;
                std::filesystem::remove(temp_path, ec);
                throw std::runtime_error("Failed to write temp session file.");
            }
            // Atomically swap the completed temp file into place over any previous descriptor.
            if (!MoveFileExW(temp_path.c_str(), target_path.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                const DWORD err = GetLastError();
                std::error_code ec;
                std::filesystem::remove(temp_path, ec);
                throw std::runtime_error("MoveFileExW failed for session file: " + std::to_string(err));
            }
#else
            // O_EXCL | 0600 prevents symlink/clobber races and restricts the auth token to the owner.
            const int fd = ::open(temp_path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
            if (fd < 0)
            {
                throw std::runtime_error(std::string("Failed to create temp session file: ") + std::strerror(errno));
            }
            std::size_t off = 0;
            while (off < json_text.size())
            {
                const ssize_t n = ::write(fd, json_text.data() + off, json_text.size() - off);
                if (n < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    const int err = errno;
                    ::close(fd);
                    (void)::unlink(temp_path.c_str());
                    throw std::runtime_error(std::string("Failed to write session file: ") + std::strerror(err));
                }
                off += static_cast<std::size_t>(n);
            }
            ::close(fd);
            // Atomic rename guarantees readers only ever observe a fully written session file.
            if (::rename(temp_path.c_str(), target_path.c_str()) != 0)
            {
                const int err = errno;
                (void)::unlink(temp_path.c_str());
                throw std::runtime_error(std::string("rename failed for session file: ") + std::strerror(err));
            }
#endif

            return internal::path_to_utf8(target_path);
        }

        /// @brief Enumerates live registered sessions sorted newest-first.
        /// @details Skips unreadable, malformed, and stale entries without modifying disk state.
        /// Ties in @c started_at_utc are broken by descending PID and then descending @c instance_id.
        /// @param[in] app_folder_name Application-specific folder name under the base session directory.
        /// @param[in] override_base_dir Optional base directory overriding the platform default.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
        /// @return Vector of live @ref SessionInfo records ordered from newest to oldest.
        std::vector<SessionInfo> discover_sessions(
            std::string_view app_folder_name,
            std::string_view override_base_dir,
            const std::optional<std::string>& xdg_runtime_dir_override
        )
        {
            const std::string dir_str =
                get_session_directory(app_folder_name, override_base_dir, xdg_runtime_dir_override);
            const std::filesystem::path dir = internal::path_from_utf8(dir_str);
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec))
            {
                return {};
            }

            std::vector<SessionInfo> out;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
            {
                if (!entry.is_regular_file(ec) || entry.path().extension() != ".json")
                {
                    continue;
                }
                try
                {
                    const std::string content = read_file_bytes(entry.path());
                    if (content.empty())
                    {
                        continue;
                    }
                    const JsonValue parsed = parse_json(content);
                    auto info = SessionInfo::from_json(parsed);
                    if (info.has_value() && is_session_alive(*info))
                    {
                        out.push_back(std::move(*info));
                    }
                }
                catch (...)
                {
                    // Ignore malformed or transiently unreadable files during passive discovery.
                }
            }

            // Order newest session first, falling back to PID and instance_id for deterministic ties.
            std::ranges::sort(
                out, [](const SessionInfo& a, const SessionInfo& b)
            {
                const double ta = parse_iso8601_utc_seconds(a.started_at_utc).value_or(0.0);
                const double tb = parse_iso8601_utc_seconds(b.started_at_utc).value_or(0.0);
                if (ta != tb)
                {
                    return ta > tb;
                }
                if (a.pid != b.pid)
                {
                    return a.pid > b.pid;
                }
                return a.instance_id > b.instance_id;
            }
            );
            return out;
        }

    }  // namespace SessionRegistry

}  // namespace vivarium
