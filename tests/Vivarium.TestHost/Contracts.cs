using Vivarium.Abstractions;

[assembly: VivariumPackage("sample_app")]

namespace Vivarium.TestHost;

/// <summary>
/// Categorizes objects managed in the sample simulation scene.
/// </summary>
public enum EntityKind
{
    /// <summary>Triangle or surface mesh entity.</summary>
    Mesh = 0,

    /// <summary>Probe or measurement sensor point.</summary>
    Sensor = 1,

    /// <summary>Volumetric simulation domain.</summary>
    FluidDomain = 2,
}

/// <summary>
/// Represents a 3D Cartesian coordinate or displacement vector.
/// </summary>
/// <param name="X">X coordinate.</param>
/// <param name="Y">Y coordinate.</param>
/// <param name="Z">Z coordinate.</param>
public sealed record Vec3(double X, double Y, double Z);

/// <summary>
/// Read-model snapshot of an entity in the scene.
/// </summary>
/// <param name="ObjectId">Unique integer identifier.</param>
/// <param name="Name">Display name of the entity.</param>
/// <param name="Kind">Entity category.</param>
/// <param name="Position">Current 3D position.</param>
/// <param name="Tag">Optional user label.</param>
public sealed record SceneObjectDto(
    int ObjectId,
    string Name,
    EntityKind Kind,
    Vec3 Position,
    string? Tag = null);

/// <summary>
/// Summary statistics computed directly over a shared-memory 2D field buffer.
/// </summary>
/// <param name="Count">Total element count.</param>
/// <param name="Min">Minimum element value.</param>
/// <param name="Max">Maximum element value.</param>
/// <param name="Sum">Sum of all elements.</param>
/// <param name="Mean">Arithmetic mean of all elements.</param>
public sealed record FieldStatsDto(
    int Count,
    double Min,
    double Max,
    double Sum,
    double Mean);

/// <summary>
/// Event payload broadcast whenever a new scene entity is created.
/// </summary>
/// <param name="ObjectId">Created entity identifier.</param>
/// <param name="Name">Created entity name.</param>
/// <param name="Kind">Created entity category.</param>
[VivariumEvent("scene.object_created")]
public sealed record ObjectCreatedEvent(int ObjectId, string Name, EntityKind Kind);

/// <summary>
/// Creates a new entity in the scene and returns its initial state.
/// </summary>
[VivariumCommand("scene.create_object", typeof(SceneObjectDto))]
public sealed record CreateObjectCommand(
    string Name,
    EntityKind Kind = EntityKind.Mesh,
    double X = 0.0,
    double Y = 0.0,
    double Z = 0.0,
    string? Tag = null);

/// <summary>
/// Translates an existing scene entity by a relative offset.
/// </summary>
[VivariumCommand("scene.move_object")]
public sealed record MoveObjectCommand(
    int ObjectId,
    double Dx,
    double Dy,
    double Dz = 0.0);

/// <summary>
/// Renames an existing scene entity.
/// </summary>
[VivariumCommand("scene.rename_object")]
public sealed record RenameObjectCommand(int ObjectId, string NewName);

/// <summary>
/// Undoes the most recently committed command or transaction batch.
/// </summary>
[VivariumCommand("scene.undo", typeof(bool))]
public sealed record UndoCommand;

/// <summary>
/// Lists all objects currently in the scene, optionally filtered by category.
/// </summary>
[VivariumQuery("scene.get_objects", typeof(SceneObjectDto[]))]
public sealed record GetObjectsQuery(EntityKind? FilterKind = null);

/// <summary>
/// Returns the labels of committed Undo history entries in chronological order.
/// </summary>
[VivariumQuery("scene.get_history", typeof(string[]))]
public sealed record GetHistoryQuery;

/// <summary>
/// Allocates a writable 2D float64 field in OS shared memory and returns its zero-copy TensorRef.
/// </summary>
[VivariumCommand("field.allocate_field", typeof(TensorRef))]
public sealed record AllocateFieldCommand(int Rows, int Cols, double InitialValue = 0.0);

/// <summary>
/// Multiplies all elements of an active shared-memory float64 field in-place on the host.
/// </summary>
[VivariumCommand("field.apply_scale")]
public sealed record ApplyFieldScaleCommand(string LeaseId, double Factor);

/// <summary>
/// Computes summary statistics directly over an active shared-memory float64 field without copying.
/// </summary>
[VivariumQuery("field.compute_stats", typeof(FieldStatsDto))]
public sealed record ComputeFieldStatsQuery(string LeaseId);

/// <summary>
/// Simulates a cancellable long-running solver step for testing cancellation and timeouts.
/// </summary>
[VivariumCommand("compute.simulate_slow", typeof(int))]
public sealed record SimulateSlowCommand(int DurationMs);

/// <summary>
/// Allocates a raw <c>u8</c> byte buffer in OS shared memory for boundary-size testing.
/// </summary>
[VivariumCommand("field.allocate_raw_bytes", typeof(TensorRef))]
public sealed record AllocateRawBytesCommand(int ByteLength, byte FillValue = 0);

/// <summary>
/// Computes a simple byte-sum checksum over an active raw <c>u8</c> shared-memory buffer.
/// </summary>
[VivariumQuery("field.checksum_raw_bytes", typeof(long))]
public sealed record ChecksumRawBytesQuery(string LeaseId);
