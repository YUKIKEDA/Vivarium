using System.Diagnostics;
using System.Text;

namespace Vivarium.Runtime.Supervision;

/// <summary>
/// Represents a single line of standard output or standard error emitted by a supervised Python script.
/// </summary>
/// <param name="IsError"><see langword="true"/> if emitted on <c>stderr</c>; <see langword="false"/> for <c>stdout</c>.</param>
/// <param name="Line">The text line without trailing newline characters.</param>
public readonly record struct VivariumProcessOutput(bool IsError, string Line);

/// <summary>
/// Final execution result of a supervised Python plugin script run.
/// </summary>
public sealed record VivariumProcessResult(
    int ExitCode,
    bool TimedOut,
    bool WasCancelled,
    string Stdout,
    string Stderr);

/// <summary>
/// Launches, monitors, captures output from, and safely terminates child Python plugin processes.
/// </summary>
public static class VivariumProcessSupervisor
{
    /// <summary>
    /// Runs a Python script connected to an active <see cref="VivariumHost"/> endpoint.
    /// </summary>
    /// <param name="host">The active Vivarium host providing endpoint, token, and SDK metadata.</param>
    /// <param name="scriptPath">Path to the user's <c>.py</c> script.</param>
    /// <param name="pythonExecutable">Python interpreter command or full path (defaults to <c>python3</c> on Unix, <c>python</c> on Windows).</param>
    /// <param name="sdkDirectory">Optional directory containing the generated Python SDK to prepend to <c>PYTHONPATH</c>.</param>
    /// <param name="arguments">Optional command-line arguments passed to the Python script.</param>
    /// <param name="timeout">Optional hard execution timeout; kills the process tree if exceeded.</param>
    /// <param name="onOutput">Optional real-time line sink for <c>stdout</c> and <c>stderr</c>.</param>
    /// <param name="ct">Cancellation token; kills the process tree when cancelled.</param>
    public static async Task<VivariumProcessResult> RunScriptAsync(
        VivariumHost host,
        string scriptPath,
        string? pythonExecutable = null,
        string? sdkDirectory = null,
        IReadOnlyList<string>? arguments = null,
        TimeSpan? timeout = null,
        Action<VivariumProcessOutput>? onOutput = null,
        CancellationToken ct = default)
    {
        ArgumentNullException.ThrowIfNull(host);
        ArgumentException.ThrowIfNullOrWhiteSpace(scriptPath);

        if (string.IsNullOrWhiteSpace(host.Endpoint))
        {
            throw new InvalidOperationException("VivariumHost must be started before running supervised scripts.");
        }

        string exe = string.IsNullOrWhiteSpace(pythonExecutable)
            ? (OperatingSystem.IsWindows() ? "python" : "python3")
            : pythonExecutable;

        var psi = new ProcessStartInfo
        {
            FileName = exe,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8,
        };

        psi.ArgumentList.Add("-u");
        psi.ArgumentList.Add(scriptPath);
        if (arguments is not null)
        {
            foreach (string arg in arguments)
            {
                psi.ArgumentList.Add(arg);
            }
        }

        string prefix = host.Router.EnvPrefix;
        psi.Environment[$"{prefix}_PIPE"] = host.Endpoint;
        psi.Environment[$"{prefix}_TOKEN"] = host.AuthToken;
        psi.Environment["PYTHONUNBUFFERED"] = "1";
        psi.Environment["PYTHONUTF8"] = "1";

        if (!string.IsNullOrWhiteSpace(sdkDirectory))
        {
            string existingPyPath = Environment.GetEnvironmentVariable("PYTHONPATH") ?? string.Empty;
            psi.Environment["PYTHONPATH"] = string.IsNullOrEmpty(existingPyPath)
                ? sdkDirectory
                : $"{sdkDirectory}{Path.PathSeparator}{existingPyPath}";
        }

        using var process = new Process { StartInfo = psi };
        if (!process.Start())
        {
            throw new InvalidOperationException($"Failed to start Python process '{exe}'.");
        }

        var stdoutSb = new StringBuilder();
        var stderrSb = new StringBuilder();

        Task stdoutTask = PumpLinesAsync(process.StandardOutput, isError: false, stdoutSb, onOutput);
        Task stderrTask = PumpLinesAsync(process.StandardError, isError: true, stderrSb, onOutput);

        bool timedOut = false;
        bool wasCancelled = false;

        using var timeoutCts = timeout.HasValue
            ? new CancellationTokenSource(timeout.Value)
            : new CancellationTokenSource();
        using var linkedCts = CancellationTokenSource.CreateLinkedTokenSource(ct, timeoutCts.Token);

        try
        {
            await process.WaitForExitAsync(linkedCts.Token).ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            timedOut = timeoutCts.IsCancellationRequested && !ct.IsCancellationRequested;
            wasCancelled = ct.IsCancellationRequested;

            TryKillProcessTree(process);
            try
            {
                await process.WaitForExitAsync(CancellationToken.None).ConfigureAwait(false);
            }
            catch (InvalidOperationException)
            {
            }
        }

        await Task.WhenAll(stdoutTask, stderrTask).ConfigureAwait(false);

        return new VivariumProcessResult(
            ExitCode: process.ExitCode,
            TimedOut: timedOut,
            WasCancelled: wasCancelled,
            Stdout: stdoutSb.ToString(),
            Stderr: stderrSb.ToString());
    }

    private static async Task PumpLinesAsync(
        StreamReader reader,
        bool isError,
        StringBuilder accumulator,
        Action<VivariumProcessOutput>? onOutput)
    {
        while (true)
        {
            string? line = await reader.ReadLineAsync().ConfigureAwait(false);
            if (line is null)
            {
                break;
            }

            lock (accumulator)
            {
                accumulator.AppendLine(line);
            }

            onOutput?.Invoke(new VivariumProcessOutput(isError, line));
        }
    }

    private static void TryKillProcessTree(Process process)
    {
        try
        {
            if (!process.HasExited)
            {
                process.Kill(entireProcessTree: true);
            }
        }
        catch (InvalidOperationException)
        {
        }
        catch (System.ComponentModel.Win32Exception)
        {
        }
    }
}
