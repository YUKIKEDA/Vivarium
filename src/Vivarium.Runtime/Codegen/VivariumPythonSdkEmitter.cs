using System.Text.Json;
using Vivarium.Runtime.Native;
using Vivarium.Runtime.Schema;

namespace Vivarium.Runtime.Codegen;

/// <summary>
/// Emits a zero-dependency, <c>ruff</c>- and <c>ty</c>-clean Python SDK package by delegating to
/// the single-source embedded emitter inside <c>vivarium_core</c>.
/// </summary>
public static unsafe class VivariumPythonSdkEmitter
{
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

        int status = VivariumCoreNative.vivarium_export_python_sdk_json(
            schemaJson,
            outputDirectory,
            string.IsNullOrWhiteSpace(pythonExecutable) ? null : pythonExecutable.Trim(),
            out byte* outPkgDir);
        VivariumCoreNative.ThrowIfFailed(status);
        return VivariumCoreNative.ConsumeNativeString(outPkgDir);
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
        return EmitFromSchemaJson(schemaJson, outputDirectory, pythonExecutable);
    }
}
