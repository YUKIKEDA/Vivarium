using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Threading;
using Vivarium.Runtime;
using Vivarium.Runtime.Supervision;

namespace Vivarium.DesktopSample;

/// <summary>
/// Application entry point supporting interactive GUI mode, <c>--emit-sdk</c>, and <c>--headless-smoke</c>.
/// </summary>
public partial class App : Application
{
    protected override async void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);

        string[] args = e.Args;
        for (int i = 0; i < args.Length; i++)
        {
            if (string.Equals(args[i], "--emit-sdk", StringComparison.Ordinal) && i + 1 < args.Length)
            {
                ShutdownMode = ShutdownMode.OnExplicitShutdown;
                try
                {
                    string pkgDir = WorkspaceBootstrapper.ExportSdk(args[i + 1]);
                    Console.WriteLine(pkgDir);
                    Shutdown(0);
                }
                catch (Exception ex)
                {
                    await Console.Error.WriteLineAsync(ex.ToString()).ConfigureAwait(true);
                    Shutdown(1);
                }

                return;
            }

            if (string.Equals(args[i], "--headless-smoke", StringComparison.Ordinal))
            {
                bool requireBundled = args.Any(static a => string.Equals(a, "--require-bundled-python", StringComparison.Ordinal));
                ShutdownMode = ShutdownMode.OnExplicitShutdown;
                int exitCode = await RunHeadlessSmokeAsync(requireBundled).ConfigureAwait(true);
                Shutdown(exitCode);
                return;
            }
        }

        var window = new MainWindow();
        MainWindow = window;
        window.Show();
    }

    private static async Task<int> RunHeadlessSmokeAsync(bool requireBundledPython)
    {
        string tempRoot = Path.Combine(Path.GetTempPath(), $"vivarium_studio_smoke_{Guid.NewGuid():N}");
        string sdkDir = Path.Combine(tempRoot, "sdk");
        string workspaceDir = Path.Combine(tempRoot, "workspace");
        string sessionBaseDir = Path.Combine(tempRoot, "sessions");
        string shmDir = Path.Combine(tempRoot, "shm");

        try
        {
            Directory.CreateDirectory(tempRoot);
            Directory.CreateDirectory(sessionBaseDir);
            Directory.CreateDirectory(shmDir);

            // Ensure WPF SynchronizationContext is installed on the STA Dispatcher thread.
            SynchronizationContext.SetSynchronizationContext(
                new DispatcherSynchronizationContext(Dispatcher.CurrentDispatcher));
            TaskScheduler uiScheduler = TaskScheduler.FromCurrentSynchronizationContext();

            WorkspaceBootstrapper.ExportSdk(sdkDir);
            WorkspaceBootstrapper.InitializeUserWorkspace(workspaceDir, sdkDir);

            AssertTrue(File.Exists(Path.Combine(sdkDir, "pyproject.toml")), "Expected pyproject.toml in SDK root.");
            AssertTrue(File.Exists(Path.Combine(sdkDir, "vivarium_studio", "__init__.py")), "Expected vivarium_studio/__init__.py.");
            AssertTrue(File.Exists(Path.Combine(workspaceDir, ".vscode", "settings.json")), "Expected .vscode/settings.json.");

            var document = new StudioDocument(Dispatcher.CurrentDispatcher);
            var bridge = new StudioDispatcherBridge(document);
            await using var host = new VivariumHost(
                VivariumGeneratedRouter.Instance,
                bridge,
                new VivariumHostOptions
                {
                    WindowTitle = "Vivarium Studio",
                    DispatcherScheduler = uiScheduler,
                    SessionDiscoveryBaseDirectory = sessionBaseDir,
                    SharedMemoryDirectory = shmDir,
                    EnableSessionDiscovery = true,
                });
            bridge.Host = host;
            await host.StartAsync().ConfigureAwait(true);

            VivariumPythonResolution pythonResolution = VivariumPythonLocator.Resolve();
            if (requireBundledPython)
            {
                AssertTrue(
                    pythonResolution.Source == VivariumPythonSource.BundledAppDirectory,
                    $"Expected BundledAppDirectory Python source, got {pythonResolution.Source} ({pythonResolution.ExecutablePath}).");
            }

            string pluginsDir = Path.Combine(AppContext.BaseDirectory, "Plugins");

            // 1. Supervised spiral layout plugin (batch transaction -> 24 items in 1 Undo step)
            string spiralScript = Path.Combine(pluginsDir, "01_spiral_layout.py");
            VivariumProcessResult spiralRes = await VivariumProcessSupervisor.RunScriptAsync(
                host,
                spiralScript,
                pythonExecutable: null,
                sdkDirectory: sdkDir,
                timeout: TimeSpan.FromSeconds(15)).ConfigureAwait(true);
            AssertTrue(spiralRes.ExitCode == 0, $"01_spiral_layout.py failed ({spiralRes.ExitCode}): {spiralRes.Stderr}");
            AssertTrue(document.Items.Count == 24, $"Expected 24 spiral items, got {document.Items.Count}.");
            AssertTrue(document.UndoHistory.Count == 1, $"Expected 1 batched Undo entry, got {document.UndoHistory.Count}.");

            AssertTrue(document.Undo(), "Expected Undo to revert spiral transaction.");
            AssertTrue(document.Items.Count == 0, $"Expected 0 items after Undo, got {document.Items.Count}.");
            AssertTrue(document.Redo(), "Expected Redo to restore spiral transaction.");
            AssertTrue(document.Items.Count == 24, $"Expected 24 items after Redo, got {document.Items.Count}.");

            // 2. Supervised zero-copy shared-memory heatmap plugin
            string heatmapScript = Path.Combine(pluginsDir, "02_numpy_heatmap.py");
            VivariumProcessResult heatRes = await VivariumProcessSupervisor.RunScriptAsync(
                host,
                heatmapScript,
                pythonExecutable: null,
                sdkDirectory: sdkDir,
                timeout: TimeSpan.FromSeconds(15)).ConfigureAwait(true);
            AssertTrue(heatRes.ExitCode == 0, $"02_numpy_heatmap.py failed ({heatRes.ExitCode}): {heatRes.Stderr}");
            AssertTrue(document.HeatmapWidth == 128 && document.HeatmapHeight == 128, "Expected 128x128 heatmap.");
            AssertTrue(document.HeatmapBgraPixels is { Length: 128 * 128 * 4 }, "Expected populated BGRA heatmap pixels.");
            AssertTrue(host.SharedMemory.ActiveLeaseCount == 0, $"Expected 0 leaked leases, got {host.SharedMemory.ActiveLeaseCount}.");

            // 3. Independent external attach (NO injected _PIPE / _TOKEN env vars; uses session discovery JSON!)
            string attachScript = Path.Combine(pluginsDir, "03_external_attach_demo.py");
            var psi = new ProcessStartInfo
            {
                FileName = pythonResolution.ExecutablePath,
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true,
            };
            psi.ArgumentList.Add("-u");
            psi.ArgumentList.Add(attachScript);
            psi.ArgumentList.Add("--session-dir");
            psi.ArgumentList.Add(sessionBaseDir);
            if (pythonResolution.Source == VivariumPythonSource.BundledAppDirectory)
            {
                psi.Environment.Remove("PYTHONHOME");
                psi.Environment["PYTHONNOUSERSITE"] = "1";
            }

            psi.Environment["PYTHONPATH"] = sdkDir;
            psi.Environment.Remove("VIVARIUM_STUDIO_PIPE");
            psi.Environment.Remove("VIVARIUM_STUDIO_TOKEN");

            using var extProc = Process.Start(psi)
                ?? throw new InvalidOperationException("Failed to start external attach script.");
            Task<string> extOutTask = extProc.StandardOutput.ReadToEndAsync();
            Task<string> extErrTask = extProc.StandardError.ReadToEndAsync();
            using var extCts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
            await extProc.WaitForExitAsync(extCts.Token).ConfigureAwait(true);
            string extOut = await extOutTask.ConfigureAwait(true);
            string extErr = await extErrTask.ConfigureAwait(true);

            AssertTrue(extProc.ExitCode == 0, $"03_external_attach_demo.py failed ({extProc.ExitCode}): {extErr}");
            AssertTrue(document.Items.Count == 25, $"Expected 25 items after external attach, got {document.Items.Count}.");
            AssertTrue(
                document.Items.Any(i => i.Kind == ShapeKind.Sensor && i.Name == "ExternalProbe"),
                "Expected ExternalProbe sensor created via external session discovery.");

            Console.WriteLine($"HEADLESS_SMOKE_OK: items={document.Items.Count}, heatmap={document.HeatmapWidth}x{document.HeatmapHeight}, pythonSource={pythonResolution.Source}, ext={extOut.Trim()}");
            return 0;
        }
        catch (Exception ex)
        {
            await Console.Error.WriteLineAsync($"HEADLESS_SMOKE_FAILED: {ex}").ConfigureAwait(true);
            return 1;
        }
        finally
        {
            if (Directory.Exists(tempRoot))
            {
                try
                {
                    Directory.Delete(tempRoot, recursive: true);
                }
                catch (IOException)
                {
                }
            }
        }
    }

    private static void AssertTrue(bool condition, string message)
    {
        if (!condition)
        {
            throw new InvalidOperationException(message);
        }
    }
}
