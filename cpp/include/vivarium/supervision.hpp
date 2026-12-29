#pragma once

#include "vivarium/dispatcher.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace vivarium
{

    /// Identifies the source from which a Python interpreter executable was resolved.
    enum class PythonSource : std::uint8_t
    {
        ExplicitPath,
        BundledAppDirectory,
        ActiveVirtualEnv,
        SystemPath,
    };

    /// Validated Python interpreter path and resolution source.
    struct PythonResolution
    {
        std::string executable_path;
        PythonSource source = PythonSource::SystemPath;
    };

    /// Exception thrown when no usable Python interpreter can be resolved.
    class PythonNotFoundException final : public std::runtime_error
    {
    public:
        PythonNotFoundException(const std::string& message, std::vector<std::string> searched = {}) :
            std::runtime_error(message),
            searched_locations_(std::move(searched))
        {
        }

        [[nodiscard]] const std::vector<std::string>& searched_locations() const noexcept
        {
            return searched_locations_;
        }

    private:
        std::vector<std::string> searched_locations_;
    };

    /// Resolves a usable CPython interpreter with deterministic priority and Store alias filtering.
    namespace PythonLocator
    {

        [[nodiscard]] PythonResolution resolve(
            std::string_view preferred_path = {}, std::string_view app_base_dir = {}
        );

        [[nodiscard]] std::optional<PythonResolution> try_resolve(
            std::string_view preferred_path = {}, std::string_view app_base_dir = {}
        );

        [[nodiscard]] bool is_bundled_executable_path(
            std::string_view candidate_path, std::string_view app_base_dir = {}
        );

    }  // namespace PythonLocator

    /// Single stdout/stderr line emitted by a supervised Python script.
    struct ProcessOutput
    {
        bool is_error = false;
        std::string line;
    };

    /// Final execution result of a supervised Python plugin script run.
    struct ProcessResult
    {
        int exit_code = -1;
        bool timed_out = false;
        bool was_cancelled = false;
        std::string stdout_text;
        std::string stderr_text;
    };

    /// Options controlling supervised Python script launch and limits.
    struct ScriptRunOptions
    {
        std::string env_prefix;
        std::string endpoint;
        std::string auth_token;
        std::string script_path;
        std::string python_executable;
        std::string sdk_directory;
        std::vector<std::string> arguments;
        std::optional<std::chrono::milliseconds> timeout;
        std::function<void(const ProcessOutput&)> on_output;
        std::size_t max_captured_output_chars = 1048576u;
        std::chrono::milliseconds post_kill_wait_timeout = std::chrono::milliseconds(3000);
        CancellationToken cancel_token = CancellationToken::none();
    };

    /// Launches, monitors, captures output from, and safely terminates child Python processes.
    namespace ProcessSupervisor
    {

        [[nodiscard]] ProcessResult run_script(const ScriptRunOptions& options);

    }  // namespace ProcessSupervisor

}  // namespace vivarium
