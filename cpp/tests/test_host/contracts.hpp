/// @file contracts.hpp
/// @brief Shared CQRS contract DTOs, commands, queries, events, and enums for the C++ test host.
/// @details Defines the wire-visible schema types in `vivarium_test_host`, re-exports them into the global namespace
/// for contract-reflection macros, and registers them with `VIVARIUM_ENUM`, `VIVARIUM_DTO`, and `VIVARIUM_EMPTY_DTO`.

#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/tensor_ref.hpp"

#include <cstdint>
#include <optional>
#include <string>

/// @brief Sample CQRS application and contract types used by the C++ integration test host.
namespace vivarium_test_host
{

    /// @brief Classification of scene entities managed by `TestCqrsApplication`.
    enum class EntityKind : std::int32_t
    {
        /// @brief Polygonal or surface mesh entity.
        Mesh = 0,
        /// @brief Virtual measurement or probe sensor entity.
        Sensor = 1,
        /// @brief Volumetric fluid simulation domain entity.
        FluidDomain = 2,
    };

    /// @brief Three-dimensional Cartesian coordinate or displacement vector.
    struct Vec3
    {
        /// @brief X component.
        double x = 0.0;
        /// @brief Y component.
        double y = 0.0;
        /// @brief Z component.
        double z = 0.0;
    };

    /// @brief Snapshot representation of a scene object returned by commands and queries.
    struct SceneObjectDto
    {
        /// @brief Unique monotonic identifier assigned when the object is created.
        std::int32_t object_id = 0;
        /// @brief Trimmed display name of the object.
        std::string name;
        /// @brief Entity classification.
        EntityKind kind = EntityKind::Mesh;
        /// @brief Current world-space position of the object.
        Vec3 position{};
        /// @brief Optional free-form tag attached to the object.
        std::optional<std::string> tag = std::nullopt;
    };

    /// @brief Summary statistics computed over a shared-memory `f64` field tensor.
    struct FieldStatsDto
    {
        /// @brief Number of elements inspected in the tensor.
        std::int32_t count = 0;
        /// @brief Minimum element value, or `0.0` when empty.
        double min = 0.0;
        /// @brief Maximum element value, or `0.0` when empty.
        double max = 0.0;
        /// @brief Sum of all element values.
        double sum = 0.0;
        /// @brief Arithmetic mean of all element values, or `0.0` when empty.
        double mean = 0.0;
    };

    /// @brief Event payload emitted after a new scene object is created.
    struct ObjectCreatedEvent
    {
        /// @brief Identifier assigned to the newly created object.
        std::int32_t object_id = 0;
        /// @brief Trimmed display name of the created object.
        std::string name;
        /// @brief Entity classification of the created object.
        EntityKind kind = EntityKind::Mesh;
    };

    /// @brief Command that creates a new scene object and emits `ObjectCreatedEvent`.
    struct CreateObjectCommand
    {
        /// @brief Requested display name (must contain non-whitespace characters).
        std::string name;
        /// @brief Entity classification to assign.
        EntityKind kind = EntityKind::Mesh;
        /// @brief Initial X coordinate.
        double x = 0.0;
        /// @brief Initial Y coordinate.
        double y = 0.0;
        /// @brief Initial Z coordinate.
        double z = 0.0;
        /// @brief Optional tag stored on the object.
        std::optional<std::string> tag = std::nullopt;
    };

    /// @brief Command that translates an existing scene object by a relative displacement.
    struct MoveObjectCommand
    {
        /// @brief Identifier of the target object.
        std::int32_t object_id = 0;
        /// @brief Relative X displacement (must not be NaN).
        double dx = 0.0;
        /// @brief Relative Y displacement (must not be NaN).
        double dy = 0.0;
        /// @brief Relative Z displacement (must not be NaN).
        double dz = 0.0;
    };

    /// @brief Command that updates the display name of an existing scene object.
    struct RenameObjectCommand
    {
        /// @brief Identifier of the target object.
        std::int32_t object_id = 0;
        /// @brief Replacement display name (must contain non-whitespace characters).
        std::string new_name;
    };

    /// @brief Empty command that pops and restores the most recent undo snapshot.
    struct UndoCommand
    {
    };

    /// @brief Query that lists scene objects, optionally filtered by `EntityKind`.
    struct GetObjectsQuery
    {
        /// @brief Optional kind filter; returns all objects when unset.
        std::optional<EntityKind> filter_kind = std::nullopt;
    };

