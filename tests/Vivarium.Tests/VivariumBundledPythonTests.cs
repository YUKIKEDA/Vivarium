using System.Diagnostics;
using System.Formats.Tar;
using System.IO.Compression;
using System.Net;
using System.Security.Cryptography;
using System.Text;
using Vivarium.BundledPython.Manifest;
using Vivarium.BundledPython.Provisioning;
using Xunit;

namespace Vivarium.Tests;

public sealed class VivariumBundledPythonTests
{
    [Fact]
    public void BundledPythonTempRootIsScopedAndPrivate()
    {
        string lockDir = ProvisioningOptions.GetTempLockDirectory();
        Assert.False(string.IsNullOrWhiteSpace(lockDir));
        if (!OperatingSystem.IsWindows())
        {
            string posixRoot = ProvisioningOptions.GetPosixUserTempRoot();
            Assert.StartsWith(posixRoot, lockDir, StringComparison.Ordinal);
            UnixFileMode mode = File.GetUnixFileMode(posixRoot);
            Assert.Equal(
                UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute,
                mode & (UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute |
                        UnixFileMode.GroupRead | UnixFileMode.GroupWrite | UnixFileMode.GroupExecute |
                        UnixFileMode.OtherRead | UnixFileMode.OtherWrite | UnixFileMode.OtherExecute));
        }
    }

    [Fact]
    public async Task EmbedZipFixtureExtractsPatchesPthWritesSiteCustomizeAndSkipsIncrementally()
    {
        using var sandbox = new TempSandbox();
        string zipPath = sandbox.PathOf("python-embed.zip");
        CreateZip(zipPath, [
            ("python.exe", "MZ-FAKE-PYTHON"),
            ("python314._pth", "python314.zip\r\n.\r\n\r\n# Uncomment to run site.main() automatically\r\n#import site\r\n"),
            ("LICENSE.txt", "PSF LICENSE TEXT"),
        ]);
        string expectedSha = ComputeSha256(zipPath);

        var options = new ProvisioningOptions(
            OutputDirectory: sandbox.PathOf("out"),
            OutputSubdir: "python",
            Version: "3.14.11",
            Distribution: "embed",
            Rid: "win-x64",
            ArchivePath: zipPath,
            ArchiveSha256: expectedSha);

        ProvisioningResult first = await PythonBundleProvisioner.ProvisionAsync(options, hostRidOverride: "win-x64");
        Assert.False(first.Skipped);
        Assert.True(File.Exists(Path.Combine(first.TargetDirectory, "python.exe")));
        Assert.True(File.Exists(Path.Combine(first.TargetDirectory, "LICENSE.txt")));

        string patchedPth = File.ReadAllText(Path.Combine(first.TargetDirectory, "python314._pth"), Encoding.UTF8);
        Assert.Contains("\nimport site\n", patchedPth.ReplaceLineEndings("\n"), StringComparison.Ordinal);
        Assert.DoesNotContain("#import site", patchedPth, StringComparison.Ordinal);

        string siteCustomizePath = Path.Combine(first.TargetDirectory, PthPatcher.SiteCustomizeFileName);
        Assert.True(File.Exists(siteCustomizePath));
        Assert.Contains(PthPatcher.SiteCustomizeMarker, File.ReadAllText(siteCustomizePath, Encoding.UTF8), StringComparison.Ordinal);

        BundleStamp? stamp = BundleStamp.TryRead(first.TargetDirectory);
        Assert.NotNull(stamp);
        Assert.Equal("win-x64", stamp!.Rid);
        Assert.Equal("3.14.11", stamp.Version);
        Assert.Equal("embed", stamp.Distribution);
        Assert.Equal(expectedSha, stamp.ArchiveSha256);

        // Plant a sentinel file; an incremental skip must leave the directory untouched.
        string sentinel = Path.Combine(first.TargetDirectory, "keep.marker");
        File.WriteAllText(sentinel, "unchanged");

        ProvisioningResult second = await PythonBundleProvisioner.ProvisionAsync(options, hostRidOverride: "win-x64");
        Assert.True(second.Skipped);
        Assert.True(File.Exists(sentinel));

        // Deleting python.exe must trigger idempotent re-extraction even when the stamp still matches.
        File.Delete(Path.Combine(first.TargetDirectory, "python.exe"));
        ProvisioningResult third = await PythonBundleProvisioner.ProvisionAsync(options, hostRidOverride: "win-x64");
        Assert.False(third.Skipped);
        Assert.True(File.Exists(Path.Combine(third.TargetDirectory, "python.exe")));
        Assert.False(File.Exists(sentinel));
    }

