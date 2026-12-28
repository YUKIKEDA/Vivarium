using System.Runtime.InteropServices;
using Vivarium.BundledPython.Provisioning;

namespace Vivarium.BundledPython.Manifest;

internal static class PythonManifest
{
    public const string DefaultVersion = "3.14.11";
    public const string LatestVersion = "3.15.3";

    public static IReadOnlyList<string> SupportedBuiltInVersions { get; } =
    [
        DefaultVersion,
        LatestVersion,
    ];

    public static IReadOnlyList<string> SupportedRids { get; } =
    [
        "win-x64",
        "win-arm64",
        "linux-x64",
        "linux-arm64",
        "osx-x64",
        "osx-arm64",
    ];

    public static IReadOnlyList<PythonManifestEntry> AllEntries { get; } =
    [
        // CPython 3.14.11 (default active bugfix branch — unified across embed and standalone).
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Embed,
            Rid: "win-x64",
            Url: "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-amd64.zip",
            Sha256: "52b9775fe08eb7344068fb2ea161482cd78fdccbbe921603271cd60aaaec5964",
            Format: PythonArchiveFormat.Zip,
            FileName: "python-3.14.11-embed-amd64.zip"),
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Embed,
            Rid: "win-arm64",
            Url: "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-arm64.zip",
            Sha256: "e3468b4af2bec7dd6390a271f347213b1a18658b0bf33a9d2b73554a2fba536e",
            Format: PythonArchiveFormat.Zip,
            FileName: "python-3.14.11-embed-arm64.zip"),
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "win-x64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
            Sha256: "2f672c11688b2da2978d8cdad544ae6b8260e015a913f0890b57855da0d7a69d",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.14.11+20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz"),
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "win-arm64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
            Sha256: "4293429d2be4d04c44dfa43310d4e58a96a4c15e57209285837b92fdf5bc04a6",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.14.11+20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz"),
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "linux-x64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
            Sha256: "af8720bd1e0d71d84f3da6cbf0d8ac93fc1bc381e868f173c880a3f134bd0b19",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.14.11+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz"),
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "linux-arm64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
            Sha256: "0d5e1d3b73331d78d11d2d8653f20fb6efb1ac2fac62845cd7fdd87dc2da2758",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.14.11+20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz"),
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "osx-x64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
            Sha256: "9e108fdb39f20ebcd1e618c3ece8d34e9b98731429e5f81729c867e94604b191",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.14.11+20261215-x86_64-apple-darwin-install_only_stripped.tar.gz"),
        new(
            Version: "3.14.11",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "osx-arm64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
            Sha256: "31560ea435133f1f81691492e56a84471e618ce242a835eb87e24c79c57c993c",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.14.11+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz"),

        // CPython 3.15.3 (latest active bugfix branch — unified across embed and standalone).
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Embed,
            Rid: "win-x64",
            Url: "https://www.python.org/ftp/python/3.15.3/python-3.15.3-embed-amd64.zip",
            Sha256: "7a81e95e5d28752c0a22b3eb6511738ce22749c78d58785bcd41678477b1be50",
            Format: PythonArchiveFormat.Zip,
            FileName: "python-3.15.3-embed-amd64.zip"),
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Embed,
            Rid: "win-arm64",
            Url: "https://www.python.org/ftp/python/3.15.3/python-3.15.3-embed-arm64.zip",
            Sha256: "6f31ac98574250e30522ca0e09fce5b1489ac89857b84091c0ec7955afee87d2",
            Format: PythonArchiveFormat.Zip,
            FileName: "python-3.15.3-embed-arm64.zip"),
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "win-x64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
            Sha256: "54093039080d089b12c3f769ce81cbe7f5b1508de1b228acd9f336d5d41d01ae",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.15.3+20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz"),
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "win-arm64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
            Sha256: "a42d463c7183f29fcdcacae8ffec343afd54d2479e0e756e60dae9b54e223254",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.15.3+20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz"),
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "linux-x64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
            Sha256: "8b24d2ebd7326059c68fabc9101526523421fc54b3a56e89e77b113111677da5",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.15.3+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz"),
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "linux-arm64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
            Sha256: "f3cc37a6c2bc9e6e7b1dbae6c4b831a9c40721e06030b8421d0dc1669057e46d",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.15.3+20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz"),
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "osx-x64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
            Sha256: "db6b7cd50c3ef04829f2d188d1ca78c4c3a5779f3dc9818229d83d08686ad198",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.15.3+20261215-x86_64-apple-darwin-install_only_stripped.tar.gz"),
        new(
            Version: "3.15.3",
            Distribution: PythonDistributionKind.Standalone,
            Rid: "osx-arm64",
            Url: "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.15.3%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
            Sha256: "84b278fa787bc1df60ca98b94e717170ac663718e63e0babaa5777d152578646",
            Format: PythonArchiveFormat.TarGz,
            FileName: "cpython-3.15.3+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz"),
    ];

    public static string DetectHostRid()
    {
        string os =
            RuntimeInformation.IsOSPlatform(OSPlatform.Windows) ? "win"
            : RuntimeInformation.IsOSPlatform(OSPlatform.OSX) ? "osx"
            : RuntimeInformation.IsOSPlatform(OSPlatform.Linux) ? "linux"
            : throw new ProvisioningException("VIVPY002", $"Unsupported host OS platform: '{RuntimeInformation.OSDescription}'.");

        string arch = RuntimeInformation.ProcessArchitecture switch
        {
            Architecture.X64 => "x64",
            Architecture.Arm64 => "arm64",
            _ => throw new ProvisioningException("VIVPY002", $"Unsupported host architecture: '{RuntimeInformation.ProcessArchitecture}'."),
        };

        return $"{os}-{arch}";
    }

    public static string NormalizeRid(string? requestedRid, string? hostRidOverride = null)
    {
        string raw = string.IsNullOrWhiteSpace(requestedRid)
            ? (hostRidOverride ?? DetectHostRid())
            : requestedRid.Trim();

        string normalized = raw.ToLowerInvariant() switch
        {
            "win10-x64" or "win-x64" => "win-x64",
            "win10-arm64" or "win-arm64" => "win-arm64",
            "linux-x64" => "linux-x64",
            "linux-arm64" => "linux-arm64",
            "osx-x64" => "osx-x64",
            "osx-arm64" => "osx-arm64",
            _ => throw new ProvisioningException(
                "VIVPY002",
                $"Unsupported target RID '{raw}'. Supported RIDs: {string.Join(", ", SupportedRids)}."),
        };

        return normalized;
    }

    public static bool IsWindowsRid(string normalizedRid) =>
        normalizedRid.StartsWith("win-", StringComparison.OrdinalIgnoreCase);

    public static PythonDistributionKind ResolveDistribution(
        string? requestedDistribution,
        string normalizedRid,
        IReadOnlyList<string> packages)
    {
        bool isWindows = IsWindowsRid(normalizedRid);
        if (string.IsNullOrWhiteSpace(requestedDistribution))
        {
            if (packages.Count > 0)
            {
                return PythonDistributionKind.Standalone;
            }

            return isWindows ? PythonDistributionKind.Embed : PythonDistributionKind.Standalone;
        }

        string trimmed = requestedDistribution.Trim();
        PythonDistributionKind parsed = trimmed.ToLowerInvariant() switch
        {
            "embed" => PythonDistributionKind.Embed,
            "standalone" => PythonDistributionKind.Standalone,
            _ => throw new ProvisioningException(
                "VIVPY002",
                $"Unsupported VivariumPythonDistribution '{trimmed}'. Valid values: 'embed', 'standalone'."),
        };

        if (parsed == PythonDistributionKind.Embed && !isWindows)
        {
            throw new ProvisioningException(
                "VIVPY002",
                $"Distribution 'embed' is only supported on Windows RIDs (got '{normalizedRid}'). Use 'standalone' on Unix platforms.");
        }

        if (parsed == PythonDistributionKind.Embed && packages.Count > 0)
        {
            throw new ProvisioningException(
                "VIVPY002",
                "Distribution 'embed' does not include pip and cannot pre-install VivariumPythonPackages. Remove VivariumPythonPackages or switch VivariumPythonDistribution to 'standalone'.");
        }

        return parsed;
    }

    public static string ResolveVersion(string? requestedVersion)
    {
        if (string.IsNullOrWhiteSpace(requestedVersion))
        {
            return DefaultVersion;
        }

        string trimmed = requestedVersion.Trim();
        return trimmed switch
        {
            "3.14" => DefaultVersion,
            "3.15" => LatestVersion,
            _ => trimmed,
        };
    }

    public static bool TryFindEntry(
        string version,
        PythonDistributionKind distribution,
        string rid,
        out PythonManifestEntry? entry)
    {
        foreach (PythonManifestEntry candidate in AllEntries)
        {
            if (string.Equals(candidate.Version, version, StringComparison.Ordinal)
                && candidate.Distribution == distribution
                && string.Equals(candidate.Rid, rid, StringComparison.OrdinalIgnoreCase))
            {
                entry = candidate;
                return true;
            }
        }

        entry = null;
        return false;
    }

    public static PythonManifestEntry GetRequiredEntry(
        string version,
        PythonDistributionKind distribution,
        string rid)
    {
        if (TryFindEntry(version, distribution, rid, out PythonManifestEntry? entry) && entry is not null)
        {
            return entry;
        }

        string available = string.Join(
            ", ",
            AllEntries
                .Where(e => e.Distribution == distribution && string.Equals(e.Rid, rid, StringComparison.OrdinalIgnoreCase))
                .Select(e => e.Version)
                .Distinct(StringComparer.Ordinal));

        string distName = distribution.ToString().ToLowerInvariant();
        string hint = string.IsNullOrEmpty(available)
            ? "No built-in entries exist for this distribution/RID combination."
            : $"Built-in versions for '{distName}' ({rid}): {available}.";
        throw new ProvisioningException(
            "VIVPY002",
            $"No built-in manifest entry found for CPython '{version}' ({distName}, {rid}). {hint} " +
            "Provide VivariumPythonArchivePath for custom or offline builds.");
    }

    public static string FormatDistributionName(PythonDistributionKind distribution) =>
        distribution == PythonDistributionKind.Embed ? "embed" : "standalone";
}
