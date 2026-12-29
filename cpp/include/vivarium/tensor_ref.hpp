/// @file tensor_ref.hpp
/// @brief Wire descriptor and validation helpers for shared-memory tensor and array buffers.

#pragma once

#include "vivarium/errors.hpp"
#include "vivarium/json.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Wire descriptor referencing an OS shared-memory tensor or array buffer.
    struct TensorRef
    {
        /// @brief Canonical `map_kind` value for file-backed shared-memory mappings.
        static constexpr std::string_view kind_file = "file";
        /// @brief Canonical `map_kind` value for Windows named shared-memory section mappings.
        static constexpr std::string_view kind_windows_named = "win_named";

        /// @brief Canonical dtype code for 1-byte boolean values.
        static constexpr std::string_view dtype_bool = "bool";
        /// @brief Canonical dtype code for signed 8-bit integers.
        static constexpr std::string_view dtype_i8 = "i8";
        /// @brief Canonical dtype code for unsigned 8-bit integers.
        static constexpr std::string_view dtype_u8 = "u8";
        /// @brief Canonical dtype code for signed 16-bit integers.
        static constexpr std::string_view dtype_i16 = "i16";
        /// @brief Canonical dtype code for unsigned 16-bit integers.
        static constexpr std::string_view dtype_u16 = "u16";
        /// @brief Canonical dtype code for IEEE 754 binary16 floating-point values.
        static constexpr std::string_view dtype_f16 = "f16";
        /// @brief Canonical dtype code for signed 32-bit integers.
        static constexpr std::string_view dtype_i32 = "i32";
        /// @brief Canonical dtype code for unsigned 32-bit integers.
        static constexpr std::string_view dtype_u32 = "u32";
        /// @brief Canonical dtype code for IEEE 754 binary32 floating-point values.
        static constexpr std::string_view dtype_f32 = "f32";
        /// @brief Canonical dtype code for signed 64-bit integers.
        static constexpr std::string_view dtype_i64 = "i64";
        /// @brief Canonical dtype code for unsigned 64-bit integers.
        static constexpr std::string_view dtype_u64 = "u64";
        /// @brief Canonical dtype code for IEEE 754 binary64 floating-point values.
        static constexpr std::string_view dtype_f64 = "f64";

        /// @brief Unique identifier of the owning `MemoryLease`.
        std::string lease_id;
        /// @brief Mapping kind (`kind_file` or `kind_windows_named`).
        std::string map_kind;
        /// @brief Filesystem path or Windows kernel object name backing the mapping.
        std::string map_path;
        /// @brief Byte offset from the start of the backing mapping.
        std::int64_t offset_bytes = 0;
        /// @brief Total payload size in bytes matching @ref dtype and @ref shape.
        std::int64_t byte_length = 0;
        /// @brief Canonical element dtype code (`"bool"`, `"i8"`, `"u8"`, `"i16"`, `"u16"`, `"f16"`, `"i32"`, `"u32"`,
        /// `"f32"`, `"i64"`, `"u64"`, or `"f64"`).
        std::string dtype;
        /// @brief Tensor dimensions with non-negative element counts.
        std::vector<std::int32_t> shape;
        /// @brief `true` if consumers must treat the shared-memory region as read-only.
        bool read_only = true;

        /// @brief Returns the element byte width of a canonical dtype code.
        /// @param[in] dt Canonical dtype code string.
        /// @return Element size in bytes (1, 2, 4, or 8).
        /// @throws SharedMemoryException If @p dt is not a supported canonical dtype code.
        [[nodiscard]] static int get_element_byte_size(std::string_view dt)
        {
            if (dt == "bool" || dt == "i8" || dt == "u8")
            {
                return 1;
            }
            if (dt == "i16" || dt == "u16" || dt == "f16")
            {
                return 2;
            }
            if (dt == "i32" || dt == "u32" || dt == "f32")
            {
                return 4;
            }
            if (dt == "i64" || dt == "u64" || dt == "f64")
            {
                return 8;
            }
            throw SharedMemoryException("Unsupported TensorRef dtype '" + std::string(dt) + "'.");
        }

        /// @brief Computes total tensor byte length with signed 64-bit overflow checking.
        /// @param[in] dt Canonical dtype code string.
        /// @param[in] dims Tensor shape dimensions; returns `0` when empty or when any dimension is `0`.
        /// @return Total byte length required to hold all elements.
        /// @throws SharedMemoryException If @p dt is unsupported, any dimension is negative, or multiplication
        /// overflows `std::int64_t`.
        [[nodiscard]] static std::int64_t compute_byte_length(
            std::string_view dt, const std::vector<std::int32_t>& dims
        )
        {
            const std::int64_t elem_size = get_element_byte_size(dt);
            if (dims.empty())
            {
                return 0;
            }
            std::int64_t count = 1;
            constexpr std::int64_t max_i64 = std::numeric_limits<std::int64_t>::max();
            for (std::int32_t dim : dims)
            {
                if (dim < 0)
                {
                    throw SharedMemoryException("TensorRef shape dimensions must be non-negative.");
                }
                if (dim == 0)
                {
                    count = 0;
                    continue;
                }
                if (count > max_i64 / dim)
                {
                    throw SharedMemoryException("TensorRef element count overflowed int64.");
                }
                count *= dim;
            }
            if (count > max_i64 / elem_size)
            {
                throw SharedMemoryException("TensorRef byte length overflowed int64.");
            }
            return count * elem_size;
        }

        /// @brief Validates required fields, non-negative bounds, and byte-length consistency with dtype and shape.
        /// @throws InvalidParamsException If any required string is empty, offsets/lengths are negative, or
        /// `byte_length` does not match `compute_byte_length(dtype, shape)`.
        /// @throws SharedMemoryException If `dtype` is unsupported or `shape` contains invalid dimensions or
        /// overflows.
        void validate() const
        {
            if (lease_id.empty())
            {
                throw InvalidParamsException("TensorRef.leaseId must not be empty.");
            }
            if (map_kind.empty())
            {
                throw InvalidParamsException("TensorRef.mapKind must not be empty.");
            }
            if (map_path.empty())
            {
                throw InvalidParamsException("TensorRef.mapPath must not be empty.");
            }
            if (offset_bytes < 0)
            {
                throw InvalidParamsException("TensorRef.offsetBytes must be non-negative.");
            }
            if (byte_length < 0)
            {
                throw InvalidParamsException("TensorRef.byteLength must be non-negative.");
            }
            const std::int64_t expected = compute_byte_length(dtype, shape);
            if (expected != byte_length)
            {
                throw InvalidParamsException(
                    "TensorRef.byteLength (" + std::to_string(byte_length) + ") does not match dtype '" + dtype
                    + "' and shape (expected " + std::to_string(expected) + ")."
                );
            }
        }

        /// @brief Serializes this descriptor to its camelCase wire JSON object representation.
        /// @return JSON object containing all `TensorRef` wire properties.
        [[nodiscard]] JsonValue to_json() const
        {
            JsonObject obj;
            obj.set("leaseId", lease_id);
            obj.set("mapKind", map_kind);
            obj.set("mapPath", map_path);
            obj.set("offsetBytes", offset_bytes);
            obj.set("byteLength", byte_length);
            obj.set("dtype", dtype);
            JsonArray shape_arr;
            shape_arr.reserve(shape.size());
            for (std::int32_t dim : shape)
            {
                shape_arr.emplace_back(static_cast<std::int64_t>(dim));
            }
            obj.set("shape", std::move(shape_arr));
            obj.set("readOnly", read_only);
            return obj;
        }

        /// @brief Parses and validates a `TensorRef` from its wire JSON representation.
        /// @param[in] val JSON value expected to be an object containing `TensorRef` properties.
        /// @return Validated `TensorRef` descriptor.
        /// @throws InvalidParamsException If required properties are missing, have wrong types, or fail validation.
        /// @throws SharedMemoryException If `dtype` is unsupported or `shape` overflows `std::int64_t`.
        [[nodiscard]] static TensorRef from_json(const JsonValue& val)
        {
            if (!val.is_object())
            {
                throw InvalidParamsException("Expected JSON object for TensorRef.");
            }
            const JsonObject& obj = val.as_object();
            auto require_str = [&](std::string_view key) -> std::string
            {
                const JsonValue* v = obj.find(key);
                if (v == nullptr || !v->is_string())
                {
                    throw InvalidParamsException("TensorRef missing string property '" + std::string(key) + "'.");
                }
                return v->as_string();
            };
            auto require_i64 = [&](std::string_view key, bool allow_missing, std::int64_t def) -> std::int64_t
            {
                const JsonValue* v = obj.find(key);
                if (v == nullptr)
                {
                    if (allow_missing)
                    {
                        return def;
                    }
                    throw InvalidParamsException("TensorRef missing integer property '" + std::string(key) + "'.");
                }
                if (v->is_int64())
                {
                    return v->as_int64();
                }
                if (v->is_uint64()
                    && v->as_uint64() <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                {
                    return static_cast<std::int64_t>(v->as_uint64());
                }
                throw InvalidParamsException("TensorRef property '" + std::string(key) + "' must be an integer.");
            };

            TensorRef ref;
            ref.lease_id = require_str("leaseId");
            ref.map_kind = require_str("mapKind");
            ref.map_path = require_str("mapPath");
            ref.offset_bytes = require_i64("offsetBytes", true, 0);
            ref.byte_length = require_i64("byteLength", false, 0);
            ref.dtype = require_str("dtype");

            const JsonValue* shape_v = obj.find("shape");
            if (shape_v == nullptr || !shape_v->is_array())
            {
                throw InvalidParamsException("TensorRef missing array property 'shape'.");
            }
            for (const JsonValue& elem : shape_v->as_array())
            {
                std::int64_t dim = 0;
                if (elem.is_int64())
                {
                    dim = elem.as_int64();
                }
                else if (elem.is_uint64()
                    && elem.as_uint64() <= static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()))
                {
                    dim = static_cast<std::int64_t>(elem.as_uint64());
                }
                else
                {
                    throw InvalidParamsException("TensorRef.shape elements must be integers.");
                }
                if (dim < 0 || dim > std::numeric_limits<std::int32_t>::max())
                {
                    throw InvalidParamsException("TensorRef.shape element out of int32 range.");
                }
                ref.shape.push_back(static_cast<std::int32_t>(dim));
            }

            if (const JsonValue* ro = obj.find("readOnly"); ro != nullptr)
            {
                if (!ro->is_bool())
                {
                    throw InvalidParamsException("TensorRef.readOnly must be a boolean.");
                }
                ref.read_only = ro->as_bool();
            }
            else
            {
                ref.read_only = true;
            }

            ref.validate();
            return ref;
        }
    };

}  // namespace vivarium
