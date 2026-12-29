using Vivarium.Abstractions;

[assembly: VivariumPackage("vivarium_studio")]

namespace Vivarium.DesktopSample;

/// <summary>Shape primitive rendered on the studio canvas.</summary>
public enum ShapeKind
{
    /// <summary>Circular canvas primitive.</summary>
    Circle = 0,

    /// <summary>Rectangular canvas primitive.</summary>
    Rectangle = 1,

    /// <summary>Sensor marker primitive.</summary>
    Sensor = 2,
}

/// <summary>Represents a visual item displayed on the WPF studio canvas.</summary>
/// <param name="Id">Unique integer identifier assigned to the canvas item.</param>
/// <param name="Name">Display label shown on the item.</param>
/// <param name="Kind">Geometric primitive type.</param>
/// <param name="X">Horizontal canvas coordinate in device-independent pixels.</param>
/// <param name="Y">Vertical canvas coordinate in device-independent pixels.</param>
/// <param name="Size">Diameter or edge length of the item.</param>
/// <param name="ColorHex">Fill color encoded as a hex RGB string.</param>
public sealed record CanvasItemDto(
    int Id,
    string Name,
    ShapeKind Kind,
    double X,
    double Y,
    double Size,
    string ColorHex);

/// <summary>Adds a new visual item to the canvas.</summary>
/// <param name="Name">Display label for the new canvas item.</param>
/// <param name="Kind">Geometric primitive type to render.</param>
/// <param name="X">Initial horizontal coordinate.</param>
/// <param name="Y">Initial vertical coordinate.</param>
/// <param name="Size">Diameter or edge length of the item.</param>
/// <param name="ColorHex">Fill color encoded as a hex RGB string.</param>
/// <returns>The created <see cref="CanvasItemDto"/> snapshot.</returns>
[VivariumCommand("canvas.add_item", typeof(CanvasItemDto))]
public sealed record AddCanvasItemCommand(
    string Name,
    ShapeKind Kind = ShapeKind.Circle,
    double X = 100.0,
    double Y = 100.0,
    double Size = 36.0,
    string ColorHex = "#38BDF8");

/// <summary>Moves an existing canvas item by a relative offset.</summary>
/// <param name="Id">Identifier of the target canvas item.</param>
/// <param name="Dx">Relative horizontal displacement.</param>
/// <param name="Dy">Relative vertical displacement.</param>
[VivariumCommand("canvas.move_item")]
public sealed record MoveCanvasItemCommand(int Id, double Dx, double Dy);

/// <summary>Removes all items and clears the heatmap layer.</summary>
[VivariumCommand("canvas.clear")]
public sealed record ClearCanvasCommand;

/// <summary>Lists canvas items, optionally filtered by <see cref="ShapeKind"/>.</summary>
/// <param name="FilterKind">Optional primitive filter; returns all items when <see langword="null"/>.</param>
/// <returns>Matching canvas items ordered by creation.</returns>
[VivariumQuery("canvas.list_items", typeof(CanvasItemDto[]))]
public sealed record ListCanvasItemsQuery(ShapeKind? FilterKind = null);

/// <summary>Undoes the most recent canvas transaction.</summary>
/// <returns><see langword="true"/> if a transaction was undone; otherwise <see langword="false"/>.</returns>
[VivariumCommand("canvas.undo", typeof(bool))]
public sealed record UndoCanvasCommand;

/// <summary>Redoes the most recently undone canvas transaction.</summary>
/// <returns><see langword="true"/> if a transaction was redone; otherwise <see langword="false"/>.</returns>
[VivariumCommand("canvas.redo", typeof(bool))]
public sealed record RedoCanvasCommand;

/// <summary>Allocates a writable shared-memory float32 heatmap buffer (<c>[Height, Width]</c>).</summary>
/// <param name="Width">Buffer width in pixels.</param>
/// <param name="Height">Buffer height in pixels.</param>
/// <returns>Zero-copy <see cref="TensorRef"/> pointing to the writable heatmap buffer.</returns>
[VivariumCommand("heatmap.allocate", typeof(TensorRef))]
public sealed record AllocateHeatmapCommand(int Width = 128, int Height = 128);

/// <summary>Commits the written shared-memory heatmap buffer to the canvas bitmap layer.</summary>
/// <param name="LeaseId">Active heatmap lease identifier returned by <c>heatmap.allocate</c>.</param>
[VivariumCommand("heatmap.commit")]
public sealed record CommitHeatmapCommand(string LeaseId);

/// <summary>Broadcasts canvas item selection changes from the WPF UI to Python clients.</summary>
/// <param name="SelectedId">Identifier of the selected item, or <see langword="null"/> when cleared.</param>
/// <param name="Name">Display name of the selected item, or <see langword="null"/> when cleared.</param>
[VivariumEvent("canvas.selection_changed")]
public sealed record SelectionChangedEvent(int? SelectedId, string? Name);
