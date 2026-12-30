using System.Collections.ObjectModel;
using System.Windows.Threading;
using Vivarium.DesktopSample.Generated;

namespace Vivarium.DesktopSample;

/// <summary>
/// Holds UI-thread-affined WPF studio document state, Undo/Redo snapshot history, and heatmap pixels.
/// </summary>
public sealed class StudioDocument
{
    /// <summary>Immutable snapshot of canvas items, selection, heatmap pixels, and ID counter stored on Undo/Redo stacks.</summary>
    /// <param name="Items">Copy of all items present when the snapshot was captured.</param>
    /// <param name="NextId">Next identifier to assign after restoring this snapshot.</param>
    /// <param name="SelectedItemId">Currently selected item identifier, or null when nothing is selected.</param>
    /// <param name="HeatmapWidth">Heatmap width in pixels at capture time.</param>
    /// <param name="HeatmapHeight">Heatmap height in pixels at capture time.</param>
    /// <param name="HeatmapBgraPixels">Cloned BGRA32 heatmap buffer, or null when cleared.</param>
    /// <param name="Label">Human-readable label shown in the Undo history list.</param>
    internal sealed record Snapshot(
        CanvasItemDto[] Items,
        int NextId,
        int? SelectedItemId,
        int HeatmapWidth,
        int HeatmapHeight,
        byte[]? HeatmapBgraPixels,
        string Label = "");

    /// <summary>Optional WPF dispatcher used to verify UI-thread affinity on state access.</summary>
    private readonly Dispatcher? _dispatcher;
    /// <summary>Stack of snapshots representing committed operations available to Undo.</summary>
    private readonly Stack<Snapshot> _undoStack = new();
    /// <summary>Stack of snapshots representing undone operations available to Redo.</summary>
    private readonly Stack<Snapshot> _redoStack = new();
    /// <summary>Monotonically incremented canvas item identifier generator.</summary>
    private int _nextId = 1;

    /// <summary>Creates a new document bound to the optional WPF dispatcher thread.</summary>
    /// <param name="dispatcher">UI dispatcher enforcing single-thread access, or null in unit tests.</param>
    public StudioDocument(Dispatcher? dispatcher = null)
    {
        _dispatcher = dispatcher;
    }

    /// <summary>Live observable collection of canvas items rendered on the viewport.</summary>
    public ObservableCollection<CanvasItemDto> Items { get; } = [];

    /// <summary>Labels describing committed Undo entries ordered from newest to oldest.</summary>
    public ObservableCollection<string> UndoHistory { get; } = [];

    /// <summary>Width of the currently rendered heatmap bitmap in pixels.</summary>
    public int HeatmapWidth { get; private set; }

    /// <summary>Height of the currently rendered heatmap bitmap in pixels.</summary>
    public int HeatmapHeight { get; private set; }

    /// <summary>BGRA32 pixel buffer backing the heatmap overlay, or null when cleared.</summary>
    public byte[]? HeatmapBgraPixels { get; private set; }

    /// <summary>Identifier of the currently selected canvas item, or null when cleared.</summary>
    public int? SelectedItemId { get; private set; }

    /// <summary>Raised after any document mutation that requires redrawing the WPF canvas.</summary>
    public event EventHandler? VisualChanged;

    /// <summary>Throws if the calling thread does not own the bound WPF <see cref="Dispatcher"/>.</summary>
    public void EnsureUiThread()
    {
        if (_dispatcher is not null && !_dispatcher.CheckAccess())
        {
            throw new InvalidOperationException("StudioDocument must be accessed on the WPF UI Dispatcher thread.");
        }
    }

    /// <summary>Captures a point-in-time snapshot of items, selection, heatmap pixels, and ID sequence.</summary>
    /// <returns>Immutable snapshot usable for Undo or transaction rollback.</returns>
    internal Snapshot CaptureSnapshot() => new(
        [.. Items],
        _nextId,
        SelectedItemId,
        HeatmapWidth,
        HeatmapHeight,
        HeatmapBgraPixels is { } px ? (byte[])px.Clone() : null);

