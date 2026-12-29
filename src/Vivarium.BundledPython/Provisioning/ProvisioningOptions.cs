using System.Runtime.InteropServices;

namespace Vivarium.BundledPython.Provisioning;

internal sealed record ProvisioningOptions(
    string OutputDirectory,
    string OutputSubdir = "python",
    string? Version = null,
    string? Distribution = null,
    string? Rid = null,
    IReadOnlyList<string>? Packages = null,
    string? CacheDirectory = null,
    string? ArchivePath = null,
    string? ArchiveSha256 = null)
{
    private const UnixFileMode OwnerOnlyDirectoryMode =
        UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute;

    public static IReadOnlyList<string> ParsePackages(string? raw)
    {
        if (string.IsNullOrWhiteSpace(raw))
        {
            return [];
        }

        string[] parts = raw.Split(
            [';', ' ', '\t', '\r', '\n'],
            StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
        return parts;
    }

    public static string GetDefaultCacheDirectory()
    {
        string? envOverride = Environment.GetEnvironmentVariable("VIVARIUM_PYTHON_CACHE_DIR");
        if (!string.IsNullOrWhiteSpace(envOverride))
        {
            return envOverride.Trim();
        }

        if (OperatingSystem.IsWindows())
        {
            string localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            if (!string.IsNullOrWhiteSpace(localAppData))
            {
                return Path.Combine(localAppData, "Vivarium", "python-cache");
            }
        }
        else if (OperatingSystem.IsMacOS())
        {
            string home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
            if (!string.IsNullOrWhiteSpace(home))
            {
                return Path.Combine(home, "Library", "Caches", "Vivarium", "python-cache");
            }
        }
        else
        {
            string? xdgCache = Environment.GetEnvironmentVariable("XDG_CACHE_HOME");
            if (!string.IsNullOrWhiteSpace(xdgCache))
            {
                return Path.Combine(xdgCache, "Vivarium", "python-cache");
            }

            string home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
            if (!string.IsNullOrWhiteSpace(home))
            {
                return Path.Combine(home, ".cache", "Vivarium", "python-cache");
            }
        }

        if (OperatingSystem.IsWindows())
        {
            return Path.Combine(Path.GetTempPath(), "Vivarium", "python-cache");
        }

        return Path.Combine(GetPosixUserTempRoot(), "python-cache");
    }

    public static string GetTempLockDirectory()
    {
        if (OperatingSystem.IsWindows())
        {
            return Path.Combine(Path.GetTempPath(), "Vivarium", "locks");
        }

        string locksDir = Path.Combine(GetPosixUserTempRoot(), "locks");
        EnsurePrivatePosixDirectory(locksDir);
        return locksDir;
    }

    public static string GetPosixUserTempRoot()
    {
        string? xdgRuntime = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        if (!string.IsNullOrWhiteSpace(xdgRuntime)
            && Path.IsPathRooted(xdgRuntime)
            && Directory.Exists(xdgRuntime)
            && !IsSymlink(xdgRuntime))
        {
            string xdgRoot = Path.Combine(xdgRuntime, "vivarium");
            EnsurePrivatePosixDirectory(xdgRoot);
            return xdgRoot;
        }

        string tempRoot = Path.Combine(Path.GetTempPath(), $"vivarium-{GetPosixUserScopeToken()}");
        EnsurePrivatePosixDirectory(tempRoot);
        return tempRoot;
    }

    internal static string GetPosixUserScopeToken()
    {
        if (!OperatingSystem.IsWindows())
        {
            try
            {
                return $"uid-{LibcGetEuid()}";
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
            {
            }
        }

        string user = Environment.UserName;
        if (string.IsNullOrWhiteSpace(user))
        {
            return "user";
        }

        char[] chars = user.ToCharArray();
        for (int i = 0; i < chars.Length; i++)
        {
            char c = chars[i];
            if (!char.IsAsciiLetterOrDigit(c) && c != '_' && c != '-')
            {
                chars[i] = '_';
            }
        }

        return new string(chars);
    }

    private static bool IsSymlink(string path)
    {
        try
        {
            return (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    private static void EnsurePrivatePosixDirectory(string path)
    {
        if (OperatingSystem.IsWindows())
        {
            Directory.CreateDirectory(path);
            return;
        }

        if (Directory.Exists(path) || File.Exists(path))
        {
            if (IsSymlink(path))
            {
                throw new UnauthorizedAccessException(
                    $"Refusing to use symbolic link '{path}' as a Vivarium private directory.");
            }
        }
        else
        {
            Directory.CreateDirectory(path, OwnerOnlyDirectoryMode);
        }

        File.SetUnixFileMode(path, OwnerOnlyDirectoryMode);
        UnixFileMode actual = File.GetUnixFileMode(path);
        if ((actual & ~OwnerOnlyDirectoryMode) != 0 || (actual & OwnerOnlyDirectoryMode) != OwnerOnlyDirectoryMode)
        {
            throw new UnauthorizedAccessException(
                $"Vivarium directory '{path}' has insecure permissions ({actual}); expected 0700.");
        }
    }

    [DllImport("libc", EntryPoint = "geteuid")]
    private static extern uint LibcGetEuid();
}

internal sealed record ProvisioningResult(
    string TargetDirectory,
    string ExecutablePath,
    BundleStamp Stamp,
    bool Skipped);
