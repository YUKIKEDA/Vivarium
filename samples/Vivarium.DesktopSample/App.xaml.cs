using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Threading;
using Vivarium.DesktopSample.Generated;

namespace Vivarium.DesktopSample;

/// <summary>
/// Application entry point supporting interactive GUI mode, <c>--emit-sdk</c>, and <c>--headless-smoke</c>.
/// </summary>
public partial class App : Application
{
    /// <summary>Handles CLI utility modes or opens the interactive <see cref="MainWindow"/>.</summary>
    /// <param name="e">Process startup arguments passed by WPF.</param>
    protected override async void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);

        string[] args = e.Args;
        for (int i = 0; i < args.Length; i++)
        {
            if (string.Equals(args[i], "--emit-sdk", StringComparison.Ordinal) && i + 1 < args.Length)
            {
                // Avoid automatic window-close shutdown while exporting the SDK headlessly.
                ShutdownMode = ShutdownMode.OnExplicitShutdown;
                try
                {
                    string sdkDir = WorkspaceBootstrapper.ExportSdk(args[i + 1]);
                    Console.WriteLine(sdkDir);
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
                bool requireBundled = args.Any(static a =>
                    string.Equals(a, "--require-bundled-python", StringComparison.Ordinal));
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

    /// <summary>Runs the full desktop host workflow headlessly on the STA WPF Dispatcher thread.</summary>
    /// <param name="requireBundledPython">When <see langword="true"/>, asserts a bundled Python runtime was selected.</param>
    /// <returns>Process exit code (<c>0</c> on success, <c>1</c> on assertion failure).</returns>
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

            // Install the WPF SynchronizationContext on this STA thread so host schedulers
            // marshal commands, queries, and transaction callbacks onto the UI Dispatcher.
            SynchronizationContext.SetSynchronizationContext(
                new DispatcherSynchronizationContext(Dispatcher.CurrentDispatcher));
            TaskScheduler uiScheduler = TaskScheduler.FromCurrentSynchronizationContext();

            WorkspaceBootstrapper.ExportSdk(sdkDir);
            WorkspaceBootstrapper.InitializeUserWorkspace(workspaceDir, sdkDir);

            AssertTrue(File.Exists(Path.Combine(sdkDir, "pyproject.toml")), "Expected pyproject.toml in SDK root.");
            AssertTrue(File.Exists(Path.Combine(sdkDir, "vivarium_studio", "__init__.py")), "Expected vivarium_studio/__init__.py.");
            AssertTrue(File.Exists(Path.Combine(workspaceDir, ".vscode", "settings.json")), "Expected .vscode/settings.json.");

            var document = new StudioDocument(Dispatcher.CurrentDispatcher);
            var handler = new StudioHandler(document);
            await using var host = new VivariumHost(
                VivariumStudioContract.SchemaJson,
                (ctx, method, payload) => VivariumStudioContract.DispatchAsync(handler, ctx, method, payload),
                new VivariumHostOptions
                {
                    WindowTitle = "Vivarium Studio",
                    CommandScheduler = uiScheduler,
                    QueryScheduler = uiScheduler,
                    SessionDiscoveryBaseDir = sessionBaseDir,
                    SharedMemoryDir = shmDir,
                    EnableSessionDiscovery = true,
                },
                handler);
            handler.Host = host;
            host.Start();

            VivariumPythonResolution pythonResolution = VivariumPython.Resolve();
            if (requireBundledPython)
            {
                AssertTrue(
                    pythonResolution.Source == VivariumPythonSource.Bundled,
                    $"Expected Bundled Python source, got {pythonResolution.Source} ({pythonResolution.ExecutablePath}).");
            }

            string pluginsDir = Path.Combine(AppContext.BaseDirectory, "Plugins");

            // 1. Supervised spiral layout plugin: 24 items must commit as 1 Undo step.
            string spiralScript = Path.Combine(pluginsDir, "01_spiral_layout.py");
            var spiralLog = new List<string>();
            VivariumScriptResult spiralRes = await host.RunScriptAsync(new VivariumScriptOptions
            {
                ScriptPath = spiralScript,
                SdkDirectory = sdkDir,
                TimeoutMs = 15_000,
                OnOutput = line =>
                {
                    lock (spiralLog)
                    {
                        spiralLog.Add($"[{(line.IsStderr ? "err" : "out")}] {line.Line}");
                    }
                },
            }).ConfigureAwait(true);
            AssertTrue(spiralRes.ExitCode == 0 && !spiralRes.TimedOut && !spiralRes.Cancelled,
                $"01_spiral_layout.py failed (exit={spiralRes.ExitCode}, timedOut={spiralRes.TimedOut}, cancelled={spiralRes.Cancelled}):\n{string.Join('\n', spiralLog)}");
            AssertTrue(document.Items.Count == 24, $"Expected 24 spiral items, got {document.Items.Count}.");
            AssertTrue(document.UndoHistory.Count == 1, $"Expected 1 batched Undo entry, got {document.UndoHistory.Count}.");

            AssertTrue(document.Undo(), "Expected Undo to revert spiral transaction.");
            AssertTrue(document.Items.Count == 0, $"Expected 0 items after Undo, got {document.Items.Count}.");
            AssertTrue(document.Redo(), "Expected Redo to restore spiral transaction.");
            AssertTrue(document.Items.Count == 24, $"Expected 24 items after Redo, got {document.Items.Count}.");

            // 2. Supervised zero-copy shared-memory heatmap plugin writing directly to OS SHM.
            string heatmapScript = Path.Combine(pluginsDir, "02_numpy_heatmap.py");
            var heatmapLog = new List<string>();
            VivariumScriptResult heatRes = await host.RunScriptAsync(new VivariumScriptOptions
            {
                ScriptPath = heatmapScript,
                SdkDirectory = sdkDir,
                TimeoutMs = 15_000,
                OnOutput = line =>
                {
                    lock (heatmapLog)
                    {
                        heatmapLog.Add($"[{(line.IsStderr ? "err" : "out")}] {line.Line}");
                    }
                },
            }).ConfigureAwait(true);
            AssertTrue(heatRes.ExitCode == 0 && !heatRes.TimedOut && !heatRes.Cancelled,
                $"02_numpy_heatmap.py failed (exit={heatRes.ExitCode}, timedOut={heatRes.TimedOut}, cancelled={heatRes.Cancelled}):\n{string.Join('\n', heatmapLog)}");
            AssertTrue(document.HeatmapWidth == 128 && document.HeatmapHeight == 128, "Expected 128x128 heatmap.");
            AssertTrue(document.HeatmapBgraPixels is { Length: 128 * 128 * 4 }, "Expected populated BGRA heatmap pixels.");
            byte[] originalHeatmap = (byte[])document.HeatmapBgraPixels!.Clone();

            // Verify Clear -> Undo -> Redo -> Undo preserves heatmap pixels and selection byte-for-byte.
            int? selectedBeforeClear = document.Items[0].Id;
            document.SelectItem(selectedBeforeClear);
            StudioDocument.Snapshot beforeClear = document.CaptureSnapshot();
            document.ClearCore();
            document.PushUndoEntry("Clear Canvas", beforeClear);
            AssertTrue(document.Items.Count == 0 && document.HeatmapBgraPixels is null, "Expected clear to wipe items and heatmap.");
            AssertTrue(document.Undo(), "Expected Undo to restore cleared canvas and heatmap.");
            AssertTrue(document.Items.Count == 24 && document.SelectedItemId == selectedBeforeClear, "Expected Undo to restore items and selection.");
            AssertTrue(
                document.HeatmapWidth == 128 && document.HeatmapHeight == 128 &&
                document.HeatmapBgraPixels is not null &&
                document.HeatmapBgraPixels.AsSpan().SequenceEqual(originalHeatmap),
                "Expected Undo to restore heatmap pixels byte-for-byte.");
            AssertTrue(document.Redo(), "Expected Redo to clear canvas and heatmap again.");
            AssertTrue(document.Items.Count == 0 && document.HeatmapBgraPixels is null, "Expected Redo to re-clear heatmap.");
            AssertTrue(document.Undo(), "Expected second Undo to restore items and heatmap again.");
            AssertTrue(
                document.HeatmapBgraPixels is not null &&
                document.HeatmapBgraPixels.AsSpan().SequenceEqual(originalHeatmap),
                "Expected second Undo to restore heatmap pixels byte-for-byte.");

            // 3. Independent external attach using session discovery JSON (no pipe/token env vars).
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
            if (pythonResolution.Source == VivariumPythonSource.Bundled)
            {
                // Keep bundled interpreters isolated from machine-wide site-packages.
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

            // 4. Confirm broadcast event delivery succeeds on the active host.
            CanvasItemDto? selected = document.SelectItem(document.Items[^1].Id);
            var payload = new SelectionChangedPayload(selected?.Id, selected?.Name);
            host.PublishEventJson(
                VivariumStudioContract.Events.CanvasSelectionChanged,
                VivariumStudioContract.EncodeJson(payload, (w, v) => v.WriteJson(w)));

            await host.StopAsync().ConfigureAwait(true);
            Console.WriteLine(
                $"HEADLESS_SMOKE_OK: items={document.Items.Count}, heatmap={document.HeatmapWidth}x{document.HeatmapHeight}, " +
                $"pythonSource={pythonResolution.Source}, ext={extOut.Trim()}");
            return 0;
        }
        catch (Exception ex)
        {
            await Console.Error.WriteLineAsync($"HEADLESS_SMOKE_FAILED: {ex}").ConfigureAwait(true);
            return 1;
        }
        finally
        {
            // Clean up temporary smoke-test artifacts while tolerating transient OS locks.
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

    /// <summary>Throws <see cref="InvalidOperationException"/> when a smoke assertion evaluates to false.</summary>
    /// <param name="condition">Invariant expected to hold.</param>
    /// <param name="message">Diagnostic message included when throwing.</param>
    private static void AssertTrue(bool condition, string message)
    {
        if (!condition)
        {
            throw new InvalidOperationException(message);
        }
    }
}
