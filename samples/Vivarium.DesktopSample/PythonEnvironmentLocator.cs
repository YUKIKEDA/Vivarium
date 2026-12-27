using System.IO;

namespace Vivarium.DesktopSample;

/// <summary>
/// Resolves which Python interpreter to invoke when launching supervised plugins.
/// Priority: user-configured path -> app-bundled portable Python -> active VIRTUAL_ENV -> PATH.
/// </summary>
public static class PythonEnvironmentLocator
{
    public static string Resolve(string? userConfiguredPath = null, string? appBaseDirectory = null)
    {
        if (!string.IsNullOrWhiteSpace(userConfiguredPath) && File.Exists(userConfiguredPath))
        {
            return userConfiguredPath;
        }

        string baseDir = string.IsNullOrWhiteSpace(appBaseDirectory)
            ? AppContext.BaseDirectory
            : appBaseDirectory;

        string bundled = OperatingSystem.IsWindows()
            ? Path.Combine(baseDir, "python", "python.exe")
            : Path.Combine(baseDir, "python", "bin", "python3");
        if (File.Exists(bundled))
        {
            return bundled;
        }

        string? virtualEnv = Environment.GetEnvironmentVariable("VIRTUAL_ENV");
        if (!string.IsNullOrWhiteSpace(virtualEnv))
        {
            string venvPython = OperatingSystem.IsWindows()
                ? Path.Combine(virtualEnv, "Scripts", "python.exe")
                : Path.Combine(virtualEnv, "bin", "python");
            if (File.Exists(venvPython))
            {
                return venvPython;
            }
        }

        return OperatingSystem.IsWindows() ? "python" : "python3";
    }
}
