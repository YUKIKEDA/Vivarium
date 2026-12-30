using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using Vivarium.DesktopSample.Generated;
using Path = System.IO.Path;

namespace Vivarium.DesktopSample;

/// <summary>
/// Interactive WPF host window showcasing Vivarium embedded script execution and external IDE attach.
/// </summary>
[SuppressMessage("Design", "CA1001:Types that own disposable fields should be disposable", Justification = "VivariumHost and CancellationTokenSource are disposed asynchronously in the Window.Closing handler.")]
public partial class MainWindow : Window
{
    /// <summary>Maximum distinct hex brushes cached before clearing to bound memory growth.</summary>
    private const int MaxBrushCacheEntries = 512;
    /// <summary>Frozen fallback brush returned when a canvas item specifies an invalid hex color.</summary>
    private static readonly SolidColorBrush s_fallbackBrush = CreateFrozenBrush(Color.FromRgb(56, 189, 248));
    /// <summary>Process-wide cache mapping case-insensitive hex strings to frozen brushes.</summary>
    private static readonly Dictionary<string, SolidColorBrush> s_brushCache = new(StringComparer.OrdinalIgnoreCase);

    /// <summary>UI-thread-affined document holding canvas items, Undo history, and heatmap pixels.</summary>
    private readonly StudioDocument _document;
    /// <summary>RPC handler translating Vivarium requests and transactions into document edits.</summary>
    private readonly StudioHandler _handler;
    /// <summary>Local directory where the embedded Python SDK package is exported on startup.</summary>
    private readonly string _sdkDir;
    /// <summary>Active WPF shape elements keyed by canvas item identifier.</summary>
    private readonly Dictionary<int, Shape> _shapesById = [];
    /// <summary>Running Vivarium host instance owned for the lifetime of this window.</summary>
    private VivariumHost? _host;
    /// <summary>Cancellation source bound to the currently executing plugin script.</summary>
    private CancellationTokenSource? _runCts;
    /// <summary>In-flight plugin task awaited during asynchronous window shutdown.</summary>
    private Task<VivariumScriptResult>? _activePluginTask;
    /// <summary>Guards re-entrant <see cref="OnClosing"/> calls while shutdown awaits active work.</summary>
    private bool _isClosingInitiated;
    /// <summary>Marks shutdown complete so the re-invoked <c>Close()</c> exits cleanly.</summary>
    private bool _isCloseCompleted;

    /// <summary>Initializes the WPF studio window, document bindings, and default Python path.</summary>
    public MainWindow()
    {
        InitializeComponent();

        _document = new StudioDocument(Dispatcher);
        _document.VisualChanged += (_, _) => RedrawCanvas();
        UndoHistoryList.ItemsSource = _document.UndoHistory;

        _handler = new StudioHandler(_document);
        _sdkDir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "VivariumStudio",
            "python_sdk");

        PythonPathBox.Text = VivariumPython.TryResolve(out VivariumPythonResolution? resolution) && resolution is not null
            ? resolution.ExecutablePath
            : string.Empty;
        LoadPluginsList();

