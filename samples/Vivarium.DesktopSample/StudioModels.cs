namespace Vivarium.DesktopSample;

/// <summary>Shape primitive rendered on the Vivarium Studio canvas.</summary>
public enum ShapeKind
{
    /// <summary>Circular canvas primitive.</summary>
    Circle = 0,

    /// <summary>Rectangular canvas primitive.</summary>
    Rectangle = 1,

    /// <summary>Sensor marker primitive created by external tooling.</summary>
    Sensor = 2,
}

/// <summary>Visual item snapshot displayed on the WPF canvas.</summary>
/// <param name="Id">Unique integer identifier assigned by the host document.</param>
/// <param name="Name">Display label rendered in tooltips.</param>
/// <param name="Kind">Geometric primitive type.</param>
/// <param name="X">Horizontal coordinate in device-independent pixels.</param>
/// <param name="Y">Vertical coordinate in device-independent pixels.</param>
/// <param name="Size">Diameter or edge length in device-independent pixels.</param>
/// <param name="ColorHex">Fill color encoded as a hex RGB string.</param>
public sealed record CanvasItemDto(
    int Id,
    string Name,
    ShapeKind Kind,
    double X,
    double Y,
    double Size,
    string ColorHex);

/// <summary>Broadcast payload emitted when the user selects or clears a canvas item.</summary>
/// <param name="SelectedId">Identifier of the selected item, or null when selection is cleared.</param>
/// <param name="Name">Display name of the selected item, or null when selection is cleared.</param>
public sealed record SelectionChangedPayload(
    int? SelectedId,
    string? Name);

/// <summary>Typed domain error returned by Vivarium Studio canvas and heatmap commands.</summary>
[VivariumUnion]
public abstract record StudioError
{
    /// <summary>Prevents external derivation outside this union hierarchy.</summary>
    private StudioError()
    {
    }

    /// <summary>Input parameters violated domain validation rules.</summary>
    /// <param name="Reason">Human-readable validation failure reason.</param>
    public sealed record ValidationFailed(string Reason) : StudioError;

    /// <summary>The referenced canvas item identifier does not exist.</summary>
    /// <param name="Id">Missing canvas item identifier.</param>
    public sealed record ItemNotFound(int Id) : StudioError;
}