    /// @brief Empty query that returns the current stack of undo entry labels.
    struct GetHistoryQuery
    {
    };

    /// @brief Command that allocates a 2D `f64` shared-memory field initialized to a constant value.
    struct AllocateFieldCommand
    {
        /// @brief Number of rows in the allocated tensor (must be positive).
        std::int32_t rows = 0;
        /// @brief Number of columns in the allocated tensor (must be positive).
        std::int32_t cols = 0;
        /// @brief Initial scalar value written to every element.
        double initial_value = 0.0;
    };

    /// @brief Command that multiplies every element of an active `f64` field lease in place.
    struct ApplyFieldScaleCommand
    {
        /// @brief Identifier of the active shared-memory lease to scale.
        std::string lease_id;
        /// @brief Multiplicative scale factor.
        double factor = 1.0;
    };

    /// @brief Query that computes min, max, sum, and mean over an active `f64` field lease.
    struct ComputeFieldStatsQuery
    {
        /// @brief Identifier of the active shared-memory lease to inspect.
        std::string lease_id;
    };

    /// @brief Command that waits for a specified duration while observing cancellation.
    struct SimulateSlowCommand
    {
        /// @brief Requested delay in milliseconds (must be non-negative).
        std::int32_t duration_ms = 0;
    };

    /// @brief Command that allocates a 1D `u8` shared-memory buffer filled with a byte value.
    struct AllocateRawBytesCommand
    {
        /// @brief Number of bytes to allocate (must be non-negative).
        std::int32_t byte_length = 0;
        /// @brief Byte value written to every position in the buffer.
        std::uint8_t fill_value = 0;
    };

    /// @brief Query that computes the unsigned byte sum checksum of an active `u8` lease.
    struct ChecksumRawBytesQuery
    {
        /// @brief Identifier of the active shared-memory lease to checksum.
        std::string lease_id;
    };

}  // namespace vivarium_test_host

/// @brief Re-export `AllocateFieldCommand` into the global namespace for reflection registration.
using vivarium_test_host::AllocateFieldCommand;
/// @brief Re-export `AllocateRawBytesCommand` into the global namespace for reflection registration.
using vivarium_test_host::AllocateRawBytesCommand;
/// @brief Re-export `ApplyFieldScaleCommand` into the global namespace for reflection registration.
using vivarium_test_host::ApplyFieldScaleCommand;
/// @brief Re-export `ChecksumRawBytesQuery` into the global namespace for reflection registration.
using vivarium_test_host::ChecksumRawBytesQuery;
/// @brief Re-export `ComputeFieldStatsQuery` into the global namespace for reflection registration.
using vivarium_test_host::ComputeFieldStatsQuery;
/// @brief Re-export `CreateObjectCommand` into the global namespace for reflection registration.
using vivarium_test_host::CreateObjectCommand;
/// @brief Re-export `EntityKind` into the global namespace for reflection registration.
using vivarium_test_host::EntityKind;
/// @brief Re-export `FieldStatsDto` into the global namespace for reflection registration.
using vivarium_test_host::FieldStatsDto;
/// @brief Re-export `GetHistoryQuery` into the global namespace for reflection registration.
using vivarium_test_host::GetHistoryQuery;
/// @brief Re-export `GetObjectsQuery` into the global namespace for reflection registration.
using vivarium_test_host::GetObjectsQuery;
/// @brief Re-export `MoveObjectCommand` into the global namespace for reflection registration.
using vivarium_test_host::MoveObjectCommand;
/// @brief Re-export `ObjectCreatedEvent` into the global namespace for reflection registration.
using vivarium_test_host::ObjectCreatedEvent;
/// @brief Re-export `RenameObjectCommand` into the global namespace for reflection registration.
using vivarium_test_host::RenameObjectCommand;
/// @brief Re-export `SceneObjectDto` into the global namespace for reflection registration.
using vivarium_test_host::SceneObjectDto;
/// @brief Re-export `SimulateSlowCommand` into the global namespace for reflection registration.
using vivarium_test_host::SimulateSlowCommand;
/// @brief Re-export `UndoCommand` into the global namespace for reflection registration.
using vivarium_test_host::UndoCommand;
/// @brief Re-export `Vec3` into the global namespace for reflection registration.
using vivarium_test_host::Vec3;

