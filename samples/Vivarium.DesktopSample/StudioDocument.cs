using System.Collections.ObjectModel;
using System.Windows.Threading;

namespace Vivarium.DesktopSample;

/// <summary>
/// Holds the WPF studio document state, Undo/Redo snapshot history, and heatmap bitmap buffer.
/// </summary>
public sealed class StudioDocument
{
    private readonly Dispatcher? _dispatcher;
    private readonly Stack<Snapshot> _undoStack = new();
    private readonly Stack<Snapshot> _redoStack = new();
    private int _nextId = 1;

    public StudioDocument(Dispatcher? dispatcher = null)
    {
        _dispatcher = dispatcher;
    }

    public ObservableCollection<CanvasItemDto> Items { get; } = [];

    public ObservableCollection<string> UndoHistory { get; } = [];

    public int HeatmapWidth { get; private set; }

    public int HeatmapHeight { get; private set; }

    public byte[]? HeatmapBgraPixels { get; private set; }

    public int? SelectedItemId { get; private set; }

    public event EventHandler? VisualChanged;

    public void EnsureUiThread()
    {
        if (_dispatcher is not null && !_dispatcher.CheckAccess())
        {
            throw new InvalidOperationException("StudioDocument must be accessed on the WPF UI Dispatcher thread.");
        }
    }

    internal Snapshot CaptureSnapshot() => new(Items.ToArray(), _nextId);

    internal void RestoreSnapshot(Snapshot snapshot)
    {
        EnsureUiThread();
        Items.Clear();
        foreach (CanvasItemDto item in snapshot.Items)
        {
            Items.Add(item);
        }

        _nextId = snapshot.NextId;
        VisualChanged?.Invoke(this, EventArgs.Empty);
    }

    internal void PushUndoEntry(string label, Snapshot before)
    {
        EnsureUiThread();
        _undoStack.Push(before with { Label = label });
        _redoStack.Clear();
        RefreshHistoryList();
    }

    public CanvasItemDto AddItemCore(AddCanvasItemCommand cmd)
    {
        EnsureUiThread();
        var item = new CanvasItemDto(
            Id: _nextId++,
            Name: cmd.Name.Trim(),
            Kind: cmd.Kind,
            X: cmd.X,
            Y: cmd.Y,
            Size: Math.Clamp(cmd.Size, 8.0, 200.0),
            ColorHex: string.IsNullOrWhiteSpace(cmd.ColorHex) ? "#38BDF8" : cmd.ColorHex.Trim());
        Items.Add(item);
        return item;
    }

    public void MoveItemCore(int id, double dx, double dy)
    {
        EnsureUiThread();
        int idx = FindIndex(id);
        if (idx < 0)
        {
            throw new KeyNotFoundException($"Canvas item {id} not found.");
        }

        CanvasItemDto cur = Items[idx];
        Items[idx] = cur with { X = cur.X + dx, Y = cur.Y + dy };
    }

    public void ClearCore()
    {
        EnsureUiThread();
        Items.Clear();
        HeatmapWidth = 0;
        HeatmapHeight = 0;
        HeatmapBgraPixels = null;
        SelectedItemId = null;
    }

    public CanvasItemDto[] ListItems(ShapeKind? filterKind)
    {
        EnsureUiThread();
        return filterKind is null
            ? [.. Items]
            : [.. Items.Where(i => i.Kind == filterKind.Value)];
    }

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

    public void NotifyVisualChanged()
    {
        EnsureUiThread();
        VisualChanged?.Invoke(this, EventArgs.Empty);
    }

    public CanvasItemDto? SelectItem(int? id)
    {
        EnsureUiThread();
        SelectedItemId = id;
        CanvasItemDto? found = id is null ? null : Items.FirstOrDefault(i => i.Id == id.Value);
        VisualChanged?.Invoke(this, EventArgs.Empty);
        return found;
    }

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

    private void RefreshHistoryList()
    {
        UndoHistory.Clear();
        foreach (Snapshot entry in _undoStack)
        {
            UndoHistory.Add(entry.Label);
        }
    }

    private static (byte R, byte G, byte B) SampleColorRamp(float t)
    {
        // Deep navy -> teal -> cyan -> amber -> bright yellow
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

    internal sealed record Snapshot(CanvasItemDto[] Items, int NextId, string Label = "");
}
