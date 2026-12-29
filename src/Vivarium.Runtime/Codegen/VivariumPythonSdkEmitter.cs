using System.Diagnostics;
using System.Reflection;
using System.Text;
using System.Text.Json;
using Vivarium.Runtime.Schema;
using Vivarium.Runtime.Supervision;

namespace Vivarium.Runtime.Codegen;

/// <summary>
/// Emits a zero-dependency, <c>ruff</c>- and <c>ty</c>-clean Python SDK package by executing the
/// embedded single-source <c>python/vivarium_codegen/emitter.py</c> script via a resolved Python interpreter.
/// </summary>
public static class VivariumPythonSdkEmitter
{
    private const string EmitterResourceName = "Vivarium.Codegen.emitter.py";

    private static readonly string[] CoreFiles =
    [
        "_errors.py",
        "_transport.py",
        "_discovery.py",
        "_transaction.py",
        "_shm.py",
        "_client.py",
    ];

    private static readonly Encoding Utf8NoBom = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);

    /// <summary>
    /// Parses <paramref name="schemaJson"/> and emits the complete Python package into
    /// <c>&lt;outputDirectory&gt;/&lt;packageName&gt;</c>.
    /// </summary>
    /// <param name="schemaJson">Intermediate Vivarium schema JSON.</param>
    /// <param name="outputDirectory">Destination parent directory.</param>
    /// <param name="pythonExecutable">Optional explicit Python interpreter path.</param>
    /// <returns>The path to the generated Python SDK package directory.</returns>
    public static string EmitFromSchemaJson(
        string schemaJson,
        string outputDirectory,
        string? pythonExecutable = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(schemaJson);
        ArgumentException.ThrowIfNullOrWhiteSpace(outputDirectory);

        VivariumSchema schema = JsonSerializer.Deserialize(
            schemaJson,
            VivariumRuntimeJsonContext.Default.VivariumSchema)
            ?? throw new InvalidDataException("Failed to deserialize VivariumSchema JSON.");

        return EmitCore(schema.PackageName, schemaJson, outputDirectory, pythonExecutable);
    }

    /// <summary>
    /// Emits the complete Python SDK package for <paramref name="schema"/> into
    /// <c>&lt;outputDirectory&gt;/&lt;packageName&gt;</c>.
    /// </summary>
    /// <param name="schema">Intermediate Vivarium schema object.</param>
    /// <param name="outputDirectory">Destination parent directory.</param>
    /// <param name="pythonExecutable">Optional explicit Python interpreter path.</param>
    /// <returns>The path to the generated Python SDK package directory.</returns>
    public static string Emit(
        VivariumSchema schema,
        string outputDirectory,
        string? pythonExecutable = null)
    {
        ArgumentNullException.ThrowIfNull(schema);
        ArgumentException.ThrowIfNullOrWhiteSpace(outputDirectory);

        string schemaJson = JsonSerializer.Serialize(schema, VivariumRuntimeJsonContext.Default.VivariumSchema);
        return EmitCore(schema.PackageName, schemaJson, outputDirectory, pythonExecutable);
    }

    private static string EmitCore(
        string packageName,
        string schemaJson,
        string outputDirectory,
        string? pythonExecutable)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(packageName);

        string exe;
        bool isBundled;
        if (string.IsNullOrWhiteSpace(pythonExecutable))
        {
            VivariumPythonResolution resolution = VivariumPythonLocator.Resolve();
            exe = resolution.ExecutablePath;
            isBundled = resolution.Source == VivariumPythonSource.BundledAppDirectory;
        }
        else
        {
            exe = pythonExecutable.Trim();
            isBundled = VivariumPythonLocator.IsBundledExecutablePath(exe);
        }

        string fullOutputDir = Path.GetFullPath(outputDirectory);
        Directory.CreateDirectory(fullOutputDir);

        string stagingDir = Path.Combine(fullOutputDir, $".vivarium_codegen_{Guid.NewGuid():N}");
        string codegenDir = Path.Combine(stagingDir, "vivarium_codegen");
        string coreDir = Path.Combine(stagingDir, "vivarium_sdk_core");
        string emitterPath = Path.Combine(codegenDir, "emitter.py");
        string schemaPath = Path.Combine(stagingDir, "schema.json");

        try
        {
            Directory.CreateDirectory(codegenDir);
            Directory.CreateDirectory(coreDir);

            Assembly asm = typeof(VivariumPythonSdkEmitter).Assembly;
            ExtractResource(asm, EmitterResourceName, emitterPath);
            foreach (string fileName in CoreFiles)
            {
                ExtractResource(asm, $"Vivarium.SdkCore.{fileName}", Path.Combine(coreDir, fileName));
            }

            File.WriteAllText(schemaPath, schemaJson, Utf8NoBom);

            var psi = new ProcessStartInfo
            {
                FileName = exe,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                StandardOutputEncoding = Encoding.UTF8,
                StandardErrorEncoding = Encoding.UTF8,
            };
            psi.ArgumentList.Add("-B");
            psi.ArgumentList.Add("-u");
            psi.ArgumentList.Add(emitterPath);
            psi.ArgumentList.Add("--schema");
            psi.ArgumentList.Add(schemaPath);
            psi.ArgumentList.Add("--out");
            psi.ArgumentList.Add(fullOutputDir);

            if (isBundled)
            {
                psi.Environment.Remove("PYTHONHOME");
                psi.Environment["PYTHONNOUSERSITE"] = "1";
            }

            psi.Environment["PYTHONDONTWRITEBYTECODE"] = "1";
            psi.Environment["PYTHONUNBUFFERED"] = "1";
            psi.Environment["PYTHONUTF8"] = "1";

            using var process = new Process { StartInfo = psi };
            if (!process.Start())
            {
                throw new InvalidOperationException($"Failed to start Python codegen process '{exe}'.");
            }

            Task<string> stdoutTask = process.StandardOutput.ReadToEndAsync();
            Task<string> stderrTask = process.StandardError.ReadToEndAsync();
            process.WaitForExit();
            Task.WaitAll(stdoutTask, stderrTask);

            if (process.ExitCode != 0)
            {
                string stderr = stderrTask.Result.Trim();
                string stdout = stdoutTask.Result.Trim();
                string detail = string.IsNullOrEmpty(stderr) ? stdout : stderr;
                throw new InvalidOperationException(
                    $"Vivarium Python SDK emitter exited with code {process.ExitCode}: {detail}");
            }

            string pkgDir = Path.Combine(fullOutputDir, packageName);
            string initPyPath = Path.Combine(pkgDir, "__init__.py");
            if (!File.Exists(initPyPath))
            {
                throw new InvalidOperationException(
                    $"Vivarium Python SDK emitter did not generate expected file '{initPyPath}'.");
            }

            return Path.Combine(outputDirectory, packageName);
        }
        finally
        {
            TryDeleteDirectory(stagingDir);
        }
    }

    private static void ExtractResource(Assembly assembly, string resourceName, string targetPath)
    {
        using Stream stream = assembly.GetManifestResourceStream(resourceName)
            ?? throw new InvalidOperationException($"Embedded resource '{resourceName}' was not found.");
        using FileStream output = File.Create(targetPath);
        stream.CopyTo(output);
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
        catch (UnauthorizedAccessException)
        {
        }
    }
}
