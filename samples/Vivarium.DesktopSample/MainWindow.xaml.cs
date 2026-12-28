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
    private readonly StudioDocument _document;
    private readonly StudioDispatcherBridge _bridge;
    private readonly string _sdkDir;
    private VivariumHost? _host;
    private CancellationTokenSource? _runCts;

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
        _runCts?.Cancel();
        if (_host is not null)
        {
            VivariumHost host = _host;
            _host = null;
            await host.DisposeAsync().ConfigureAwait(true);
        }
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
        if (_host is null || PluginCombo.SelectedItem is not string pluginName)
        {
            return;
        }

        string scriptPath = Path.Combine(AppContext.BaseDirectory, "Plugins", pluginName);
        if (!File.Exists(scriptPath))
        {
            AppendLog($"[plugin:error] Missing script: {scriptPath}");
            return;
        }

        _runCts = new CancellationTokenSource();
        RunPluginButton.IsEnabled = false;
        CancelPluginButton.IsEnabled = true;

        try
        {
            string configuredPython = PythonPathBox.Text.Trim();
            VivariumPythonResolution pythonResolution = VivariumPythonLocator.Resolve(
                string.IsNullOrWhiteSpace(configuredPython) ? null : configuredPython);
            AppendLog($"[plugin] Running {pluginName} with {pythonResolution.ExecutablePath} ({pythonResolution.Source})");

            VivariumProcessResult result = await VivariumProcessSupervisor.RunScriptAsync(
                _host,
                scriptPath,
                pythonExecutable: string.IsNullOrWhiteSpace(configuredPython) ? null : pythonResolution.ExecutablePath,
                sdkDirectory: _sdkDir,
                timeout: TimeSpan.FromSeconds(30),
                onOutput: outLine =>
                {
                    _ = Dispatcher.BeginInvoke(() =>
                    {
                        string prefix = outLine.IsError ? "[py:err]" : "[py:out]";
                        AppendLog($"{prefix} {outLine.Line}");
                    });
                },
                ct: _runCts.Token).ConfigureAwait(true);

            AppendLog(result.TimedOut
                ? "[plugin] Timed out and terminated process tree."
                : result.WasCancelled
                    ? "[plugin] Cancelled and terminated process tree."
                    : $"[plugin] Exited with code {result.ExitCode}");
        }
        catch (Exception ex)
        {
            AppendLog($"[plugin:error] {ex.Message}");
        }
        finally
        {
            _runCts?.Dispose();
            _runCts = null;
            RunPluginButton.IsEnabled = true;
            CancelPluginButton.IsEnabled = false;
        }
    }

    private void OnCancelPluginClick(object sender, RoutedEventArgs e) => _runCts?.Cancel();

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

        StudioCanvas.Children.Clear();
        foreach (CanvasItemDto item in _document.Items)
        {
            Brush fill = ParseBrush(item.ColorHex);
            bool isSelected = _document.SelectedItemId == item.Id;

            Shape shape = item.Kind == ShapeKind.Rectangle
                ? new Rectangle { Width = item.Size, Height = item.Size, RadiusX = 4, RadiusY = 4 }
                : new Ellipse { Width = item.Size, Height = item.Size };

            shape.Fill = fill;
            shape.Stroke = isSelected ? Brushes.White : Brushes.Transparent;
            shape.StrokeThickness = isSelected ? 2.5 : 0;
            shape.Cursor = Cursors.Hand;
            shape.ToolTip = $"{item.Name} (#{item.Id}, {item.Kind})";
            int capturedId = item.Id;
            shape.MouseLeftButtonDown += async (_, _) => await SelectItemAsync(capturedId).ConfigureAwait(true);

            Canvas.SetLeft(shape, item.X - (item.Size / 2.0));
            Canvas.SetTop(shape, item.Y - (item.Size / 2.0));
            StudioCanvas.Children.Add(shape);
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
        try
        {
            object? converted = ColorConverter.ConvertFromString(hex);
            if (converted is Color color)
            {
                return new SolidColorBrush(color);
            }
        }
        catch (FormatException)
        {
        }

        return new SolidColorBrush(Color.FromRgb(56, 189, 248));
    }

    private void AppendLog(string message)
    {
        LogBox.AppendText($"{message}\n");
        LogBox.ScrollToEnd();
    }
}
