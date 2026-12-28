using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace Vivarium.BundledPython.Provisioning;

internal sealed record BundleStamp(
    string Rid,
    string Version,
    string Distribution,
    string ArchiveSha256,
    IReadOnlyList<string> Packages)
{
    public const string FileName = ".vivarium-stamp.json";
    public const string ProvisioningMarkerFileName = ".vivarium-provisioning";

    public static string GetStampPath(string targetDirectory) =>
        Path.Combine(targetDirectory, FileName);

    public static string GetProvisioningMarkerPath(string targetDirectory) =>
        Path.Combine(targetDirectory, ProvisioningMarkerFileName);

    public static BundleStamp? TryRead(string targetDirectory)
    {
        string path = GetStampPath(targetDirectory);
        if (!File.Exists(path))
        {
            return null;
        }

        try
        {
            string json = File.ReadAllText(path, Encoding.UTF8);
            return JsonSerializer.Deserialize(json, BundleStampJsonContext.Default.BundleStamp);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException)
        {
            return null;
        }
    }

    public static void WriteAtomic(string targetDirectory, BundleStamp stamp)
    {
        string path = GetStampPath(targetDirectory);
        string tempPath = $"{path}.{Guid.NewGuid():N}.tmp";
        string json = JsonSerializer.Serialize(stamp, BundleStampJsonContext.Default.BundleStamp);

        try
        {
            File.WriteAllText(tempPath, json + "\n", new UTF8Encoding(encoderShouldEmitUTF8Identifier: false));
            File.Move(tempPath, path, overwrite: true);
        }
        catch
        {
            TryDeleteFile(tempPath);
            throw;
        }
    }

    public bool Matches(BundleStamp other)
    {
        if (!string.Equals(Rid, other.Rid, StringComparison.OrdinalIgnoreCase)
            || !string.Equals(Version, other.Version, StringComparison.Ordinal)
            || !string.Equals(Distribution, other.Distribution, StringComparison.OrdinalIgnoreCase)
            || !string.Equals(ArchiveSha256, other.ArchiveSha256, StringComparison.OrdinalIgnoreCase))
        {
            return false;
        }

        IReadOnlyList<string> left = Packages ?? [];
        IReadOnlyList<string> right = other.Packages ?? [];
        if (left.Count != right.Count)
        {
            return false;
        }

        for (int i = 0; i < left.Count; i++)
        {
            if (!string.Equals(left[i], right[i], StringComparison.Ordinal))
            {
                return false;
            }
        }

        return true;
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

[JsonSerializable(typeof(BundleStamp))]
[JsonSourceGenerationOptions(PropertyNamingPolicy = JsonKnownNamingPolicy.CamelCase, WriteIndented = true)]
internal sealed partial class BundleStampJsonContext : JsonSerializerContext
{
}
