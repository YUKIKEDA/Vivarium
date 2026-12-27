using System.IO;
using System.Text;
using System.Text.Json;

namespace Vivarium.DesktopSample;

/// <summary>
/// Prepares the generated Python SDK and an optional VS Code / Jupyter plugin workspace for end users.
/// </summary>
public static class WorkspaceBootstrapper
{
    private static readonly JsonSerializerOptions IndentedJsonOptions = new() { WriteIndented = true };
    public static string ExportSdk(string sdkRootDirectory)
    {
        Directory.CreateDirectory(sdkRootDirectory);
        return VivariumGeneratedRouter.Instance.ExportPythonSdk(sdkRootDirectory);
    }

    public static void InitializeUserWorkspace(string workspaceDirectory, string sdkRootDirectory)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(workspaceDirectory);
        ArgumentException.ThrowIfNullOrWhiteSpace(sdkRootDirectory);

        string fullSdkRoot = Path.GetFullPath(sdkRootDirectory);
        Directory.CreateDirectory(workspaceDirectory);
        string vscodeDir = Path.Combine(workspaceDirectory, ".vscode");
        Directory.CreateDirectory(vscodeDir);

        string normalizedSdkPath = fullSdkRoot.Replace('\\', '/');
        var settings = new Dictionary<string, object>(StringComparer.Ordinal)
        {
            ["python.analysis.extraPaths"] = new[] { normalizedSdkPath },
            ["terminal.integrated.env.windows"] = new Dictionary<string, string>(StringComparer.Ordinal)
            {
                ["PYTHONPATH"] = normalizedSdkPath,
            },
            ["terminal.integrated.env.linux"] = new Dictionary<string, string>(StringComparer.Ordinal)
            {
                ["PYTHONPATH"] = normalizedSdkPath,
            },
            ["terminal.integrated.env.osx"] = new Dictionary<string, string>(StringComparer.Ordinal)
            {
                ["PYTHONPATH"] = normalizedSdkPath,
            },
        };

        string settingsJson = JsonSerializer.Serialize(settings, IndentedJsonOptions);
        File.WriteAllText(Path.Combine(vscodeDir, "settings.json"), settingsJson + "\n", new UTF8Encoding(false));

        string pluginsSrc = Path.Combine(AppContext.BaseDirectory, "Plugins");
        if (Directory.Exists(pluginsSrc))
        {
            foreach (string pyFile in Directory.GetFiles(pluginsSrc, "*.py"))
            {
                string dest = Path.Combine(workspaceDirectory, Path.GetFileName(pyFile));
                if (!File.Exists(dest))
                {
                    File.Copy(pyFile, dest);
                }
            }
        }

        string readmePath = Path.Combine(workspaceDirectory, "README.md");
        if (!File.Exists(readmePath))
        {
            string readme = $"""
                # Vivarium Studio Python Workspace

                This folder is pre-configured for VS Code (Pylance autocomplete) and terminal runs
                against the running **Vivarium Studio** desktop app.

                ## 1. Run with VS Code (zero install)

                Open this folder in VS Code. `.vscode/settings.json` already points
                `python.analysis.extraPaths` and `PYTHONPATH` to:

                `{normalizedSdkPath}`

                ## 2. Install into your virtual environment (`pip` / `uv`)

                ```bash
                pip install -e "{normalizedSdkPath}"
                # or
                uv pip install -e "{normalizedSdkPath}"
                ```

                ## 3. Connect from Jupyter Notebook

                ```python
                import sys
                sys.path.insert(0, r"{fullSdkRoot}")
                import vivarium_studio

                with vivarium_studio.connect(window_title="Vivarium Studio") as app:
                    print(app.canvas.list_items())
                ```
                """;
            File.WriteAllText(readmePath, readme.ReplaceLineEndings("\n") + "\n", new UTF8Encoding(false));
        }
    }
}
