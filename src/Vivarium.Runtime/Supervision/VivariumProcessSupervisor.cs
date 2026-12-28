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
    /// <summary>Default maximum number of characters retained per stdout/stderr stream (1 MiB of UTF-16 chars).</summary>
    public const int DefaultMaxCapturedOutputChars = 1_048_576;

    /// <summary>Default timeout applied when waiting for process exit and pipe drain after termination.</summary>
    public static readonly TimeSpan DefaultPostKillWaitTimeout = TimeSpan.FromSeconds(3);

    private const string TruncationMarker = "... [output truncated]";

    /// <summary>
    /// Runs a Python script connected to an active <see cref="VivariumHost"/> endpoint.
    /// </summary>
    /// <param name="host">The active Vivarium host providing endpoint, token, and SDK metadata.</param>
    /// <param name="scriptPath">Path to the user's <c>.py</c> script.</param>
    /// <param name="pythonExecutable">Optional Python interpreter command or full path. When <see langword="null"/> or whitespace, <see cref="VivariumPythonLocator.Resolve"/> selects the interpreter automatically.</param>
    /// <param name="sdkDirectory">Optional directory containing the generated Python SDK to prepend to <c>PYTHONPATH</c>.</param>
    /// <param name="arguments">Optional command-line arguments passed to the Python script.</param>
    /// <param name="timeout">Optional hard execution timeout; kills the process tree if exceeded.</param>
    /// <param name="onOutput">Optional real-time line sink for <c>stdout</c> and <c>stderr</c>.</param>
    /// <param name="ct">Cancellation token; kills the process tree when cancelled.</param>
    /// <remarks>
    /// When the resolved interpreter comes from the application's bundled <c>python/</c> directory, <c>PYTHONHOME</c> is removed
    /// and <c>PYTHONNOUSERSITE=1</c> is injected to isolate the embedded runtime from host Python installations.
    /// </remarks>
    public static Task<VivariumProcessResult> RunScriptAsync(
        VivariumHost host,
        string scriptPath,
        string? pythonExecutable = null,
        string? sdkDirectory = null,
        IReadOnlyList<string>? arguments = null,
        TimeSpan? timeout = null,
        Action<VivariumProcessOutput>? onOutput = null,
        CancellationToken ct = default) =>
        RunScriptAsync(
            host,
            scriptPath,
            pythonExecutable,
            sdkDirectory,
            arguments,
            timeout,
            onOutput,
            DefaultMaxCapturedOutputChars,
            DefaultPostKillWaitTimeout,
            ct);

    /// <summary>
    /// Runs a Python script connected to an active <see cref="VivariumHost"/> endpoint with explicit output capture and post-kill wait limits.
    /// </summary>
    /// <param name="host">The active Vivarium host providing endpoint, token, and SDK metadata.</param>
    /// <param name="scriptPath">Path to the user's <c>.py</c> script.</param>
    /// <param name="pythonExecutable">Optional Python interpreter command or full path. When <see langword="null"/> or whitespace, <see cref="VivariumPythonLocator.Resolve"/> selects the interpreter automatically.</param>
    /// <param name="sdkDirectory">Optional directory containing the generated Python SDK to prepend to <c>PYTHONPATH</c>.</param>
    /// <param name="arguments">Optional command-line arguments passed to the Python script.</param>
    /// <param name="timeout">Optional hard execution timeout; kills the process tree if exceeded.</param>
    /// <param name="onOutput">Optional real-time line sink for <c>stdout</c> and <c>stderr</c>.</param>
    /// <param name="maxCapturedOutputChars">Maximum number of characters captured per stdout/stderr stream while still draining pipes.</param>
    /// <param name="postKillWaitTimeout">Maximum time to wait for exit and pipe drain after terminating the process tree.</param>
    /// <param name="ct">Cancellation token; kills the process tree when cancelled.</param>
    public static async Task<VivariumProcessResult> RunScriptAsync(
        VivariumHost host,
        string scriptPath,
        string? pythonExecutable,
        string? sdkDirectory,
        IReadOnlyList<string>? arguments,
        TimeSpan? timeout,
        Action<VivariumProcessOutput>? onOutput,
        int maxCapturedOutputChars,
        TimeSpan? postKillWaitTimeout,
        CancellationToken ct = default)
    {
        ArgumentNullException.ThrowIfNull(host);
        ArgumentException.ThrowIfNullOrWhiteSpace(scriptPath);
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(maxCapturedOutputChars);

        TimeSpan effectivePostKillWait = postKillWaitTimeout ?? DefaultPostKillWaitTimeout;
        if (effectivePostKillWait <= TimeSpan.Zero)
        {
            throw new ArgumentOutOfRangeException(nameof(postKillWaitTimeout), "Post-kill wait timeout must be positive.");
        }

        if (string.IsNullOrWhiteSpace(host.Endpoint))
        {
            throw new InvalidOperationException("VivariumHost must be started before running supervised scripts.");
        }

        string exe;
        bool isBundled;
        if (string.IsNullOrWhiteSpace(pythonExecutable))
        {
            VivariumPythonResolution resolution = VivariumPythonLocator.Resolve();
            exe = resolution.ExecutablePath;
            isBundled = resolution.Source == VivariumPythonSource.BundledAppDirectory;
        }
        else
        {
            exe = pythonExecutable.Trim();
            isBundled = VivariumPythonLocator.IsBundledExecutablePath(exe);
        }

        ProcessStartInfo psi = CreateProcessStartInfo(
            exe,
            isBundled,
            scriptPath,
            host.Router.EnvPrefix,
            host.Endpoint,
            host.AuthToken,
            sdkDirectory,
            arguments);

        using var process = new Process { StartInfo = psi };
        if (!process.Start())
        {
            throw new InvalidOperationException($"Failed to start Python process '{exe}'.");
        }

        var stdoutSb = new StringBuilder();
        var stderrSb = new StringBuilder();

        Task stdoutTask = PumpLinesAsync(process.StandardOutput, isError: false, stdoutSb, maxCapturedOutputChars, onOutput);
        Task stderrTask = PumpLinesAsync(process.StandardError, isError: true, stderrSb, maxCapturedOutputChars, onOutput);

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
                await process.WaitForExitAsync(CancellationToken.None)
                    .WaitAsync(effectivePostKillWait, CancellationToken.None)
                    .ConfigureAwait(false);
            }
            catch (Exception ex) when (ex is InvalidOperationException or TimeoutException)
            {
            }
        }

        try
        {
            await Task.WhenAll(stdoutTask, stderrTask)
                .WaitAsync(effectivePostKillWait, CancellationToken.None)
                .ConfigureAwait(false);
        }
        catch (TimeoutException)
        {
            TryCloseStream(process.StandardOutput);
            TryCloseStream(process.StandardError);
        }

        int exitCode = -1;
        try
        {
            if (process.HasExited)
            {
                exitCode = process.ExitCode;
            }
        }
        catch (InvalidOperationException)
        {
        }

        string stdout;
        lock (stdoutSb)
        {
            stdout = stdoutSb.ToString();
        }

        string stderr;
        lock (stderrSb)
        {
            stderr = stderrSb.ToString();
        }

        return new VivariumProcessResult(
            ExitCode: exitCode,
            TimedOut: timedOut,
            WasCancelled: wasCancelled,
            Stdout: stdout,
            Stderr: stderr);
    }

    internal static ProcessStartInfo CreateProcessStartInfo(
        string pythonExecutable,
        bool isBundled,
        string scriptPath,
        string envPrefix,
        string endpoint,
        string authToken,
        string? sdkDirectory = null,
        IReadOnlyList<string>? arguments = null)
    {
        var psi = new ProcessStartInfo
        {
            FileName = pythonExecutable,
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

        if (isBundled)
        {
            psi.Environment.Remove("PYTHONHOME");
            psi.Environment["PYTHONNOUSERSITE"] = "1";
        }

        psi.Environment[$"{envPrefix}_PIPE"] = endpoint;
        psi.Environment[$"{envPrefix}_TOKEN"] = authToken;
        psi.Environment["PYTHONUNBUFFERED"] = "1";
        psi.Environment["PYTHONUTF8"] = "1";

        if (!string.IsNullOrWhiteSpace(sdkDirectory))
        {
            string existingPyPath = Environment.GetEnvironmentVariable("PYTHONPATH") ?? string.Empty;
            psi.Environment["PYTHONPATH"] = string.IsNullOrEmpty(existingPyPath)
                ? sdkDirectory
                : $"{sdkDirectory}{Path.PathSeparator}{existingPyPath}";
        }

        return psi;
    }

    private static async Task PumpLinesAsync(
        StreamReader reader,
        bool isError,
        StringBuilder accumulator,
        int maxCapturedChars,
        Action<VivariumProcessOutput>? onOutput)
    {
        bool truncated = false;
        try
        {
            while (true)
            {
                string? line = await reader.ReadLineAsync().ConfigureAwait(false);
                if (line is null)
                {
                    break;
                }

                if (!truncated)
                {
                    lock (accumulator)
                    {
                        int remaining = maxCapturedChars - accumulator.Length;
                        if (remaining <= 0)
                        {
                            accumulator.AppendLine(TruncationMarker);
                            truncated = true;
                        }
                        else if (line.Length + Environment.NewLine.Length <= remaining)
                        {
                            accumulator.AppendLine(line);
                        }
                        else
                        {
                            accumulator.Append(line.AsSpan(0, remaining));
                            accumulator.AppendLine();
                            accumulator.AppendLine(TruncationMarker);
                            truncated = true;
                        }
                    }
                }

                onOutput?.Invoke(new VivariumProcessOutput(isError, line));
            }
        }
        catch (Exception ex) when (ex is IOException or ObjectDisposedException)
        {
        }
    }

    private static void TryCloseStream(StreamReader reader)
    {
        try
        {
            reader.Close();
        }
        catch (Exception ex) when (ex is IOException or ObjectDisposedException)
        {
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
