/// @file sdk_emitter.hpp
/// @brief Python SDK package generator backed by the embedded `vivarium_codegen/emitter.py` script.

#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/schema.hpp"

#include <string>
#include <string_view>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Emits a zero-dependency Python SDK package directly from a serialized schema JSON document.
    /// @details Parses @p schema_json to extract `packageName`, stages the embedded `emitter.py` and
    /// `vivarium_sdk_core/*.py` modules into a temporary directory, and executes the emitter.
    /// @param[in] schema_json Language-neutral intermediate schema encoded as UTF-8 JSON.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @param[in] python_executable Optional explicit Python interpreter path; auto-resolved when empty.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk_from_json(
        std::string_view schema_json, std::string_view output_directory, std::string_view python_executable = {}
    );

    /// @brief Emits a zero-dependency Python SDK package from an intermediate schema.
    /// @details Extracts the embedded `vivarium_codegen/emitter.py` and `vivarium_sdk_core/*.py`
    /// modules into a temporary staging directory and executes them with the resolved Python interpreter.
    /// @param[in] schema Language-neutral intermediate schema describing enums, DTOs, methods, and events.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @param[in] python_executable Optional explicit Python interpreter path; auto-resolved when empty.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk(
        const Schema& schema, std::string_view output_directory, std::string_view python_executable = {}
    );

    /// @brief Emits a zero-dependency Python SDK package directly from a registered contract.
    /// @details Exports the intermediate schema from @p contract and invokes the embedded Python SDK emitter.
    /// @param[in] contract Registered Vivarium contract whose schema is exported.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @param[in] python_executable Optional explicit Python interpreter path; auto-resolved when empty.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk(
        const Contract& contract, std::string_view output_directory, std::string_view python_executable = {}
    );

}  // namespace vivarium
