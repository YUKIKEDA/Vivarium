/// @file discovery.hpp
/// @brief Local session metadata serialization and discovery registry utilities.

#pragma once

#include "vivarium/json.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Session metadata written to disk for external IDE and Jupyter auto-discovery.
    struct SessionInfo
    {
        /// @brief Operating system process ID of the running host.
        int pid = 0;
        /// @brief Unique identifier assigned to the host instance.
        std::string instance_id;
        /// @brief Package name exposed by the host contract.
        std::string package_name;
        /// @brief IPC transport name (`"named_pipe"` on Windows or `"unix_socket"` on POSIX).
        std::string transport;
        /// @brief Named pipe or Unix domain socket endpoint path.
        std::string endpoint;
        /// @brief Authentication token required for session handshake.
        std::string token;
        /// @brief Optional host window title displayed by external clients.
        std::optional<std::string> window_title;
        /// @brief UTC host start timestamp formatted as ISO-8601 text.
        std::string started_at_utc;

        /// @brief Serializes this session descriptor to a JSON object.
        /// @return JSON representation of the session metadata.
        [[nodiscard]] JsonValue to_json() const;

        /// @brief Parses a session descriptor from a JSON value.
        /// @param[in] val JSON value expected to represent a session metadata object.
        /// @return Parsed session descriptor, or `std::nullopt` if required fields are missing or invalid.
        [[nodiscard]] static std::optional<SessionInfo> from_json(const JsonValue& val);
    };

    /// @brief Publishes, enumerates, and cleans up local session discovery files.
    /// @details Matches the C# and Python Vivarium discovery layout and stale-entry pruning rules.
    namespace SessionRegistry
    {

        /// @brief Resolves the filesystem directory storing session discovery files.
        /// @param[in] app_folder_name Application-specific subdirectory name under the base data path.
        /// @param[in] override_base_dir Optional base directory overriding the platform default.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override (`std::nullopt` reads env,
        /// empty string forces `/tmp/vivarium-<user>` fallback).
        /// @return Full path to the session discovery directory.
        [[nodiscard]] std::string get_session_directory(
            std::string_view app_folder_name,
            std::string_view override_base_dir = {},
            const std::optional<std::string>& xdg_runtime_dir_override = std::nullopt
        );

        /// @brief Formats the current UTC wall-clock time as an ISO-8601 timestamp string.
        /// @return ISO-8601 UTC timestamp string.
        [[nodiscard]] std::string format_utc_now_iso8601();

        /// @brief Parses an ISO-8601 UTC timestamp string into seconds since the Unix epoch.
        /// @param[in] text ISO-8601 UTC timestamp string to parse.
        /// @return Epoch timestamp in seconds, or `std::nullopt` if @p text is invalid.
        [[nodiscard]] std::optional<double> parse_iso8601_utc_seconds(std::string_view text);

        /// @brief Checks whether a process with the given PID is currently alive.
        /// @param[in] pid Operating system process identifier.
        /// @return `true` if the process appears to be running, otherwise `false`.
        [[nodiscard]] bool is_process_alive(int pid) noexcept;

        /// @brief Queries the UTC start time of a running process in Unix epoch seconds.
        /// @param[in] pid Operating system process identifier.
        /// @return Process start time in seconds since the Unix epoch, or `std::nullopt` if unavailable.
        [[nodiscard]] std::optional<double> get_process_start_time_utc_seconds(int pid) noexcept;

        /// @brief Removes discovery files whose owning processes have exited or been reused.
        /// @param[in] session_directory Directory containing session discovery JSON files.
        /// @return Number of stale session files removed.
        std::size_t purge_stale_sessions(std::string_view session_directory);

        /// @brief Writes a session discovery file for an active host instance.
        /// @param[in] app_folder_name Application-specific subdirectory name under the base data path.
        /// @param[in] info Session metadata to persist to disk.
        /// @param[in] override_base_dir Optional base directory overriding the platform default.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override (`std::nullopt` reads env,
        /// empty string forces `/tmp/vivarium-<user>` fallback).
        /// @return Full path to the written session discovery file.
        [[nodiscard]] std::string register_session(
            std::string_view app_folder_name,
            const SessionInfo& info,
            std::string_view override_base_dir = {},
            const std::optional<std::string>& xdg_runtime_dir_override = std::nullopt
        );

        /// @brief Discovers currently active host sessions for the given application folder.
        /// @param[in] app_folder_name Application-specific subdirectory name under the base data path.
        /// @param[in] override_base_dir Optional base directory overriding the platform default.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
        /// @return List of active session descriptors found in the discovery directory.
        [[nodiscard]] std::vector<SessionInfo> discover_sessions(
            std::string_view app_folder_name,
            std::string_view override_base_dir = {},
            const std::optional<std::string>& xdg_runtime_dir_override = std::nullopt
        );

    }  // namespace SessionRegistry

}  // namespace vivarium
