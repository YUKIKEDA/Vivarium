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
    /// <param name="appFolderName">Application-specific directory name.</param>
    /// <param name="overrideBaseDirectory">Optional explicit base directory overriding platform defaults.</param>
    /// <returns>Resolved session discovery directory path.</returns>
    public static string GetSessionDirectory(string appFolderName, string? overrideBaseDirectory = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(appFolderName);
        int status = VivariumCoreNative.vivarium_session_get_directory(
            appFolderName,
            string.IsNullOrWhiteSpace(overrideBaseDirectory) ? null : overrideBaseDirectory,
            VivariumCoreNative.GetManagedUnixXdgRuntimeDir(),
            out byte* outDir);
        VivariumCoreNative.ThrowIfFailed(status);
        return VivariumCoreNative.ConsumeNativeString(outDir);
    }

    /// <summary>
    /// Writes a session discovery JSON file atomically and purges stale files from dead processes.
    /// </summary>
    /// <param name="appFolderName">Application-specific directory name.</param>
    /// <param name="info">Session metadata to publish.</param>
    /// <param name="overrideBaseDirectory">Optional explicit base directory overriding platform defaults.</param>
    /// <returns>Full path to the written session JSON file.</returns>
    public static string RegisterSession(
        string appFolderName,
        VivariumSessionInfo info,
        string? overrideBaseDirectory = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(appFolderName);
        ArgumentNullException.ThrowIfNull(info);

        string json = JsonSerializer.Serialize(info, VivariumRuntimeJsonContext.Default.VivariumSessionInfo);
        int status = VivariumCoreNative.vivarium_session_register(
            appFolderName,
            json,
            string.IsNullOrWhiteSpace(overrideBaseDirectory) ? null : overrideBaseDirectory,
            VivariumCoreNative.GetManagedUnixXdgRuntimeDir(),
            out byte* outPath);
        VivariumCoreNative.ThrowIfFailed(status);
        return VivariumCoreNative.ConsumeNativeString(outPath);
    }

    /// <summary>
    /// Removes any session JSON files in <paramref name="sessionDirectory"/> whose owning process is dead,
    /// whose PID appears reused, or whose Unix socket file no longer exists.
    /// </summary>
    /// <param name="sessionDirectory">Directory containing session JSON files.</param>
    /// <returns>Number of removed stale session files.</returns>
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
    /// <param name="pid">Operating system process identifier.</param>
    /// <returns><see langword="true"/> if alive; otherwise <see langword="false"/>.</returns>
    public static bool IsProcessAlive(int pid) =>
        VivariumCoreNative.vivarium_session_is_process_alive(pid) != 0;
}
