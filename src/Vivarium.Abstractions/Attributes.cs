namespace Vivarium.Abstractions;

/// <summary>
/// Configures the generated Python SDK package metadata and discovery conventions for an assembly.
/// </summary>
[AttributeUsage(AttributeTargets.Assembly, Inherited = false, AllowMultiple = false)]
public sealed class VivariumPackageAttribute : Attribute
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumPackageAttribute"/> class.
    /// </summary>
    /// <param name="packageName">The Python package import name (e.g., <c>sample_app</c>).</param>
    /// <param name="envPrefix">Optional environment variable prefix. Defaults to upper-cased <paramref name="packageName"/>.</param>
    /// <param name="appFolderName">Optional session discovery directory name. Defaults to <paramref name="packageName"/>.</param>
    public VivariumPackageAttribute(string packageName, string? envPrefix = null, string? appFolderName = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(packageName);
        PackageName = packageName;
        EnvPrefix = string.IsNullOrWhiteSpace(envPrefix) ? packageName.ToUpperInvariant() : envPrefix;
        AppFolderName = string.IsNullOrWhiteSpace(appFolderName) ? packageName : appFolderName;
    }

    /// <summary>Gets the Python package import name.</summary>
    public string PackageName { get; }

    /// <summary>Gets the environment variable prefix used for pipe and token handoff.</summary>
    public string EnvPrefix { get; }

    /// <summary>Gets the folder name used for external session discovery files.</summary>
    public string AppFolderName { get; }
}

/// <summary>
/// Exposes a CQRS command DTO type to Python plugins via the specified <c>namespace.action</c> RPC method.
/// </summary>
[AttributeUsage(AttributeTargets.Class | AttributeTargets.Struct, Inherited = false, AllowMultiple = false)]
public sealed class VivariumCommandAttribute : Attribute
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumCommandAttribute"/> class.
    /// </summary>
    /// <param name="method">The dot-qualified RPC method name (e.g., <c>scene.move_object</c>).</param>
    /// <param name="responseType">Optional response DTO type if the command returns a result; <see langword="null"/> for void commands.</param>
    public VivariumCommandAttribute(string method, Type? responseType = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(method);
        Method = method;
        ResponseType = responseType;
    }

    /// <summary>Gets the dot-qualified RPC method name.</summary>
    public string Method { get; }

    /// <summary>Gets the optional command result type, or <see langword="null"/> for commands without a return value.</summary>
    public Type? ResponseType { get; }
}

/// <summary>
/// Exposes a CQRS query DTO type to Python plugins via the specified <c>namespace.action</c> RPC method.
/// </summary>
[AttributeUsage(AttributeTargets.Class | AttributeTargets.Struct, Inherited = false, AllowMultiple = false)]
public sealed class VivariumQueryAttribute : Attribute
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumQueryAttribute"/> class.
    /// </summary>
    /// <param name="method">The dot-qualified RPC method name (e.g., <c>scene.get_objects</c>).</param>
    /// <param name="responseType">The query response type returned to Python callers.</param>
    public VivariumQueryAttribute(string method, Type responseType)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(method);
        ArgumentNullException.ThrowIfNull(responseType);
        Method = method;
        ResponseType = responseType;
    }

    /// <summary>Gets the dot-qualified RPC method name.</summary>
    public string Method { get; }

    /// <summary>Gets the query response type.</summary>
    public Type ResponseType { get; }
}

/// <summary>
/// Exposes a host event payload DTO that can be pushed from the application to connected Python clients.
/// </summary>
[AttributeUsage(AttributeTargets.Class | AttributeTargets.Struct, Inherited = false, AllowMultiple = false)]
public sealed class VivariumEventAttribute : Attribute
{
    /// <summary>
    /// Initializes a new instance of the <see cref="VivariumEventAttribute"/> class.
    /// </summary>
    /// <param name="topic">The dot-qualified event topic name (e.g., <c>scene.selection_changed</c>).</param>
    public VivariumEventAttribute(string topic)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(topic);
        Topic = topic;
    }

    /// <summary>Gets the dot-qualified event topic name.</summary>
    public string Topic { get; }
}
