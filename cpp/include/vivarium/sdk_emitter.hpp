/// @file sdk_emitter.hpp
/// @brief Zero-Python-dependency native C++20 Python SDK package generator.

#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/schema.hpp"

#include <string>
#include <string_view>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Emits a zero-dependency Python SDK package directly from serialized schema JSON.
    /// @details Parses @p schema_json into a validated @ref Schema and writes all generated modules,
    /// `.pyi` stubs, `py.typed`, `pyproject.toml`, and embedded `vivarium_sdk_core` runtime files
    /// entirely in memory without invoking an external Python interpreter.
    /// @param[in] schema_json Language-neutral intermediate schema encoded as UTF-8 JSON.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk_from_json(
        std::string_view schema_json, std::string_view output_directory
    );

    /// @brief Emits a zero-dependency Python SDK package from an intermediate schema.
    /// @details Generates `types.py`/`.pyi`, `__init__.py`/`.pyi`, `py.typed`, `pyproject.toml`,
    /// and embedded `vivarium_sdk_core` runtime modules entirely in memory with no Python runtime dependency.
    /// @param[in] schema Language-neutral intermediate schema describing enums, DTOs, methods, and events.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk(const Schema& schema, std::string_view output_directory);

    /// @brief Emits a zero-dependency Python SDK package directly from a registered contract.
    /// @details Exports the intermediate schema from @p contract and renders the Python SDK in memory.
    /// @param[in] contract Registered Vivarium contract whose schema is exported.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @return Path to the generated Python SDK package directory.
    [[nodiscard]] std::string export_python_sdk(const Contract& contract, std::string_view output_directory);

}  // namespace vivarium
