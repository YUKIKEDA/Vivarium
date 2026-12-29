/// @file supervision.hpp
/// @brief Python interpreter discovery and supervised child-process execution utilities.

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

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Identifies the source from which a Python interpreter executable was resolved.
    enum class PythonSource : std::uint8_t
    {
        /// @brief Interpreter path was explicitly supplied by the caller.
        ExplicitPath,
        /// @brief Interpreter was discovered inside the application bundle directory.
        BundledAppDirectory,
        /// @brief Interpreter was discovered from the active virtual environment.
        ActiveVirtualEnv,
        /// @brief Interpreter was discovered by searching the system `PATH`.
        SystemPath,
    };

    /// @brief Validated Python interpreter path and the source that produced it.
    struct PythonResolution
    {
        /// @brief Filesystem path to the validated Python executable.
        std::string executable_path;
        /// @brief Resolution origin of @ref executable_path.
        PythonSource source = PythonSource::SystemPath;
    };

    /// @brief Exception thrown when no usable Python interpreter can be resolved.
    class PythonNotFoundException final : public std::runtime_error
    {
    public:
        /// @brief Constructs an exception describing the failed Python lookup.
        /// @param[in] message Human-readable error message.
        /// @param[in] searched Optional list of candidate locations that were inspected.
        PythonNotFoundException(const std::string& message, std::vector<std::string> searched = {}) :
            std::runtime_error(message),
            searched_locations_(std::move(searched))
        {
        }

        /// @brief Returns the candidate locations searched before failing.
        /// @return Reference to the list of inspected paths or environment sources.
        [[nodiscard]] const std::vector<std::string>& searched_locations() const noexcept
        {
            return searched_locations_;
        }

    private:
        /// @brief Candidate locations inspected during interpreter resolution.
        std::vector<std::string> searched_locations_;
    };

    /// @brief Resolves a usable CPython interpreter with deterministic priority and Store alias filtering.
    namespace PythonLocator
    {

        /// @brief Resolves a usable Python interpreter executable or throws if none is found.
        /// @param[in] preferred_path Optional explicit interpreter path checked first.
        /// @param[in] app_base_dir Optional application base directory searched for a bundled interpreter.
        /// @return Validated executable path and its resolution source.
        /// @throws PythonNotFoundException If no valid CPython interpreter can be located.
        [[nodiscard]] PythonResolution resolve(
            std::string_view preferred_path = {}, std::string_view app_base_dir = {}
        );

        /// @brief Resolves a usable Python interpreter with optional environment overrides.
        /// @param[in] preferred_path Optional explicit interpreter path checked first.
        /// @param[in] app_base_dir Optional application base directory searched for a bundled interpreter.
        /// @param[in] virtual_env_override Optional `VIRTUAL_ENV` override (`std::nullopt` reads process env).
        /// @param[in] path_override Optional `PATH` override (`std::nullopt` reads process env).
        /// @return Validated executable path and its resolution source.
        /// @throws PythonNotFoundException If no valid CPython interpreter can be located.
        [[nodiscard]] PythonResolution resolve_with_env(
            std::string_view preferred_path,
            std::string_view app_base_dir,
            const std::optional<std::string>& virtual_env_override,
            const std::optional<std::string>& path_override
        );

        /// @brief Attempts to resolve a usable Python interpreter without throwing when missing.
        /// @param[in] preferred_path Optional explicit interpreter path checked first.
        /// @param[in] app_base_dir Optional application base directory searched for a bundled interpreter.
        /// @return Validated resolution result, or `std::nullopt` if no usable interpreter was found.
        [[nodiscard]] std::optional<PythonResolution> try_resolve(
            std::string_view preferred_path = {}, std::string_view app_base_dir = {}
        );

        /// @brief Checks whether a candidate interpreter path resides inside the application bundle directory.
        /// @param[in] candidate_path Candidate executable path to test.
        /// @param[in] app_base_dir Optional application base directory; defaults to the running executable directory.
        /// @return `true` if @p candidate_path points to a bundled interpreter under @p app_base_dir.
        [[nodiscard]] bool is_bundled_executable_path(
            std::string_view candidate_path, std::string_view app_base_dir = {}
        );

    }  // namespace PythonLocator

    /// @brief Single stdout or stderr line emitted by a supervised Python script.
    struct ProcessOutput
    {
        /// @brief `true` when @ref line originated from stderr; `false` for stdout.
        bool is_error = false;
        /// @brief Line text captured from the child process stream.
        std::string line;
    };

    /// @brief Final execution result of a supervised Python plugin script run.
    struct ProcessResult
    {
        /// @brief Process exit code, or `-1` if the process failed to exit normally.
        int exit_code = -1;
        /// @brief `true` if execution exceeded the configured timeout and was terminated.
        bool timed_out = false;
        /// @brief `true` if execution was cancelled via the caller's cancellation token.
        bool was_cancelled = false;
        /// @brief Captured stdout text, truncated to `ScriptRunOptions::max_captured_output_chars`.
        std::string stdout_text;
        /// @brief Captured stderr text, truncated to `ScriptRunOptions::max_captured_output_chars`.
        std::string stderr_text;
    };

    /// @brief Options controlling supervised Python script launch, environment injection, and limits.
    struct ScriptRunOptions
    {
        /// @brief Environment variable prefix used to pass endpoint and token to the child script.
        std::string env_prefix;
        /// @brief Active host IPC endpoint passed to the script environment.
        std::string endpoint;
        /// @brief Authentication token passed to the script environment.
        std::string auth_token;
        /// @brief Path to the Python script to execute.
        std::string script_path;
        /// @brief Optional explicit Python interpreter executable path.
        std::string python_executable;
        /// @brief Optional application base directory used to locate and isolate bundled Python runtimes.
        std::string app_base_directory;
        /// @brief Optional directory prepended to `PYTHONPATH` so the script can import the SDK.
        std::string sdk_directory;
        /// @brief Optional environment variable overrides applied before isolation (`std::nullopt` removes key).
        std::vector<std::pair<std::string, std::optional<std::string>>> environment_overrides;
        /// @brief Command-line arguments forwarded to the Python script.
        std::vector<std::string> arguments;
        /// @brief Optional wall-clock execution timeout before terminating the child process tree.
        std::optional<std::chrono::milliseconds> timeout;
        /// @brief Optional streaming callback invoked for each captured stdout/stderr line.
        std::function<void(const ProcessOutput&)> on_output;
        /// @brief Maximum number of characters retained per output stream in `ProcessResult`.
        std::size_t max_captured_output_chars = 1048576u;
        /// @brief Grace period waited for process exit and pipe drain after issuing termination.
        std::chrono::milliseconds post_kill_wait_timeout = std::chrono::milliseconds(3000);
        /// @brief Cooperative cancellation token used to stop the supervised process.
        CancellationToken cancel_token = CancellationToken::none();
    };

    /// @brief Launches, monitors, captures output from, and safely terminates child Python processes.
    namespace ProcessSupervisor
    {

        /// @brief Executes a Python script in a supervised child process with host credentials injected.
        /// @details Resolves a Python interpreter if `options.python_executable` is empty, configures
        /// environment variables for the host endpoint and token, streams stdout/stderr lines, and
        /// terminates the process tree on timeout or cancellation.
        /// @param[in] options Launch, environment, timeout, and output-capture settings.
        /// @return Captured output, exit code, and timeout/cancellation status.
        [[nodiscard]] ProcessResult run_script(const ScriptRunOptions& options);

    }  // namespace ProcessSupervisor

}  // namespace vivarium
