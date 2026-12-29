using System.Diagnostics.CodeAnalysis;
using Vivarium.Runtime.Native;

namespace Vivarium.Runtime.Supervision;

/// <summary>
/// Identifies the source from which a Python interpreter executable was resolved.
/// </summary>
public enum VivariumPythonSource
{
    /// <summary>Explicitly specified by the caller via <c>preferredPath</c>.</summary>
    ExplicitPath,

    /// <summary>Resolved from the application's bundled <c>python/</c> directory.</summary>
    BundledAppDirectory,

    /// <summary>Resolved from the currently active <c>VIRTUAL_ENV</c> environment variable.</summary>
    ActiveVirtualEnv,

    /// <summary>Resolved by scanning executable entries on the system <c>PATH</c>.</summary>
    SystemPath,
}

/// <summary>
/// Describes a validated Python interpreter path and the source from which it was resolved.
/// </summary>
/// <param name="ExecutablePath">Full path to the validated Python executable.</param>
/// <param name="Source">Resolution source indicating where the executable was found.</param>
public sealed record VivariumPythonResolution(
    string ExecutablePath,
    VivariumPythonSource Source);

/// <summary>
/// Exception thrown when no usable Python interpreter can be resolved.
/// </summary>
public sealed class VivariumPythonNotFoundException : InvalidOperationException
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumPythonNotFoundException"/> class.
    /// </summary>
    /// <param name="message">Human-readable failure details including remediation guidance.</param>
    /// <param name="searchedLocations">Optional list of candidate paths or directories that were inspected.</param>
    /// <param name="innerException">Optional inner cause.</param>
    public VivariumPythonNotFoundException(
        string message,
        IReadOnlyList<string>? searchedLocations = null,
        Exception? innerException = null)
        : base(message, innerException)
    {
        SearchedLocations = searchedLocations is null ? [] : [.. searchedLocations];
    }

    /// <summary>
    /// Gets the candidate executable paths that were inspected during resolution.
    /// </summary>
    public IReadOnlyList<string> SearchedLocations { get; }
}

/// <summary>
/// Resolves a usable CPython interpreter executable with deterministic priority and Windows Store alias filtering.
/// </summary>
/// <remarks>
/// Priority order: explicit path, bundled <c>&lt;AppBase&gt;/python/</c>, active <c>VIRTUAL_ENV</c>, then system <c>PATH</c>.
/// Windows Store dummy aliases under <c>\Microsoft\WindowsApps\</c>, zero-byte placeholders, and unresolved app-execution
/// reparse points are excluded automatically.
/// </remarks>
public static class VivariumPythonLocator
{
    private const string WindowsAppsSegment = @"\Microsoft\WindowsApps\";
    private const string ProvisioningMarkerFileName = ".vivarium-provisioning";

    /// <summary>
    /// Resolves a usable Python interpreter executable or throws <see cref="VivariumPythonNotFoundException"/>.
    /// </summary>
    /// <param name="preferredPath">Optional explicit interpreter path. When specified, resolution never falls back to lower-priority sources.</param>
    /// <param name="appBaseDirectory">Optional application base directory override (defaults to <see cref="AppContext.BaseDirectory"/>).</param>
    /// <returns>The validated interpreter executable path and its resolution source.</returns>
    /// <exception cref="VivariumPythonNotFoundException">Thrown when <paramref name="preferredPath"/> is invalid or no usable interpreter is found.</exception>
    public static VivariumPythonResolution Resolve(
        string? preferredPath = null,
        string? appBaseDirectory = null)
    {
        string baseDir = string.IsNullOrWhiteSpace(appBaseDirectory)
            ? AppContext.BaseDirectory
            : appBaseDirectory;
        string? virtualEnv = Environment.GetEnvironmentVariable("VIRTUAL_ENV") ?? string.Empty;
        string? pathEnv = Environment.GetEnvironmentVariable("PATH") ?? string.Empty;
        string? pref = string.IsNullOrWhiteSpace(preferredPath) ? null : preferredPath.Trim();

        unsafe
        {
            int status = VivariumCoreNative.vivarium_python_resolve(
                pref,
                baseDir,
                virtualEnv,
                pathEnv,
                out byte* outExe,
                out int outSource);
            if (status == VivariumCoreNative.Ok)
            {
                string exe = VivariumCoreNative.ConsumeNativeString(outExe);
                return new VivariumPythonResolution(exe, (VivariumPythonSource)outSource);
            }

            string[] searched = VivariumCoreNative.ParseSearchedLocationsJson(VivariumCoreNative.GetLastRpcErrorDataJson());
            string searchedSummary = searched.Length == 0 ? "(none)" : string.Join(", ", searched);

            if (pref is not null)
            {
                throw new VivariumPythonNotFoundException(
                    $"指定された Python インタープリタ '{pref}' は存在しないか、無効なエイリアスです。" +
                    $"探索対象: {searchedSummary}。有効な実行ファイルパスを指定するか、Vivarium.BundledPython を導入してください。",
                    searched);
            }

            throw new VivariumPythonNotFoundException(
                $"利用可能な Python インタープリタが見つかりませんでした。探索対象: {searchedSummary}。" +
                "Vivarium.BundledPython を導入するか、Python 3.11 以上をインストールしてパスを指定してください。",
                searched);
        }
    }

