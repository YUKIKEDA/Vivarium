/// @file sdk_emitter.hpp
/// @brief Python SDK package generator matching the C# and Python Vivarium emitters.

#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/schema.hpp"

#include <string>
#include <string_view>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Emits a zero-dependency Python SDK package from an intermediate schema.
    /// @details Produces ruff- and ty-clean Python sources byte-identical to the C#
    /// `VivariumPythonSdkEmitter` and Python `vivarium_codegen` emitters.
    /// @param[in] schema Language-neutral intermediate schema describing enums, DTOs, methods, and events.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk(const Schema& schema, std::string_view output_directory);

    /// @brief Emits a zero-dependency Python SDK package directly from a registered contract.
    /// @details Exports the intermediate schema from @p contract and writes the generated Python SDK
    /// package into @p output_directory.
    /// @param[in] contract Registered Vivarium contract whose schema is exported.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk(const Contract& contract, std::string_view output_directory);

}  // namespace vivarium
