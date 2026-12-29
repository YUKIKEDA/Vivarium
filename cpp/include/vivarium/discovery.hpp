#pragma once

#include "vivarium/json.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vivarium
{

    /// Session metadata written to disk for external IDE / Jupyter auto-discovery.
    struct SessionInfo
    {
        int pid = 0;
        std::string instance_id;
        std::string package_name;
        std::string transport;  // "named_pipe" or "unix_socket"
        std::string endpoint;
        std::string token;
        std::optional<std::string> window_title;
        std::string started_at_utc;

        [[nodiscard]] JsonValue to_json() const;
        [[nodiscard]] static std::optional<SessionInfo> from_json(const JsonValue& val);
    };

    /// Publishes and cleans up local session discovery files matching C# and Python discovery logic.
    namespace SessionRegistry
    {

        [[nodiscard]] std::string get_session_directory(
            std::string_view app_folder_name, std::string_view override_base_dir = {}
        );

        [[nodiscard]] std::string format_utc_now_iso8601();

        [[nodiscard]] std::optional<double> parse_iso8601_utc_seconds(std::string_view text);

        [[nodiscard]] bool is_process_alive(int pid) noexcept;

        [[nodiscard]] std::optional<double> get_process_start_time_utc_seconds(int pid) noexcept;

        std::size_t purge_stale_sessions(std::string_view session_directory);

        [[nodiscard]] std::string register_session(
            std::string_view app_folder_name, const SessionInfo& info, std::string_view override_base_dir = {}
        );

        [[nodiscard]] std::vector<SessionInfo> discover_sessions(
            std::string_view app_folder_name, std::string_view override_base_dir = {}
        );

    }  // namespace SessionRegistry

}  // namespace vivarium