        Loaded += OnLoaded;
        Closing += OnClosing;
    }

    /// <summary>Exports the Python SDK and starts the UI-thread-bound <see cref="VivariumHost"/>.</summary>
    /// <param name="sender">Window event source.</param>
    /// <param name="e">Routed event arguments.</param>
    private void OnLoaded(object sender, RoutedEventArgs e)
    {
        try
        {
            WorkspaceBootstrapper.ExportSdk(_sdkDir);
            TaskScheduler uiScheduler = TaskScheduler.FromCurrentSynchronizationContext();
            _host = new VivariumHost(
                VivariumStudioContract.SchemaJson,
                (ctx, method, payload) => VivariumStudioContract.DispatchAsync(_handler, ctx, method, payload),
                new VivariumHostOptions
                {
                    WindowTitle = "Vivarium Studio",
                    CommandScheduler = uiScheduler,
                    QueryScheduler = uiScheduler,
                    EnableSessionDiscovery = true,
                },
                _handler);
            _handler.Host = _host;
            _host.Start();

            SessionInfoBox.Text =
                $"WindowTitle: Vivarium Studio\n" +
                $"PID: {Environment.ProcessId}\n" +
                $"Endpoint: {_host.Endpoint}\n" +
                $"SDK: {_sdkDir}\n" +
                $"SessionFile: {_host.SessionFilePath}";
            AppendLog($"[host] Started VivariumHost on {_host.Endpoint}");
            AppendLog($"[host] Exported Python SDK (+ pyproject.toml) to {_sdkDir}");
        }
        catch (Exception ex)
        {
            AppendLog($"[host:error] {ex.Message}");
        }
    }

    /// <summary>Cancels any running plugin and disposes the native host cleanly before closing.</summary>
    /// <param name="sender">Window event source.</param>
    /// <param name="e">Cancelable closing arguments.</param>
    private async void OnClosing(object? sender, System.ComponentModel.CancelEventArgs e)
    {
        if (_isCloseCompleted)
        {
            return;
        }

        // Defer actual window teardown until the active script and host pump exit cleanly.
        e.Cancel = true;
        if (_isClosingInitiated)
        {
            return;
        }

        _isClosingInitiated = true;
        try
        {
            CancelActivePlugin();

            if (_activePluginTask is { } activeTask)
            {
                try
                {
                    await activeTask.ConfigureAwait(true);
                }
                catch (Exception)
                {
                    // Ignore cancellation/script failures while shutting down the window.
                }
            }

            if (_host is { } host)
            {
                _host = null;
                try
                {
                    // Dispose asynchronously so UI-scheduler-bound RPCs cannot deadlock OnClosing.
                    await host.DisposeAsync().ConfigureAwait(true);
                }
                catch (Exception)
                {
                    // Ignore disposal errors so the window can always complete closing.
                }
            }
        }
        finally
        {
            _isCloseCompleted = true;
            if (!Dispatcher.HasShutdownStarted && !Dispatcher.HasShutdownFinished)
            {
                _ = Dispatcher.BeginInvoke(Close);
            }
        }
    }

    /// <summary>Populates the plugin dropdown with scripts copied under the output <c>Plugins/</c> directory.</summary>
    private void LoadPluginsList()
    {
        string pluginsDir = Path.Combine(AppContext.BaseDirectory, "Plugins");
        if (!Directory.Exists(pluginsDir))
        {
            return;
        }

        string[] files = [.. Directory.GetFiles(pluginsDir, "*.py").OrderBy(f => f, StringComparer.Ordinal)];
        foreach (string file in files)
        {
            PluginCombo.Items.Add(Path.GetFileName(file));
        }

        if (PluginCombo.Items.Count > 0)
        {
            PluginCombo.SelectedIndex = 0;
        }
    }

    /// <summary>Launches the selected plugin script with live stdout/stderr streaming and cancellation.</summary>
    /// <param name="sender">Toolbar button source.</param>
    /// <param name="e">Routed event arguments.</param>
    private async void OnRunPluginClick(object sender, RoutedEventArgs e)
    {
        if (_isClosingInitiated || _host is null || PluginCombo.SelectedItem is not string pluginName)
        {
            return;
        }

        string scriptPath = Path.Combine(AppContext.BaseDirectory, "Plugins", pluginName);
        if (!File.Exists(scriptPath))
        {
            AppendLog($"[plugin:error] Missing script: {scriptPath}");
            return;
        }

        using var cts = new CancellationTokenSource();
        _runCts = cts;
        RunPluginButton.IsEnabled = false;
        CancelPluginButton.IsEnabled = true;

        try
        {
            string configuredPython = PythonPathBox.Text.Trim();
            VivariumPythonResolution pythonResolution = VivariumPython.Resolve(
                string.IsNullOrWhiteSpace(configuredPython) ? null : configuredPython);
            AppendLog($"[plugin] Running {pluginName} with {pythonResolution.ExecutablePath} ({pythonResolution.Source})");

            Task<VivariumScriptResult> runTask = _host.RunScriptAsync(
                new VivariumScriptOptions
                {
                    ScriptPath = scriptPath,
                    PythonExecutable = string.IsNullOrWhiteSpace(configuredPython) ? null : pythonResolution.ExecutablePath,
                    SdkDirectory = _sdkDir,
                    TimeoutMs = 30_000,
                    OnOutput = outLine =>
                    {
                        if (_isClosingInitiated || _isCloseCompleted || Dispatcher.HasShutdownStarted || Dispatcher.HasShutdownFinished)
                        {
                            return;
                        }

                        // Marshal captured script lines from the poll thread back onto the UI thread.
                        _ = Dispatcher.BeginInvoke(() =>
                        {
                            if (_isClosingInitiated || _isCloseCompleted || Dispatcher.HasShutdownStarted || Dispatcher.HasShutdownFinished)
                            {
                                return;
                            }

                            string prefix = outLine.IsStderr ? "[py:err]" : "[py:out]";
                            AppendLog($"{prefix} {outLine.Line}");
                        });
                    },
                },
                cts.Token);
            _activePluginTask = runTask;

            VivariumScriptResult result = await runTask.ConfigureAwait(true);

            if (!_isCloseCompleted)
            {
                AppendLog(result.TimedOut
                    ? "[plugin] Timed out and terminated process tree."
                    : result.Cancelled
                        ? "[plugin] Cancelled and terminated process tree."
                        : $"[plugin] Exited with code {result.ExitCode}");
            }
        }
        catch (Exception ex)
        {
            if (!_isCloseCompleted)
            {
                AppendLog($"[plugin:error] {ex.Message}");
            }
        }
        finally
        {
            _activePluginTask = null;
            if (ReferenceEquals(_runCts, cts))
            {
                _runCts = null;
            }

            if (!_isClosingInitiated && !_isCloseCompleted && !Dispatcher.HasShutdownStarted && !Dispatcher.HasShutdownFinished)
            {
                RunPluginButton.IsEnabled = true;
                CancelPluginButton.IsEnabled = false;
            }
        }
    }

    /// <summary>Signals cancellation to the currently running plugin subprocess.</summary>
    /// <param name="sender">Toolbar button source.</param>
    /// <param name="e">Routed event arguments.</param>
    private void OnCancelPluginClick(object sender, RoutedEventArgs e) => CancelActivePlugin();

    /// <summary>Safely cancels <see cref="_runCts"/> if a plugin execution is active.</summary>
    private void CancelActivePlugin()
    {
        CancellationTokenSource? cts = _runCts;
        if (cts is null)
        {
            return;
        }

        try
        {
            cts.Cancel();
        }
        catch (ObjectDisposedException)
        {
            // Ignore race if the plugin finished and disposed cts concurrently.
        }
    }

    /// <summary>Undoes the most recent canvas transaction.</summary>
    /// <param name="sender">Toolbar button source.</param>
    /// <param name="e">Routed event arguments.</param>
    private void OnUndoClick(object sender, RoutedEventArgs e) => _document.Undo();

    /// <summary>Redoes the most recently undone canvas transaction.</summary>
    /// <param name="sender">Toolbar button source.</param>
    /// <param name="e">Routed event arguments.</param>
    private void OnRedoClick(object sender, RoutedEventArgs e) => _document.Redo();

    /// <summary>Clears all canvas items and heatmap pixels as a single undoable operation.</summary>
    /// <param name="sender">Toolbar button source.</param>
    /// <param name="e">Routed event arguments.</param>
    private void OnClearClick(object sender, RoutedEventArgs e)
    {
        StudioDocument.Snapshot before = _document.CaptureSnapshot();
        _document.ClearCore();
        _document.PushUndoEntry("Clear Canvas", before);
        _document.NotifyVisualChanged();
    }

    /// <summary>Initializes a VS Code / Jupyter workspace directory and opens it in Explorer.</summary>
    /// <param name="sender">Toolbar button source.</param>
    /// <param name="e">Routed event arguments.</param>
    private void OnExportWorkspaceClick(object sender, RoutedEventArgs e)
    {
        string workspaceDir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "VivariumStudio",
            "python_workspace");
        WorkspaceBootstrapper.InitializeUserWorkspace(workspaceDir, _sdkDir);
        AppendLog($"[workspace] Initialized VS Code workspace at {workspaceDir}");
        try
        {
            Process.Start(new ProcessStartInfo
            {
                FileName = workspaceDir,
                UseShellExecute = true,
            });
        }
        catch (Exception ex)
        {
            AppendLog($"[workspace:warn] Could not open folder automatically: {ex.Message}");
        }
    }

    /// <summary>Synchronizes the WPF heatmap image and canvas shapes with <see cref="_document"/>.</summary>
    private void RedrawCanvas()
    {
        if (_document.HeatmapBgraPixels is { } pixels && _document.HeatmapWidth > 0 && _document.HeatmapHeight > 0)
        {
            var bmp = BitmapSource.Create(
                _document.HeatmapWidth,
                _document.HeatmapHeight,
                96,
                96,
                PixelFormats.Bgra32,
                palette: null,
                pixels,
                stride: _document.HeatmapWidth * 4);
            HeatmapImage.Source = bmp;
        }
        else
        {
            HeatmapImage.Source = null;
        }

        // Reuse existing Shape elements across redraws so hover/selection state stays smooth.
        var activeIds = new HashSet<int>();
        for (int i = 0; i < _document.Items.Count; i++)
        {
            CanvasItemDto item = _document.Items[i];
            activeIds.Add(item.Id);

            bool wantsRect = item.Kind == ShapeKind.Rectangle;
            if (!_shapesById.TryGetValue(item.Id, out Shape? shape) || (shape is Rectangle) != wantsRect)
            {
                if (shape is not null)
                {
                    StudioCanvas.Children.Remove(shape);
                }

                shape = wantsRect
                    ? new Rectangle { RadiusX = 4, RadiusY = 4 }
                    : new Ellipse();
                shape.Cursor = Cursors.Hand;
                int capturedId = item.Id;
                shape.MouseLeftButtonDown += (_, _) => SelectItem(capturedId);
                _shapesById[item.Id] = shape;
                StudioCanvas.Children.Add(shape);
            }

            bool isSelected = _document.SelectedItemId == item.Id;
            shape.Width = item.Size;
            shape.Height = item.Size;
            shape.Fill = ParseBrush(item.ColorHex);
            shape.Stroke = isSelected ? Brushes.White : Brushes.Transparent;
            shape.StrokeThickness = isSelected ? 2.5 : 0;
            shape.ToolTip = $"{item.Name} (#{item.Id}, {item.Kind})";

            Canvas.SetLeft(shape, item.X - (item.Size / 2.0));
            Canvas.SetTop(shape, item.Y - (item.Size / 2.0));
            Panel.SetZIndex(shape, i);
        }

        if (_shapesById.Count != activeIds.Count)
        {
            List<int> staleIds = [];
            foreach (int id in _shapesById.Keys)
            {
                if (!activeIds.Contains(id))
                {
                    staleIds.Add(id);
                }
            }

            foreach (int id in staleIds)
            {
                StudioCanvas.Children.Remove(_shapesById[id]);
                _shapesById.Remove(id);
            }
        }
    }

    /// <summary>Updates the selected item and broadcasts <c>canvas.selection_changed</c> to connected guests.</summary>
    /// <param name="id">Identifier of the clicked canvas item.</param>
    private void SelectItem(int id)
    {
        CanvasItemDto? selected = _document.SelectItem(id);
        if (_host is not null)
        {
            var payload = new SelectionChangedPayload(selected?.Id, selected?.Name);
            _host.PublishEventJson(
                VivariumStudioContract.Events.CanvasSelectionChanged,
                VivariumStudioContract.EncodeJson(payload, (w, v) => v.WriteJson(w)));
        }
    }

    /// <summary>Converts a hex color string to a cached frozen <see cref="SolidColorBrush"/>.</summary>
    /// <param name="hex">RGB/ARGB hex color string.</param>
    /// <returns>Frozen brush instance, or <see cref="s_fallbackBrush"/> on invalid input.</returns>
    private static SolidColorBrush ParseBrush(string hex)
    {
        if (s_brushCache.TryGetValue(hex, out SolidColorBrush? cached))
        {
            return cached;
        }

        try
        {
            object? converted = ColorConverter.ConvertFromString(hex);
            if (converted is Color color)
            {
                SolidColorBrush brush = CreateFrozenBrush(color);
                if (s_brushCache.Count >= MaxBrushCacheEntries)
                {
                    s_brushCache.Clear();
                }

                s_brushCache[hex] = brush;
                return brush;
            }
        }
        catch (FormatException)
        {
            // Fall back to the default accent color when plugins send malformed hex codes.
        }

        return s_fallbackBrush;
    }

    /// <summary>Creates a frozen <see cref="SolidColorBrush"/> for cheap reuse across redraws.</summary>
    /// <param name="color">Brush fill color.</param>
    /// <returns>Immutable frozen brush.</returns>
    private static SolidColorBrush CreateFrozenBrush(Color color)
    {
        var brush = new SolidColorBrush(color);
        brush.Freeze();
        return brush;
    }

    /// <summary>Appends a line to the log console and scrolls to the newest output.</summary>
    /// <param name="message">Text line to append.</param>
    private void AppendLog(string message)
    {
        LogBox.AppendText($"{message}\n");
        LogBox.ScrollToEnd();
    }
}
