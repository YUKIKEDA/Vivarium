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

        return Path.Combine(Path.GetTempPath(), "Vivarium", "python-cache");
    }
}

internal sealed record ProvisioningResult(
    string TargetDirectory,
    string ExecutablePath,
    BundleStamp Stamp,
    bool Skipped);
