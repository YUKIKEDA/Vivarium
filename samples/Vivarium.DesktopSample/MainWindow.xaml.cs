using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using Vivarium.Runtime;
using Vivarium.Runtime.Supervision;
using Path = System.IO.Path;

namespace Vivarium.DesktopSample;

/// <summary>
/// Interactive WPF host window showcasing Vivarium embedded script execution and external IDE attach.
/// </summary>
[SuppressMessage("Design", "CA1001:Types that own disposable fields should be disposable", Justification = "VivariumHost and CancellationTokenSource are disposed asynchronously in the Window.Closing handler.")]
public partial class MainWindow : Window
{
    private const int MaxBrushCacheEntries = 512;
    private static readonly SolidColorBrush s_fallbackBrush = CreateFrozenBrush(Color.FromRgb(56, 189, 248));
    private static readonly Dictionary<string, SolidColorBrush> s_brushCache = new(StringComparer.OrdinalIgnoreCase);

    private readonly StudioDocument _document;
    private readonly StudioDispatcherBridge _bridge;
    private readonly string _sdkDir;
    private readonly Dictionary<int, Shape> _shapesById = [];
    private VivariumHost? _host;
    private CancellationTokenSource? _runCts;
    private Task? _activePluginTask;
    private bool _isClosingInitiated;
    private bool _isCloseCompleted;

    public MainWindow()
    {
        InitializeComponent();

        _document = new StudioDocument(Dispatcher);
        _document.VisualChanged += (_, _) => RedrawCanvas();
        UndoHistoryList.ItemsSource = _document.UndoHistory;

        _bridge = new StudioDispatcherBridge(_document);
        _sdkDir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "VivariumStudio",
            "python_sdk");

        PythonPathBox.Text = VivariumPythonLocator.TryResolve(out VivariumPythonResolution? resolution)
            ? resolution.ExecutablePath
            : string.Empty;
        LoadPluginsList();

        Loaded += OnLoaded;
        Closing += OnClosing;
    }

    private async void OnLoaded(object sender, RoutedEventArgs e)
    {
        try
        {
            WorkspaceBootstrapper.ExportSdk(_sdkDir);
            TaskScheduler uiScheduler = TaskScheduler.FromCurrentSynchronizationContext();
            _host = new VivariumHost(
                VivariumGeneratedRouter.Instance,
                _bridge,
                new VivariumHostOptions
                {
                    WindowTitle = "Vivarium Studio",
                    DispatcherScheduler = uiScheduler,
                    EnableSessionDiscovery = true,
                });
            _bridge.Host = _host;
            await _host.StartAsync().ConfigureAwait(true);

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

    private async void OnClosing(object? sender, System.ComponentModel.CancelEventArgs e)
    {
        if (_isCloseCompleted)
        {
            return;
        }

        e.Cancel = true;
        if (_isClosingInitiated)
        {
            return;
        }

        _isClosingInitiated = true;
        CancelActivePlugin();

        if (_activePluginTask is { } activeTask)
        {
            try
            {
                await activeTask.ConfigureAwait(true);
            }
            catch (Exception)
            {
            }
        }

        if (_host is { } host)
        {
            _host = null;
            await host.DisposeAsync().ConfigureAwait(true);
        }

        _isCloseCompleted = true;
        _ = Dispatcher.BeginInvoke(Close);
    }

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
            VivariumPythonResolution pythonResolution = VivariumPythonLocator.Resolve(
                string.IsNullOrWhiteSpace(configuredPython) ? null : configuredPython);
            AppendLog($"[plugin] Running {pluginName} with {pythonResolution.ExecutablePath} ({pythonResolution.Source})");

            Task<VivariumProcessResult> runTask = VivariumProcessSupervisor.RunScriptAsync(
                _host,
                scriptPath,
                pythonExecutable: string.IsNullOrWhiteSpace(configuredPython) ? null : pythonResolution.ExecutablePath,
                sdkDirectory: _sdkDir,
                timeout: TimeSpan.FromSeconds(30),
                onOutput: outLine =>
                {
                    if (_isCloseCompleted)
                    {
                        return;
                    }

                    _ = Dispatcher.BeginInvoke(() =>
                    {
                        if (_isCloseCompleted)
                        {
                            return;
                        }

                        string prefix = outLine.IsError ? "[py:err]" : "[py:out]";
                        AppendLog($"{prefix} {outLine.Line}");
                    });
                },
                ct: cts.Token);
            _activePluginTask = runTask;

            VivariumProcessResult result = await runTask.ConfigureAwait(true);

            if (!_isCloseCompleted)
            {
                AppendLog(result.TimedOut
                    ? "[plugin] Timed out and terminated process tree."
                    : result.WasCancelled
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

            if (!_isCloseCompleted)
            {
                RunPluginButton.IsEnabled = true;
                CancelPluginButton.IsEnabled = false;
            }
        }
    }

    private void OnCancelPluginClick(object sender, RoutedEventArgs e) => CancelActivePlugin();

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
        }
    }

    private void OnUndoClick(object sender, RoutedEventArgs e) => _document.Undo();

    private void OnRedoClick(object sender, RoutedEventArgs e) => _document.Redo();

    private void OnClearClick(object sender, RoutedEventArgs e)
    {
        StudioDocument.Snapshot before = _document.CaptureSnapshot();
        _document.ClearCore();
        _document.PushUndoEntry("Clear Canvas", before);
        _document.NotifyVisualChanged();
    }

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
                shape.MouseLeftButtonDown += async (_, _) => await SelectItemAsync(capturedId).ConfigureAwait(true);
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

    private async Task SelectItemAsync(int id)
    {
        CanvasItemDto? selected = _document.SelectItem(id);
        if (_host is not null)
        {
            await _host.PublishEventAsync(
                "canvas.selection_changed",
                new SelectionChangedEvent(selected?.Id, selected?.Name)).ConfigureAwait(true);
        }
    }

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
        }

        return s_fallbackBrush;
    }

    private static SolidColorBrush CreateFrozenBrush(Color color)
    {
        var brush = new SolidColorBrush(color);
        brush.Freeze();
        return brush;
    }

    private void AppendLog(string message)
    {
        LogBox.AppendText($"{message}\n");
        LogBox.ScrollToEnd();
    }
}