    [Fact]
    public async Task StandaloneTarGzFixtureStripsTopPythonDirPromotesLicenseAndPreservesUnixMode()
    {
        using var sandbox = new TempSandbox();
        string tarGzPath = sandbox.PathOf("cpython-standalone.tar.gz");
        CreateStandaloneTarGz(tarGzPath, includeLicenseInRoot: false, escapePath: null);
        string expectedSha = ComputeSha256(tarGzPath);

        var options = new ProvisioningOptions(
            OutputDirectory: sandbox.PathOf("out"),
            OutputSubdir: "python",
            Version: "3.14.11",
            Distribution: "standalone",
            Rid: "linux-x64",
            ArchivePath: tarGzPath,
            ArchiveSha256: expectedSha);

        ProvisioningResult result = await PythonBundleProvisioner.ProvisionAsync(options, hostRidOverride: "linux-x64");
        Assert.False(result.Skipped);
        Assert.False(Directory.Exists(Path.Combine(result.TargetDirectory, "python")));
        Assert.True(File.Exists(Path.Combine(result.TargetDirectory, "bin", "python3.14")));
        Assert.True(File.Exists(Path.Combine(result.TargetDirectory, "bin", "python3")));
        Assert.True(File.Exists(Path.Combine(result.TargetDirectory, "bin", "python")));
        Assert.True(File.Exists(Path.Combine(result.TargetDirectory, "LICENSE.txt")));
        Assert.True(File.Exists(Path.Combine(result.TargetDirectory, "lib", "python3.14", "LICENSE.txt")));
        Assert.False(Directory.Exists(Path.Combine(result.TargetDirectory, "lib", "python3.14", "test")));

        if (!OperatingSystem.IsWindows())
        {
            UnixFileMode mode = File.GetUnixFileMode(Path.Combine(result.TargetDirectory, "bin", "python3.14"));
            Assert.True((mode & UnixFileMode.UserExecute) != 0);
            Assert.Equal("python3.14", new FileInfo(Path.Combine(result.TargetDirectory, "bin", "python3")).LinkTarget);
        }
    }

