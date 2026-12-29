/// @file standalone_python.hpp
/// @brief Internal helper for executing standalone Python utility scripts such as the embedded SDK emitter.

#pragma once

#include "vivarium/supervision.hpp"

#include <string>
#include <string_view>
#include <vector>

/// @brief Internal runtime helpers for Vivarium.
namespace vivarium::internal
{

    /// @brief Runs a Python script without requiring an active host IPC endpoint or writing bytecode caches.
    /// @param[in] script_path Filesystem path to the Python script to execute.
    /// @param[in] python_executable Optional explicit Python interpreter path; auto-resolved when empty.
    /// @param[in] arguments Command-line arguments forwarded to the script.
    /// @return Captured stdout, stderr, exit code, and timeout flags.
    [[nodiscard]] ProcessResult run_standalone_python_script(
        std::string_view script_path, std::string_view python_executable, const std::vector<std::string>& arguments
    );

}  // namespace vivarium::internal
