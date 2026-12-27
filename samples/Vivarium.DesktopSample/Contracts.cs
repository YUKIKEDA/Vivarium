using Vivarium.Abstractions;

[assembly: VivariumPackage("vivarium_studio")]

namespace Vivarium.DesktopSample;

/// <summary>Shape primitive rendered on the studio canvas.</summary>
public enum ShapeKind
{
    Circle = 0,
    Rectangle = 1,
    Sensor = 2,
}

/// <summary>Represents a visual item displayed on the WPF studio canvas.</summary>
public sealed record CanvasItemDto(
    int Id,
    string Name,
    ShapeKind Kind,
    double X,
    double Y,
    double Size,
    string ColorHex);

/// <summary>Adds a new visual item to the canvas.</summary>
[VivariumCommand("canvas.add_item", typeof(CanvasItemDto))]
public sealed record AddCanvasItemCommand(
    string Name,
    ShapeKind Kind = ShapeKind.Circle,
    double X = 100.0,
    double Y = 100.0,
    double Size = 36.0,
    string ColorHex = "#38BDF8");

/// <summary>Moves an existing canvas item by a relative offset.</summary>
[VivariumCommand("canvas.move_item")]
public sealed record MoveCanvasItemCommand(int Id, double Dx, double Dy);

/// <summary>Removes all items and clears the heatmap layer.</summary>
[VivariumCommand("canvas.clear")]
public sealed record ClearCanvasCommand;

/// <summary>Lists canvas items, optionally filtered by <see cref="ShapeKind"/>.</summary>
[VivariumQuery("canvas.list_items", typeof(CanvasItemDto[]))]
public sealed record ListCanvasItemsQuery(ShapeKind? FilterKind = null);

/// <summary>Undoes the most recent canvas transaction.</summary>
[VivariumCommand("canvas.undo", typeof(bool))]
public sealed record UndoCanvasCommand;

/// <summary>Redoes the most recently undone canvas transaction.</summary>
[VivariumCommand("canvas.redo", typeof(bool))]
public sealed record RedoCanvasCommand;

/// <summary>Allocates a writable shared-memory float32 heatmap buffer (<c>[Height, Width]</c>).</summary>
[VivariumCommand("heatmap.allocate", typeof(TensorRef))]
public sealed record AllocateHeatmapCommand(int Width = 128, int Height = 128);

/// <summary>Commits the written shared-memory heatmap buffer to the canvas bitmap layer.</summary>
[VivariumCommand("heatmap.commit")]
public sealed record CommitHeatmapCommand(string LeaseId);

/// <summary>Broadcasts canvas item selection changes from the WPF UI to Python clients.</summary>
[VivariumEvent("canvas.selection_changed")]
public sealed record SelectionChangedEvent(int? SelectedId, string? Name);
