/// @file sdk_emitter.cpp
/// @brief Executes the embedded `python/vivarium_codegen/emitter.py` script to generate Python SDK packages.

#include "vivarium/sdk_emitter.hpp"

#include "vivarium/json.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "platform_security.hpp"
#include "sdk_core_embedded.hpp"
#include "standalone_python.hpp"
#include "utf8_path.hpp"

namespace vivarium
{

    namespace
    {

        /// @brief RAII guard removing the ephemeral SDK codegen staging directory on scope exit.
        struct StagingCleanupGuard
        {
            /// @brief Ephemeral staging directory path deleted when this guard is destroyed.
            std::filesystem::path dir;

            /// @brief Best-effort removal of @ref dir without allowing exceptions to escape.
            ~StagingCleanupGuard() noexcept
            {
                try
                {
                    std::error_code ec;
                    std::filesystem::remove_all(dir, ec);
                }
                catch (...)
                {
                }
            }
        };

        /// @brief Writes raw bytes in binary mode to @p path, throwing if writing fails.
        /// @param[in] path Destination filesystem path.
        /// @param[in] data Pointer to the byte buffer to write.
        /// @param[in] size Number of bytes to write.
        /// @throws std::runtime_error If opening or writing @p path fails.
        void write_binary_file(const std::filesystem::path& path, const unsigned char* data, std::size_t size)
        {
            std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open())
            {
                throw std::runtime_error("Failed to open file for writing: " + internal::path_to_utf8(path));
            }
            if (size > 0)
            {
                ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
            }
            ofs.close();
            if (!ofs)
            {
                throw std::runtime_error("Failed to write file: " + internal::path_to_utf8(path));
            }
        }

        /// @brief Writes a UTF-8 text buffer in binary mode to @p path without newline translation.
        /// @param[in] path Destination filesystem path.
        /// @param[in] text Text bytes to write.
        /// @throws std::runtime_error If opening or writing @p path fails.
        void write_text_file(const std::filesystem::path& path, std::string_view text)
        {
            write_binary_file(path, reinterpret_cast<const unsigned char*>(text.data()), text.size());
        }

    }  // namespace

    /// @brief Emits a zero-dependency Python SDK package directly from serialized schema JSON.
    /// @param[in] schema_json Language-neutral intermediate schema encoded as UTF-8 JSON.
    /// @param[in] output_directory Destination parent directory.
    /// @param[in] python_executable Optional explicit Python interpreter path; auto-resolved when empty.
    /// @return Path to the generated `<output_directory>/<package_name>` directory.
    /// @throws std::invalid_argument If @p output_directory, @p schema_json, or `packageName` is empty/invalid.
    /// @throws std::runtime_error If staging, subprocess execution, or output validation fails.
    std::string export_python_sdk_from_json(
        std::string_view schema_json, std::string_view output_directory, std::string_view python_executable
    )
    {
        if (output_directory.empty())
        {
            throw std::invalid_argument("output_directory must not be empty.");
        }
        if (schema_json.empty())
        {
            throw std::invalid_argument("schema_json must not be empty.");
        }

        const JsonValue parsed = parse_json(schema_json);
        if (!parsed.is_object())
        {
            throw std::invalid_argument("schema_json root must be a JSON object.");
        }
        const JsonValue* pkg_val = parsed.as_object().find("packageName");
        if (pkg_val == nullptr || !pkg_val->is_string() || pkg_val->as_string().empty())
        {
            throw std::invalid_argument("schema_json must contain a non-empty string 'packageName'.");
        }
        const std::string& package_name = pkg_val->as_string();

        const std::filesystem::path out_dir = std::filesystem::absolute(internal::path_from_utf8(output_directory));
        std::filesystem::create_directories(out_dir);

        const std::filesystem::path staging_dir =
            out_dir / internal::path_from_utf8(".vivarium_codegen_" + internal::random_hex_bytes(8));
        StagingCleanupGuard cleanup{staging_dir};

        // Stage embedded emitter.py and vivarium_sdk_core/*.py side by side so relative sibling lookup succeeds.
        const std::filesystem::path codegen_dir = staging_dir / "vivarium_codegen";
        const std::filesystem::path core_dir = staging_dir / "vivarium_sdk_core";
        std::filesystem::create_directories(codegen_dir);
        std::filesystem::create_directories(core_dir);

        const std::filesystem::path emitter_path = codegen_dir / "emitter.py";
        write_binary_file(emitter_path, embedded_sdk::k_emitter_py, embedded_sdk::k_emitter_py_size);

        for (const auto& entry : embedded_sdk::k_core_files)
        {
            write_binary_file(core_dir / internal::path_from_utf8(entry.name), entry.data, entry.size);
        }

        const std::filesystem::path schema_path = staging_dir / "schema.json";
        write_text_file(schema_path, schema_json);

        const std::string emitter_utf8 = internal::path_to_utf8(emitter_path);
        const std::string schema_utf8 = internal::path_to_utf8(schema_path);
        const std::string out_utf8 = internal::path_to_utf8(out_dir);

        const ProcessResult res = internal::run_standalone_python_script(
            emitter_utf8, python_executable, {"--schema", schema_utf8, "--out", out_utf8}
        );
        if (res.exit_code != 0)
        {
            const std::string detail = res.stderr_text.empty() ? res.stdout_text : res.stderr_text;
            throw std::runtime_error(
                "Vivarium Python SDK emitter exited with code " + std::to_string(res.exit_code) + ": " + detail
            );
        }

        const std::filesystem::path pkg_dir = out_dir / internal::path_from_utf8(package_name);
        if (!std::filesystem::exists(pkg_dir / "__init__.py"))
        {
            throw std::runtime_error(
                "Vivarium Python SDK emitter did not generate expected file: "
                + internal::path_to_utf8(pkg_dir / "__init__.py")
            );
        }

        return internal::path_to_utf8(
            internal::path_from_utf8(output_directory) / internal::path_from_utf8(package_name)
        );
    }

    /// @brief Emits a zero-dependency Python SDK package using the embedded `emitter.py` script.
    /// @param[in] schema Language-neutral intermediate schema.
    /// @param[in] output_directory Destination parent directory.
    /// @param[in] python_executable Optional explicit Python interpreter path; auto-resolved when empty.
    /// @return Path to the generated `<output_directory>/<package_name>` directory.
    /// @throws std::invalid_argument If @p output_directory or `schema.package_name` is empty.
    /// @throws std::runtime_error If staging, subprocess execution, or output validation fails.
    std::string export_python_sdk(
        const Schema& schema, std::string_view output_directory, std::string_view python_executable
    )
    {
        if (schema.package_name.empty())
        {
            throw std::invalid_argument("schema.package_name must not be empty.");
        }
        return export_python_sdk_from_json(schema.to_json_string(), output_directory, python_executable);
    }

    /// @brief Emits a zero-dependency Python SDK package directly from a registered contract.
    /// @param[in] contract Registered Vivarium contract.
    /// @param[in] output_directory Destination parent directory.
    /// @param[in] python_executable Optional explicit Python interpreter path; auto-resolved when empty.
    /// @return Path to the generated `<output_directory>/<package_name>` directory.
    std::string export_python_sdk(
        const Contract& contract, std::string_view output_directory, std::string_view python_executable
    )
    {
        return export_python_sdk(contract.schema(), output_directory, python_executable);
    }

}  // namespace vivarium