VIVARIUM_ENUM(
    EntityKind,
    "",
    VIVARIUM_ENUM_VALUE(EntityKind, Mesh),
    VIVARIUM_ENUM_VALUE(EntityKind, Sensor),
    VIVARIUM_ENUM_VALUE(EntityKind, FluidDomain)
)

VIVARIUM_DTO(Vec3, "", vivarium::field("X", &Vec3::x), vivarium::field("Y", &Vec3::y), vivarium::field("Z", &Vec3::z))

VIVARIUM_DTO(
    SceneObjectDto,
    "",
    vivarium::field("ObjectId", &SceneObjectDto::object_id),
    vivarium::field("Name", &SceneObjectDto::name),
    vivarium::field("Kind", &SceneObjectDto::kind),
    vivarium::field("Position", &SceneObjectDto::position),
    vivarium::field("Tag", &SceneObjectDto::tag, std::nullopt)
)

VIVARIUM_DTO(
    FieldStatsDto,
    "",
    vivarium::field("Count", &FieldStatsDto::count),
    vivarium::field("Min", &FieldStatsDto::min),
    vivarium::field("Max", &FieldStatsDto::max),
    vivarium::field("Sum", &FieldStatsDto::sum),
    vivarium::field("Mean", &FieldStatsDto::mean)
)

VIVARIUM_DTO(
    ObjectCreatedEvent,
    "",
    vivarium::field("ObjectId", &ObjectCreatedEvent::object_id),
    vivarium::field("Name", &ObjectCreatedEvent::name),
    vivarium::field("Kind", &ObjectCreatedEvent::kind)
)

VIVARIUM_DTO(
    CreateObjectCommand,
    "",
    vivarium::field("Name", &CreateObjectCommand::name),
    vivarium::field("Kind", &CreateObjectCommand::kind, EntityKind::Mesh),
    vivarium::field("X", &CreateObjectCommand::x, 0.0),
    vivarium::field("Y", &CreateObjectCommand::y, 0.0),
    vivarium::field("Z", &CreateObjectCommand::z, 0.0),
    vivarium::field("Tag", &CreateObjectCommand::tag, std::nullopt)
)

VIVARIUM_DTO(
    MoveObjectCommand,
    "",
    vivarium::field("ObjectId", &MoveObjectCommand::object_id),
    vivarium::field("Dx", &MoveObjectCommand::dx),
    vivarium::field("Dy", &MoveObjectCommand::dy),
    vivarium::field("Dz", &MoveObjectCommand::dz, 0.0)
)

VIVARIUM_DTO(
    RenameObjectCommand,
    "",
    vivarium::field("ObjectId", &RenameObjectCommand::object_id),
    vivarium::field("NewName", &RenameObjectCommand::new_name)
)

VIVARIUM_EMPTY_DTO(UndoCommand, "")

VIVARIUM_DTO(GetObjectsQuery, "", vivarium::field("FilterKind", &GetObjectsQuery::filter_kind, std::nullopt))

VIVARIUM_EMPTY_DTO(GetHistoryQuery, "")

VIVARIUM_DTO(
    AllocateFieldCommand,
    "",
    vivarium::field("Rows", &AllocateFieldCommand::rows),
    vivarium::field("Cols", &AllocateFieldCommand::cols),
    vivarium::field("InitialValue", &AllocateFieldCommand::initial_value, 0.0)
)

VIVARIUM_DTO(
    ApplyFieldScaleCommand,
    "",
    vivarium::field("LeaseId", &ApplyFieldScaleCommand::lease_id),
    vivarium::field("Factor", &ApplyFieldScaleCommand::factor)
)

VIVARIUM_DTO(ComputeFieldStatsQuery, "", vivarium::field("LeaseId", &ComputeFieldStatsQuery::lease_id))

VIVARIUM_DTO(SimulateSlowCommand, "", vivarium::field("DurationMs", &SimulateSlowCommand::duration_ms))

VIVARIUM_DTO(
    AllocateRawBytesCommand,
    "",
    vivarium::field("ByteLength", &AllocateRawBytesCommand::byte_length),
    vivarium::field("FillValue", &AllocateRawBytesCommand::fill_value, std::uint8_t{0})
)

VIVARIUM_DTO(ChecksumRawBytesQuery, "", vivarium::field("LeaseId", &ChecksumRawBytesQuery::lease_id))
