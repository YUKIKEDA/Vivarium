using System.Text;
using Vivarium.Abstractions;
using Vivarium.Runtime;

namespace Vivarium.ApiDocGenerator;

internal static class Program
{
    private const string OutputDirRelative = "docs/guide/reference/api";

    public static int Main(string[] args)
    {
        bool checkOnly = args.Contains("--check", StringComparer.Ordinal);
        string repoRoot = FindRepositoryRoot();

        AssemblyTarget[] targets =
        [
            new(
                typeof(VivariumPackageAttribute).Assembly,
                "Vivarium.Abstractions",
                "csharp-abstractions.md",
                SidebarPosition: 1
            ),
            new(
                typeof(VivariumHost).Assembly,
                "Vivarium.Runtime",
                "csharp-runtime.md",
                SidebarPosition: 2
            ),
        ];

        var docModel = new XmlDocModel(targets.Select(t => t.Assembly));
        var typeLinks = new Dictionary<string, (string FileName, string Anchor)>(StringComparer.Ordinal);
        foreach (AssemblyTarget target in targets)
        {
            foreach (Type type in target.Assembly.GetExportedTypes().Where(t => t.DeclaringType is null))
            {
                string fullName = (type.FullName ?? type.Name).Replace('+', '.');
                typeLinks[fullName] = (target.OutputFileName, TypeFormatter.ShortName(type).ToLowerInvariant());
            }
        }

        var renderer = new CSharpDocRenderer(docModel, typeLinks);
        var encoding = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);
        var drifted = new List<string>();
        string outputDir = Path.Combine(repoRoot, OutputDirRelative.Replace('/', Path.DirectorySeparatorChar));

        foreach (AssemblyTarget target in targets)
        {
            string expected = renderer.RenderAssembly(target);
            string filePath = Path.Combine(outputDir, target.OutputFileName);
            string displayPath = $"{OutputDirRelative}/{target.OutputFileName}";

            if (checkOnly)
            {
                if (!File.Exists(filePath))
                {
                    Console.Error.WriteLine($"MISSING: {displayPath}");
                    drifted.Add(displayPath);
                    continue;
                }

                string actual = File.ReadAllText(filePath, Encoding.UTF8).ReplaceLineEndings("\n");
                if (!string.Equals(actual, expected, StringComparison.Ordinal))
                {
                    Console.Error.WriteLine($"DRIFTED: {displayPath}");
                    drifted.Add(displayPath);
                }

                continue;
            }

            Directory.CreateDirectory(outputDir);
            File.WriteAllText(filePath, expected, encoding);
            Console.WriteLine($"Wrote {displayPath} ({encoding.GetByteCount(expected)} bytes)");
        }

        if (checkOnly)
        {
            if (drifted.Count > 0)
            {
                Console.Error.WriteLine(
                    "C# API docs are out of date. Run 'python tools/generate-api-docs.py' to regenerate."
                );
                return 1;
            }

            Console.WriteLine($"C# API docs check passed ({targets.Length} files up to date).");
        }

        return 0;
    }

    private static string FindRepositoryRoot()
    {
        for (DirectoryInfo? dir = new(AppContext.BaseDirectory); dir is not null; dir = dir.Parent)
        {
            if (File.Exists(Path.Combine(dir.FullName, "Vivarium.sln")))
            {
                return dir.FullName;
            }
        }

        throw new InvalidOperationException(
            $"Could not find repository root containing Vivarium.sln above '{AppContext.BaseDirectory}'."
        );
    }
}

internal sealed record AssemblyTarget(
    System.Reflection.Assembly Assembly,
    string AssemblyName,
    string OutputFileName,
    int SidebarPosition
);
