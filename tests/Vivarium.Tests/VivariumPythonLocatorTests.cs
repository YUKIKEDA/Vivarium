using System.Diagnostics;
using Vivarium.Runtime.Supervision;
using Xunit;

namespace Vivarium.Tests;

public sealed class VivariumPythonLocatorTests
{
    [Fact]
    public void ResolveFollowsFourLevelPriorityOnWindowsLayout()
    {
        using var sandbox = new TempSandbox();
        string explicitExe = sandbox.CreateNonEmptyFile("explicit", "python.exe");
        string bundledExe = sandbox.CreateNonEmptyFile("app", "python", "python.exe");
        string venvDir = sandbox.CreateDirectory("venv");
        string venvExe = sandbox.CreateNonEmptyFile("venv", "Scripts", "python.exe");
        string pathDir = sandbox.CreateDirectory("sysbin");
        string pathExe = sandbox.CreateNonEmptyFile("sysbin", "python.exe");

        // 1. ExplicitPath beats everything
        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? r1, explicitExe, sandbox.PathOf("app"), venvDir, pathDir, isWindows: true));
        Assert.Equal(Path.GetFullPath(explicitExe), r1!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.ExplicitPath, r1.Source);

        // 2. BundledAppDirectory beats ActiveVirtualEnv and SystemPath
        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? r2, null, sandbox.PathOf("app"), venvDir, pathDir, isWindows: true));
        Assert.Equal(Path.GetFullPath(bundledExe), r2!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.BundledAppDirectory, r2.Source);

        // 3. ActiveVirtualEnv beats SystemPath when bundled is absent
        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? r3, null, sandbox.PathOf("empty-app"), venvDir, pathDir, isWindows: true));
        Assert.Equal(Path.GetFullPath(venvExe), r3!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.ActiveVirtualEnv, r3.Source);

        // 4. SystemPath is selected when higher priorities are absent
        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? r4, null, sandbox.PathOf("empty-app"), null, pathDir, isWindows: true));
        Assert.Equal(Path.GetFullPath(pathExe), r4!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.SystemPath, r4.Source);
    }

    [Fact]
    public void ResolveFollowsPriorityAndPrefersPython3OnUnixLayout()
    {
        using var sandbox = new TempSandbox();
        string bundledPy = sandbox.CreateNonEmptyFile("app", "python", "bin", "python");
        string bundledPy3 = sandbox.CreateNonEmptyFile("app", "python", "bin", "python3");
        string venvDir = sandbox.CreateDirectory("venv");
        string venvPy3 = sandbox.CreateNonEmptyFile("venv", "bin", "python3");
        sandbox.CreateNonEmptyFile("venv", "bin", "python");
        string dirWithPython = sandbox.CreateDirectory("bin1");
        sandbox.CreateNonEmptyFile("bin1", "python");
        string dirWithPython3 = sandbox.CreateDirectory("bin2");
        string pathPy3 = sandbox.CreateNonEmptyFile("bin2", "python3");
        string combinedPath = $"{dirWithPython}{Path.PathSeparator}{dirWithPython3}";

        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? rBundled, null, sandbox.PathOf("app"), venvDir, combinedPath, isWindows: false, pathSeparatorOverride: Path.PathSeparator));
        Assert.Equal(Path.GetFullPath(bundledPy3), rBundled!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.BundledAppDirectory, rBundled.Source);

        File.Delete(bundledPy3);
        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? rBundledFallback, null, sandbox.PathOf("app"), venvDir, combinedPath, isWindows: false, pathSeparatorOverride: Path.PathSeparator));
        Assert.Equal(Path.GetFullPath(bundledPy), rBundledFallback!.ExecutablePath);

        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? rVenv, null, sandbox.PathOf("empty-app"), venvDir, combinedPath, isWindows: false, pathSeparatorOverride: Path.PathSeparator));
        Assert.Equal(Path.GetFullPath(venvPy3), rVenv!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.ActiveVirtualEnv, rVenv.Source);

        // Across PATH, python3 in a later directory beats python in an earlier directory.
        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? rPath, null, sandbox.PathOf("empty-app"), null, combinedPath, isWindows: false, pathSeparatorOverride: Path.PathSeparator));
        Assert.Equal(Path.GetFullPath(pathPy3), rPath!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.SystemPath, rPath.Source);
    }

    [Fact]
    public void ExplicitMissingOrInvalidPathThrowsWithoutFallingBack()
    {
        using var sandbox = new TempSandbox();
        sandbox.CreateNonEmptyFile("app", "python", "python.exe");
        string missing = sandbox.PathOf("does-not-exist", "python.exe");

        Assert.False(VivariumPythonLocator.TryResolve(out VivariumPythonResolution? resolution, missing, sandbox.PathOf("app")));
        Assert.Null(resolution);

        VivariumPythonNotFoundException ex = Assert.Throws<VivariumPythonNotFoundException>(
            () => VivariumPythonLocator.Resolve(missing, sandbox.PathOf("app")));
        Assert.IsAssignableFrom<InvalidOperationException>(ex);
        Assert.Contains(missing, ex.Message, StringComparison.Ordinal);
        Assert.Contains("Vivarium.BundledPython", ex.Message, StringComparison.Ordinal);
        Assert.NotEmpty(ex.SearchedLocations);

        // WindowsApps path supplied explicitly must also fail without falling back.
        string storePath = sandbox.CreateNonEmptyFile("Microsoft", "WindowsApps", "python.exe");
        Assert.False(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? storeRes, storePath, sandbox.PathOf("app"), null, null, isWindows: true));
        Assert.Null(storeRes);
    }

    [Fact]
    public void SystemPathSkipsWindowsAppsZeroByteAndAliasCandidates()
    {
        using var sandbox = new TempSandbox();
        string storeDir = sandbox.CreateDirectory("local", "microsoft", "windowsapps");
        sandbox.CreateNonEmptyFile("local", "microsoft", "windowsapps", "python.exe");

        string zeroByteDir = sandbox.CreateDirectory("zero");
        sandbox.CreateEmptyFile("zero", "python.exe");

        string aliasDir = sandbox.CreateDirectory("alias");
        string aliasExe = sandbox.CreateNonEmptyFile("alias", "python.exe");

        string realDir = sandbox.CreateDirectory("real");
        string realExe = sandbox.CreateNonEmptyFile("real", "python.exe");

        string pathEnv = $"{storeDir};{zeroByteDir};{aliasDir};{realDir}";

        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? resolution,
            preferredPath: null,
            appBaseDirectory: sandbox.PathOf("empty-app"),
            virtualEnv: null,
            pathEnv: pathEnv,
            isWindows: true,
            isWindowsAppAliasOverride: p => string.Equals(p, Path.GetFullPath(aliasExe), StringComparison.OrdinalIgnoreCase)));
        Assert.Equal(Path.GetFullPath(realExe), resolution!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.SystemPath, resolution.Source);
    }

    [Fact]
    public void RealWindowsAppsStoreAliasIsExcludedWhenPresent()
    {
        if (!OperatingSystem.IsWindows())
        {
            return;
        }

        string storeExe = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "Microsoft",
            "WindowsApps",
            "python.exe");
        if (!File.Exists(storeExe))
        {
            return;
        }

        Assert.False(VivariumPythonLocator.TryResolve(out VivariumPythonResolution? resolution, preferredPath: storeExe));
        Assert.Null(resolution);
    }

    [Fact]
    public void NotFoundThrowsWithActionableBundledPythonGuidance()
    {
        string origVenv = Environment.GetEnvironmentVariable("VIRTUAL_ENV") ?? string.Empty;
        string origPath = Environment.GetEnvironmentVariable("PATH") ?? string.Empty;
        using var sandbox = new TempSandbox();
        try
        {
            Environment.SetEnvironmentVariable("VIRTUAL_ENV", null);
            Environment.SetEnvironmentVariable("PATH", sandbox.CreateDirectory("empty-path"));

            VivariumPythonNotFoundException ex = Assert.Throws<VivariumPythonNotFoundException>(
                () => VivariumPythonLocator.Resolve(preferredPath: null, appBaseDirectory: sandbox.PathOf("empty-app")));
            Assert.Contains("Vivarium.BundledPython", ex.Message, StringComparison.Ordinal);
            Assert.NotEmpty(ex.SearchedLocations);
        }
        finally
        {
            Environment.SetEnvironmentVariable("VIRTUAL_ENV", string.IsNullOrEmpty(origVenv) ? null : origVenv);
            Environment.SetEnvironmentVariable("PATH", string.IsNullOrEmpty(origPath) ? null : origPath);
        }
    }

    [Fact]
    public void ProcessSupervisorIsolatesBundledPythonEnvironmentAndKeepsSdkPythonPath()
    {
        string? origHome = Environment.GetEnvironmentVariable("PYTHONHOME");
        string? origPyPath = Environment.GetEnvironmentVariable("PYTHONPATH");
        try
        {
            Environment.SetEnvironmentVariable("PYTHONHOME", @"C:\legacy-python");
            Environment.SetEnvironmentVariable("PYTHONPATH", @"C:\existing-libs");

            ProcessStartInfo bundledPsi = VivariumProcessSupervisor.CreateProcessStartInfo(
                pythonExecutable: @"C:\app\python\python.exe",
                isBundled: true,
                scriptPath: @"C:\app\plugin.py",
                envPrefix: "DEMO",
                endpoint: @"\\.\pipe\demo",
                authToken: "secret",
                sdkDirectory: @"C:\app\sdk");

            Assert.False(bundledPsi.Environment.ContainsKey("PYTHONHOME"));
            Assert.Equal("1", bundledPsi.Environment["PYTHONNOUSERSITE"]);
            Assert.StartsWith(@"C:\app\sdk" + Path.PathSeparator, bundledPsi.Environment["PYTHONPATH"], StringComparison.Ordinal);

            ProcessStartInfo systemPsi = VivariumProcessSupervisor.CreateProcessStartInfo(
                pythonExecutable: @"C:\Python312\python.exe",
                isBundled: false,
                scriptPath: @"C:\app\plugin.py",
                envPrefix: "DEMO",
                endpoint: @"\\.\pipe\demo",
                authToken: "secret",
                sdkDirectory: @"C:\app\sdk");

            Assert.Equal(@"C:\legacy-python", systemPsi.Environment["PYTHONHOME"]);
            Assert.False(systemPsi.Environment.ContainsKey("PYTHONNOUSERSITE"));
        }
        finally
        {
            Environment.SetEnvironmentVariable("PYTHONHOME", origHome);
            Environment.SetEnvironmentVariable("PYTHONPATH", origPyPath);
        }
    }

    [Fact]
    public void IsBundledExecutablePathMatchesAppBasePythonLayout()
    {
        using var sandbox = new TempSandbox();
        string winBundled = sandbox.PathOf("app", "python", "python.exe");
        Assert.True(VivariumPythonLocator.IsBundledExecutablePath(winBundled, sandbox.PathOf("app"), isWindowsOverride: true));
        Assert.False(VivariumPythonLocator.IsBundledExecutablePath(sandbox.PathOf("other", "python.exe"), sandbox.PathOf("app"), isWindowsOverride: true));

        string unixBundled = sandbox.PathOf("app", "python", "bin", "python3");
        Assert.True(VivariumPythonLocator.IsBundledExecutablePath(unixBundled, sandbox.PathOf("app"), isWindowsOverride: false));
    }

    [Fact]
    public void IncompleteBundledDirectoryWithProvisioningMarkerIsSkipped()
    {
        using var sandbox = new TempSandbox();
        sandbox.CreateNonEmptyFile("app", "python", "python.exe");
        sandbox.CreateNonEmptyFile("app", "python", ".vivarium-provisioning");
        string venvDir = sandbox.CreateDirectory("venv");
        string venvExe = sandbox.CreateNonEmptyFile("venv", "Scripts", "python.exe");

        Assert.True(VivariumPythonLocator.TryResolveCore(
            out VivariumPythonResolution? resolution,
            preferredPath: null,
            appBaseDirectory: sandbox.PathOf("app"),
            virtualEnv: venvDir,
            pathEnv: null,
            isWindows: true));
        Assert.Equal(Path.GetFullPath(venvExe), resolution!.ExecutablePath);
        Assert.Equal(VivariumPythonSource.ActiveVirtualEnv, resolution.Source);
    }

    private sealed class TempSandbox : IDisposable
    {
        public string Root { get; } = Path.Combine(Path.GetTempPath(), $"viv_loc_{Guid.NewGuid():N}");

        public TempSandbox() => Directory.CreateDirectory(Root);

        public string PathOf(params string[] segments) =>
            Path.Combine([Root, .. segments]);

        public string CreateDirectory(params string[] segments)
        {
            string dir = PathOf(segments);
            Directory.CreateDirectory(dir);
            return dir;
        }

        public string CreateNonEmptyFile(params string[] segments)
        {
            string file = PathOf(segments);
            Directory.CreateDirectory(Path.GetDirectoryName(file)!);
            File.WriteAllBytes(file, [0x4D, 0x5A, 0x00, 0x01]);
            return file;
        }

        public string CreateEmptyFile(params string[] segments)
        {
            string file = PathOf(segments);
            Directory.CreateDirectory(Path.GetDirectoryName(file)!);
            File.WriteAllBytes(file, []);
            return file;
        }

        public void Dispose()
        {
            if (Directory.Exists(Root))
            {
                try
                {
                    Directory.Delete(Root, recursive: true);
                }
                catch (IOException)
                {
                }
            }
        }
    }
}
