namespace Vivarium;

/// <summary>Marks a partial class or interface as a code-first Vivarium RPC contract.</summary>
/// <remarks>
/// The bundled Roslyn source generator inspects this type and emits normalized <c>SchemaIr</c>
/// JSON, zero-reflection JSON codecs, <c>DispatchAsync</c>, <c>ExportPythonSdk</c>, and
/// <c>CreateHost</c> helpers without requiring a <c>.viv</c> schema file.
/// </remarks>
[AttributeUsage(AttributeTargets.Class | AttributeTargets.Interface, Inherited = false, AllowMultiple = false)]
public sealed class VivariumContractAttribute : Attribute
{
    /// <summary>Initializes a new contract attribute for the generated Python guest package.</summary>
    /// <param name="packageName">Snake-case Python package identifier (for example <c>"my_app"</c>).</param>
    public VivariumContractAttribute(string packageName)
    {
        PackageName = packageName;
    }

    /// <summary>Snake-case Python guest package name emitted by <c>ExportPythonSdk</c>.</summary>
    public string PackageName { get; }

    /// <summary>Optional uppercase environment variable prefix; defaults to <see cref="PackageName"/> uppercased.</summary>
    public string? EnvPrefix { get; set; }

    /// <summary>Optional session discovery folder name; defaults to PascalCase of <see cref="PackageName"/>.</summary>
    public string? AppFolder { get; set; }
}

/// <summary>Marks a handler method as a state-mutating Vivarium command executed on the writer gate.</summary>
[AttributeUsage(AttributeTargets.Method, Inherited = false, AllowMultiple = false)]
public sealed class VivariumCommandAttribute : Attribute
{
    /// <summary>Initializes a new command attribute.</summary>
    /// <param name="wireName">Optional wire RPC name (<c>"namespace.method"</c> or <c>"method"</c>). When omitted, derives snake_case from the method name.</param>
    public VivariumCommandAttribute(string? wireName = null)
    {
        WireName = wireName;
    }

    /// <summary>Optional explicit wire RPC method name.</summary>
    public string? WireName { get; }

    /// <summary>Optional struct or <see cref="VivariumUnionAttribute"/> type representing typed domain errors.</summary>
    public Type? Throws { get; set; }
}

/// <summary>Marks a handler method as a read-only Vivarium query eligible for parallel reader-gate execution.</summary>
[AttributeUsage(AttributeTargets.Method, Inherited = false, AllowMultiple = false)]
public sealed class VivariumQueryAttribute : Attribute
{
    /// <summary>Initializes a new query attribute.</summary>
    /// <param name="wireName">Optional wire RPC name (<c>"namespace.method"</c> or <c>"method"</c>). When omitted, derives snake_case from the method name.</param>
    public VivariumQueryAttribute(string? wireName = null)
    {
        WireName = wireName;
    }

    /// <summary>Optional explicit wire RPC method name.</summary>
    public string? WireName { get; }

    /// <summary>Optional struct or <see cref="VivariumUnionAttribute"/> type representing typed domain errors.</summary>
    public Type? Throws { get; set; }
}

/// <summary>Declares a broadcast event topic emitted by a code-first Vivarium contract.</summary>
[AttributeUsage(AttributeTargets.Class | AttributeTargets.Interface, Inherited = false, AllowMultiple = true)]
public sealed class VivariumEventAttribute : Attribute
{
    /// <summary>Initializes a new broadcast event declaration.</summary>
    /// <param name="topic">Wire event topic name (<c>"namespace.event"</c> or <c>"event"</c>).</param>
    /// <param name="payloadType">Record or primitive payload type serialized to JSON on broadcast.</param>
    public VivariumEventAttribute(string topic, Type payloadType)
    {
        Topic = topic;
        PayloadType = payloadType;
    }

    /// <summary>Wire event topic name.</summary>
    public string Topic { get; }

    /// <summary>CLR payload type broadcast with the event.</summary>
    public Type PayloadType { get; }

    /// <summary>Optional summary emitted into the generated Python guest SDK docstrings.</summary>
    public string? Summary { get; set; }
}

/// <summary>Marks an <see langword="abstract"/> record hierarchy as a tagged discriminated union (<c>{"kind":"..."}</c>).</summary>
[AttributeUsage(AttributeTargets.Class, Inherited = false, AllowMultiple = false)]
public sealed class VivariumUnionAttribute : Attribute
{
}

/// <summary>Overrides the wire discriminator tag name emitted for a <see cref="VivariumUnionAttribute"/> variant.</summary>
[AttributeUsage(AttributeTargets.Class, Inherited = false, AllowMultiple = false)]
public sealed class VivariumVariantAttribute : Attribute
{
    /// <summary>Initializes a new variant discriminator override.</summary>
    /// <param name="name">Explicit wire <c>"kind"</c> tag value for this variant.</param>
    public VivariumVariantAttribute(string name)
    {
        Name = name;
    }

    /// <summary>Explicit wire <c>"kind"</c> tag value.</summary>
    public string Name { get; }
}

/// <summary>Overrides the wire JSON property or parameter name for a code-first DTO member or method parameter.</summary>
[AttributeUsage(AttributeTargets.Property | AttributeTargets.Parameter, Inherited = false, AllowMultiple = false)]
public sealed class VivariumPropertyAttribute : Attribute
{
    /// <summary>Initializes a new wire property name override.</summary>
    /// <param name="name">Explicit JSON field or RPC parameter identifier.</param>
    public VivariumPropertyAttribute(string name)
    {
        Name = name;
    }

    /// <summary>Explicit JSON field or RPC parameter identifier.</summary>
    public string Name { get; }
}
