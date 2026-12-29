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

        constexpr double pid_reuse_grace_seconds = 5.0;
#ifdef _WIN32
        constexpr std::uint64_t windows_epoch_diff_100ns = 116444736000000000ULL;
#endif

        std::int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept
        {
            y -= m <= 2U ? 1 : 0;
            const int era = (y >= 0 ? y : y - 399) / 400;
            const auto yoe = static_cast<unsigned>(y - era * 400);
            const unsigned doy = (153U * (m > 2U ? m - 3U : m + 9U) + 2U) / 5U + d - 1U;
            const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
            return static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
        }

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

        bool is_session_alive(const SessionInfo& info) noexcept
        {
            try
            {
                if (!SessionRegistry::is_process_alive(info.pid))
                {
                    return false;
                }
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

        std::string get_session_directory(std::string_view app_folder_name, std::string_view override_base_dir)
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
            std::string xdg = internal::get_env_utf8("XDG_RUNTIME_DIR");
            if (!xdg.empty() && std::filesystem::exists(xdg))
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

            const std::int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
            const double epoch_secs =
                static_cast<double>(days) * 86400.0 + hour * 3600.0 + minute * 60.0 + second + frac - tz_offset_secs;
            return epoch_secs;
        }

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
                const std::size_t rparen = stat_text.rfind(')');
                if (rparen == std::string::npos || rparen + 2 >= stat_text.size())
                {
                    return std::nullopt;
                }
                std::istringstream iss(stat_text.substr(rparen + 2));
                std::string field;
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

        std::string register_session(
            std::string_view app_folder_name, const SessionInfo& info, std::string_view override_base_dir
        )
        {
            const std::string dir_str = get_session_directory(app_folder_name, override_base_dir);
            const std::filesystem::path dir = internal::path_from_utf8(dir_str);

#ifdef _WIN32
            std::filesystem::create_directories(dir);
#else
            if (!override_base_dir.empty())
            {
                std::filesystem::create_directories(override_base_dir);
                internal::ensure_secure_child_directories(
                    override_base_dir, {std::string(app_folder_name), "sessions"}
                );
            }
            else
            {
                std::string xdg = internal::get_env_utf8("XDG_RUNTIME_DIR");
                if (!xdg.empty() && std::filesystem::exists(xdg))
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
            const std::filesystem::path temp_path =
                dir / internal::path_from_utf8(file_name + "." + internal::random_hex_bytes(8) + ".tmp");

            const std::string json_text = to_json_string(info.to_json());

#ifdef _WIN32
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
            if (!MoveFileExW(temp_path.c_str(), target_path.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                const DWORD err = GetLastError();
                std::error_code ec;
                std::filesystem::remove(temp_path, ec);
                throw std::runtime_error("MoveFileExW failed for session file: " + std::to_string(err));
            }
#else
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
            if (::rename(temp_path.c_str(), target_path.c_str()) != 0)
            {
                const int err = errno;
                (void)::unlink(temp_path.c_str());
                throw std::runtime_error(std::string("rename failed for session file: ") + std::strerror(err));
            }
#endif

            return internal::path_to_utf8(target_path);
        }

        std::vector<SessionInfo> discover_sessions(std::string_view app_folder_name, std::string_view override_base_dir)
        {
            const std::string dir_str = get_session_directory(app_folder_name, override_base_dir);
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
                }
            }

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
