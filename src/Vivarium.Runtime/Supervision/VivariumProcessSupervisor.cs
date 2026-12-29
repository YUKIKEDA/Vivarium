using System.Diagnostics;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using Vivarium.Runtime.Native;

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
/// Launches, monitors, captures output from, and safely terminates child Python plugin processes via <c>vivarium_core</c>.
/// </summary>
public static unsafe class VivariumProcessSupervisor
{
    /// <summary>Default maximum number of characters retained per stdout/stderr stream (2 MiB of UTF-16 chars).</summary>
    public const int DefaultMaxCapturedOutputChars = 1_048_576;

    /// <summary>Default timeout applied when waiting for process exit and pipe drain after termination.</summary>
    public static readonly TimeSpan DefaultPostKillWaitTimeout = TimeSpan.FromSeconds(3);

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
    public static Task<VivariumProcessResult> RunScriptAsync(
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

        string envPrefix = host.Router.EnvPrefix;
        string endpoint = host.Endpoint;
        string authToken = host.AuthToken;
        string[] argsCopy = arguments is null ? [] : [.. arguments];
        for (int i = 0; i < argsCopy.Length; i++)
        {
            if (argsCopy[i] is null)
            {
                throw new ArgumentNullException(nameof(arguments), "Script arguments cannot contain null elements.");
            }
        }

        // Snapshot managed environment overrides so Unix Environment.SetEnvironmentVariable changes reach vivarium_core.
        (string Key, string? Value)[] envOverrides =
        [
            ("VIRTUAL_ENV", Environment.GetEnvironmentVariable("VIRTUAL_ENV")),
            ("PATH", Environment.GetEnvironmentVariable("PATH")),
            ("PYTHONPATH", Environment.GetEnvironmentVariable("PYTHONPATH")),
            ("PYTHONHOME", Environment.GetEnvironmentVariable("PYTHONHOME")),
            ("PYTHONNOUSERSITE", Environment.GetEnvironmentVariable("PYTHONNOUSERSITE")),
        ];

        return Task.Run(() =>
        {
            VivariumCoreNative.ThrowIfFailed(VivariumCoreNative.vivarium_cancel_source_create(out nint cancelSource));
            nint cancelToken = VivariumCoreNative.vivarium_cancel_source_token(cancelSource);
            using CancellationTokenRegistration reg = ct.CanBeCanceled
                ? ct.Register(static state => VivariumCoreNative.vivarium_cancel_source_cancel((nint)state!), cancelSource)
                : default;

            GCHandle outputHandle = default;
            if (onOutput is not null)
            {
                outputHandle = GCHandle.Alloc(onOutput);
            }

            List<GCHandle> pinnedBuffers = [];
            try
            {
                byte* PinUtf8(string? value)
                {
                    if (string.IsNullOrEmpty(value))
                    {
                        return null;
                    }

                    byte[] bytes = VivariumCoreNative.ToNullTerminatedUtf8(value);
                    var h = GCHandle.Alloc(bytes, GCHandleType.Pinned);
                    pinnedBuffers.Add(h);
                    return (byte*)h.AddrOfPinnedObject();
                }

                byte*[] argPtrs = new byte*[argsCopy.Length];
                for (int i = 0; i < argsCopy.Length; i++)
                {
                    byte[] bytes = VivariumCoreNative.ToNullTerminatedUtf8(argsCopy[i]);
                    var h = GCHandle.Alloc(bytes, GCHandleType.Pinned);
                    pinnedBuffers.Add(h);
                    argPtrs[i] = (byte*)h.AddrOfPinnedObject();
                }

                byte*[] envKeyPtrs = new byte*[envOverrides.Length];
                byte*[] envValPtrs = new byte*[envOverrides.Length];
                for (int i = 0; i < envOverrides.Length; i++)
                {
                    byte[] kBytes = VivariumCoreNative.ToNullTerminatedUtf8(envOverrides[i].Key);
                    var kh = GCHandle.Alloc(kBytes, GCHandleType.Pinned);
                    pinnedBuffers.Add(kh);
                    envKeyPtrs[i] = (byte*)kh.AddrOfPinnedObject();

                    if (envOverrides[i].Value is { } v)
                    {
                        byte[] vBytes = VivariumCoreNative.ToNullTerminatedUtf8(v);
                        var vh = GCHandle.Alloc(vBytes, GCHandleType.Pinned);
                        pinnedBuffers.Add(vh);
                        envValPtrs[i] = (byte*)vh.AddrOfPinnedObject();
                    }
                    else
                    {
                        envValPtrs[i] = null;
                    }
                }

                fixed (byte** argsArrayPtr = argPtrs)
                fixed (byte** envKeysArrayPtr = envKeyPtrs)
                fixed (byte** envValsArrayPtr = envValPtrs)
                {
                    var nativeOpts = new VivariumCoreNative.ScriptOptions
                    {
                        EnvPrefix = PinUtf8(envPrefix),
                        Endpoint = PinUtf8(endpoint),
                        AuthToken = PinUtf8(authToken),
                        ScriptPath = PinUtf8(scriptPath),
                        PythonExecutable = PinUtf8(string.IsNullOrWhiteSpace(pythonExecutable) ? null : pythonExecutable.Trim()),
                        AppBaseDirectory = PinUtf8(AppContext.BaseDirectory),
                        SdkDirectory = PinUtf8(string.IsNullOrWhiteSpace(sdkDirectory) ? null : sdkDirectory),
                        EnvKeys = envKeyPtrs.Length > 0 ? envKeysArrayPtr : null,
                        EnvValues = envValPtrs.Length > 0 ? envValsArrayPtr : null,
                        EnvCount = (nuint)envKeyPtrs.Length,
                        Arguments = argPtrs.Length > 0 ? argsArrayPtr : null,
                        ArgumentCount = (nuint)argPtrs.Length,
                        TimeoutMs = timeout.HasValue && timeout.Value > TimeSpan.Zero && timeout.Value != Timeout.InfiniteTimeSpan
                            ? Math.Max(1L, (long)timeout.Value.TotalMilliseconds)
                            : 0,
                        MaxCapturedOutputChars = (nuint)maxCapturedOutputChars,
                        PostKillWaitTimeoutMs = Math.Max(1L, (long)effectivePostKillWait.TotalMilliseconds),
                        OnOutput = outputHandle.IsAllocated ? &OnOutputCallback : null,
                        OnOutputUserData = outputHandle.IsAllocated ? (void*)GCHandle.ToIntPtr(outputHandle) : null,
                    };

                    int status = VivariumCoreNative.vivarium_run_script(&nativeOpts, cancelToken, out VivariumCoreNative.ProcessResult res);
                    try
                    {
                        VivariumCoreNative.ThrowIfFailed(status);
                        return new VivariumProcessResult(
                            ExitCode: res.ExitCode,
                            TimedOut: res.TimedOut != 0,
                            WasCancelled: res.WasCancelled != 0,
                            Stdout: VivariumCoreNative.PtrToUtf8String(res.StdoutText),
                            Stderr: VivariumCoreNative.PtrToUtf8String(res.StderrText));
                    }
                    finally
                    {
                        VivariumCoreNative.vivarium_process_result_free(ref res);
                    }
                }
            }
            finally
            {
                foreach (GCHandle h in pinnedBuffers)
                {
                    if (h.IsAllocated)
                    {
                        h.Free();
                    }
                }

                if (outputHandle.IsAllocated)
                {
                    outputHandle.Free();
                }

                reg.Dispose();
                VivariumCoreNative.vivarium_cancel_source_destroy(cancelSource);
            }
        }, CancellationToken.None);
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnOutputCallback(void* userData, int isError, byte* line)
    {
        if (userData == null)
        {
            return;
        }

        try
        {
            var handle = GCHandle.FromIntPtr((nint)userData);
            if (handle.Target is Action<VivariumProcessOutput> callback)
            {
                callback(new VivariumProcessOutput(isError != 0, VivariumCoreNative.PtrToUtf8String(line)));
            }
        }
        catch
        {
            // Swallow callback errors across the C ABI boundary.
        }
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
}
