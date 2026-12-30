using Microsoft.CodeAnalysis;

namespace Vivarium.Generator;

/// <summary>Roslyn diagnostic descriptors emitted by <see cref="VivariumSourceGenerator"/>.</summary>
internal static class Diagnostics
{
    /// <summary>Diagnostic category shared across all Vivarium source generator analyzer reports.</summary>
    private const string Category = "Vivarium";

    /// <summary>Contract class is missing the <c>partial</c> modifier required for generated members.</summary>
    internal static readonly DiagnosticDescriptor MustBePartial = new(
        id: "VIV001",
        title: "Vivarium contract class must be partial",
        messageFormat: "Contract class '{0}' must be declared 'partial' so Vivarium can generate dispatch and SDK export members",
        category: Category,
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    /// <summary>Contract package metadata (<c>packageName</c>, <c>envPrefix</c>, or <c>appFolder</c>) is invalid.</summary>
    internal static readonly DiagnosticDescriptor InvalidContractMetadata = new(
        id: "VIV002",
        title: "Invalid Vivarium contract metadata",
        messageFormat: "Invalid [VivariumContract] metadata on '{0}': {1}",
        category: Category,
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    /// <summary>RPC method or event wire name is invalid, reserved, or duplicated.</summary>
    internal static readonly DiagnosticDescriptor InvalidWireName = new(
        id: "VIV003",
        title: "Invalid or duplicate Vivarium wire name",
        messageFormat: "Invalid wire name '{0}' on '{1}': {2}",
        category: Category,
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    /// <summary>Query method returns <c>void</c>, <c>Task</c>, or <c>ValueTask</c> without a result payload.</summary>
    internal static readonly DiagnosticDescriptor VoidQuery = new(
        id: "VIV004",
        title: "Vivarium query must return a value",
        messageFormat: "Query method '{0}' must return a non-void result type (T, Task<T>, or ValueTask<T>)",
        category: Category,
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    /// <summary>Method parameter, return value, event payload, or DTO member uses an unsupported type.</summary>
    internal static readonly DiagnosticDescriptor UnsupportedType = new(
        id: "VIV005",
        title: "Unsupported Vivarium contract type",
        messageFormat: "Unsupported type '{0}' at '{1}': {2}",
        category: Category,
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    /// <summary>Discriminated union hierarchy has no variants or contains a forbidden <c>kind</c> property.</summary>
    internal static readonly DiagnosticDescriptor InvalidUnion = new(
        id: "VIV006",
        title: "Invalid Vivarium discriminated union",
        messageFormat: "Invalid [VivariumUnion] '{0}': {1}",
        category: Category,
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    /// <summary><c>Throws</c> type is not a valid struct record or <c>[VivariumUnion]</c> error type.</summary>
    internal static readonly DiagnosticDescriptor InvalidThrowsType = new(
        id: "VIV007",
        title: "Invalid Vivarium Throws error type",
        messageFormat: "Throws type '{0}' on '{1}' must be a record/class struct or [VivariumUnion] abstract record",
        category: Category,
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);
}
