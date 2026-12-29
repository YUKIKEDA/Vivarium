/// @file sdk_emitter.cpp
/// @brief Implementation of the zero-Python-dependency native C++20 Python SDK package emitter.
/// @details Generates ruff- and ty-clean Python runtime modules, typed DTO/enum definitions,
/// `.pyi` stub files, `py.typed`, and `pyproject.toml` entirely in memory with zero external
/// Python interpreter dependency.

#include "vivarium/sdk_emitter.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "sdk_core_embedded.hpp"
#include "sdk_emitter_internal.hpp"
#include "utf8_path.hpp"

namespace vivarium
{

    namespace
    {

        /// @brief Validates that @p name is a safe single-segment Python package identifier.
        /// @param[in] name Candidate package name.
        /// @throws std::invalid_argument If empty or containing invalid/path-traversal characters.
        void validate_package_name(std::string_view name)
        {
            if (name.empty())
            {
                throw std::invalid_argument("Schema package_name must not be empty.");
            }
            const auto is_start = [](char c) noexcept
            {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
            };
            const auto is_cont = [](char c) noexcept
            {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
            };
            if (!is_start(name.front()))
            {
                throw std::invalid_argument(
                    "Schema package_name must be a valid single-segment Python identifier: '" + std::string(name) + "'."
                );
            }
            for (char c : name)
            {
                if (!is_cont(c))
                {
                    throw std::invalid_argument(
                        "Schema package_name must be a valid single-segment Python identifier: '" + std::string(name)
                        + "'."
                    );
                }
            }
        }

        /// @brief Writes raw bytes in binary mode to @p path, failing loudly on I/O errors.
        /// @param[in] path Destination file path.
        /// @param[in] data Pointer to raw bytes to write.
        /// @param[in] size Number of bytes starting at @p data.
        /// @throws std::runtime_error If opening or writing the file fails.
        void write_bytes_file(const std::filesystem::path& path, const unsigned char* data, std::size_t size)
        {
            // Always write in binary mode so generated Python files keep LF line endings on Windows.
            std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs)
            {
                throw std::runtime_error("Failed to open output file: " + internal::path_to_utf8(path));
            }
            if (size > 0)
            {
                ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                if (!ofs)
                {
                    throw std::runtime_error("Failed to write output file: " + internal::path_to_utf8(path));
                }
            }
        }

        /// @brief Writes UTF-8 text in binary mode to preserve LF line endings verbatim.
        /// @param[in] path Destination file path.
        /// @param[in] text UTF-8 text contents to write.
        /// @throws std::runtime_error If opening or writing the file fails.
        void write_text_file(const std::filesystem::path& path, std::string_view text)
        {
            write_bytes_file(path, reinterpret_cast<const unsigned char*>(text.data()), text.size());
        }

    }  // namespace

    /// @brief Emits a zero-dependency Python SDK package directly from serialized `vivarium.schema.json`.
    /// @param[in] schema_json Language-neutral intermediate schema encoded as UTF-8 JSON.
    /// @param[in] output_directory Filesystem directory where the generated package files are written.
    /// @return UTF-8 path to the emitted Python package directory.
    /// @throws JsonParseException If @p schema_json is malformed JSON.
    /// @throws std::invalid_argument If schema fields or @p output_directory are invalid.
    /// @throws std::runtime_error If writing any generated file fails.
    std::string export_python_sdk_from_json(std::string_view schema_json, std::string_view output_directory)
    {
        if (schema_json.empty())
        {
            throw std::invalid_argument("schema_json must not be empty.");
        }
        const Schema schema = Schema::from_json_string(schema_json);
        return export_python_sdk(schema, output_directory);
    }

    /// @brief Emits a zero-dependency, ruff- and ty-clean Python SDK package from a parsed schema.
    /// @details Creates the target package directory, writes the embedded runtime modules from
    /// `embedded_sdk::k_core_files`, writes a PEP 561 `py.typed` marker, renders `types.py`/`.pyi`,
    /// `__init__.py`/`.pyi`, and writes `pyproject.toml` in @p output_directory.
    /// @param[in] schema Validated contract schema describing types, enums, and RPC methods.
    /// @param[in] output_directory UTF-8 path to the directory where the package folder is created.
    /// @return UTF-8 path to the emitted Python package directory.
    /// @throws std::invalid_argument If `schema.package_name` or @p output_directory is empty or unsafe.
    /// @throws std::runtime_error If writing any generated file fails.
    std::string export_python_sdk(const Schema& schema, std::string_view output_directory)
    {
        validate_package_name(schema.package_name);
        if (output_directory.empty())
        {
            throw std::invalid_argument("output_directory must not be empty.");
        }

        const std::filesystem::path out_dir = internal::path_from_utf8(output_directory);
        const std::filesystem::path pkg_dir = out_dir / internal::path_from_utf8(schema.package_name);
        std::filesystem::create_directories(pkg_dir);

        for (const auto& ef : embedded_sdk::k_core_files)
        {
            write_bytes_file(pkg_dir / internal::path_from_utf8(ef.name), ef.data, ef.size);
        }

        write_text_file(pkg_dir / "py.typed", "");

        const sdk_emitter_internal::RenderedTypes types = sdk_emitter_internal::render_types_modules(schema);
        write_text_file(pkg_dir / "types.py", types.py);
        write_text_file(pkg_dir / "types.pyi", types.pyi);

        const auto [init_py, init_pyi] = sdk_emitter_internal::render_init_modules(schema, types.exported);
        write_text_file(pkg_dir / "__init__.py", init_py);
        write_text_file(pkg_dir / "__init__.pyi", init_pyi);

        write_text_file(out_dir / "pyproject.toml", sdk_emitter_internal::render_pyproject_toml(schema.package_name));
        return internal::path_to_utf8(pkg_dir);
    }

    /// @brief Emits a zero-dependency Python SDK package from a loaded `Contract`.
    /// @param[in] contract Contract instance providing the schema to export.
    /// @param[in] output_directory UTF-8 path to the directory where the package folder is created.
    /// @return UTF-8 path to the emitted Python package directory.
    /// @throws std::invalid_argument If the contract schema's `package_name` or @p output_directory is empty or unsafe.
    /// @throws std::runtime_error If writing any generated file fails.
    std::string export_python_sdk(const Contract& contract, std::string_view output_directory)
    {
        return export_python_sdk(contract.schema(), output_directory);
    }

}  // namespace vivarium
