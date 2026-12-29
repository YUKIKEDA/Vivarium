using System.Security.Cryptography;
using System.Text;
using Vivarium.BundledPython.Manifest;

namespace Vivarium.BundledPython.Provisioning;

internal static class PythonBundleProvisioner
{
    private static readonly TimeSpan TargetLockTimeout = TimeSpan.FromMinutes(10);

    public static async Task<ProvisioningResult> ProvisionAsync(
        ProvisioningOptions options,
        HttpClient? httpClient = null,
        string? hostRidOverride = null,
        CancellationToken ct = default)
    {
        ArgumentNullException.ThrowIfNull(options);
        if (string.IsNullOrWhiteSpace(options.OutputDirectory))
        {
            throw new ProvisioningException("VIVPY002", "Output directory must not be empty.");
        }

        string outputSubdir = string.IsNullOrWhiteSpace(options.OutputSubdir) ? "python" : options.OutputSubdir.Trim();
        string outputRoot = Path.GetFullPath(options.OutputDirectory);
        string targetDir = Path.GetFullPath(Path.Combine(outputRoot, outputSubdir));
        string parentDir = Path.GetDirectoryName(targetDir)
            ?? throw new ProvisioningException("VIVPY002", $"Invalid target directory '{targetDir}'.");
        Directory.CreateDirectory(parentDir);

        string hostRid = hostRidOverride is null
            ? PythonManifest.DetectHostRid()
            : PythonManifest.NormalizeRid(hostRidOverride, hostRidOverride);
        string targetRid = PythonManifest.NormalizeRid(options.Rid, hostRid);
        bool isTargetWindows = PythonManifest.IsWindowsRid(targetRid);
        IReadOnlyList<string> packages = options.Packages ?? [];
        PythonDistributionKind distribution = PythonManifest.ResolveDistribution(options.Distribution, targetRid, packages);
        string distributionName = PythonManifest.FormatDistributionName(distribution);
        string version = PythonManifest.ResolveVersion(options.Version);

        if (packages.Count > 0 && !PackageInstaller.CanHostExecuteRid(hostRid, targetRid))
        {
            throw new ProvisioningException(
                "VIVPY003",
                $"Cannot pre-install VivariumPythonPackages ({string.Join(", ", packages)}) because target RID '{targetRid}' cannot be executed on build host RID '{hostRid}'.");
        }

        bool useLocalArchive = !string.IsNullOrWhiteSpace(options.ArchivePath);
        string? expectedSha = null;
        PythonManifestEntry? manifestEntry = null;

        if (useLocalArchive)
        {
            expectedSha = string.IsNullOrWhiteSpace(options.ArchiveSha256)
                ? null
                : ArchiveCache.NormalizeSha256(options.ArchiveSha256);
        }
        else
        {
            manifestEntry = PythonManifest.GetRequiredEntry(version, distribution, targetRid);
            expectedSha = string.IsNullOrWhiteSpace(options.ArchiveSha256)
                ? ArchiveCache.NormalizeSha256(manifestEntry.Sha256)
                : ArchiveCache.NormalizeSha256(options.ArchiveSha256);
        }

        string normalizedLockKey = OperatingSystem.IsWindows() ? targetDir.ToLowerInvariant() : targetDir;
        string targetHash = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(normalizedLockKey))).ToLowerInvariant();
        string lockFilePath = Path.Combine(ProvisioningOptions.GetTempLockDirectory(), $"{targetHash}.lock");
        using FileStream targetLock = await ArchiveCache
            .AcquireFileLockAsync(lockFilePath, TargetLockTimeout, ct)
            .ConfigureAwait(false);

        string shortHash = targetHash[..12];
        CleanupOrphanedWorkDirectories(parentDir, shortHash);

        // Compute archive hash early for local archives so stamp comparison detects local file replacements.
        ResolvedArchive? preResolvedLocal = useLocalArchive
            ? ArchiveCache.ResolveLocalArchive(options.ArchivePath!, expectedSha)
            : null;
        string effectiveSha = preResolvedLocal?.Sha256 ?? expectedSha!;

        var desiredStamp = new BundleStamp(
            Rid: targetRid,
            Version: version,
            Distribution: distributionName,
            ArchiveSha256: effectiveSha,
            Packages: [.. packages]);

        if (IsUpToDate(targetDir, desiredStamp, distribution, isTargetWindows, out string? existingExe))
        {
            return new ProvisioningResult(targetDir, existingExe!, desiredStamp, Skipped: true);
        }

        ResolvedArchive archive;
        if (preResolvedLocal is not null)
        {
            archive = preResolvedLocal;
        }
        else
        {
            string cacheDir = string.IsNullOrWhiteSpace(options.CacheDirectory)
                ? ProvisioningOptions.GetDefaultCacheDirectory()
                : options.CacheDirectory.Trim();

            using HttpClient? ownedClient = httpClient is null ? new HttpClient { Timeout = TimeSpan.FromMinutes(10) } : null;
            HttpClient client = httpClient ?? ownedClient!;
            archive = await ArchiveCache
                .AcquireFromCacheOrDownloadAsync(manifestEntry!, cacheDir, expectedSha, client, ct)
                .ConfigureAwait(false);
        }

        string stagingDir = Path.Combine(parentDir, $".vivarium-staging-{shortHash}-{Guid.NewGuid():N}");
        string backupDir = Path.Combine(parentDir, $".vivarium-old-{shortHash}-{Guid.NewGuid():N}");
        string exePath;
        bool movedTargetToBackup = false;
        bool movedStagingToTarget = false;
        try
        {
            ArchiveExtractor.Extract(archive.FilePath, archive.Format, stagingDir, isTargetWindows);

            if (distribution == PythonDistributionKind.Embed
                || Directory.GetFiles(stagingDir, "python*._pth", SearchOption.TopDirectoryOnly).Length > 0)
            {
                PthPatcher.PatchDirectory(stagingDir);
            }

            File.WriteAllText(
                BundleStamp.GetProvisioningMarkerPath(stagingDir),
                "provisioning\n",
                new UTF8Encoding(encoderShouldEmitUTF8Identifier: false));

            if (Directory.Exists(targetDir))
            {
                Directory.Move(targetDir, backupDir);
                movedTargetToBackup = true;
            }

            Directory.Move(stagingDir, targetDir);
            movedStagingToTarget = true;

            await PackageInstaller
                .InstallPackagesAsync(targetDir, targetRid, hostRid, packages, ct)
                .ConfigureAwait(false);

            exePath = ArchiveExtractor.FindPythonExecutable(targetDir, isTargetWindows)
                ?? throw new ProvisioningException("VIVPY005", $"Bundled Python executable missing under '{targetDir}'.");

            BundleStamp.WriteAtomic(targetDir, desiredStamp);

            string markerPath = BundleStamp.GetProvisioningMarkerPath(targetDir);
            if (File.Exists(markerPath))
            {
                File.Delete(markerPath);
            }
        }
        catch
        {
            TryDeleteDirectory(stagingDir);
            if (movedStagingToTarget)
            {
                TryDeleteDirectory(targetDir);
            }

            if (movedTargetToBackup && !Directory.Exists(targetDir) && Directory.Exists(backupDir))
            {
                try
                {
                    Directory.Move(backupDir, targetDir);
                }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                {
                }
            }

            throw;
        }

        TryDeleteDirectory(backupDir);
        return new ProvisioningResult(targetDir, exePath, desiredStamp, Skipped: false);
    }

    private static bool IsUpToDate(
        string targetDir,
        BundleStamp desiredStamp,
        PythonDistributionKind distribution,
        bool isTargetWindows,
        out string? executablePath)
    {
        executablePath = null;
        if (!Directory.Exists(targetDir) || File.Exists(BundleStamp.GetProvisioningMarkerPath(targetDir)))
        {
            return false;
        }

        BundleStamp? existingStamp = BundleStamp.TryRead(targetDir);
        if (existingStamp is null || !existingStamp.Matches(desiredStamp))
        {
            return false;
        }

        string? exe = ArchiveExtractor.FindPythonExecutable(targetDir, isTargetWindows);
        if (exe is null || !ArchiveExtractor.HasRootLicense(targetDir))
        {
            return false;
        }

        if (distribution == PythonDistributionKind.Embed && !PthPatcher.IsDirectoryPatched(targetDir))
        {
            return false;
        }

        executablePath = exe;
        return true;
    }

    private static void CleanupOrphanedWorkDirectories(string parentDir, string shortHash)
    {
        if (!Directory.Exists(parentDir))
        {
            return;
        }

        foreach (string pattern in new[] { $".vivarium-staging-{shortHash}-*", $".vivarium-old-{shortHash}-*" })
        {
            foreach (string dir in Directory.GetDirectories(parentDir, pattern, SearchOption.TopDirectoryOnly))
            {
                TryDeleteDirectory(dir);
            }
        }
    }

    private static void TryDeleteDirectory(string path)
    {
        for (int attempt = 0; attempt < 5; attempt++)
        {
            try
            {
                if (!Directory.Exists(path))
                {
                    return;
                }

                Directory.Delete(path, recursive: true);
                return;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                if (attempt == 4)
                {
                    return;
                }

                Thread.Sleep(40);
            }
        }
    }
}