    /// <summary>Replaces current items, selection, heatmap pixels, and ID counter from a snapshot.</summary>
    /// <param name="snapshot">Snapshot state to restore.</param>
    internal void RestoreSnapshot(Snapshot snapshot)
    {
        EnsureUiThread();
        Items.Clear();
        foreach (CanvasItemDto item in snapshot.Items)
        {
            Items.Add(item);
        }

        _nextId = snapshot.NextId;
        SelectedItemId = snapshot.SelectedItemId;
        HeatmapWidth = snapshot.HeatmapWidth;
        HeatmapHeight = snapshot.HeatmapHeight;
        HeatmapBgraPixels = snapshot.HeatmapBgraPixels is { } px ? (byte[])px.Clone() : null;
        VisualChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>Pushes an Undo entry and clears the Redo stack after a committed mutation.</summary>
    /// <param name="label">Human-readable operation label.</param>
    /// <param name="before">Snapshot captured prior to applying the mutation.</param>
    internal void PushUndoEntry(string label, Snapshot before)
    {
        EnsureUiThread();
        _undoStack.Push(before with { Label = label });
        _redoStack.Clear();
        RefreshHistoryList();
    }

    /// <summary>Appends a sanitized item to <see cref="Items"/> without pushing an Undo entry.</summary>
    /// <param name="name">Display label for the new item.</param>
    /// <param name="kind">Geometric primitive kind.</param>
    /// <param name="x">Horizontal coordinate in DIP.</param>
    /// <param name="y">Vertical coordinate in DIP.</param>
    /// <param name="size">Diameter or edge length clamped to <c>[8, 200]</c> DIP.</param>
    /// <param name="colorHex">Fill color hex string.</param>
    /// <returns>The created item snapshot.</returns>
    public CanvasItemDto AddItemCore(string name, ShapeKind kind, double x, double y, double size, string colorHex)
    {
        EnsureUiThread();
        var item = new CanvasItemDto(
            Id: _nextId++,
            Name: name.Trim(),
            Kind: kind,
            X: x,
            Y: y,
            Size: Math.Clamp(size, 8.0, 200.0),
            ColorHex: string.IsNullOrWhiteSpace(colorHex) ? "#38BDF8" : colorHex.Trim());
        Items.Add(item);
        return item;
    }

    /// <summary>Shifts an existing item by a relative offset.</summary>
    /// <param name="id">Target item identifier.</param>
    /// <param name="dx">Horizontal displacement in DIP.</param>
    /// <param name="dy">Vertical displacement in DIP.</param>
    /// <returns><see langword="true"/> if the item existed and was moved; otherwise <see langword="false"/>.</returns>
    public bool MoveItemCore(int id, double dx, double dy)
    {
        EnsureUiThread();
        int idx = FindIndex(id);
        if (idx < 0)
        {
            return false;
        }

        CanvasItemDto cur = Items[idx];
        Items[idx] = cur with { X = cur.X + dx, Y = cur.Y + dy };
        return true;
    }

    /// <summary>Clears all canvas items, heatmap pixels, and selection state.</summary>
    public void ClearCore()
    {
        EnsureUiThread();
        Items.Clear();
        HeatmapWidth = 0;
        HeatmapHeight = 0;
        HeatmapBgraPixels = null;
        SelectedItemId = null;
    }

    /// <summary>Returns items optionally filtered by primitive kind.</summary>
    /// <param name="filterKind">Optional shape filter; null returns all items.</param>
    /// <returns>Snapshot list ordered by insertion.</returns>
    public List<CanvasItemDto> ListItems(ShapeKind? filterKind)
    {
        EnsureUiThread();
        return filterKind is null
            ? [.. Items]
            : [.. Items.Where(i => i.Kind == filterKind.Value)];
    }

    /// <summary>Converts a row-major float32 scalar field into a BGRA32 overlay bitmap.</summary>
    /// <param name="width">Image width in pixels.</param>
    /// <param name="height">Image height in pixels.</param>
    /// <param name="values">Normalized scalar samples of length <c>width * height</c>.</param>
    public void ApplyHeatmap(int width, int height, ReadOnlySpan<float> values)
    {
        EnsureUiThread();
        if (width <= 0 || height <= 0 || values.Length != width * height)
        {
            throw new InvalidOperationException("Heatmap buffer dimensions do not match requested size.");
        }

        var pixels = new byte[width * height * 4];
        for (int i = 0; i < values.Length; i++)
        {
            // Map each scalar sample [0, 1] into a translucent BGRA32 pixel for WPF BitmapSource.
            float t = Math.Clamp(values[i], 0.0f, 1.0f);
            (byte r, byte g, byte b) = SampleColorRamp(t);
            int offset = i * 4;
            pixels[offset] = b;
            pixels[offset + 1] = g;
            pixels[offset + 2] = r;
            pixels[offset + 3] = 215;
        }

        HeatmapWidth = width;
        HeatmapHeight = height;
        HeatmapBgraPixels = pixels;
        VisualChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>Reverts the most recent Undo snapshot and moves the current state onto Redo.</summary>
    /// <returns><see langword="true"/> when an operation was undone; otherwise <see langword="false"/>.</returns>
    public bool Undo()
    {
        EnsureUiThread();
        if (_undoStack.Count == 0)
        {
            return false;
        }

        Snapshot target = _undoStack.Pop();
        _redoStack.Push(CaptureSnapshot() with { Label = target.Label });
        RestoreSnapshot(target);
        RefreshHistoryList();
        return true;
    }

    /// <summary>Reapplies the most recently undone snapshot and pushes the current state onto Undo.</summary>
    /// <returns><see langword="true"/> when an operation was redone; otherwise <see langword="false"/>.</returns>
    public bool Redo()
    {
        EnsureUiThread();
        if (_redoStack.Count == 0)
        {
            return false;
        }

        Snapshot target = _redoStack.Pop();
        _undoStack.Push(CaptureSnapshot() with { Label = target.Label });
        RestoreSnapshot(target);
        RefreshHistoryList();
        return true;
    }

    /// <summary>Raises <see cref="VisualChanged"/> to trigger a canvas redraw on the UI thread.</summary>
    public void NotifyVisualChanged()
    {
        EnsureUiThread();
        VisualChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>Selects a canvas item by identifier and notifies the renderer.</summary>
    /// <param name="id">Item identifier to select, or null to clear selection.</param>
    /// <returns>The matching item snapshot, or null when cleared or missing.</returns>
    public CanvasItemDto? SelectItem(int? id)
    {
        EnsureUiThread();
        SelectedItemId = id;
        CanvasItemDto? found = id is null ? null : Items.FirstOrDefault(i => i.Id == id.Value);
        VisualChanged?.Invoke(this, EventArgs.Empty);
        return found;
    }

    /// <summary>Locates the index of a canvas item with the specified identifier.</summary>
    /// <param name="id">Target item identifier.</param>
    /// <returns>Zero-based index inside <see cref="Items"/>, or <c>-1</c> if absent.</returns>
    private int FindIndex(int id)
    {
        for (int i = 0; i < Items.Count; i++)
        {
            if (Items[i].Id == id)
            {
                return i;
            }
        }

        return -1;
    }

    /// <summary>Rebuilds the observable <see cref="UndoHistory"/> list from the internal stack.</summary>
    private void RefreshHistoryList()
    {
        UndoHistory.Clear();
        foreach (Snapshot entry in _undoStack)
        {
            UndoHistory.Add(entry.Label);
        }
    }

    /// <summary>Interpolates a normalized heatmap value across a high-contrast 4-stop ramp.</summary>
    /// <param name="t">Clamped scalar value in <c>[0.0, 1.0]</c>.</param>
    /// <returns>RGB channel tuple corresponding to <paramref name="t"/>.</returns>
    private static (byte R, byte G, byte B) SampleColorRamp(float t)
    {
        // Deep navy -> teal -> cyan -> amber -> bright yellow for dark-theme readability.
        if (t < 0.25f)
        {
            float u = t / 0.25f;
            return ((byte)(15 + (u * 10)), (byte)(23 + (u * 85)), (byte)(42 + (u * 115)));
        }

        if (t < 0.55f)
        {
            float u = (t - 0.25f) / 0.30f;
            return ((byte)(25 + (u * 31)), (byte)(108 + (u * 81)), (byte)(157 + (u * 91)));
        }

        if (t < 0.80f)
        {
            float u = (t - 0.55f) / 0.25f;
            return ((byte)(56 + (u * 189)), (byte)(189 - (u * 31)), (byte)(248 - (u * 180)));
        }

        float v = (t - 0.80f) / 0.20f;
        return ((byte)(245 + (v * 9)), (byte)(158 + (v * 82)), (byte)(68 + (v * 70)));
    }
}
