using System.IO;
using System.Text;
using System.Text.Json;
using Vivarium.DesktopSample.Generated;

namespace Vivarium.DesktopSample;

/// <summary>
/// Exports the embedded Python guest SDK and initializes a VS Code / Jupyter plugin workspace.
/// </summary>
public static class WorkspaceBootstrapper
{
    /// <summary>JSON serializer options used when formatting generated workspace settings.</summary>
    private static readonly JsonSerializerOptions IndentedJsonOptions = new() { WriteIndented = true };

    /// <summary>Writes the embedded <c>vivarium_studio</c> Python SDK package into the target directory.</summary>
    /// <param name="sdkRootDirectory">Destination folder receiving <c>pyproject.toml</c> and package files.</param>
    /// <returns>Full path to the exported package directory.</returns>
    public static string ExportSdk(string sdkRootDirectory)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(sdkRootDirectory);
        string fullRoot = Path.GetFullPath(sdkRootDirectory);
        Directory.CreateDirectory(fullRoot);
        VivariumStudioContract.ExportPythonSdk(fullRoot);
        return Path.Combine(fullRoot, VivariumStudioContract.PackageName);
    }

    /// <summary>Creates a ready-to-open VS Code and Jupyter workspace preconfigured for Pylance.</summary>
    /// <param name="workspaceDirectory">Target workspace folder receiving <c>.vscode/settings.json</c> and sample plugins.</param>
    /// <param name="sdkRootDirectory">Exported SDK root directory referenced by <c>PYTHONPATH</c>.</param>
    public static void InitializeUserWorkspace(string workspaceDirectory, string sdkRootDirectory)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(workspaceDirectory);
        ArgumentException.ThrowIfNullOrWhiteSpace(sdkRootDirectory);

        string fullSdkRoot = Path.GetFullPath(sdkRootDirectory);
        Directory.CreateDirectory(workspaceDirectory);
        string vscodeDir = Path.Combine(workspaceDirectory, ".vscode");
        Directory.CreateDirectory(vscodeDir);

        // Normalize backslashes so generated settings.json stays valid across all OS terminals.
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

        // Copy sample plugins only if absent so user edits inside the workspace are preserved.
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