    [Fact]
    public async Task Sha256MismatchFailsWithVivpy001AndDeletesOnlyCorruptedCacheFile()
    {
        using var sandbox = new TempSandbox();
        string localZip = sandbox.PathOf("user-mirror.zip");
        CreateZip(localZip, [("python.exe", "MZ"), ("LICENSE.txt", "PSF")]);
        string wrongSha = new('0', 64);

        ProvisioningException localEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(
                    OutputDirectory: sandbox.PathOf("out"),
                    ArchivePath: localZip,
                    ArchiveSha256: wrongSha,
                    Rid: "win-x64",
                    Distribution: "embed"),
                hostRidOverride: "win-x64"));
        Assert.Equal("VIVPY001", localEx.ErrorCode);
        Assert.True(File.Exists(localZip));

        // Cached file mismatch must delete the corrupted cached file.
        PythonManifestEntry entry = PythonManifest.GetRequiredEntry("3.14.11", PythonDistributionKind.Embed, "win-x64");
        string cacheDir = sandbox.PathOf("cache");
        Directory.CreateDirectory(cacheDir);
        string cachedFile = Path.Combine(cacheDir, entry.FileName);
        File.WriteAllText(cachedFile, "corrupted-bytes");

        using var httpClient = new HttpClient(new CountingHandler([]));
        ProvisioningException cacheEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            ArchiveCache.AcquireFromCacheOrDownloadAsync(entry, cacheDir, null, httpClient));
        Assert.Equal("VIVPY001", cacheEx.ErrorCode);
        Assert.False(File.Exists(cachedFile));
    }

    [Fact]
    public async Task RejectsZipSlipTarSlipMissingLicenseCrossRidPackagesAndLinuxEmbed()
    {
        using var sandbox = new TempSandbox();

        string slipZip = sandbox.PathOf("slip.zip");
        CreateZip(slipZip, [("../escape.txt", "bad"), ("python.exe", "MZ"), ("LICENSE.txt", "PSF")]);
        ProvisioningException zipEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(sandbox.PathOf("o1"), ArchivePath: slipZip, Rid: "win-x64", Distribution: "embed"),
                hostRidOverride: "win-x64"));
        Assert.Equal("VIVPY005", zipEx.ErrorCode);

        string slipTar = sandbox.PathOf("slip.tar.gz");
        CreateStandaloneTarGz(slipTar, includeLicenseInRoot: true, escapePath: "python/../../evil.txt");
        ProvisioningException tarEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(sandbox.PathOf("o2"), ArchivePath: slipTar, Rid: "linux-x64", Distribution: "standalone"),
                hostRidOverride: "linux-x64"));
        Assert.Equal("VIVPY005", tarEx.ErrorCode);

        string noLicenseZip = sandbox.PathOf("no-lic.zip");
        CreateZip(noLicenseZip, [("python.exe", "MZ")]);
        ProvisioningException licEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(sandbox.PathOf("o3"), ArchivePath: noLicenseZip, Rid: "win-x64", Distribution: "embed"),
                hostRidOverride: "win-x64"));
        Assert.Equal("VIVPY005", licEx.ErrorCode);

        ProvisioningException crossEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(
                    sandbox.PathOf("o4"),
                    Rid: "linux-x64",
                    Packages: ["numpy==2.2.1"]),
                hostRidOverride: "win-x64"));
        Assert.Equal("VIVPY003", crossEx.ErrorCode);

        ProvisioningException embedLinuxEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(
                    sandbox.PathOf("o5"),
                    Rid: "linux-x64",
                    Distribution: "embed"),
                hostRidOverride: "linux-x64"));
        Assert.Equal("VIVPY002", embedLinuxEx.ErrorCode);
    }

    [Fact]
    public void ManifestCoversAllSixRidsForBothActiveVersionsAndAutoSwitchesToStandaloneWhenPackagesSpecified()
    {
        foreach (string version in PythonManifest.SupportedBuiltInVersions)
        {
            foreach (string rid in PythonManifest.SupportedRids)
            {
                PythonManifestEntry standalone = PythonManifest.GetRequiredEntry(
                    version,
                    PythonDistributionKind.Standalone,
                    rid);
                Assert.Equal(64, standalone.Sha256.Length);
                Assert.True(standalone.Sha256.All(Uri.IsHexDigit));
                Assert.StartsWith("https://", standalone.Url, StringComparison.Ordinal);
            }

            foreach (string rid in new[] { "win-x64", "win-arm64" })
            {
                PythonManifestEntry embed = PythonManifest.GetRequiredEntry(
                    version,
                    PythonDistributionKind.Embed,
                    rid);
                Assert.Equal(64, embed.Sha256.Length);
                Assert.True(embed.Sha256.All(Uri.IsHexDigit));
            }
        }

        Assert.Equal(PythonDistributionKind.Embed, PythonManifest.ResolveDistribution(null, "win-x64", []));
        Assert.Equal(PythonDistributionKind.Standalone, PythonManifest.ResolveDistribution(null, "win-x64", ["numpy==2.2.1"]));
        Assert.Equal(PythonDistributionKind.Standalone, PythonManifest.ResolveDistribution(null, "linux-x64", []));
        Assert.Equal("3.14.11", PythonManifest.ResolveVersion(null));
        Assert.Equal("3.14.11", PythonManifest.ResolveVersion("3.14"));
        Assert.Equal("3.15.3", PythonManifest.ResolveVersion("3.15"));
    }

    [Fact]
    public async Task ConcurrentArchiveCacheAcquisitionsDownloadOnlyOnce()
    {
        using var sandbox = new TempSandbox();
        byte[] payload = Encoding.UTF8.GetBytes("deterministic-archive-payload");
        string sha = Convert.ToHexString(SHA256.HashData(payload)).ToLowerInvariant();
        var entry = new PythonManifestEntry(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Embed,
            Rid: "win-x64",
            Url: "https://example.invalid/test.zip",
            Sha256: sha,
            Format: PythonArchiveFormat.Zip,
            FileName: "test-concurrent.zip");

        var handler = new CountingHandler(payload);
        using var httpClient = new HttpClient(handler);
        string cacheDir = sandbox.PathOf("cache");

        Task<ResolvedArchive>[] tasks = Enumerable.Range(0, 6)
            .Select(_ => ArchiveCache.AcquireFromCacheOrDownloadAsync(entry, cacheDir, null, httpClient))
            .ToArray();
        ResolvedArchive[] results = await Task.WhenAll(tasks);

        Assert.Equal(1, handler.RequestCount);
        Assert.All(results, r => Assert.Equal(sha, r.Sha256));
    }

    [Fact]
    public void UstarTarGzWithGarbageBytesAfterNullInNameExtractsCleanly()
    {
        using var sandbox = new TempSandbox();
        string tarGzPath = sandbox.PathOf("ustar-null-garbage.tar.gz");
        using (var fs = new FileStream(tarGzPath, FileMode.Create, FileAccess.Write, FileShare.None))
        using (var gz = new GZipStream(fs, CompressionLevel.Fastest))
        {
            WriteRawUstarFile(gz, "python/python.exe", "MZ-REAL", trailingGarbage: "leftover_junk_bytes");
            WriteRawUstarFile(gz, "python/LICENSE.txt", "PSF LICENSE", trailingGarbage: "old_header_fragment");
            gz.Write(new byte[1024]);
        }

        string destDir = sandbox.PathOf("extracted");
        string exe = ArchiveExtractor.Extract(tarGzPath, PythonArchiveFormat.TarGz, destDir, isTargetWindows: true);
        Assert.True(File.Exists(exe));
        Assert.Equal("MZ-REAL", File.ReadAllText(exe, Encoding.UTF8));
        Assert.Equal("PSF LICENSE", File.ReadAllText(Path.Combine(destDir, "LICENSE.txt"), Encoding.UTF8));
    }

    [Fact]
    public async Task PipInstallFailureRollsBackExistingBundleAndLeavesNoBrokenInitialDirectory()
    {
        using var sandbox = new TempSandbox();
        string outDir = sandbox.PathOf("out");
        string targetDir = Path.Combine(outDir, "python");

        string hostRid = PythonManifest.DetectHostRid();
        bool isWindows = PythonManifest.IsWindowsRid(hostRid);
        string initialArchive = sandbox.PathOf(isWindows ? "initial.zip" : "initial.tar.gz");
        if (isWindows)
        {
            CreateZip(initialArchive, [
                ("python.exe", "MZ-INITIAL"),
                ("LICENSE.txt", "PSF INITIAL"),
            ]);
        }
        else
        {
            CreateStandaloneTarGz(
                initialArchive,
                includeLicenseInRoot: true,
                escapePath: null,
                pythonScriptContent: "#!/bin/sh\necho simulated pip failure >&2\nexit 1\n");
        }

        string initialSha = ComputeSha256(initialArchive);

        // 1. Initial provisioning failure (pip install fails on fake binary) must leave no python/ directory behind.
        ProvisioningException initEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(
                    OutputDirectory: outDir,
                    OutputSubdir: "python",
                    Version: "3.14.11",
                    Distribution: "standalone",
                    Rid: hostRid,
                    ArchivePath: initialArchive,
                    ArchiveSha256: initialSha,
                    Packages: ["nonexistent-failing-pkg"]),
                hostRidOverride: hostRid));
        Assert.Equal("VIVPY006", initEx.ErrorCode);
        Assert.False(Directory.Exists(targetDir));

        // 2. Establish a valid existing bundle with a sentinel file.
        ProvisioningResult ok = await PythonBundleProvisioner.ProvisionAsync(
            new ProvisioningOptions(
                OutputDirectory: outDir,
                OutputSubdir: "python",
                Version: "3.14.11",
                Distribution: isWindows ? "embed" : "standalone",
                Rid: hostRid,
                ArchivePath: initialArchive,
                ArchiveSha256: initialSha),
            hostRidOverride: hostRid);
        Assert.False(ok.Skipped);
        Assert.False(File.Exists(BundleStamp.GetProvisioningMarkerPath(targetDir)));

        string sentinel = Path.Combine(targetDir, "keep.marker");
        File.WriteAllText(sentinel, "original-bundle");

        // 3. Re-provisioning with a failing pip install must restore the original bundle completely.
        ProvisioningException upgradeEx = await Assert.ThrowsAsync<ProvisioningException>(() =>
            PythonBundleProvisioner.ProvisionAsync(
                new ProvisioningOptions(
                    OutputDirectory: outDir,
                    OutputSubdir: "python",
                    Version: "3.14.11",
                    Distribution: "standalone",
                    Rid: hostRid,
                    ArchivePath: initialArchive,
                    ArchiveSha256: initialSha,
                    Packages: ["nonexistent-failing-pkg"]),
                hostRidOverride: hostRid));
        Assert.Equal("VIVPY006", upgradeEx.ErrorCode);
        Assert.True(Directory.Exists(targetDir));
        Assert.Equal("original-bundle", File.ReadAllText(sentinel));
        Assert.False(File.Exists(BundleStamp.GetProvisioningMarkerPath(targetDir)));
        BundleStamp? restoredStamp = BundleStamp.TryRead(targetDir);
        Assert.NotNull(restoredStamp);
        Assert.Empty(restoredStamp!.Packages);
    }

    [Fact]
    public async Task PipInstallCancellationKillsChildProcessAndRestoresExistingBundle()
    {
        using var sandbox = new TempSandbox();
        string outDir = sandbox.PathOf("out");
        string targetDir = Path.Combine(outDir, "python");

        string hostRid = PythonManifest.DetectHostRid();
        bool isWindows = PythonManifest.IsWindowsRid(hostRid);
        string initialArchive = sandbox.PathOf(isWindows ? "initial.zip" : "initial.tar.gz");
        string slowArchive = sandbox.PathOf(isWindows ? "slow.zip" : "slow.tar.gz");

        if (isWindows)
        {
            CreateZip(initialArchive, [
                ("python.exe", "MZ-INITIAL"),
                ("LICENSE.txt", "PSF INITIAL"),
            ]);
            string sleeperExe = CompileWindowsSleeperExe(sandbox.PathOf("sleeper"));
            CreateZipWithFile(slowArchive, ("python.exe", sleeperExe), ("LICENSE.txt", "PSF SLOW"));
        }
        else
        {
            CreateStandaloneTarGz(
                initialArchive,
                includeLicenseInRoot: true,
                escapePath: null,
                pythonScriptContent: "#!/bin/sh\nexit 0\n");
            CreateStandaloneTarGz(
                slowArchive,
                includeLicenseInRoot: true,
                escapePath: null,
                pythonScriptContent: "#!/bin/sh\nsleep 30\n");
        }

        ProvisioningResult ok = await PythonBundleProvisioner.ProvisionAsync(
            new ProvisioningOptions(
                OutputDirectory: outDir,
                OutputSubdir: "python",
                Version: "3.14.11",
                Distribution: isWindows ? "embed" : "standalone",
                Rid: hostRid,
                ArchivePath: initialArchive,
                ArchiveSha256: ComputeSha256(initialArchive)),
            hostRidOverride: hostRid);
        Assert.False(ok.Skipped);

        string sentinel = Path.Combine(targetDir, "keep.marker");
        File.WriteAllText(sentinel, "original-bundle");

        using var cts = new CancellationTokenSource();
        Task<ProvisioningResult> provisionTask = PythonBundleProvisioner.ProvisionAsync(
            new ProvisioningOptions(
                OutputDirectory: outDir,
                OutputSubdir: "python",
                Version: "3.14.11",
                Distribution: "standalone",
                Rid: hostRid,
                ArchivePath: slowArchive,
                ArchiveSha256: ComputeSha256(slowArchive),
                Packages: ["dummy-slow-pkg"]),
            hostRidOverride: hostRid,
            ct: cts.Token);

        // Wait until the existing bundle has been moved to .vivarium-old-* and pip install starts.
        var sw = Stopwatch.StartNew();
        while (sw.Elapsed < TimeSpan.FromSeconds(5) &&
               !provisionTask.IsCompleted &&
               Directory.GetDirectories(outDir, ".vivarium-old-*").Length == 0)
        {
            await Task.Delay(20);
        }

        Assert.NotEmpty(Directory.GetDirectories(outDir, ".vivarium-old-*"));
        await Task.Delay(150);
        cts.Cancel();

        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => provisionTask.WaitAsync(TimeSpan.FromSeconds(10)));
        Assert.True(Directory.Exists(targetDir));
        Assert.Equal("original-bundle", File.ReadAllText(sentinel));
        Assert.False(File.Exists(BundleStamp.GetProvisioningMarkerPath(targetDir)));
        Assert.Empty(Directory.GetDirectories(outDir, ".vivarium-old-*"));
        Assert.Empty(Directory.GetDirectories(outDir, ".vivarium-staging-*"));
        BundleStamp? restoredStamp = BundleStamp.TryRead(targetDir);
        Assert.NotNull(restoredStamp);
        Assert.Empty(restoredStamp!.Packages);
    }

    private static string CompileWindowsSleeperExe(string workDir)
    {
        Directory.CreateDirectory(workDir);
        string srcPath = Path.Combine(workDir, "sleeper.cs");
        string exePath = Path.Combine(workDir, "python.exe");
        File.WriteAllText(
            srcPath,
            "class Program { static int Main() { System.Threading.Thread.Sleep(30000); return 1; } }",
            new UTF8Encoding(false));

        string winDir = Environment.GetFolderPath(Environment.SpecialFolder.Windows);
        string cscPath = Path.Combine(winDir, "Microsoft.NET", "Framework64", "v4.0.30319", "csc.exe");
        if (!File.Exists(cscPath))
        {
            cscPath = Path.Combine(winDir, "Microsoft.NET", "Framework", "v4.0.30319", "csc.exe");
        }

        var psi = new ProcessStartInfo
        {
            FileName = cscPath,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true,
        };
        psi.ArgumentList.Add("/nologo");
        psi.ArgumentList.Add("/target:exe");
        psi.ArgumentList.Add($"/out:{exePath}");
        psi.ArgumentList.Add(srcPath);

        using Process proc = Process.Start(psi) ?? throw new InvalidOperationException("Failed to start csc.exe");
        string stdout = proc.StandardOutput.ReadToEnd();
        string stderr = proc.StandardError.ReadToEnd();
        proc.WaitForExit();
        if (proc.ExitCode != 0)
        {
            throw new InvalidOperationException($"csc.exe failed ({proc.ExitCode}): {stdout}\n{stderr}");
        }

        return exePath;
    }

    private static void CreateZipWithFile(string zipPath, (string Name, string SourcePath) binaryEntry, (string Name, string Content) textEntry)
    {
        using ZipArchive zip = ZipFile.Open(zipPath, ZipArchiveMode.Create);
        zip.CreateEntryFromFile(binaryEntry.SourcePath, binaryEntry.Name);
        ZipArchiveEntry entry = zip.CreateEntry(textEntry.Name);
        using var writer = new StreamWriter(entry.Open(), new UTF8Encoding(false));
        writer.Write(textEntry.Content);
    }

    private static void WriteRawUstarFile(Stream output, string entryName, string content, string trailingGarbage)
    {
        byte[] header = new byte[512];
        byte[] nameBytes = Encoding.ASCII.GetBytes(entryName);
        Array.Copy(nameBytes, 0, header, 0, nameBytes.Length);
        header[nameBytes.Length] = 0;
        byte[] garbageBytes = Encoding.ASCII.GetBytes(trailingGarbage);
        Array.Copy(garbageBytes, 0, header, nameBytes.Length + 1, garbageBytes.Length);

        byte[] data = Encoding.UTF8.GetBytes(content);
        Encoding.ASCII.GetBytes("0000644\0").CopyTo(header, 100);
        Encoding.ASCII.GetBytes("0000000\0").CopyTo(header, 108);
        Encoding.ASCII.GetBytes("0000000\0").CopyTo(header, 116);
        Encoding.ASCII.GetBytes(Convert.ToString(data.Length, 8).PadLeft(11, '0') + "\0").CopyTo(header, 124);
        Encoding.ASCII.GetBytes("00000000000\0").CopyTo(header, 136);
        Array.Fill(header, (byte)' ', 148, 8);
        header[156] = (byte)'0';
        Encoding.ASCII.GetBytes("ustar\0").CopyTo(header, 257);
        Encoding.ASCII.GetBytes("00").CopyTo(header, 263);

        int checksum = 0;
        foreach (byte b in header)
        {
            checksum += b;
        }

        Encoding.ASCII.GetBytes(Convert.ToString(checksum, 8).PadLeft(6, '0') + "\0 ").CopyTo(header, 148);
        output.Write(header);
        output.Write(data);
        int padding = (512 - (data.Length % 512)) % 512;
        if (padding > 0)
        {
            output.Write(new byte[padding]);
        }
    }

    private static void CreateZip(string zipPath, IEnumerable<(string Name, string Content)> entries)
    {
        using ZipArchive zip = ZipFile.Open(zipPath, ZipArchiveMode.Create);
        foreach ((string name, string content) in entries)
        {
            ZipArchiveEntry entry = zip.CreateEntry(name);
            using var writer = new StreamWriter(entry.Open(), new UTF8Encoding(false));
            writer.Write(content);
        }
    }

    private static void CreateStandaloneTarGz(
        string tarGzPath,
        bool includeLicenseInRoot,
        string? escapePath,
        string pythonScriptContent = "#!/bin/sh\n")
    {
        using var fs = new FileStream(tarGzPath, FileMode.Create, FileAccess.Write, FileShare.None);
        using var gz = new GZipStream(fs, CompressionLevel.Fastest);
        using var writer = new TarWriter(gz, TarEntryFormat.Pax, leaveOpen: false);

        writer.WriteEntry(new PaxTarEntry(TarEntryType.Directory, "python/"));
        writer.WriteEntry(new PaxTarEntry(TarEntryType.Directory, "python/bin/"));
        writer.WriteEntry(new PaxTarEntry(TarEntryType.Directory, "python/lib/python3.14/test/"));

        var pyBin = new PaxTarEntry(TarEntryType.RegularFile, "python/bin/python3.14")
        {
            DataStream = new MemoryStream(Encoding.UTF8.GetBytes(pythonScriptContent)),
            Mode = UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute |
                   UnixFileMode.GroupRead | UnixFileMode.GroupExecute |
                   UnixFileMode.OtherRead | UnixFileMode.OtherExecute,
        };
        writer.WriteEntry(pyBin);

        writer.WriteEntry(new PaxTarEntry(TarEntryType.SymbolicLink, "python/bin/python3") { LinkName = "python3.14" });
        writer.WriteEntry(new PaxTarEntry(TarEntryType.SymbolicLink, "python/bin/python") { LinkName = "python3.14" });

        string licensePath = includeLicenseInRoot ? "python/LICENSE.txt" : "python/lib/python3.14/LICENSE.txt";
        var licEntry = new PaxTarEntry(TarEntryType.RegularFile, licensePath)
        {
            DataStream = new MemoryStream(Encoding.UTF8.GetBytes("PSF LICENSE")),
        };
        writer.WriteEntry(licEntry);

        var testEntry = new PaxTarEntry(TarEntryType.RegularFile, "python/lib/python3.14/test/test_dummy.py")
        {
            DataStream = new MemoryStream(Encoding.UTF8.GetBytes("pass\n")),
        };
        writer.WriteEntry(testEntry);

        if (escapePath is not null)
        {
            var badEntry = new PaxTarEntry(TarEntryType.RegularFile, escapePath)
            {
                DataStream = new MemoryStream(Encoding.UTF8.GetBytes("bad")),
            };
            writer.WriteEntry(badEntry);
        }
    }

    private static string ComputeSha256(string path)
    {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read);
        return Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
    }

    [Fact]
    public async Task ProvisionerCleansOwnOrphansWithoutTouchingSiblingTarget()
    {
        string tempRoot = Path.Combine(Path.GetTempPath(), $"viv_bp_orphan_{Guid.NewGuid():N}");
        string outDir = Path.Combine(tempRoot, "out");
        Directory.CreateDirectory(outDir);
        string archivePath = Path.Combine(tempRoot, "fake.zip");
        CreateZip(archivePath, [("python.exe", "fake"), ("LICENSE.txt", "MIT")]);
        string sha = ComputeSha256(archivePath);

        string targetA = Path.GetFullPath(Path.Combine(outDir, "pyA"));
        string normA = OperatingSystem.IsWindows() ? targetA.ToLowerInvariant() : targetA;
        string hashA = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(normA))).ToLowerInvariant()[..12];

        string ownStaging = Path.Combine(outDir, $".vivarium-staging-{hashA}-dead1111");
        string ownOld = Path.Combine(outDir, $".vivarium-old-{hashA}-dead2222");
        string siblingStaging = Path.Combine(outDir, ".vivarium-staging-000000000000-live3333");
        Directory.CreateDirectory(ownStaging);
        Directory.CreateDirectory(ownOld);
        Directory.CreateDirectory(siblingStaging);

        try
        {
            var opts = new ProvisioningOptions(
                OutputDirectory: outDir,
                OutputSubdir: "pyA",
                Version: "3.14.11",
                Rid: "win-x64",
                ArchivePath: archivePath,
                ArchiveSha256: sha);
            await PythonBundleProvisioner.ProvisionAsync(opts, hostRidOverride: "win-x64");

            Assert.False(Directory.Exists(ownStaging));
            Assert.False(Directory.Exists(ownOld));
            Assert.True(Directory.Exists(siblingStaging));
        }
        finally
        {
            if (Directory.Exists(tempRoot))
            {
                Directory.Delete(tempRoot, recursive: true);
            }
        }
    }

    [Fact]
    public void ProvisioningOptionsRespectsCacheDirEnvVarAndCopyGuardsDepthAndSelfContainment()
    {
        string? orig = Environment.GetEnvironmentVariable("VIVARIUM_PYTHON_CACHE_DIR");
        string tempRoot = Path.Combine(Path.GetTempPath(), $"viv_bp_depth_{Guid.NewGuid():N}");
        try
        {
            Environment.SetEnvironmentVariable("VIVARIUM_PYTHON_CACHE_DIR", tempRoot);
            Assert.Equal(tempRoot, ProvisioningOptions.GetDefaultCacheDirectory());

            // Self-containment guard (dest inside source).
            string src = Path.Combine(tempRoot, "src");
            string nestedDest = Path.Combine(src, "child");
            Directory.CreateDirectory(src);
            var exSelf = Assert.Throws<ProvisioningException>(() => ArchiveExtractor.CopyDirectoryRecursive(src, nestedDest));
            Assert.Equal("VIVPY005", exSelf.ErrorCode);

            // Max recursion depth guard.
            string deepDest = Path.Combine(tempRoot, "dest");
            var exDepth = Assert.Throws<ProvisioningException>(() => ArchiveExtractor.CopyDirectoryRecursive(src, deepDest, depth: 33));
            Assert.Equal("VIVPY005", exDepth.ErrorCode);
        }
        finally
        {
            Environment.SetEnvironmentVariable("VIVARIUM_PYTHON_CACHE_DIR", orig);
            if (Directory.Exists(tempRoot))
            {
                Directory.Delete(tempRoot, recursive: true);
            }
        }
    }

    private sealed class CountingHandler(byte[] payload) : HttpMessageHandler
    {
        private int _count;
        public int RequestCount => Volatile.Read(ref _count);

        protected override async Task<HttpResponseMessage> SendAsync(HttpRequestMessage request, CancellationToken cancellationToken)
        {
            Interlocked.Increment(ref _count);
            await Task.Delay(50, cancellationToken).ConfigureAwait(false);
            return new HttpResponseMessage(HttpStatusCode.OK)
            {
                Content = new ByteArrayContent(payload),
            };
        }
    }

    private sealed class TempSandbox : IDisposable
    {
        public string Root { get; } = Path.Combine(Path.GetTempPath(), $"viv_bun_{Guid.NewGuid():N}");

        public TempSandbox() => Directory.CreateDirectory(Root);

        public string PathOf(params string[] segments) => Path.Combine([Root, .. segments]);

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
