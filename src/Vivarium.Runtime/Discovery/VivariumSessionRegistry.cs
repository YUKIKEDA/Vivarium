using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.Text.Json;
using Vivarium.Runtime.Internal;
using Vivarium.Runtime.Schema;

namespace Vivarium.Runtime.Discovery;

/// <summary>
/// Publishes and cleans up local session discovery files so external VS Code or Jupyter processes can attach automatically.
/// </summary>
public static class VivariumSessionRegistry
{
    private static readonly TimeSpan PidReuseGrace = TimeSpan.FromSeconds(5);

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
        if (!string.IsNullOrWhiteSpace(xdg) && Directory.Exists(xdg))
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
        if (!OperatingSystem.IsWindows())
        {
            if (!string.IsNullOrWhiteSpace(overrideBaseDirectory))
            {
                Directory.CreateDirectory(overrideBaseDirectory);
                UnixDirectorySecurity.EnsureSecureChildDirectories(overrideBaseDirectory, appFolderName, "sessions");
            }
            else
            {
                string? xdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
                if (!string.IsNullOrWhiteSpace(xdg) && Directory.Exists(xdg))
                {
                    UnixDirectorySecurity.EnsureSecureChildDirectories(xdg, appFolderName, "sessions");
                }
                else
                {
                    string tempRoot = Path.GetTempPath();
                    Directory.CreateDirectory(tempRoot);
                    UnixDirectorySecurity.EnsureSecureChildDirectories(
                        tempRoot,
                        $"vivarium-{Environment.UserName}",
                        appFolderName,
                        "sessions");
                }
            }
        }
        else
        {
            Directory.CreateDirectory(dir);
        }

        PurgeStaleSessions(dir);

        string targetPath = Path.Combine(dir, $"{info.Pid}_{info.InstanceId}.json");
        string tempPath = $"{targetPath}.{Guid.NewGuid():N}.tmp";

        byte[] jsonBytes = JsonSerializer.SerializeToUtf8Bytes(
            info,
            VivariumRuntimeJsonContext.Default.VivariumSessionInfo);

        var options = new FileStreamOptions
        {
            Mode = FileMode.CreateNew,
            Access = FileAccess.Write,
            Share = FileShare.None,
        };
        if (!OperatingSystem.IsWindows())
        {
            options.UnixCreateMode = UnixFileMode.UserRead | UnixFileMode.UserWrite;
        }

        try
        {
            using var fs = new FileStream(tempPath, options);
            fs.Write(jsonBytes);
        }
        catch
        {
            try
            {
                if (File.Exists(tempPath))
                {
                    File.Delete(tempPath);
                }
            }
            catch (IOException)
            {
            }

            throw;
        }

        File.Move(tempPath, targetPath, overwrite: true);
        return targetPath;
    }

    /// <summary>
    /// Removes any session JSON files in <paramref name="sessionDirectory"/> whose owning process is dead,
    /// whose PID appears reused, or whose Unix socket file no longer exists.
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
                if (info is null || !IsSessionAlive(info))
                {
                    File.Delete(file);
                    removed++;
                }
            }
            catch (JsonException)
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
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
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

    private static bool IsSessionAlive(VivariumSessionInfo info)
    {
        if (!IsProcessAlive(info.Pid))
        {
            return false;
        }

        if (DateTimeOffset.TryParse(
                info.StartedAtUtc,
                CultureInfo.InvariantCulture,
                DateTimeStyles.AssumeUniversal | DateTimeStyles.AdjustToUniversal,
                out DateTimeOffset sessionStartedUtc) &&
            TryGetProcessStartTimeUtc(info.Pid, out DateTimeOffset procStartUtc) &&
            procStartUtc > sessionStartedUtc + PidReuseGrace)
        {
            return false;
        }

        if (!OperatingSystem.IsWindows() &&
            string.Equals(info.Transport, "unix_socket", StringComparison.Ordinal) &&
            !File.Exists(info.Endpoint))
        {
            return false;
        }

        return true;
    }

    private static bool TryGetProcessStartTimeUtc(int pid, out DateTimeOffset startTimeUtc)
    {
        try
        {
            using Process proc = Process.GetProcessById(pid);
            startTimeUtc = proc.StartTime.ToUniversalTime();
            return true;
        }
        catch (Exception ex) when (
            ex is ArgumentException or
            InvalidOperationException or
            Win32Exception or
            NotSupportedException or
            PlatformNotSupportedException)
        {
            startTimeUtc = default;
            return false;
        }
    }
}
