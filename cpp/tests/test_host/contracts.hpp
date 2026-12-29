#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/tensor_ref.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace vivarium_test_host
{

    enum class EntityKind : std::int32_t
    {
        Mesh = 0,
        Sensor = 1,
        FluidDomain = 2,
    };

    struct Vec3
    {
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
    };

    struct SceneObjectDto
    {
        std::int32_t object_id = 0;
        std::string name;
        EntityKind kind = EntityKind::Mesh;
        Vec3 position{};
        std::optional<std::string> tag = std::nullopt;
    };

    struct FieldStatsDto
    {
        std::int32_t count = 0;
        double min = 0.0;
        double max = 0.0;
        double sum = 0.0;
        double mean = 0.0;
    };

    struct ObjectCreatedEvent
    {
        std::int32_t object_id = 0;
        std::string name;
        EntityKind kind = EntityKind::Mesh;
    };

    struct CreateObjectCommand
    {
        std::string name;
        EntityKind kind = EntityKind::Mesh;
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
        std::optional<std::string> tag = std::nullopt;
    };

    struct MoveObjectCommand
    {
        std::int32_t object_id = 0;
        double dx = 0.0;
        double dy = 0.0;
        double dz = 0.0;
    };

    struct RenameObjectCommand
    {
        std::int32_t object_id = 0;
        std::string new_name;
    };

    struct UndoCommand
    {
    };

    struct GetObjectsQuery
    {
        std::optional<EntityKind> filter_kind = std::nullopt;
    };

    struct GetHistoryQuery
    {
    };

    struct AllocateFieldCommand
    {
        std::int32_t rows = 0;
        std::int32_t cols = 0;
        double initial_value = 0.0;
    };

    struct ApplyFieldScaleCommand
    {
        std::string lease_id;
        double factor = 1.0;
    };

    struct ComputeFieldStatsQuery
    {
        std::string lease_id;
    };

    struct SimulateSlowCommand
    {
        std::int32_t duration_ms = 0;
    };

    struct AllocateRawBytesCommand
    {
        std::int32_t byte_length = 0;
        std::uint8_t fill_value = 0;
    };

    struct ChecksumRawBytesQuery
    {
        std::string lease_id;
    };

}  // namespace vivarium_test_host

using vivarium_test_host::AllocateFieldCommand;
using vivarium_test_host::AllocateRawBytesCommand;
using vivarium_test_host::ApplyFieldScaleCommand;
using vivarium_test_host::ChecksumRawBytesQuery;
using vivarium_test_host::ComputeFieldStatsQuery;
using vivarium_test_host::CreateObjectCommand;
using vivarium_test_host::EntityKind;
using vivarium_test_host::FieldStatsDto;
using vivarium_test_host::GetHistoryQuery;
using vivarium_test_host::GetObjectsQuery;
using vivarium_test_host::MoveObjectCommand;
using vivarium_test_host::ObjectCreatedEvent;
using vivarium_test_host::RenameObjectCommand;
using vivarium_test_host::SceneObjectDto;
using vivarium_test_host::SimulateSlowCommand;
using vivarium_test_host::UndoCommand;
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
