using System.Formats.Tar;
using System.IO.Compression;
using Vivarium.BundledPython.Manifest;

namespace Vivarium.BundledPython.Provisioning;

internal static class ArchiveExtractor
{
    private const string TopPythonPrefix = "python/";
    private const int MaxLinkCopyDepth = 32;

    public static string Extract(
        string archivePath,
        PythonArchiveFormat format,
        string destinationDirectory,
        bool isTargetWindows)
    {
        if (Directory.Exists(destinationDirectory))
        {
            Directory.Delete(destinationDirectory, recursive: true);
        }

        Directory.CreateDirectory(destinationDirectory);
        string rootFull = EnsureTrailingSeparator(Path.GetFullPath(destinationDirectory));

        switch (format)
        {
            case PythonArchiveFormat.Zip:
                ExtractZip(archivePath, rootFull);
                break;
            case PythonArchiveFormat.TarGz:
                ExtractTarGz(archivePath, rootFull);
                break;
            default:
                throw new ProvisioningException("VIVPY005", $"Unsupported archive format '{format}'.");
        }

        CleanupUnneededArtifacts(destinationDirectory);
        EnsureRootLicense(destinationDirectory);

        string? exePath = FindPythonExecutable(destinationDirectory, isTargetWindows);
        if (exePath is null)
        {
            string expected = isTargetWindows ? "python.exe" : "bin/python3 (or bin/python)";
            throw new ProvisioningException(
                "VIVPY005",
                $"Extracted Python archive did not contain the expected interpreter executable '{expected}' under '{destinationDirectory}'.");
        }

        return exePath;
    }

    public static string? FindPythonExecutable(string pythonDirectory, bool isTargetWindows)
    {
        if (isTargetWindows)
        {
            string winExe = Path.Combine(pythonDirectory, "python.exe");
            return File.Exists(winExe) ? winExe : null;
        }

        string unixPy3 = Path.Combine(pythonDirectory, "bin", "python3");
        if (File.Exists(unixPy3))
        {
            return unixPy3;
        }

        string unixPy = Path.Combine(pythonDirectory, "bin", "python");
        return File.Exists(unixPy) ? unixPy : null;
    }

    public static bool HasRootLicense(string pythonDirectory)
    {
        return File.Exists(Path.Combine(pythonDirectory, "LICENSE.txt"))
            || File.Exists(Path.Combine(pythonDirectory, "LICENSE"));
    }

    private static void ExtractZip(string archivePath, string rootFull)
    {
        using ZipArchive archive = ZipFile.OpenRead(archivePath);
        List<ZipArchiveEntry> entries = [.. archive.Entries];
        bool stripPythonPrefix = ShouldStripTopPythonPrefix(entries.Select(e => e.FullName));

        foreach (ZipArchiveEntry entry in entries)
        {
            string relative = NormalizeEntryPath(entry.FullName, stripPythonPrefix);
            if (string.IsNullOrEmpty(relative))
            {
                continue;
            }

            string targetPath = ResolveSafePath(rootFull, relative, entry.FullName);
            if (entry.FullName.EndsWith('/') || entry.FullName.EndsWith('\\'))
            {
                Directory.CreateDirectory(targetPath);
                continue;
            }

            EnsureParentDirectory(targetPath);
            entry.ExtractToFile(targetPath, overwrite: true);

            if (!OperatingSystem.IsWindows())
            {
                TryApplyZipUnixMode(targetPath, entry.ExternalAttributes);
            }
        }
    }