    /// <summary>
    /// Attempts to resolve a usable Python interpreter executable without throwing when none is found.
    /// </summary>
    /// <param name="resolution">When this method returns <see langword="true"/>, contains the resolved interpreter details; otherwise <see langword="null"/>.</param>
    /// <param name="preferredPath">Optional explicit interpreter path. When specified, resolution never falls back to lower-priority sources.</param>
    /// <param name="appBaseDirectory">Optional application base directory override (defaults to <see cref="AppContext.BaseDirectory"/>).</param>
    /// <returns><see langword="true"/> if a usable Python interpreter was resolved; otherwise <see langword="false"/>.</returns>
    public static bool TryResolve(
        [NotNullWhen(true)] out VivariumPythonResolution? resolution,
        string? preferredPath = null,
        string? appBaseDirectory = null)
    {
        string baseDir = string.IsNullOrWhiteSpace(appBaseDirectory)
            ? AppContext.BaseDirectory
            : appBaseDirectory;
        string virtualEnv = Environment.GetEnvironmentVariable("VIRTUAL_ENV") ?? string.Empty;
        string pathEnv = Environment.GetEnvironmentVariable("PATH") ?? string.Empty;
        string? pref = string.IsNullOrWhiteSpace(preferredPath) ? null : preferredPath.Trim();

        unsafe
        {
            int status = VivariumCoreNative.vivarium_python_resolve(
                pref,
                baseDir,
                virtualEnv,
                pathEnv,
                out byte* outExe,
                out int outSource);
            if (status == VivariumCoreNative.Ok)
            {
                string exe = VivariumCoreNative.ConsumeNativeString(outExe);
                resolution = new VivariumPythonResolution(exe, (VivariumPythonSource)outSource);
                return true;
            }
        }

        resolution = null;
        return false;
    }

    internal static bool IsBundledExecutablePath(
        string candidatePath,
        string? appBaseDirectory = null,
        bool? isWindowsOverride = null)
    {
        if (string.IsNullOrWhiteSpace(candidatePath))
        {
            return false;
        }

        bool isWindows = isWindowsOverride ?? OperatingSystem.IsWindows();
        string baseDir = string.IsNullOrWhiteSpace(appBaseDirectory)
            ? AppContext.BaseDirectory
            : appBaseDirectory;
        StringComparison comparison = isWindows ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;

        string normalizedCandidate;
        try
        {
            normalizedCandidate = Path.GetFullPath(candidatePath.Trim());
        }
        catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return false;
        }

