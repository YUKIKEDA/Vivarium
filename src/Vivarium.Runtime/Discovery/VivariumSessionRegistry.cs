using System.Diagnostics;
using System.Runtime.Versioning;
using System.Text.Json;
using Vivarium.Runtime.Schema;

namespace Vivarium.Runtime.Discovery;

/// <summary>
/// Publishes and cleans up local session discovery files so external VS Code or Jupyter processes can attach automatically.
/// </summary>
public static class VivariumSessionRegistry
{
    /// <summary>
    /// Resolves the canonical per-user session discovery directory for <paramref name="appFolderName"/>.
    /// </summary>
    public static string GetSessionDirectory(string appFolderName, string? overrideBaseDirectory = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(appFolderName);

        if (!string.IsNullOrWhiteSpace(overrideBaseDirectory))
        {
            return Path.Combine(overrideBaseDirectory, appFolderName, "sessions");
        }

        if (OperatingSystem.IsWindows())
        {
            string localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            return Path.Combine(localAppData, appFolderName, "sessions");
        }

        string? xdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        if (!string.IsNullOrWhiteSpace(xdg))
        {
            return Path.Combine(xdg, appFolderName, "sessions");
        }

        return Path.Combine(Path.GetTempPath(), $"vivarium-{Environment.UserName}", appFolderName, "sessions");
    }

    /// <summary>
    /// Writes a session discovery JSON file atomically and purges stale files from dead processes.
    /// </summary>
    public static string RegisterSession(
        string appFolderName,
        VivariumSessionInfo info,
        string? overrideBaseDirectory = null)
    {
        string dir = GetSessionDirectory(appFolderName, overrideBaseDirectory);
        Directory.CreateDirectory(dir);
        if (!OperatingSystem.IsWindows())
        {
            TrySetUnixPermissions(dir, isDirectory: true);
        }

        PurgeStaleSessions(dir);

        string targetPath = Path.Combine(dir, $"{info.Pid}_{info.InstanceId}.json");
        string tempPath = $"{targetPath}.{Guid.NewGuid():N}.tmp";

        byte[] jsonBytes = JsonSerializer.SerializeToUtf8Bytes(
            info,
            VivariumRuntimeJsonContext.Default.VivariumSessionInfo);
        File.WriteAllBytes(tempPath, jsonBytes);

        if (!OperatingSystem.IsWindows())
        {
            TrySetUnixPermissions(tempPath, isDirectory: false);
        }

        File.Move(tempPath, targetPath, overwrite: true);
        return targetPath;
    }

    /// <summary>
    /// Removes any session JSON files in <paramref name="sessionDirectory"/> whose owning PID is no longer alive.
    /// </summary>
    public static int PurgeStaleSessions(string sessionDirectory)
    {
        if (!Directory.Exists(sessionDirectory))
        {
            return 0;
        }

        int removed = 0;
        foreach (string file in Directory.EnumerateFiles(sessionDirectory, "*.json"))
        {
            try
            {
                byte[] bytes = File.ReadAllBytes(file);
                VivariumSessionInfo? info = JsonSerializer.Deserialize(
                    bytes,
                    VivariumRuntimeJsonContext.Default.VivariumSessionInfo);
                if (info is null || !IsProcessAlive(info.Pid))
                {
                    File.Delete(file);
                    removed++;
                }
            }
            catch (Exception)
            {
                try
                {
                    File.Delete(file);
                    removed++;
                }
                catch (IOException)
                {
                }
            }
        }

        return removed;
    }

    /// <summary>
    /// Checks whether an OS process ID currently exists.
    /// </summary>
    public static bool IsProcessAlive(int pid)
    {
        if (pid <= 0)
        {
            return false;
        }

        try
        {
            using Process proc = Process.GetProcessById(pid);
            return !proc.HasExited;
        }
        catch (ArgumentException)
        {
            return false;
        }
        catch (InvalidOperationException)
        {
            return false;
        }
    }

    [UnsupportedOSPlatform("windows")]
    private static void TrySetUnixPermissions(string path, bool isDirectory)
    {
        try
        {
            UnixFileMode mode = isDirectory
                ? UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute
                : UnixFileMode.UserRead | UnixFileMode.UserWrite;
            File.SetUnixFileMode(path, mode);
        }
        catch (IOException)
        {
        }
    }
}