    private static void ExtractTarGz(string archivePath, string rootFull)
    {
        var deferredLinks = new List<(string DestPath, string LinkTargetPath, string OriginalName)>();

        using var fileStream = new FileStream(archivePath, FileMode.Open, FileAccess.Read, FileShare.Read);
        using var gzipStream = new GZipStream(fileStream, CompressionMode.Decompress);
        using var tarReader = new TarReader(gzipStream, leaveOpen: false);

        while (tarReader.GetNextEntry(copyData: false) is TarEntry entry)
        {
            string relative = NormalizeEntryPath(entry.Name, stripPythonPrefix: true);
            if (string.IsNullOrEmpty(relative))
            {
                continue;
            }

            string destPath = ResolveSafePath(rootFull, relative, entry.Name);
            switch (entry.EntryType)
            {
                case TarEntryType.Directory:
                    Directory.CreateDirectory(destPath);
                    break;

                case TarEntryType.RegularFile:
                case TarEntryType.V7RegularFile:
                case TarEntryType.ContiguousFile:
                    EnsureParentDirectory(destPath);
                    entry.ExtractToFile(destPath, overwrite: true);
                    if (!OperatingSystem.IsWindows() && entry.Mode != UnixFileMode.None)
                    {
                        File.SetUnixFileMode(destPath, entry.Mode);
                    }

                    break;

                case TarEntryType.SymbolicLink:
                    {
                        EnsureParentDirectory(destPath);
                        string linkTarget = TruncateAtNull(entry.LinkName ?? string.Empty);
                        ValidateLinkTarget(rootFull, destPath, linkTarget, isHardLink: false, entry.Name);

                        if (File.Exists(destPath) || Directory.Exists(destPath))
                        {
                            File.Delete(destPath);
                        }

                        if (!OperatingSystem.IsWindows())
                        {
                            File.CreateSymbolicLink(destPath, linkTarget);
                        }
                        else
                        {
                            string resolvedTarget = ResolveLinkTargetFullPath(destPath, linkTarget, rootFull, isHardLink: false);
                            try
                            {
                                File.CreateSymbolicLink(destPath, linkTarget);
                            }
                            catch (Exception ex) when (ex is UnauthorizedAccessException or IOException)
                            {
                                deferredLinks.Add((destPath, resolvedTarget, entry.Name));
                            }
                        }

                        break;
                    }

                case TarEntryType.HardLink:
                    {
                        EnsureParentDirectory(destPath);
                        string linkTarget = NormalizeEntryPath(entry.LinkName ?? string.Empty, stripPythonPrefix: true);
                        string resolvedTarget = ResolveSafePath(rootFull, linkTarget, entry.Name);
                        deferredLinks.Add((destPath, resolvedTarget, entry.Name));
                        break;
                    }
            }
        }

        // Materialize deferred hard links and Windows non-admin symlinks after all regular files exist.
        foreach ((string destPath, string targetPath, string originalName) in deferredLinks)
        {
            if (File.Exists(targetPath))
            {
                File.Copy(targetPath, destPath, overwrite: true);
            }
            else if (Directory.Exists(targetPath))
            {
                CopyDirectoryRecursive(targetPath, destPath);
            }
            else
            {
                throw new ProvisioningException(
                    "VIVPY005",
                    $"Archive link entry '{originalName}' references missing target '{targetPath}'.");
            }
        }
    }

    private static bool ShouldStripTopPythonPrefix(IEnumerable<string> rawNames)
    {
        bool sawAny = false;
        foreach (string raw in rawNames)
        {
            string normalized = raw.Replace('\\', '/').TrimStart('/');
            if (normalized.StartsWith("./", StringComparison.Ordinal))
            {
                normalized = normalized[2..];
            }

            if (string.IsNullOrEmpty(normalized))
            {
                continue;
            }

            sawAny = true;
            if (!normalized.StartsWith(TopPythonPrefix, StringComparison.Ordinal)
                && !string.Equals(normalized, "python", StringComparison.Ordinal))
            {
                return false;
            }
        }

        return sawAny;
    }

    private static string NormalizeEntryPath(string rawName, bool stripPythonPrefix)
    {
        string normalized = TruncateAtNull(rawName).Replace('\\', '/');
        while (normalized.StartsWith("./", StringComparison.Ordinal))
        {
            normalized = normalized[2..];
        }

        if (normalized is "" or "." or "python")
        {
            return stripPythonPrefix && normalized == "python" ? string.Empty : normalized.TrimEnd('/');
        }

        if (stripPythonPrefix && normalized.StartsWith(TopPythonPrefix, StringComparison.Ordinal))
        {
            normalized = normalized[TopPythonPrefix.Length..];
        }

        return normalized.TrimEnd('/');
    }

    private static string TruncateAtNull(string value)
    {
        int nullIndex = value.IndexOf('\0');
        return nullIndex >= 0 ? value[..nullIndex] : value;
    }

    private static string ResolveSafePath(string rootFull, string relativePath, string originalName)
    {
        if (Path.IsPathRooted(relativePath) || relativePath.StartsWith('/'))
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Archive entry '{originalName}' escapes destination directory (absolute path).");
        }