        foreach (string bundled in GetBundledCandidates(baseDir, isWindows))
        {
            try
            {
                if (string.Equals(normalizedCandidate, Path.GetFullPath(bundled), comparison))
                {
                    return true;
                }
            }
            catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException)
            {
            }
        }

        return false;
    }

    internal static bool TryResolveCore(
        [NotNullWhen(true)] out VivariumPythonResolution? resolution,
        string? preferredPath,
        string? appBaseDirectory,
        string? virtualEnv,
        string? pathEnv,
        bool isWindows,
        List<string>? searchedLocations = null,
        Func<string, bool>? isWindowsAppAliasOverride = null,
        char? pathSeparatorOverride = null)
    {
        if (!string.IsNullOrWhiteSpace(preferredPath))
        {
            string trimmed = preferredPath.Trim();
            searchedLocations?.Add(trimmed);
            if (TryValidateExecutable(trimmed, isWindows, isWindowsAppAliasOverride, out string? validated))
            {
                resolution = new VivariumPythonResolution(validated, VivariumPythonSource.ExplicitPath);
                return true;
            }

            resolution = null;
            return false;
        }

        string baseDir = string.IsNullOrWhiteSpace(appBaseDirectory)
            ? AppContext.BaseDirectory
            : appBaseDirectory;

        string bundledMarkerPath = Path.Combine(baseDir, "python", ProvisioningMarkerFileName);
        if (!File.Exists(bundledMarkerPath))
        {
            foreach (string candidate in GetBundledCandidates(baseDir, isWindows))
            {
                searchedLocations?.Add(candidate);
                if (TryValidateExecutable(candidate, isWindows, isWindowsAppAliasOverride, out string? validated))
                {
                    resolution = new VivariumPythonResolution(validated, VivariumPythonSource.BundledAppDirectory);
                    return true;
                }
            }
        }

        if (!string.IsNullOrWhiteSpace(virtualEnv))
        {
            string trimmedVenv = virtualEnv.Trim();
            foreach (string candidate in GetVirtualEnvCandidates(trimmedVenv, isWindows))
            {
                searchedLocations?.Add(candidate);
                if (TryValidateExecutable(candidate, isWindows, isWindowsAppAliasOverride, out string? validated))
                {
                    resolution = new VivariumPythonResolution(validated, VivariumPythonSource.ActiveVirtualEnv);
                    return true;
                }
            }
        }

        if (!string.IsNullOrWhiteSpace(pathEnv))
        {
            char separator = pathSeparatorOverride ?? (isWindows ? ';' : ':');
            string[] exeNames = isWindows ? ["python.exe"] : ["python3", "python"];
            string[] pathDirs = pathEnv.Split(separator, StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);

            foreach (string exeName in exeNames)
            {
                foreach (string rawDir in pathDirs)
                {
                    string dir = rawDir.Trim().Trim('"');
                    if (string.IsNullOrEmpty(dir))
                    {
                        continue;
                    }

                    string candidate;
                    try
                    {
                        candidate = Path.Combine(dir, exeName);
                    }
                    catch (ArgumentException)
                    {
                        continue;
                    }

                    searchedLocations?.Add(candidate);
                    if (TryValidateExecutable(candidate, isWindows, isWindowsAppAliasOverride, out string? validated))
                    {
                        resolution = new VivariumPythonResolution(validated, VivariumPythonSource.SystemPath);
                        return true;
                    }
                }
            }
        }

        resolution = null;
        return false;
    }

    private static string[] GetBundledCandidates(string baseDir, bool isWindows)
    {
        return isWindows
            ? [Path.Combine(baseDir, "python", "python.exe")]
            : [
                Path.Combine(baseDir, "python", "bin", "python3"),
                Path.Combine(baseDir, "python", "bin", "python"),
            ];
    }

    private static string[] GetVirtualEnvCandidates(string virtualEnv, bool isWindows)
    {
        return isWindows
            ? [Path.Combine(virtualEnv, "Scripts", "python.exe")]
            : [
                Path.Combine(virtualEnv, "bin", "python3"),
                Path.Combine(virtualEnv, "bin", "python"),
            ];
    }

    private static bool TryValidateExecutable(
        string candidatePath,
        bool isWindows,
        Func<string, bool>? isWindowsAppAliasOverride,
        [NotNullWhen(true)] out string? fullPath)
    {
        fullPath = null;
        try
        {
            string resolvedPath = Path.GetFullPath(candidatePath);

            if (isWindows && IsWindowsAppsPath(resolvedPath))
            {
                return false;
            }

            if (isWindows && isWindowsAppAliasOverride is not null && isWindowsAppAliasOverride(resolvedPath))
            {
                return false;
            }

            var info = new FileInfo(resolvedPath);
            if (!info.Exists)
            {
                return false;
            }

            if (isWindows)
            {
                if ((info.Attributes & FileAttributes.ReparsePoint) != 0)
                {
                    FileSystemInfo? target = info.ResolveLinkTarget(returnFinalTarget: true);
                    if (target is not FileInfo targetInfo || !targetInfo.Exists)
                    {
                        return false;
                    }

                    if (IsWindowsAppsPath(targetInfo.FullName) || targetInfo.Length == 0)
                    {
                        return false;
                    }
                }
                else if (info.Length == 0)
                {
                    return false;
                }
            }
            else if (info.LinkTarget is not null)
            {
                FileSystemInfo? target = info.ResolveLinkTarget(returnFinalTarget: true);
                if (target is not FileInfo targetInfo || !targetInfo.Exists)
                {
                    return false;
                }
            }

            fullPath = resolvedPath;
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException or PathTooLongException)
        {
            return false;
        }
    }

    private static bool IsWindowsAppsPath(string path)
    {
        string normalized = path.Replace('/', '\\');
        return normalized.Contains(WindowsAppsSegment, StringComparison.OrdinalIgnoreCase);
    }
}
