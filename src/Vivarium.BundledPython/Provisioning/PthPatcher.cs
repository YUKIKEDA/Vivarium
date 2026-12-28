using System.Text;

namespace Vivarium.BundledPython.Provisioning;

internal static class PthPatcher
{
    public const string SiteCustomizeFileName = "sitecustomize.py";
    public const string SiteCustomizeMarker = "# Vivarium.BundledPython PYTHONPATH bridge";

    private const string SiteCustomizeContent =
        """
        # Vivarium.BundledPython PYTHONPATH bridge
        # Windows embeddable CPython sets sys.flags.isolated=1 whenever a python*._pth file is present,
        # which ignores PYTHONPATH even after enabling `import site`.
        # Forward PYTHONPATH entries to sys.path while keeping PYTHONHOME and user site-packages isolated.
        import os
        import sys

        _raw = os.environ.get("PYTHONPATH", "")
        if _raw:
            for _entry in reversed(_raw.split(os.pathsep)):
                if _entry:
                    _abs = os.path.abspath(_entry)
                    if _abs not in sys.path:
                        sys.path.insert(0, _abs)
        """;

    public static int PatchDirectory(string pythonDirectory)
    {
        string[] pthFiles = Directory.GetFiles(pythonDirectory, "python*._pth", SearchOption.TopDirectoryOnly);
        if (pthFiles.Length == 0)
        {
            return 0;
        }

        var utf8NoBom = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);
        foreach (string pthFile in pthFiles)
        {
            string original = File.ReadAllText(pthFile, Encoding.UTF8);
            string patched = PatchPthContent(original);
            if (!string.Equals(original, patched, StringComparison.Ordinal))
            {
                File.WriteAllText(pthFile, patched, utf8NoBom);
            }
        }

        string siteCustomizePath = Path.Combine(pythonDirectory, SiteCustomizeFileName);
        string normalizedScript = SiteCustomizeContent.ReplaceLineEndings("\n") + "\n";
        if (!File.Exists(siteCustomizePath)
            || !File.ReadAllText(siteCustomizePath, Encoding.UTF8).Contains(SiteCustomizeMarker, StringComparison.Ordinal))
        {
            File.WriteAllText(siteCustomizePath, normalizedScript, utf8NoBom);
        }

        return pthFiles.Length;
    }

    public static bool IsDirectoryPatched(string pythonDirectory)
    {
        string[] pthFiles = Directory.GetFiles(pythonDirectory, "python*._pth", SearchOption.TopDirectoryOnly);
        if (pthFiles.Length == 0)
        {
            return false;
        }

        foreach (string pthFile in pthFiles)
        {
            string content = File.ReadAllText(pthFile, Encoding.UTF8);
            bool hasImportSite = content
                .Split(["\r\n", "\n"], StringSplitOptions.None)
                .Any(line => string.Equals(line.Trim(), "import site", StringComparison.Ordinal));
            if (!hasImportSite)
            {
                return false;
            }
        }

        string siteCustomizePath = Path.Combine(pythonDirectory, SiteCustomizeFileName);
        return File.Exists(siteCustomizePath)
            && File.ReadAllText(siteCustomizePath, Encoding.UTF8).Contains(SiteCustomizeMarker, StringComparison.Ordinal);
    }

    public static string PatchPthContent(string content)
    {
        string newline = content.Contains("\r\n", StringComparison.Ordinal) ? "\r\n" : "\n";
        bool hadTrailingNewline = content.EndsWith('\n');
        string[] lines = content.ReplaceLineEndings("\n").Split('\n');
        if (hadTrailingNewline && lines.Length > 0 && lines[^1].Length == 0)
        {
            lines = lines[..^1];
        }

        bool foundImportSite = false;
        for (int i = 0; i < lines.Length; i++)
        {
            string trimmed = lines[i].Trim();
            if (string.Equals(trimmed, "import site", StringComparison.Ordinal))
            {
                foundImportSite = true;
                continue;
            }

            if (trimmed.StartsWith('#') && string.Equals(trimmed[1..].Trim(), "import site", StringComparison.Ordinal))
            {
                lines[i] = "import site";
                foundImportSite = true;
            }
        }

        string result = string.Join(newline, lines);
        if (!foundImportSite)
        {
            result = result.Length == 0 ? "import site" : $"{result}{newline}import site";
        }

        return result + newline;
    }
}
