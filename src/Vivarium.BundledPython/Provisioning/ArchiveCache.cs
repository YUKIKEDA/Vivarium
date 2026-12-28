using System.Security.Cryptography;
using Vivarium.BundledPython.Manifest;

namespace Vivarium.BundledPython.Provisioning;

internal sealed record ResolvedArchive(string FilePath, string Sha256, PythonArchiveFormat Format);

internal static class ArchiveCache
{
    private static readonly TimeSpan DefaultLockTimeout = TimeSpan.FromMinutes(5);

    public static ResolvedArchive ResolveLocalArchive(string archivePath, string? expectedSha256)
    {
        string fullPath = Path.GetFullPath(archivePath.Trim());
        if (!File.Exists(fullPath))
        {
            throw new ProvisioningException(
                "VIVPY004",
                $"Local Python archive '{fullPath}' was not found.");
        }

        PythonArchiveFormat format = InferArchiveFormat(fullPath);
        string actualSha = ComputeSha256Hex(fullPath);

        if (!string.IsNullOrWhiteSpace(expectedSha256))
        {
            string normalizedExpected = NormalizeSha256(expectedSha256);
            if (!string.Equals(actualSha, normalizedExpected, StringComparison.OrdinalIgnoreCase))
            {
                // Never delete a user-supplied local archive file on hash mismatch.
                throw new ProvisioningException(
                    "VIVPY001",
                    $"SHA-256 mismatch for local archive '{fullPath}'. Expected '{normalizedExpected}', got '{actualSha}'.");
            }
        }

        return new ResolvedArchive(fullPath, actualSha, format);
    }

    public static async Task<ResolvedArchive> AcquireFromCacheOrDownloadAsync(
        PythonManifestEntry entry,
        string cacheDirectory,
        string? expectedSha256Override,
        HttpClient httpClient,
        CancellationToken ct = default)
    {
        Directory.CreateDirectory(cacheDirectory);
        string cacheFile = Path.Combine(cacheDirectory, entry.FileName);
        string lockFile = $"{cacheFile}.lock";
        string expectedSha = string.IsNullOrWhiteSpace(expectedSha256Override)
            ? NormalizeSha256(entry.Sha256)
            : NormalizeSha256(expectedSha256Override);

        using FileStream lockStream = await AcquireFileLockAsync(lockFile, DefaultLockTimeout, ct).ConfigureAwait(false);
        if (File.Exists(cacheFile))
        {
            string cachedSha = ComputeSha256Hex(cacheFile);
            if (!string.Equals(cachedSha, expectedSha, StringComparison.OrdinalIgnoreCase))
            {
                TryDeleteFile(cacheFile);
                throw new ProvisioningException(
                    "VIVPY001",
                    $"SHA-256 mismatch for cached archive '{cacheFile}'. Expected '{expectedSha}', got '{cachedSha}'. The corrupted cache file has been deleted; rebuild to re-download.");
            }

            return new ResolvedArchive(cacheFile, cachedSha, entry.Format);
        }

        string tempFile = $"{cacheFile}.{Guid.NewGuid():N}.tmp";
        try
        {
            using HttpResponseMessage response = await httpClient
                .GetAsync(entry.Url, HttpCompletionOption.ResponseHeadersRead, ct)
                .ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                throw new ProvisioningException(
                    "VIVPY004",
                    $"Failed to download Python archive from '{entry.Url}': HTTP {(int)response.StatusCode} {response.ReasonPhrase}.");
            }

            using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
            await using (Stream remote = await response.Content.ReadAsStreamAsync(ct).ConfigureAwait(false))
            await using (var local = new FileStream(tempFile, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                byte[] buffer = new byte[81920];
                while (true)
                {
                    int read = await remote.ReadAsync(buffer, ct).ConfigureAwait(false);
                    if (read == 0)
                    {
                        break;
                    }

                    sha.AppendData(buffer, 0, read);
                    await local.WriteAsync(buffer.AsMemory(0, read), ct).ConfigureAwait(false);
                }
            }

            string actualSha = Convert.ToHexString(sha.GetHashAndReset()).ToLowerInvariant();
            if (!string.Equals(actualSha, expectedSha, StringComparison.OrdinalIgnoreCase))
            {
                TryDeleteFile(tempFile);
                throw new ProvisioningException(
                    "VIVPY001",
                    $"SHA-256 mismatch for downloaded archive '{entry.Url}'. Expected '{expectedSha}', got '{actualSha}'.");
            }

            File.Move(tempFile, cacheFile, overwrite: true);
            return new ResolvedArchive(cacheFile, actualSha, entry.Format);
        }
        catch (ProvisioningException)
        {
            TryDeleteFile(tempFile);
            throw;
        }
        catch (Exception ex) when (ex is HttpRequestException or TaskCanceledException or IOException)
        {
            TryDeleteFile(tempFile);
            throw new ProvisioningException(
                "VIVPY004",
                $"Failed to download Python archive from '{entry.Url}': {ex.Message}",
                ex);
        }
    }

    public static async Task<FileStream> AcquireFileLockAsync(
        string lockFilePath,
        TimeSpan timeout,
        CancellationToken ct)
    {
        string? parent = Path.GetDirectoryName(lockFilePath);
        if (!string.IsNullOrEmpty(parent))
        {
            Directory.CreateDirectory(parent);
        }

        DateTime deadline = DateTime.UtcNow + timeout;
        int delayMs = 25;

        while (true)
        {
            ct.ThrowIfCancellationRequested();
            try
            {
                return new FileStream(lockFilePath, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
            }
            catch (IOException) when (DateTime.UtcNow < deadline)
            {
                await Task.Delay(delayMs, ct).ConfigureAwait(false);
                delayMs = Math.Min(delayMs * 2, 250);
            }
        }
    }

    public static string ComputeSha256Hex(string filePath)
    {
        using var stream = new FileStream(filePath, FileMode.Open, FileAccess.Read, FileShare.Read);
        byte[] hash = SHA256.HashData(stream);
        return Convert.ToHexString(hash).ToLowerInvariant();
    }

    public static string NormalizeSha256(string sha256)
    {
        string trimmed = sha256.Trim().ToLowerInvariant();
        if (trimmed.Length != 64 || !trimmed.All(Uri.IsHexDigit))
        {
            throw new ProvisioningException(
                "VIVPY001",
                $"Invalid SHA-256 digest '{sha256}'. Expected a 64-character hexadecimal string.");
        }

        return trimmed;
    }

    public static PythonArchiveFormat InferArchiveFormat(string filePath)
    {
        if (filePath.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
        {
            return PythonArchiveFormat.Zip;
        }

        if (filePath.EndsWith(".tar.gz", StringComparison.OrdinalIgnoreCase)
            || filePath.EndsWith(".tgz", StringComparison.OrdinalIgnoreCase))
        {
            return PythonArchiveFormat.TarGz;
        }

        throw new ProvisioningException(
            "VIVPY005",
            $"Unsupported archive format for '{filePath}'. Expected '.zip', '.tar.gz', or '.tgz'.");
    }

    private static void TryDeleteFile(string path)
    {
        try
        {
            if (File.Exists(path))
            {
                File.Delete(path);
            }
        }
        catch (IOException)
        {
        }
    }
}
