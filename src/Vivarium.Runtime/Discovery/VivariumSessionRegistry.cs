using System.Text.Json;
using Vivarium.Runtime.Native;
using Vivarium.Runtime.Schema;

namespace Vivarium.Runtime.Discovery;

/// <summary>
/// Publishes and cleans up local session discovery files via the shared <c>vivarium_core</c> registry.
/// </summary>
public static unsafe class VivariumSessionRegistry
{
    /// <summary>
    /// Resolves the canonical per-user session discovery directory for <paramref name="appFolderName"/>.
    /// </summary>
    public static string GetSessionDirectory(string appFolderName, string? overrideBaseDirectory = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(appFolderName);
        string? effectiveBase = ResolveEffectiveBaseDirectory(overrideBaseDirectory);
        int status = VivariumCoreNative.vivarium_session_get_directory(appFolderName, effectiveBase, out byte* outDir);
        VivariumCoreNative.ThrowIfFailed(status);
        return VivariumCoreNative.ConsumeNativeString(outDir);
    }

    /// <summary>
    /// Writes a session discovery JSON file atomically and purges stale files from dead processes.
    /// </summary>
    public static string RegisterSession(
        string appFolderName,
        VivariumSessionInfo info,
        string? overrideBaseDirectory = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(appFolderName);
        ArgumentNullException.ThrowIfNull(info);

        string json = JsonSerializer.Serialize(info, VivariumRuntimeJsonContext.Default.VivariumSessionInfo);
        int status = VivariumCoreNative.vivarium_session_register(appFolderName, json, overrideBaseDirectory, out byte* outPath);
        VivariumCoreNative.ThrowIfFailed(status);
        return VivariumCoreNative.ConsumeNativeString(outPath);
    }

    private static string? ResolveEffectiveBaseDirectory(string? overrideBaseDirectory)
    {
        if (!string.IsNullOrWhiteSpace(overrideBaseDirectory) || OperatingSystem.IsWindows())
        {
            return overrideBaseDirectory;
        }

        // Read XDG_RUNTIME_DIR in managed code so Environment.SetEnvironmentVariable overrides are respected on Unix.
        string? xdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        if (!string.IsNullOrWhiteSpace(xdg) && Directory.Exists(xdg))
        {
            return xdg;
        }

        return Path.Combine(Path.GetTempPath(), $"vivarium-{Environment.UserName}");
    }

    /// <summary>
    /// Removes any session JSON files in <paramref name="sessionDirectory"/> whose owning process is dead,
    /// whose PID appears reused, or whose Unix socket file no longer exists.
    /// </summary>
    public static int PurgeStaleSessions(string sessionDirectory)
    {
        if (string.IsNullOrWhiteSpace(sessionDirectory))
        {
            return 0;
        }

        int status = VivariumCoreNative.vivarium_session_purge_stale(sessionDirectory, out nuint removed);
        VivariumCoreNative.ThrowIfFailed(status);
        return checked((int)removed);
    }

    /// <summary>
    /// Checks whether an OS process ID currently exists.
    /// </summary>
    public static bool IsProcessAlive(int pid) =>
        VivariumCoreNative.vivarium_session_is_process_alive(pid) != 0;
}