        string combined = Path.GetFullPath(Path.Combine(rootFull, relativePath.Replace('/', Path.DirectorySeparatorChar)));
        StringComparison comparison = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        if (!combined.StartsWith(rootFull, comparison)
            && !string.Equals(EnsureTrailingSeparator(combined), rootFull, comparison))
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Archive entry '{originalName}' escapes destination directory (path traversal detected).");
        }

        return combined;
    }

    private static void ValidateLinkTarget(
        string rootFull,
        string destPath,
        string linkTarget,
        bool isHardLink,
        string originalName)
    {
        if (string.IsNullOrEmpty(linkTarget) || Path.IsPathRooted(linkTarget) || linkTarget.StartsWith('/'))
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Archive link entry '{originalName}' contains an invalid or absolute link target '{linkTarget}'.");
        }

        string resolved = ResolveLinkTargetFullPath(destPath, linkTarget, rootFull, isHardLink);
        StringComparison comparison = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        if (!resolved.StartsWith(rootFull, comparison))
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Archive link entry '{originalName}' targets '{linkTarget}' outside destination directory.");
        }
    }

    private static string ResolveLinkTargetFullPath(string destPath, string linkTarget, string rootFull, bool isHardLink)
    {
        string baseDir = isHardLink ? rootFull : (Path.GetDirectoryName(destPath) ?? rootFull);
        return Path.GetFullPath(Path.Combine(baseDir, linkTarget.Replace('/', Path.DirectorySeparatorChar)));
    }

    private static void CleanupUnneededArtifacts(string destinationDirectory)
    {
        foreach (string cacheDir in Directory.GetDirectories(destinationDirectory, "__pycache__", SearchOption.AllDirectories).ToArray())
        {
            TryDeleteDirectory(cacheDir);
        }

        string libDir = Path.Combine(destinationDirectory, "lib");
        if (Directory.Exists(libDir))
        {
            foreach (string pyLibDir in Directory.GetDirectories(libDir, "python*", SearchOption.TopDirectoryOnly))
            {
                string testDir = Path.Combine(pyLibDir, "test");
                if (Directory.Exists(testDir))
                {
                    TryDeleteDirectory(testDir);
                }
            }
        }
    }

    private static void EnsureRootLicense(string destinationDirectory)
    {
        if (HasRootLicense(destinationDirectory))
        {
            return;
        }

        string? foundLicense = Directory.EnumerateFiles(destinationDirectory, "LICENSE*", SearchOption.AllDirectories)
            .FirstOrDefault(path =>
            {
                string fileName = Path.GetFileName(path);
                return string.Equals(fileName, "LICENSE.txt", StringComparison.OrdinalIgnoreCase)
                    || string.Equals(fileName, "LICENSE", StringComparison.OrdinalIgnoreCase);
            });

        if (foundLicense is null)
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Extracted Python archive under '{destinationDirectory}' does not contain a CPython LICENSE or LICENSE.txt file.");
        }

        File.Copy(foundLicense, Path.Combine(destinationDirectory, "LICENSE.txt"), overwrite: true);
    }

    private static void TryApplyZipUnixMode(string targetPath, int externalAttributes)
    {
        if (OperatingSystem.IsWindows())
        {
            return;
        }

        int unixPerms = (externalAttributes >> 16) & 0x1FF;
        if (unixPerms != 0)
        {
            File.SetUnixFileMode(targetPath, (UnixFileMode)unixPerms);
        }
    }

    private static void EnsureParentDirectory(string targetPath)
    {
        string? parent = Path.GetDirectoryName(targetPath);
        if (!string.IsNullOrEmpty(parent))
        {
            Directory.CreateDirectory(parent);
        }
    }

    private static string EnsureTrailingSeparator(string path) =>
        path.EndsWith(Path.DirectorySeparatorChar) ? path : path + Path.DirectorySeparatorChar;

    internal static void CopyDirectoryRecursive(string sourceDir, string destDir, int depth = 0)
    {
        if (depth > MaxLinkCopyDepth)
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Directory link copy exceeded maximum recursion depth ({MaxLinkCopyDepth}) at '{sourceDir}'.");
        }

        string sourceFull = EnsureTrailingSeparator(Path.GetFullPath(sourceDir));
        string destFull = EnsureTrailingSeparator(Path.GetFullPath(destDir));
        StringComparison comparison = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        if (destFull.StartsWith(sourceFull, comparison))
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Refusing recursive directory link copy into its own subdirectory: '{sourceDir}' -> '{destDir}'.");
        }

        Directory.CreateDirectory(destDir);
        foreach (string file in Directory.GetFiles(sourceDir))
        {
            File.Copy(file, Path.Combine(destDir, Path.GetFileName(file)), overwrite: true);
        }

        foreach (string dir in Directory.GetDirectories(sourceDir))
        {
            CopyDirectoryRecursive(dir, Path.Combine(destDir, Path.GetFileName(dir)), depth + 1);
        }
    }

    private static void TryDeleteDirectory(string path)
    {
        try
        {
            if (Directory.Exists(path))
            {
                Directory.Delete(path, recursive: true);
            }
        }
        catch (IOException)
        {
        }
    }
}
