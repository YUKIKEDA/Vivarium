#pragma once

#include <string>
#include <string_view>

#include "vivarium/contract.hpp"
#include "vivarium/schema.hpp"

namespace vivarium {

/// Emits a zero-dependency, ruff- and ty-clean Python SDK package byte-identical
/// to C# VivariumPythonSdkEmitter and Python vivarium_codegen.
[[nodiscard]] std::string export_python_sdk(
    const Schema& schema,
    std::string_view output_directory);

/// Parses a vivarium.schema.json string and emits the Python SDK package.
[[nodiscard]] std::string export_python_sdk(
    const Contract& contract,
    std::string_view output_directory);

} // namespace vivarium
