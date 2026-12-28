using System.Text;
using Vivarium.BundledPython.Provisioning;

namespace Vivarium.BundledPython;

internal static class Program
{
    public static async Task<int> Main(string[] args)
    {
        try
        {
            string[] effectiveArgs = ExpandArgsFile(args);
            ProvisioningOptions options = ParseOptions(effectiveArgs);
            ProvisioningResult result = await PythonBundleProvisioner.ProvisionAsync(options).ConfigureAwait(false);
            string action = result.Skipped ? "up-to-date (skipped)" : "provisioned";
            Console.WriteLine(
                $"Vivarium.BundledPython: {action} CPython {result.Stamp.Version} ({result.Stamp.Distribution}, {result.Stamp.Rid}) at {result.TargetDirectory}");
            return 0;
        }
        catch (ProvisioningException ex)
        {
            await Console.Error.WriteLineAsync($"VIVARIUM : error {ex.ErrorCode}: {ex.Message}").ConfigureAwait(false);
            return 1;
        }
        catch (Exception ex)
        {
            await Console.Error.WriteLineAsync($"VIVARIUM : error VIVPY099: {ex.Message}").ConfigureAwait(false);
            return 1;
        }
    }

    private static string[] ExpandArgsFile(string[] args)
    {
        if (args.Length == 2 && string.Equals(args[0], "--args-file", StringComparison.Ordinal))
        {
            string argsFile = Path.GetFullPath(args[1]);
            if (!File.Exists(argsFile))
            {
                throw new ProvisioningException("VIVPY002", $"Arguments file '{argsFile}' does not exist.");
            }

            return [.. File.ReadAllLines(argsFile, Encoding.UTF8).Where(line => !string.IsNullOrWhiteSpace(line))];
        }

        return args;
    }

    private static ProvisioningOptions ParseOptions(string[] args)
    {
        var values = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (string arg in args)
        {
            if (!arg.StartsWith("--", StringComparison.Ordinal))
            {
                throw new ProvisioningException("VIVPY002", $"Unrecognized argument '{arg}'. Expected '--key=value'.");
            }

            int eq = arg.IndexOf('=');
            if (eq <= 2)
            {
                throw new ProvisioningException("VIVPY002", $"Malformed argument '{arg}'. Expected '--key=value'.");
            }

            string key = arg[2..eq];
            string value = arg[(eq + 1)..];
            values[key] = value;
        }

        if (!values.TryGetValue("output-dir", out string? outputDir) || string.IsNullOrWhiteSpace(outputDir))
        {
            throw new ProvisioningException("VIVPY002", "Missing required argument '--output-dir=<path>'.");
        }

        values.TryGetValue("output-subdir", out string? outputSubdir);
        values.TryGetValue("version", out string? version);
        values.TryGetValue("distribution", out string? distribution);
        values.TryGetValue("rid", out string? rid);
        values.TryGetValue("packages", out string? packagesRaw);
        values.TryGetValue("cache-dir", out string? cacheDir);
        values.TryGetValue("archive-path", out string? archivePath);
        values.TryGetValue("archive-sha256", out string? archiveSha256);

        return new ProvisioningOptions(
            OutputDirectory: outputDir,
            OutputSubdir: string.IsNullOrWhiteSpace(outputSubdir) ? "python" : outputSubdir,
            Version: NullIfWhiteSpace(version),
            Distribution: NullIfWhiteSpace(distribution),
            Rid: NullIfWhiteSpace(rid),
            Packages: ProvisioningOptions.ParsePackages(packagesRaw),
            CacheDirectory: NullIfWhiteSpace(cacheDir),
            ArchivePath: NullIfWhiteSpace(archivePath),
            ArchiveSha256: NullIfWhiteSpace(archiveSha256));
    }

    private static string? NullIfWhiteSpace(string? value) =>
        string.IsNullOrWhiteSpace(value) ? null : value.Trim();
}
