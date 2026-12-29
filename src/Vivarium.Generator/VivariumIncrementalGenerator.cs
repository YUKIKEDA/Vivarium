using System;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Xml.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;
using Microsoft.CodeAnalysis.Text;

namespace Vivarium.Generator;

/// <summary>
/// Incremental Roslyn Source Generator that builds a zero-reflection, NativeAOT-compatible
/// <c>IVivariumRouter</c> (using direct <c>JsonElement</c> / <c>Utf8JsonWriter</c> codecs)
/// and embedded <c>vivarium.schema.json</c> from Vivarium DTO attributes using value-equatable models.
/// </summary>
[Generator(LanguageNames.CSharp)]
public sealed class VivariumIncrementalGenerator : IIncrementalGenerator
{
    private const string PackageAttrName = "Vivarium.Abstractions.VivariumPackageAttribute";
    private const string CommandAttrName = "Vivarium.Abstractions.VivariumCommandAttribute";
    private const string QueryAttrName = "Vivarium.Abstractions.VivariumQueryAttribute";
    private const string EventAttrName = "Vivarium.Abstractions.VivariumEventAttribute";
    private const string TensorRefFullName = "Vivarium.Abstractions.TensorRef";
    private const string JsonElementFullName = "System.Text.Json.JsonElement";

    private static readonly SymbolDisplayFormat GlobalTypeFormat =
        SymbolDisplayFormat.FullyQualifiedFormat.WithMiscellaneousOptions(
            SymbolDisplayMiscellaneousOptions.IncludeNullableReferenceTypeModifier);

    private static readonly SymbolDisplayFormat NonNullGlobalTypeFormat =
        SymbolDisplayFormat.FullyQualifiedFormat;

    private static readonly DiagnosticDescriptor DuplicateMethodRule = new(
        id: "VIVGEN001",
        title: "Duplicate Vivarium RPC method name",
        messageFormat: "{0}",
        category: "Vivarium.Generator",
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    private static readonly DiagnosticDescriptor DuplicateEventTopicRule = new(
        id: "VIVGEN002",
        title: "Duplicate Vivarium event topic",
        messageFormat: "{0}",
        category: "Vivarium.Generator",
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    private static readonly DiagnosticDescriptor InvalidAttributeRule = new(
        id: "VIVGEN003",
        title: "Invalid Vivarium attribute argument",
        messageFormat: "{0}",
        category: "Vivarium.Generator",
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    private static readonly DiagnosticDescriptor UnsupportedDtoRule = new(
        id: "VIVGEN004",
        title: "Unsupported or unconstructible Vivarium DTO type",
        messageFormat: "{0}",
        category: "Vivarium.Generator",
        defaultSeverity: DiagnosticSeverity.Error,
        isEnabledByDefault: true);

    private static readonly HashSet<string> PythonKeywords = new(StringComparer.Ordinal)
    {
        "False", "None", "True", "and", "as", "assert", "async", "await", "break",
        "class", "continue", "def", "del", "elif", "else", "except", "finally", "for",
        "from", "global", "if", "import", "in", "is", "lambda", "nonlocal", "not",
        "or", "pass", "raise", "return", "try", "while", "with", "yield",
    };

    /// <inheritdoc />
    public void Initialize(IncrementalGeneratorInitializationContext context)
    {
        IncrementalValueProvider<PackageConfigSpec> packageProvider = context.CompilationProvider
            .Select(static (compilation, _) => ExtractPackageConfig(compilation));

        IncrementalValueProvider<EquatableArray<CollectedFragment>> commandFragments = context.SyntaxProvider
            .ForAttributeWithMetadataName(
                CommandAttrName,
                predicate: static (node, _) => node is TypeDeclarationSyntax,
                transform: static (ctx, _) => ExtractEndpointFragment(ctx, isQuery: false))
            .Where(static f => f is not null)
            .Select(static (f, _) => f!)
            .Collect()
            .Select(static (items, _) => EquatableArray<CollectedFragment>.FromImmutable(items));

        IncrementalValueProvider<EquatableArray<CollectedFragment>> queryFragments = context.SyntaxProvider
            .ForAttributeWithMetadataName(
                QueryAttrName,
                predicate: static (node, _) => node is TypeDeclarationSyntax,
                transform: static (ctx, _) => ExtractEndpointFragment(ctx, isQuery: true))
            .Where(static f => f is not null)
            .Select(static (f, _) => f!)
            .Collect()
            .Select(static (items, _) => EquatableArray<CollectedFragment>.FromImmutable(items));

        IncrementalValueProvider<EquatableArray<CollectedFragment>> eventFragments = context.SyntaxProvider
            .ForAttributeWithMetadataName(
                EventAttrName,
                predicate: static (node, _) => node is TypeDeclarationSyntax,
                transform: static (ctx, _) => ExtractEventFragment(ctx))
            .Where(static f => f is not null)
            .Select(static (f, _) => f!)
            .Collect()
            .Select(static (items, _) => EquatableArray<CollectedFragment>.FromImmutable(items));

        var pipeline = packageProvider
            .Combine(commandFragments)
            .Combine(queryFragments)
            .Combine(eventFragments)
            .Select(static (nested, _) => new GeneratorInput(
                nested.Left.Left.Left,
                nested.Left.Left.Right,
                nested.Left.Right,
                nested.Right));

        context.RegisterSourceOutput(pipeline, static (spc, input) =>
        {
            Execute(spc, input);
        });
    }

    private static PackageConfigSpec ExtractPackageConfig(Compilation compilation)
    {
        AttributeData? pkgAttr = compilation.Assembly.GetAttributes()
            .FirstOrDefault(static a => a.AttributeClass?.ToDisplayString() == PackageAttrName);

        string assemblyName = compilation.AssemblyName ?? "vivarium_app";
        string defaultPkg = SanitizePythonIdentifier(ToSnakeCase(assemblyName));
        string pkgName = GetConstructorStringArg(pkgAttr, 0) ?? defaultPkg;
        string envPrefix = GetConstructorStringArg(pkgAttr, 1) ?? pkgName.ToUpperInvariant();
        string appFolder = GetConstructorStringArg(pkgAttr, 2) ?? pkgName;

        return new PackageConfigSpec(
            PackageName: pkgName,
            EnvPrefix: envPrefix,
            AppFolderName: appFolder,
            HasExplicitPackageAttribute: pkgAttr is not null,
            AssemblyName: assemblyName);
    }

    private static CollectedFragment? ExtractEndpointFragment(GeneratorAttributeSyntaxContext ctx, bool isQuery)
    {
        if (ctx.TargetSymbol is not INamedTypeSymbol sym || ctx.Attributes.Length == 0)
        {
            return null;
        }

        AttributeData attr = ctx.Attributes[0];
        SourceLocationSpec? loc = CaptureLocation(sym);
        var builder = new FragmentBuilder();

        string? method = GetConstructorStringArg(attr, 0);
        ITypeSymbol? responseType = GetConstructorTypeArg(attr, 1);
        if (string.IsNullOrWhiteSpace(method))
        {
            string attrLabel = isQuery ? "VivariumQuery" : "VivariumCommand";
            builder.AddDiagnostic("VIVGEN003", $"[{attrLabel}] on '{sym.Name}' requires a non-empty RPC method name.", loc);
            return builder.Build(endpoint: null, eventSpec: null);
        }

        if (isQuery && (responseType is null || responseType.SpecialType == SpecialType.System_Void))
        {
            builder.AddDiagnostic("VIVGEN003", $"[VivariumQuery] on '{sym.Name}' ('{method}') requires a non-void responseType.", loc);
            return builder.Build(endpoint: null, eventSpec: null);
        }

        (string ns, string action) = SplitMethod(method!);
        string reqKey = builder.EnsureDtoCodec(sym, includeInSchemaDtos: false, requireDeserialization: true);
        DtoCodecSpec reqCodec = builder.Dtos[reqKey];
        string? summary = ExtractSummary(sym);

        TypeDescSpec? retDesc = null;
        string? responseGlobal = null;
        if (responseType is not null && responseType.SpecialType != SpecialType.System_Void)
        {
            retDesc = builder.InspectType(
                responseType,
                isNullableAnnotation: responseType.NullableAnnotation == NullableAnnotation.Annotated,
                includeDtosInSchema: true,
                usageLocation: loc);
            responseGlobal = responseType.ToDisplayString(GlobalTypeFormat);
        }

        string declaringNs = sym.ContainingNamespace is { IsGlobalNamespace: false } nsSym
            ? nsSym.ToDisplayString()
            : string.Empty;

        var endpoint = new EndpointSpec(
            Method: method!,
            Namespace: ns,
            ActionName: action,
            Kind: isQuery ? "query" : "command",
            Summary: summary,
            ReturnSummary: retDesc is not null ? ExtractReturns(sym) : null,
            RequestFullGlobalType: sym.ToDisplayString(NonNullGlobalTypeFormat),
            RequestDtoKey: reqKey,
            Parameters: reqCodec.SchemaOrderedFields,
            ResponseFullGlobalType: responseGlobal,
            ReturnTypeDesc: retDesc,
            DeclaringNamespace: declaringNs,
            Location: loc);

        return builder.Build(endpoint, eventSpec: null);
    }

    private static CollectedFragment? ExtractEventFragment(GeneratorAttributeSyntaxContext ctx)
    {
        if (ctx.TargetSymbol is not INamedTypeSymbol sym || ctx.Attributes.Length == 0)
        {
            return null;
        }

        SourceLocationSpec? loc = CaptureLocation(sym);
        var builder = new FragmentBuilder();
        string? topic = GetConstructorStringArg(ctx.Attributes[0], 0);
        if (string.IsNullOrWhiteSpace(topic))
        {
            builder.AddDiagnostic("VIVGEN003", $"[VivariumEvent] on '{sym.Name}' requires a non-empty topic name.", loc);
            return builder.Build(endpoint: null, eventSpec: null);
        }

        TypeDescSpec payloadDesc = builder.InspectType(sym, isNullableAnnotation: false, includeDtosInSchema: true, usageLocation: loc);
        string declaringNs = sym.ContainingNamespace is { IsGlobalNamespace: false } nsSym
            ? nsSym.ToDisplayString()
            : string.Empty;

        var eventSpec = new EventSpec(
            Topic: topic!,
            Summary: ExtractSummary(sym),
            PayloadFullGlobalType: sym.ToDisplayString(NonNullGlobalTypeFormat),
            PayloadDesc: payloadDesc,
            DeclaringNamespace: declaringNs,
            Location: loc);

        return builder.Build(endpoint: null, eventSpec: eventSpec);
    }

    private static void Execute(SourceProductionContext spc, GeneratorInput input)
    {
        var endpoints = new List<EndpointSpec>();
        var events = new List<EventSpec>();
        var dtoMap = new Dictionary<string, DtoCodecSpec>(StringComparer.Ordinal);
        var enumMap = new Dictionary<string, EnumSpec>(StringComparer.Ordinal);
        var reportedDiags = new HashSet<DiagnosticInfoSpec>();

        void EmitDiagnosticOnce(DiagnosticInfoSpec diag)
        {
            if (reportedDiags.Add(diag))
            {
                ReportDiagnostic(spc, diag);
            }
        }

        void MergeFragment(CollectedFragment fragment)
        {
            foreach (DiagnosticInfoSpec diag in fragment.Diagnostics)
            {
                EmitDiagnosticOnce(diag);
            }

            if (fragment.Endpoint is not null)
            {
                endpoints.Add(fragment.Endpoint);
            }

            if (fragment.Event is not null)
            {
                events.Add(fragment.Event);
            }

            foreach (DtoCodecSpec dto in fragment.Dtos)
            {
                if (dtoMap.TryGetValue(dto.DtoKey, out DtoCodecSpec? existing))
                {
                    bool include = existing.IncludeInSchemaDtos || dto.IncludeInSchemaDtos;
                    string? summary = existing.Summary ?? dto.Summary;
                    DtoCodecSpec preferred = dto.CtorOrderedFields.Length > existing.CtorOrderedFields.Length ? dto : existing;
                    dtoMap[dto.DtoKey] = preferred with
                    {
                        IncludeInSchemaDtos = include,
                        Summary = summary,
                    };
                }
                else
                {
                    dtoMap[dto.DtoKey] = dto;
                }
            }

            foreach (EnumSpec en in fragment.Enums)
            {
                if (!enumMap.ContainsKey(en.EnumKey))
                {
                    enumMap[en.EnumKey] = en;
                }
            }
        }

        foreach (CollectedFragment f in input.CommandFragments) MergeFragment(f);
        foreach (CollectedFragment f in input.QueryFragments) MergeFragment(f);
        foreach (CollectedFragment f in input.EventFragments) MergeFragment(f);

        if (!input.Package.HasExplicitPackageAttribute &&
            endpoints.Count == 0 &&
            events.Count == 0 &&
            reportedDiags.Count == 0)
        {
            return;
        }

        endpoints.Sort(static (a, b) =>
        {
            int c = string.CompareOrdinal(a.RequestFullGlobalType, b.RequestFullGlobalType);
            return c != 0 ? c : string.CompareOrdinal(a.Method, b.Method);
        });
        events.Sort(static (a, b) =>
        {
            int c = string.CompareOrdinal(a.PayloadFullGlobalType, b.PayloadFullGlobalType);
            return c != 0 ? c : string.CompareOrdinal(a.Topic, b.Topic);
        });

        // Deduplicate endpoints and events, emitting VIVGEN001 / VIVGEN002 for duplicates.
        var dedupEndpoints = new List<EndpointSpec>(endpoints.Count);
        var seenMethods = new HashSet<string>(StringComparer.Ordinal);
        foreach (EndpointSpec ep in endpoints)
        {
            if (seenMethods.Add(ep.Method))
            {
                dedupEndpoints.Add(ep);
            }
            else
            {
                EmitDiagnosticOnce(new DiagnosticInfoSpec(
                    "VIVGEN001",
                    $"Duplicate Vivarium RPC method '{ep.Method}' declared on '{ep.RequestFullGlobalType}'.",
                    ep.Location));
            }
        }

        var dedupEvents = new List<EventSpec>(events.Count);
        var seenTopics = new HashSet<string>(StringComparer.Ordinal);
        foreach (EventSpec ev in events)
        {
            if (seenTopics.Add(ev.Topic))
            {
                dedupEvents.Add(ev);
            }
            else
            {
                EmitDiagnosticOnce(new DiagnosticInfoSpec(
                    "VIVGEN002",
                    $"Duplicate Vivarium event topic '{ev.Topic}' declared on '{ev.PayloadFullGlobalType}'.",
                    ev.Location));
            }
        }

        List<DtoCodecSpec> orderedCodecs = dtoMap.Values
            .OrderBy(static d => d.DtoKey, StringComparer.Ordinal)
            .ToList();
        List<EnumSpec> orderedEnums = enumMap.Values
            .OrderBy(static e => e.EnumKey, StringComparer.Ordinal)
            .ToList();

        // Resolve colliding schema names across schema-visible DTOs and Enums.
        (Dictionary<string, string> dtoSchemaNames, Dictionary<string, string> enumSchemaNames) =
            ResolveUniqueSchemaNames(orderedCodecs, orderedEnums);

        for (int i = 0; i < orderedCodecs.Count; i++)
        {
            DtoCodecSpec dto = orderedCodecs[i];
            string resolvedName = dtoSchemaNames.TryGetValue(dto.DtoKey, out string? dn) ? dn : dto.BaseSchemaName;
            orderedCodecs[i] = dto with
            {
                SchemaName = resolvedName,
                CtorOrderedFields = RemapFields(dto.CtorOrderedFields, dtoSchemaNames, enumSchemaNames),
                SchemaOrderedFields = RemapFields(dto.SchemaOrderedFields, dtoSchemaNames, enumSchemaNames),
            };
        }

        for (int i = 0; i < orderedEnums.Count; i++)
        {
            EnumSpec en = orderedEnums[i];
            orderedEnums[i] = en with { SchemaName = enumSchemaNames[en.EnumKey] };
        }

        for (int i = 0; i < dedupEndpoints.Count; i++)
        {
            EndpointSpec ep = dedupEndpoints[i];
            dedupEndpoints[i] = ep with
            {
                Parameters = RemapFields(ep.Parameters, dtoSchemaNames, enumSchemaNames),
                ReturnTypeDesc = ep.ReturnTypeDesc is null
                    ? null
                    : RemapTypeDesc(ep.ReturnTypeDesc, dtoSchemaNames, enumSchemaNames),
            };
        }

        for (int i = 0; i < dedupEvents.Count; i++)
        {
            EventSpec ev = dedupEvents[i];
            dedupEvents[i] = ev with
            {
                PayloadDesc = RemapTypeDesc(ev.PayloadDesc, dtoSchemaNames, enumSchemaNames),
            };
        }

        var dtoCodecIds = new Dictionary<string, string>(orderedCodecs.Count, StringComparer.Ordinal);
        for (int i = 0; i < orderedCodecs.Count; i++)
        {
            dtoCodecIds[orderedCodecs[i].DtoKey] =
                $"Dto_{i.ToString(CultureInfo.InvariantCulture)}_{SanitizeCSharpIdentifier(orderedCodecs[i].SchemaName)}";
        }

        string rootNamespace = InferRootNamespace(dedupEndpoints, dedupEvents, input.Package.AssemblyName);
        string schemaJson = BuildSchemaJson(input.Package, orderedEnums, orderedCodecs, dedupEndpoints, dedupEvents);
        string routerSource = BuildRouterSource(
            rootNamespace,
            input.Package,
            schemaJson,
            orderedCodecs,
            dtoCodecIds,
            dedupEndpoints,
            dedupEvents);

        spc.AddSource("VivariumGeneratedRouter.g.cs", routerSource);
    }

    private static void ReportDiagnostic(SourceProductionContext spc, DiagnosticInfoSpec diag)
    {
        DiagnosticDescriptor descriptor = diag.Id switch
        {
            "VIVGEN001" => DuplicateMethodRule,
            "VIVGEN002" => DuplicateEventTopicRule,
            "VIVGEN003" => InvalidAttributeRule,
            "VIVGEN004" => UnsupportedDtoRule,
            _ => InvalidAttributeRule,
        };
        Location loc = diag.Location?.ToLocation() ?? Location.None;
        spc.ReportDiagnostic(Diagnostic.Create(descriptor, loc, diag.Message));
    }

    private static (Dictionary<string, string> DtoNames, Dictionary<string, string> EnumNames)
        ResolveUniqueSchemaNames(List<DtoCodecSpec> orderedCodecs, List<EnumSpec> orderedEnums)
    {
        var entries = new List<(bool IsDto, bool IsGeneric, string Key, string BaseName, EquatableArray<string> Qualifiers, EquatableArray<string> TypeArgTokens)>();
        foreach (DtoCodecSpec dto in orderedCodecs)
        {
            if (dto.IncludeInSchemaDtos)
            {
                entries.Add((true, dto.GenericArgTokens.Length > 0, dto.DtoKey, dto.BaseSchemaName, dto.QualificationSegments, dto.GenericArgTokens));
            }
        }

        foreach (EnumSpec en in orderedEnums)
        {
            entries.Add((false, false, en.EnumKey, en.BaseSchemaName, en.QualificationSegments, EquatableArray<string>.Empty));
        }

        var dtoNames = new Dictionary<string, string>(StringComparer.Ordinal);
        var enumNames = new Dictionary<string, string>(StringComparer.Ordinal);
        var usedNames = new HashSet<string>(StringComparer.Ordinal);
        var dtoByKey = new Dictionary<string, DtoCodecSpec>(StringComparer.Ordinal);
        foreach (DtoCodecSpec dto in orderedCodecs)
        {
            dtoByKey[dto.DtoKey] = dto;
        }

        // Pass 1: assign non-generic DTO and Enum names first so generic DTO names can incorporate them.
        var nonGenericEntries = entries.Where(static e => !e.IsGeneric).ToList();
        AssignUniqueNames(nonGenericEntries, dtoNames, enumNames, usedNames);

        var resolvedGenericBases = new Dictionary<string, string>(StringComparer.Ordinal);
        var visitingKeys = new HashSet<string>(StringComparer.Ordinal);
        string ResolveGenericBase(string key, DtoCodecSpec spec)
        {
            if (resolvedGenericBases.TryGetValue(key, out string? cached))
            {
                return cached;
            }

            if (!visitingKeys.Add(key))
            {
                return spec.BaseSchemaName;
            }

            try
            {
                string[] resolvedArgs = new string[spec.GenericArgTokens.Length];
                for (int i = 0; i < spec.GenericArgTokens.Length; i++)
                {
                    resolvedArgs[i] = ResolveTypeArgToken(
                        spec.GenericArgTokens[i],
                        dtoNames,
                        enumNames,
                        dtoByKey,
                        ResolveGenericBase);
                }

                string genericBase = $"{spec.BaseSchemaName}Of{string.Join("And", resolvedArgs)}";
                resolvedGenericBases[key] = genericBase;
                return genericBase;
            }
            finally
            {
                visitingKeys.Remove(key);
            }
        }

        var genericEntries = new List<(bool IsDto, bool IsGeneric, string Key, string BaseName, EquatableArray<string> Qualifiers, EquatableArray<string> TypeArgTokens)>();
        foreach (var e in entries)
        {
            if (!e.IsGeneric)
            {
                continue;
            }

            string genericBase = dtoByKey.TryGetValue(e.Key, out DtoCodecSpec? spec)
                ? ResolveGenericBase(e.Key, spec)
                : e.BaseName;
            genericEntries.Add((e.IsDto, true, e.Key, genericBase, e.Qualifiers, e.TypeArgTokens));
        }

        AssignUniqueNames(genericEntries, dtoNames, enumNames, usedNames);
        return (dtoNames, enumNames);
    }

    private static string ResolveTypeArgToken(
        string tok,
        Dictionary<string, string> dtoNames,
        Dictionary<string, string> enumNames,
        Dictionary<string, DtoCodecSpec> dtoByKey,
        Func<string, DtoCodecSpec, string> resolveGenericBase)
    {
        if (tok.StartsWith("D:", StringComparison.Ordinal))
        {
            (string dtoKey, string fallback) = SplitKeyAndFallback(tok.Substring(2));
            if (dtoNames.TryGetValue(dtoKey, out string? dn))
            {
                return dn;
            }

            if (dtoByKey.TryGetValue(dtoKey, out DtoCodecSpec? spec))
            {
                return spec.GenericArgTokens.Length > 0
                    ? resolveGenericBase(dtoKey, spec)
                    : spec.BaseSchemaName;
            }

            return fallback;
        }

        if (tok.StartsWith("E:", StringComparison.Ordinal))
        {
            (string enumKey, string fallback) = SplitKeyAndFallback(tok.Substring(2));
            return enumNames.TryGetValue(enumKey, out string? en) ? en : fallback;
        }

        int colonIdx = tok.IndexOf(':');
        if (colonIdx > 0)
        {
            string prefix = tok.Substring(0, colonIdx);
            string payload = tok.Substring(colonIdx + 1);
            switch (prefix)
            {
                case "Nullable":
                    return ResolveTypeArgToken(payload, dtoNames, enumNames, dtoByKey, resolveGenericBase) + "Nullable";
                case "Array":
                    return ResolveTypeArgToken(payload, dtoNames, enumNames, dtoByKey, resolveGenericBase) + "Array";
                case "Dict":
                {
                    int sep = FindTopLevelComma(payload);
                    if (sep > 0)
                    {
                        string k = ResolveTypeArgToken(payload.Substring(0, sep), dtoNames, enumNames, dtoByKey, resolveGenericBase);
                        string v = ResolveTypeArgToken(payload.Substring(sep + 1), dtoNames, enumNames, dtoByKey, resolveGenericBase);
                        return $"DictOf{k}And{v}";
                    }

                    return "DictOf" + ResolveTypeArgToken(payload, dtoNames, enumNames, dtoByKey, resolveGenericBase);
                }
                case "List":
                case "Set":
                case "SortedSet":
                case "Queue":
                case "Collection":
                case "ReadOnlyCollection":
                case "ImmutableArray":
                case "ImmutableList":
                case "ImmutableHashSet":
                    return $"{prefix}Of{ResolveTypeArgToken(payload, dtoNames, enumNames, dtoByKey, resolveGenericBase)}";
            }
        }

        return tok;
    }

    private static (string Key, string Fallback) SplitKeyAndFallback(string raw)
    {
        int bar = raw.LastIndexOf('|');
        if (bar >= 0)
        {
            return (raw.Substring(0, bar), raw.Substring(bar + 1));
        }

        return (raw, SanitizeCSharpIdentifier(raw));
    }

    private static int FindTopLevelComma(string raw)
    {
        int depth = 0;
        for (int i = 0; i < raw.Length; i++)
        {
            char c = raw[i];
            if (c is '<' or '{')
            {
                depth++;
            }
            else if (c is '>' or '}')
            {
                depth--;
            }
            else if (c == ',' && depth == 0)
            {
                return i;
            }
        }

        return -1;
    }

    private static void AssignUniqueNames(
        List<(bool IsDto, bool IsGeneric, string Key, string BaseName, EquatableArray<string> Qualifiers, EquatableArray<string> TypeArgTokens)> entries,
        Dictionary<string, string> dtoNames,
        Dictionary<string, string> enumNames,
        HashSet<string> usedNames)
    {
        var baseCounts = new Dictionary<string, int>(StringComparer.Ordinal);
        foreach (var e in entries)
        {
            baseCounts.TryGetValue(e.BaseName, out int c);
            baseCounts[e.BaseName] = c + 1;
        }

        // Assign non-colliding names first so they retain exact simple names.
        foreach (var e in entries)
        {
            if (baseCounts[e.BaseName] == 1 && usedNames.Add(e.BaseName))
            {
                if (e.IsDto) dtoNames[e.Key] = e.BaseName;
                else enumNames[e.Key] = e.BaseName;
            }
        }

        // Disambiguate colliding names by prepending PascalCased containing-type/namespace segments outward.
        foreach (var e in entries)
        {
            if ((e.IsDto && dtoNames.ContainsKey(e.Key)) || (!e.IsDto && enumNames.ContainsKey(e.Key)))
            {
                continue;
            }

            string candidate = e.BaseName;
            string prefix = string.Empty;
            bool assigned = false;
            for (int depth = 0; depth < e.Qualifiers.Length; depth++)
            {
                prefix = SanitizeCSharpIdentifier(e.Qualifiers[depth]) + prefix;
                candidate = prefix + e.BaseName;
                if (usedNames.Add(candidate))
                {
                    assigned = true;
                    break;
                }
            }

            if (!assigned)
            {
                string root = string.IsNullOrEmpty(prefix) ? e.BaseName : prefix + e.BaseName;
                int suffix = 2;
                while (!usedNames.Add($"{root}_{suffix.ToString(CultureInfo.InvariantCulture)}"))
                {
                    suffix++;
                }

                candidate = $"{root}_{suffix.ToString(CultureInfo.InvariantCulture)}";
            }

            if (e.IsDto) dtoNames[e.Key] = candidate;
            else enumNames[e.Key] = candidate;
        }
    }

    private static EquatableArray<FieldSpec> RemapFields(
        EquatableArray<FieldSpec> fields,
        Dictionary<string, string> dtoNames,
        Dictionary<string, string> enumNames)
    {
        if (fields.Length == 0)
        {
            return fields;
        }

        var remapped = new FieldSpec[fields.Length];
        for (int i = 0; i < fields.Length; i++)
        {
            FieldSpec f = fields[i];
            TypeDescSpec newType = RemapTypeDesc(f.Type, dtoNames, enumNames);
            string? pyDefault = f.DefaultPythonLiteral;
            if (f.DefaultEnumKey is not null && enumNames.TryGetValue(f.DefaultEnumKey, out string? resolvedEnumName))
            {
                pyDefault = f.DefaultEnumMemberName is not null
                    ? $"{resolvedEnumName}.{f.DefaultEnumMemberName}"
                    : $"{resolvedEnumName}({f.DefaultEnumRawValue})";
            }

            remapped[i] = f with { Type = newType, DefaultPythonLiteral = pyDefault };
        }

        return EquatableArray<FieldSpec>.From(remapped);
    }

    private static TypeDescSpec RemapTypeDesc(
        TypeDescSpec desc,
        Dictionary<string, string> dtoNames,
        Dictionary<string, string> enumNames)
    {
        string? newTarget = desc.TargetName;
        if (desc.Kind == "dto" && desc.DtoKey is not null && dtoNames.TryGetValue(desc.DtoKey, out string? dn))
        {
            newTarget = dn;
        }
        else if (desc.Kind == "enum" && desc.EnumKey is not null && enumNames.TryGetValue(desc.EnumKey, out string? en))
        {
            newTarget = en;
        }

        TypeDescSpec? newElem = desc.ElementType is null
            ? null
            : RemapTypeDesc(desc.ElementType, dtoNames, enumNames);

        if (newTarget == desc.TargetName && ReferenceEquals(newElem, desc.ElementType))
        {
            return desc;
        }

        return desc with { TargetName = newTarget, ElementType = newElem };
    }

    private static string InferRootNamespace(List<EndpointSpec> endpoints, List<EventSpec> events, string assemblyName)
    {
        foreach (EndpointSpec ep in endpoints)
        {
            if (!string.IsNullOrEmpty(ep.DeclaringNamespace))
            {
                return ep.DeclaringNamespace;
            }
        }

        foreach (EventSpec ev in events)
        {
            if (!string.IsNullOrEmpty(ev.DeclaringNamespace))
            {
                return ev.DeclaringNamespace;
            }
        }

        if (!string.IsNullOrWhiteSpace(assemblyName))
        {
            var sb = new StringBuilder(assemblyName.Length);
            foreach (char c in assemblyName)
            {
                sb.Append(char.IsLetterOrDigit(c) || c == '_' || c == '.' ? c : '_');
            }

            return sb.ToString();
        }

        return "VivariumGenerated";
    }

    private static string BuildRouterSource(
        string rootNamespace,
        PackageConfigSpec pkg,
        string schemaJson,
        List<DtoCodecSpec> orderedCodecs,
        Dictionary<string, string> dtoCodecIds,
        List<EndpointSpec> endpoints,
        List<EventSpec> events)
    {
        var sb = new StringBuilder();
        sb.AppendLine("// <auto-generated/>");
        sb.AppendLine("#nullable enable");
        sb.AppendLine("using System;");
        sb.AppendLine("using System.Buffers;");
        sb.AppendLine("using System.Collections.Generic;");
        sb.AppendLine("using System.Globalization;");
        sb.AppendLine("using System.Runtime.CompilerServices;");
        sb.AppendLine("using System.Text.Json;");
        sb.AppendLine("using System.Threading;");
        sb.AppendLine("using System.Threading.Tasks;");
        sb.AppendLine("using Vivarium.Abstractions;");
        sb.AppendLine("using Vivarium.Runtime;");
        sb.AppendLine("using Vivarium.Runtime.Codegen;");
        sb.AppendLine("using Vivarium.Runtime.Transport;");
        sb.AppendLine();
        sb.AppendLine($"namespace {rootNamespace};");
        sb.AppendLine();
        sb.AppendLine("/// <summary>");
        sb.AppendLine("/// Auto-generated reflection-free NativeAOT router for Vivarium CQRS endpoints.");
        sb.AppendLine("/// </summary>");
        sb.AppendLine("public sealed class VivariumGeneratedRouter : IVivariumRouter");
        sb.AppendLine("{");
        sb.AppendLine("    /// <summary>Gets the shared singleton router instance.</summary>");
        sb.AppendLine("    public static VivariumGeneratedRouter Instance { get; } = new();");
        sb.AppendLine();
        sb.AppendLine("    /// <inheritdoc />");
        sb.AppendLine($"    public string PackageName => {JsonEscape(pkg.PackageName)};");
        sb.AppendLine();
        sb.AppendLine("    /// <inheritdoc />");
        sb.AppendLine($"    public string EnvPrefix => {JsonEscape(pkg.EnvPrefix)};");
        sb.AppendLine();
        sb.AppendLine("    /// <inheritdoc />");
        sb.AppendLine($"    public string AppFolderName => {JsonEscape(pkg.AppFolderName)};");
        sb.AppendLine();
        sb.AppendLine("    /// <inheritdoc />");
        sb.AppendLine($"    public string SchemaJson => {JsonEscape(schemaJson)};");
        sb.AppendLine();
        sb.AppendLine("    /// <inheritdoc />");
        sb.AppendLine("    public bool IsQuery(string method) => method switch");
        sb.AppendLine("    {");
        foreach (EndpointSpec ep in endpoints)
        {
            if (ep.Kind == "query")
            {
                sb.AppendLine($"        {JsonEscape(ep.Method)} => true,");
            }
        }

        sb.AppendLine("        _ => false,");
        sb.AppendLine("    };");
        sb.AppendLine();
        sb.AppendLine("    /// <summary>");
        sb.AppendLine("    /// Emits the complete zero-dependency Python SDK package into <paramref name=\"outputDirectory\"/>.");
        sb.AppendLine("    /// </summary>");
        sb.AppendLine("    /// <param name=\"outputDirectory\">Destination parent directory.</param>");
        sb.AppendLine("    /// <param name=\"pythonExecutable\">Optional explicit Python interpreter path.</param>");
        sb.AppendLine("    /// <returns>The path to the generated Python package folder.</returns>");
        sb.AppendLine("    public string ExportPythonSdk(string outputDirectory, string? pythonExecutable = null) =>");
        sb.AppendLine("        VivariumPythonSdkEmitter.EmitFromSchemaJson(SchemaJson, outputDirectory, pythonExecutable);");
        sb.AppendLine();
        sb.AppendLine("    /// <inheritdoc />");
        sb.AppendLine("    public async ValueTask<byte[]?> DispatchAsync(");
        sb.AppendLine("        string method,");
        sb.AppendLine("        JsonElement? parameters,");
        sb.AppendLine("        IVivariumDispatcherBridge bridge,");
        sb.AppendLine("        CancellationToken ct)");
        sb.AppendLine("    {");
        sb.AppendLine("        ArgumentNullException.ThrowIfNull(bridge);");
        sb.AppendLine("        switch (method)");
        sb.AppendLine("        {");

        foreach (EndpointSpec ep in endpoints)
        {
            string reqCodecId = dtoCodecIds[ep.RequestDtoKey];
            sb.AppendLine($"            case {JsonEscape(ep.Method)}:");
            sb.AppendLine("            {");
            sb.AppendLine($"                var dto = Read_{reqCodecId}(parameters);");

            if (ep.Kind == "query" && ep.ResponseFullGlobalType is not null && ep.ReturnTypeDesc is not null)
            {
                sb.AppendLine($"                var res = await bridge.ExecuteQueryAsync<{ep.RequestFullGlobalType}, {ep.ResponseFullGlobalType}>(dto, ct).ConfigureAwait(false);");
                sb.AppendLine("                using var _jw = global::Vivarium.Runtime.Transport.VivariumWireJson.RentWriter();");
                sb.AppendLine("                Utf8JsonWriter _w = _jw.Writer;");
                int varSeq = 0;
                EmitWriteValueStatements(sb, "_w", "res", ep.ReturnTypeDesc, dtoCodecIds, ref varSeq, "                ");
                sb.AppendLine("                return _jw.ToUtf8Bytes();");
            }
            else if (ep.ResponseFullGlobalType is not null && ep.ReturnTypeDesc is not null)
            {
                sb.AppendLine($"                var res = await bridge.ExecuteCommandAsync<{ep.RequestFullGlobalType}, {ep.ResponseFullGlobalType}>(dto, ct).ConfigureAwait(false);");
                sb.AppendLine("                using var _jw = global::Vivarium.Runtime.Transport.VivariumWireJson.RentWriter();");
                sb.AppendLine("                Utf8JsonWriter _w = _jw.Writer;");
                int varSeq = 0;
                EmitWriteValueStatements(sb, "_w", "res", ep.ReturnTypeDesc, dtoCodecIds, ref varSeq, "                ");
                sb.AppendLine("                return _jw.ToUtf8Bytes();");
            }
            else
            {
                sb.AppendLine($"                await bridge.ExecuteCommandAsync<{ep.RequestFullGlobalType}>(dto, ct).ConfigureAwait(false);");
                sb.AppendLine("                return null;");
            }

            sb.AppendLine("            }");
        }

        sb.AppendLine("            default:");
        sb.AppendLine("                throw new VivariumMethodNotFoundException(method);");
        sb.AppendLine("        }");
        sb.AppendLine("    }");
        sb.AppendLine();
        sb.AppendLine("    /// <inheritdoc />");
        sb.AppendLine("    public byte[] SerializeEvent<TEvent>(string topic, TEvent payload) where TEvent : notnull");
        sb.AppendLine("    {");
        sb.AppendLine("        switch (topic)");
        sb.AppendLine("        {");

        foreach (EventSpec ev in events)
        {
            sb.AppendLine($"            case {JsonEscape(ev.Topic)}:");
            sb.AppendLine("            {");
            sb.AppendLine($"                if (typeof(TEvent) != typeof({ev.PayloadFullGlobalType}))");
            sb.AppendLine($"                    throw new global::System.ArgumentException($\"Expected event payload type '{ev.PayloadFullGlobalType}' for topic '{ev.Topic}', got '{{typeof(TEvent).FullName}}'.\", nameof(payload));");
            sb.AppendLine($"                {ev.PayloadFullGlobalType} typed = global::System.Runtime.CompilerServices.Unsafe.As<TEvent, {ev.PayloadFullGlobalType}>(ref payload);");
            sb.AppendLine("                using var _jw = global::Vivarium.Runtime.Transport.VivariumWireJson.RentWriter();");
            sb.AppendLine("                Utf8JsonWriter _w = _jw.Writer;");
            int varSeq = 0;
            EmitWriteValueStatements(sb, "_w", "typed", ev.PayloadDesc, dtoCodecIds, ref varSeq, "                ");
            sb.AppendLine("                return _jw.ToUtf8Bytes();");
            sb.AppendLine("            }");
        }

        sb.AppendLine("            default:");
        sb.AppendLine("                throw new VivariumMethodNotFoundException(topic);");
        sb.AppendLine("        }");
        sb.AppendLine("    }");

        foreach (DtoCodecSpec codec in orderedCodecs)
        {
            EmitDtoCodecMethods(sb, codec, dtoCodecIds);
        }

        sb.AppendLine("}");
        return sb.ToString();
    }

    private static void EmitDtoCodecMethods(
        StringBuilder sb,
        DtoCodecSpec codec,
        Dictionary<string, string> dtoCodecIds)
    {
        string codecId = dtoCodecIds[codec.DtoKey];

        if (codec.SkipCodecBody)
        {
            sb.AppendLine();
            sb.AppendLine($"    private static {codec.FullGlobalType} Read_{codecId}(JsonElement? element) =>");
            sb.AppendLine("        throw new global::System.NotSupportedException(\"Unsupported Vivarium contract DTO.\");");
            sb.AppendLine();
            sb.AppendLine($"    private static void Write_{codecId}(Utf8JsonWriter writer, {codec.FullGlobalType} value) =>");
            sb.AppendLine("        throw new global::System.NotSupportedException(\"Unsupported Vivarium contract DTO.\");");
            return;
        }

        sb.AppendLine();
        sb.AppendLine($"    private static {codec.FullGlobalType} Read_{codecId}(JsonElement? element)");
        sb.AppendLine("    {");
        sb.AppendLine("        try");
        sb.AppendLine("        {");
        if (codec.CtorOrderedFields.Length == 0)
        {
            sb.AppendLine("            if (element.HasValue && element.Value.ValueKind != JsonValueKind.Object && element.Value.ValueKind != JsonValueKind.Null && element.Value.ValueKind != JsonValueKind.Undefined)");
            sb.AppendLine($"                throw new JsonException(\"Expected JSON object for '{codec.SchemaName}'.\");");
            sb.AppendLine($"            return new {codec.FullGlobalType}();");
        }
        else
        {
            sb.AppendLine("            bool hasObj = element.HasValue && element.Value.ValueKind == JsonValueKind.Object;");
            sb.AppendLine("            if (element.HasValue && !hasObj && element.Value.ValueKind != JsonValueKind.Null && element.Value.ValueKind != JsonValueKind.Undefined)");
            sb.AppendLine($"                throw new JsonException(\"Expected JSON object for '{codec.SchemaName}'.\");");
            sb.AppendLine("            JsonElement obj = hasObj ? element!.Value : default;");

            int varSeq = 0;
            for (int i = 0; i < codec.CtorOrderedFields.Length; i++)
            {
                FieldSpec f = codec.CtorOrderedFields[i];
                string varName = $"f_{i.ToString(CultureInfo.InvariantCulture)}";
                string propVar = $"p_{i.ToString(CultureInfo.InvariantCulture)}";

                sb.AppendLine($"            {f.FieldGlobalType} {varName};");
                sb.AppendLine($"            if (hasObj && obj.TryGetProperty({JsonEscape(f.WireName)}, out JsonElement {propVar}))");
                sb.AppendLine("            {");
                if (f.Type.Nullable)
                {
                    sb.AppendLine($"                if ({propVar}.ValueKind == JsonValueKind.Null)");
                    sb.AppendLine("                {");
                    sb.AppendLine($"                    {varName} = default({f.FieldGlobalType});");
                    sb.AppendLine("                }");
                    sb.AppendLine("                else");
                    sb.AppendLine("                {");
                    EmitReadNonNullStatements(sb, varName, propVar, f.Type, dtoCodecIds, ref varSeq, "                    ");
                    sb.AppendLine("                }");
                }
                else
                {
                    sb.AppendLine($"                if ({propVar}.ValueKind == JsonValueKind.Null) throw new JsonException(\"Property '{f.WireName}' cannot be null.\");");
                    EmitReadNonNullStatements(sb, varName, propVar, f.Type, dtoCodecIds, ref varSeq, "                ");
                }

                sb.AppendLine("            }");
                if (f.HasDefault && f.DefaultCSharpExpr is not null)
                {
                    sb.AppendLine("            else");
                    sb.AppendLine("            {");
                    sb.AppendLine($"                {varName} = {f.DefaultCSharpExpr};");
                    sb.AppendLine("            }");
                }
                else if (f.Type.Nullable)
                {
                    sb.AppendLine("            else");
                    sb.AppendLine("            {");
                    sb.AppendLine($"                {varName} = default;");
                    sb.AppendLine("            }");
                }
                else
                {
                    sb.AppendLine("            else");
                    sb.AppendLine("            {");
                    sb.AppendLine($"                throw new JsonException(\"Missing required property '{f.WireName}'.\");");
                    sb.AppendLine("            }");
                }
            }

            if (codec.UsesPrimaryCtor)
            {
                string args = string.Join(", ", Enumerable.Range(0, codec.CtorOrderedFields.Length)
                    .Select(static idx => $"f_{idx.ToString(CultureInfo.InvariantCulture)}"));
                sb.AppendLine($"            return new {codec.FullGlobalType}({args});");
            }
            else
            {
                sb.AppendLine($"            return new {codec.FullGlobalType}");
                sb.AppendLine("            {");
                for (int i = 0; i < codec.CtorOrderedFields.Length; i++)
                {
                    sb.AppendLine($"                {codec.CtorOrderedFields[i].PropertyName} = f_{i.ToString(CultureInfo.InvariantCulture)},");
                }

                sb.AppendLine("            };");
            }
        }

        sb.AppendLine("        }");
        sb.AppendLine("        catch (global::System.Exception _ex) when (_ex is global::System.InvalidOperationException or global::System.FormatException or global::System.OverflowException)");
        sb.AppendLine("        {");
        sb.AppendLine($"            throw new JsonException(\"Invalid JSON parameter value for '{codec.SchemaName}': \" + _ex.Message, _ex);");
        sb.AppendLine("        }");
        sb.AppendLine("    }");

        sb.AppendLine();
        sb.AppendLine($"    private static void Write_{codecId}(Utf8JsonWriter writer, {codec.FullGlobalType} value)");
        sb.AppendLine("    {");
        sb.AppendLine("        writer.WriteStartObject();");
        int writeSeq = 0;
        foreach (FieldSpec f in codec.CtorOrderedFields)
        {
            string access = $"value.{f.PropertyName}";
            bool hasNonNullDefault = f.HasDefault && f.DefaultPythonLiteral is not null && f.DefaultPythonLiteral != "None";
            if (f.Type.Nullable && !hasNonNullDefault)
            {
                sb.AppendLine($"        if ({access} is not null)");
                sb.AppendLine("        {");
                sb.AppendLine($"            writer.WritePropertyName({JsonEscape(f.WireName)});");
                string unwrappedAccess = f.Type.IsValueType ? $"{access}.Value" : access;
                TypeDescSpec nonNullDesc = f.Type with { Nullable = false };
                EmitWriteValueStatements(sb, "writer", unwrappedAccess, nonNullDesc, dtoCodecIds, ref writeSeq, "            ");
                sb.AppendLine("        }");
            }
            else
            {
                sb.AppendLine($"        writer.WritePropertyName({JsonEscape(f.WireName)});");
                EmitWriteValueStatements(sb, "writer", access, f.Type, dtoCodecIds, ref writeSeq, "        ");
            }
        }

        sb.AppendLine("        writer.WriteEndObject();");
        sb.AppendLine("    }");
    }

    private static void EmitReadNonNullStatements(
        StringBuilder sb,
        string targetVar,
        string elExpr,
        TypeDescSpec desc,
        Dictionary<string, string> dtoCodecIds,
        ref int varSeq,
        string indent)
    {
        if (desc.Kind == "unsupported")
        {
            sb.AppendLine($"{indent}throw new global::System.NotSupportedException(\"Unsupported Vivarium contract type.\");");
            return;
        }

        if (desc.WireCodec is not null)
        {
            string helper = desc.WireCodec switch
            {
                "guid" => "ReadGuid",
                "datetime" => "ReadDateTime",
                "datetime_offset" => "ReadDateTimeOffset",
                "timespan" => "ReadTimeSpan",
                "dateonly" => "ReadDateOnly",
                "timeonly" => "ReadTimeOnly",
                "uri" => "ReadUri",
                _ => throw new InvalidOperationException($"Unknown wire codec '{desc.WireCodec}'."),
            };
            sb.AppendLine($"{indent}{targetVar} = VivariumWireJson.{helper}({elExpr});");
            return;
        }

        if (desc.ReadMethod is not null)
        {
            if (desc.Kind == "str")
            {
                sb.AppendLine($"{indent}if ({elExpr}.ValueKind != JsonValueKind.String) throw new JsonException(\"Expected JSON string.\");");
            }

            sb.AppendLine($"{indent}{targetVar} = {elExpr}.{desc.ReadMethod};");
            return;
        }

        if (desc.Kind == "tensor_ref")
        {
            sb.AppendLine($"{indent}{targetVar} = VivariumWireJson.ReadTensorRef({elExpr});");
            return;
        }

        if (desc.Kind == "enum")
        {
            string enumRead = desc.EnumReadMethod ?? "GetInt32()";
            sb.AppendLine($"{indent}{targetVar} = ({desc.NonNullGlobalType}){elExpr}.{enumRead};");
            return;
        }

        if (desc.Kind == "dto" && desc.DtoKey is not null && dtoCodecIds.TryGetValue(desc.DtoKey, out string? codecId))
        {
            sb.AppendLine($"{indent}if ({elExpr}.ValueKind != JsonValueKind.Object) throw new JsonException(\"Expected JSON object.\");");
            sb.AppendLine($"{indent}{targetVar} = Read_{codecId}({elExpr});");
            return;
        }

        if (desc.Kind == "array" && desc.ElementType is not null)
        {
            TypeDescSpec elem = desc.ElementType;
            int id = varSeq++;
            string idStr = id.ToString(CultureInfo.InvariantCulture);
            string listVar = $"_list_{idStr}";
            string itemElVar = $"_arrItem_{idStr}";
            string itemValVar = $"_arrVal_{idStr}";
            bool isNativeArray = desc.CollectionFactory == "array";
            string idxVar = $"_arrIdx_{idStr}";

            sb.AppendLine($"{indent}if ({elExpr}.ValueKind != JsonValueKind.Array) throw new JsonException(\"Expected JSON array.\");");
            if (isNativeArray)
            {
                string arrayAlloc = FormatArrayAllocation(elem.FullGlobalType, $"{elExpr}.GetArrayLength()");
                sb.AppendLine($"{indent}{elem.FullGlobalType}[] {listVar} = {arrayAlloc};");
                sb.AppendLine($"{indent}int {idxVar} = 0;");
            }
            else
            {
                sb.AppendLine($"{indent}var {listVar} = new List<{elem.FullGlobalType}>({elExpr}.GetArrayLength());");
            }

            sb.AppendLine($"{indent}foreach (var {itemElVar} in {elExpr}.EnumerateArray())");
            sb.AppendLine($"{indent}{{");
            sb.AppendLine($"{indent}    {elem.FullGlobalType} {itemValVar};");
            if (elem.Nullable)
            {
                sb.AppendLine($"{indent}    if ({itemElVar}.ValueKind == JsonValueKind.Null)");
                sb.AppendLine($"{indent}    {{");
                sb.AppendLine($"{indent}        {itemValVar} = default({elem.FullGlobalType});");
                sb.AppendLine($"{indent}    }}");
                sb.AppendLine($"{indent}    else");
                sb.AppendLine($"{indent}    {{");
                EmitReadNonNullStatements(sb, itemValVar, itemElVar, elem, dtoCodecIds, ref varSeq, indent + "        ");
                sb.AppendLine($"{indent}    }}");
            }
            else
            {
                sb.AppendLine($"{indent}    if ({itemElVar}.ValueKind == JsonValueKind.Null) throw new JsonException(\"Collection element cannot be null.\");");
                EmitReadNonNullStatements(sb, itemValVar, itemElVar, elem, dtoCodecIds, ref varSeq, indent + "    ");
            }

            if (isNativeArray)
            {
                sb.AppendLine($"{indent}    {listVar}[{idxVar}++] = {itemValVar};");
            }
            else
            {
                sb.AppendLine($"{indent}    {listVar}.Add({itemValVar});");
            }

            sb.AppendLine($"{indent}}}");
            string assignExpr = desc.CollectionFactory switch
            {
                "array" => listVar,
                "hashset" => $"new global::System.Collections.Generic.HashSet<{elem.FullGlobalType}>({listVar})",
                "sortedset" => $"new global::System.Collections.Generic.SortedSet<{elem.FullGlobalType}>({listVar})",
                "queue" => $"new global::System.Collections.Generic.Queue<{elem.FullGlobalType}>({listVar})",
                "collection" => $"new global::System.Collections.ObjectModel.Collection<{elem.FullGlobalType}>({listVar})",
                "readonlycollection" => $"new global::System.Collections.ObjectModel.ReadOnlyCollection<{elem.FullGlobalType}>({listVar})",
                "immutablearray" => $"global::System.Collections.Immutable.ImmutableArray.CreateRange({listVar})",
                "immutablelist" => $"global::System.Collections.Immutable.ImmutableList.CreateRange({listVar})",
                "immutablehashset" => $"global::System.Collections.Immutable.ImmutableHashSet.CreateRange({listVar})",
                _ => listVar,
            };
            sb.AppendLine($"{indent}{targetVar} = {assignExpr};");
            return;
        }

        if (desc.Kind == "dict" && desc.ElementType is not null)
        {
            TypeDescSpec elem = desc.ElementType;
            int id = varSeq++;
            string idStr = id.ToString(CultureInfo.InvariantCulture);
            string dictVar = $"_dict_{idStr}";
            string kvVar = $"_kv_{idStr}";
            string valElExpr = $"{kvVar}.Value";
            string valVar = $"_dictVal_{idStr}";

            sb.AppendLine($"{indent}if ({elExpr}.ValueKind != JsonValueKind.Object) throw new JsonException(\"Expected JSON object.\");");
            sb.AppendLine($"{indent}var {dictVar} = new Dictionary<string, {elem.FullGlobalType}>();");
            sb.AppendLine($"{indent}foreach (var {kvVar} in {elExpr}.EnumerateObject())");
            sb.AppendLine($"{indent}{{");
            sb.AppendLine($"{indent}    {elem.FullGlobalType} {valVar};");
            if (elem.Nullable)
            {
                sb.AppendLine($"{indent}    if ({valElExpr}.ValueKind == JsonValueKind.Null)");
                sb.AppendLine($"{indent}    {{");
                sb.AppendLine($"{indent}        {valVar} = default({elem.FullGlobalType});");
                sb.AppendLine($"{indent}    }}");
                sb.AppendLine($"{indent}    else");
                sb.AppendLine($"{indent}    {{");
                EmitReadNonNullStatements(sb, valVar, valElExpr, elem, dtoCodecIds, ref varSeq, indent + "        ");
                sb.AppendLine($"{indent}    }}");
            }
            else
            {
                sb.AppendLine($"{indent}    if ({valElExpr}.ValueKind == JsonValueKind.Null) throw new JsonException(\"Dictionary value cannot be null.\");");
                EmitReadNonNullStatements(sb, valVar, valElExpr, elem, dtoCodecIds, ref varSeq, indent + "    ");
            }

            sb.AppendLine($"{indent}    {dictVar}[{kvVar}.Name] = {valVar};");
            sb.AppendLine($"{indent}}}");
            string assignDictExpr = desc.CollectionFactory switch
            {
                "sorteddict" => $"new global::System.Collections.Generic.SortedDictionary<string, {elem.FullGlobalType}>({dictVar})",
                "concurrentdict" => $"new global::System.Collections.Concurrent.ConcurrentDictionary<string, {elem.FullGlobalType}>({dictVar})",
                "readonlydict" => $"new global::System.Collections.ObjectModel.ReadOnlyDictionary<string, {elem.FullGlobalType}>({dictVar})",
                "immutabledict" => $"global::System.Collections.Immutable.ImmutableDictionary.CreateRange({dictVar})",
                _ => dictVar,
            };
            sb.AppendLine($"{indent}{targetVar} = {assignDictExpr};");
            return;
        }

        sb.AppendLine($"{indent}{targetVar} = {elExpr}.Clone();");
    }

    private static void EmitWriteValueStatements(
        StringBuilder sb,
        string writerExpr,
        string valExpr,
        TypeDescSpec desc,
        Dictionary<string, string> dtoCodecIds,
        ref int varSeq,
        string indent)
    {
        if (desc.Kind == "unsupported")
        {
            sb.AppendLine($"{indent}throw new global::System.NotSupportedException(\"Unsupported Vivarium contract type.\");");
            return;
        }

        if (desc.Nullable)
        {
            string unwrapped = desc.IsValueType ? $"{valExpr}.Value" : valExpr;
            TypeDescSpec nonNull = desc with { Nullable = false };
            sb.AppendLine($"{indent}if ({valExpr} is null)");
            sb.AppendLine($"{indent}{{");
            sb.AppendLine($"{indent}    {writerExpr}.WriteNullValue();");
            sb.AppendLine($"{indent}}}");
            sb.AppendLine($"{indent}else");
            sb.AppendLine($"{indent}{{");
            EmitWriteValueStatements(sb, writerExpr, unwrapped, nonNull, dtoCodecIds, ref varSeq, indent + "    ");
            sb.AppendLine($"{indent}}}");
            return;
        }

        if (desc.WireCodec is not null)
        {
            string helper = desc.WireCodec switch
            {
                "guid" => "WriteGuid",
                "datetime" => "WriteDateTime",
                "datetime_offset" => "WriteDateTimeOffset",
                "timespan" => "WriteTimeSpan",
                "dateonly" => "WriteDateOnly",
                "timeonly" => "WriteTimeOnly",
                "uri" => "WriteUri",
                _ => throw new InvalidOperationException($"Unknown wire codec '{desc.WireCodec}'."),
            };
            sb.AppendLine($"{indent}VivariumWireJson.{helper}({writerExpr}, {valExpr});");
            return;
        }

        switch (desc.Kind)
        {
            case "bool":
                sb.AppendLine($"{indent}{writerExpr}.WriteBooleanValue({valExpr});");
                break;
            case "int":
            case "float":
                sb.AppendLine($"{indent}{writerExpr}.WriteNumberValue({valExpr});");
                break;
            case "str":
                sb.AppendLine($"{indent}{writerExpr}.WriteStringValue({valExpr});");
                break;
            case "enum":
                string castType = desc.EnumIsUInt64 ? "ulong" : "long";
                sb.AppendLine($"{indent}{writerExpr}.WriteNumberValue(({castType}){valExpr});");
                break;
            case "tensor_ref":
                sb.AppendLine($"{indent}VivariumWireJson.WriteTensorRef({writerExpr}, {valExpr});");
                break;
            case "dto":
                sb.AppendLine($"{indent}Write_{dtoCodecIds[desc.DtoKey!]}({writerExpr}, {valExpr});");
                break;
            case "array":
            {
                TypeDescSpec elem = desc.ElementType ?? TypeDescSpec.Any;
                int id = varSeq++;
                string elemVar = $"_el_{id.ToString(CultureInfo.InvariantCulture)}";
                sb.AppendLine($"{indent}{writerExpr}.WriteStartArray();");
                if (desc.CollectionFactory == "immutablearray")
                {
                    sb.AppendLine($"{indent}if (!{valExpr}.IsDefault)");
                    sb.AppendLine($"{indent}{{");
                    sb.AppendLine($"{indent}    foreach (var {elemVar} in {valExpr})");
                    sb.AppendLine($"{indent}    {{");
                    EmitWriteValueStatements(sb, writerExpr, elemVar, elem, dtoCodecIds, ref varSeq, indent + "        ");
                    sb.AppendLine($"{indent}    }}");
                    sb.AppendLine($"{indent}}}");
                }
                else
                {
                    sb.AppendLine($"{indent}foreach (var {elemVar} in {valExpr})");
                    sb.AppendLine($"{indent}{{");
                    EmitWriteValueStatements(sb, writerExpr, elemVar, elem, dtoCodecIds, ref varSeq, indent + "    ");
                    sb.AppendLine($"{indent}}}");
                }

                sb.AppendLine($"{indent}{writerExpr}.WriteEndArray();");
                break;
            }
            case "dict":
            {
                TypeDescSpec elem = desc.ElementType ?? TypeDescSpec.Any;
                int id = varSeq++;
                string kvVar = $"_kv_{id.ToString(CultureInfo.InvariantCulture)}";
                sb.AppendLine($"{indent}{writerExpr}.WriteStartObject();");
                sb.AppendLine($"{indent}foreach (var {kvVar} in {valExpr})");
                sb.AppendLine($"{indent}{{");
                sb.AppendLine($"{indent}    {writerExpr}.WritePropertyName({kvVar}.Key);");
                EmitWriteValueStatements(sb, writerExpr, $"{kvVar}.Value", elem, dtoCodecIds, ref varSeq, indent + "    ");
                sb.AppendLine($"{indent}}}");
                sb.AppendLine($"{indent}{writerExpr}.WriteEndObject();");
                break;
            }
            default:
                if (desc.IsJsonElement)
                {
                    sb.AppendLine($"{indent}VivariumWireJson.WriteJsonElement({writerExpr}, {valExpr});");
                }
                else
                {
                    sb.AppendLine($"{indent}VivariumWireJson.WriteAny({writerExpr}, {valExpr});");
                }

                break;
        }
    }

    private static string BuildSchemaJson(
        PackageConfigSpec pkg,
        List<EnumSpec> enums,
        List<DtoCodecSpec> orderedCodecs,
        List<EndpointSpec> endpoints,
        List<EventSpec> events)
    {
        var sb = new StringBuilder();
        sb.Append('{');
        sb.Append("\"schemaVersion\":\"1.0\",");
        sb.Append($"\"packageName\":{JsonEscape(pkg.PackageName)},");
        sb.Append($"\"envPrefix\":{JsonEscape(pkg.EnvPrefix)},");
        sb.Append($"\"appFolderName\":{JsonEscape(pkg.AppFolderName)},");

        sb.Append("\"enums\":[");
        for (int eIdx = 0; eIdx < enums.Count; eIdx++)
        {
            if (eIdx > 0) sb.Append(',');
            EnumSpec en = enums[eIdx];
            sb.Append('{');
            sb.Append($"\"name\":{JsonEscape(en.SchemaName)},");
            if (en.Summary is not null)
            {
                sb.Append($"\"summary\":{JsonEscape(en.Summary)},");
            }

            sb.Append("\"members\":[");
            for (int i = 0; i < en.Members.Length; i++)
            {
                if (i > 0) sb.Append(',');
                EnumMemberSpec mem = en.Members[i];
                sb.Append($"{{\"name\":{JsonEscape(mem.Name)},\"value\":{mem.RawValue}");
                if (mem.Summary is not null)
                {
                    sb.Append($",\"summary\":{JsonEscape(mem.Summary)}");
                }

                sb.Append('}');
            }

            sb.Append("]}");
        }

        sb.Append("],");

        sb.Append("\"dtos\":[");
        bool firstDto = true;
        foreach (DtoCodecSpec dto in orderedCodecs)
        {
            if (!dto.IncludeInSchemaDtos)
            {
                continue;
            }

            if (!firstDto) sb.Append(',');
            firstDto = false;
            sb.Append('{');
            sb.Append($"\"name\":{JsonEscape(dto.SchemaName)},");
            if (dto.Summary is not null)
            {
                sb.Append($"\"summary\":{JsonEscape(dto.Summary)},");
            }

            sb.Append("\"fields\":[");
            AppendFieldsJson(sb, dto.SchemaOrderedFields);
            sb.Append("]}");
        }

        sb.Append("],");

        sb.Append("\"methods\":[");
        for (int i = 0; i < endpoints.Count; i++)
        {
            if (i > 0) sb.Append(',');
            EndpointSpec ep = endpoints[i];
            sb.Append('{');
            sb.Append($"\"method\":{JsonEscape(ep.Method)},");
            sb.Append($"\"namespace\":{JsonEscape(ep.Namespace)},");
            sb.Append($"\"actionName\":{JsonEscape(ep.ActionName)},");
            sb.Append($"\"kind\":{JsonEscape(ep.Kind)},");
            if (ep.Summary is not null)
            {
                sb.Append($"\"summary\":{JsonEscape(ep.Summary)},");
            }

            sb.Append("\"parameters\":[");
            AppendFieldsJson(sb, ep.Parameters);
            sb.Append(']');
            if (ep.ReturnTypeDesc is not null)
            {
                sb.Append($",\"returnType\":{ep.ReturnTypeDesc.ToJson()}");
            }

            if (ep.ReturnSummary is not null)
            {
                sb.Append($",\"returnSummary\":{JsonEscape(ep.ReturnSummary)}");
            }

            sb.Append('}');
        }

        sb.Append("],");

        sb.Append("\"events\":[");
        for (int i = 0; i < events.Count; i++)
        {
            if (i > 0) sb.Append(',');
            EventSpec ev = events[i];
            sb.Append('{');
            sb.Append($"\"topic\":{JsonEscape(ev.Topic)},");
            if (ev.Summary is not null)
            {
                sb.Append($"\"summary\":{JsonEscape(ev.Summary)},");
            }

            sb.Append($"\"payloadType\":{ev.PayloadDesc.ToJson()}");
            sb.Append('}');
        }

        sb.Append("]}");
        return sb.ToString();
    }

    private static void AppendFieldsJson(StringBuilder sb, EquatableArray<FieldSpec> fields)
    {
        for (int i = 0; i < fields.Length; i++)
        {
            if (i > 0) sb.Append(',');
            FieldSpec f = fields[i];
            sb.Append('{');
            sb.Append($"\"cSharpName\":{JsonEscape(f.CSharpName)},");
            sb.Append($"\"wireName\":{JsonEscape(f.WireName)},");
            sb.Append($"\"pythonName\":{JsonEscape(f.PythonName)},");
            sb.Append($"\"type\":{f.Type.ToJson()},");
            sb.Append($"\"hasDefault\":{(f.HasDefault ? "true" : "false")}");
            if (f.DefaultPythonLiteral is not null)
            {
                sb.Append($",\"defaultPythonLiteral\":{JsonEscape(f.DefaultPythonLiteral)}");
            }

            if (f.Summary is not null)
            {
                sb.Append($",\"summary\":{JsonEscape(f.Summary)}");
            }

            sb.Append('}');
        }
    }

    private static SourceLocationSpec? CaptureLocation(ISymbol symbol)
    {
        Location? loc = symbol.Locations.FirstOrDefault(static l => l.IsInSource);
        if (loc is null || loc.SourceTree is null)
        {
            return null;
        }

        FileLinePositionSpan lineSpan = loc.GetLineSpan();
        return new SourceLocationSpec(
            FilePath: lineSpan.Path,
            Start: loc.SourceSpan.Start,
            Length: loc.SourceSpan.Length,
            StartLine: lineSpan.StartLinePosition.Line,
            StartCharacter: lineSpan.StartLinePosition.Character,
            EndLine: lineSpan.EndLinePosition.Line,
            EndCharacter: lineSpan.EndLinePosition.Character);
    }

    private static string? GetConstructorStringArg(AttributeData? attr, int index)
    {
        if (attr is null || index >= attr.ConstructorArguments.Length)
        {
            return null;
        }

        TypedConstant arg = attr.ConstructorArguments[index];
        if (arg.IsNull || arg.Value is not string s || string.IsNullOrWhiteSpace(s))
        {
            return null;
        }

        return s;
    }

    private static ITypeSymbol? GetConstructorTypeArg(AttributeData? attr, int index)
    {
        if (attr is null || index >= attr.ConstructorArguments.Length)
        {
            return null;
        }

        TypedConstant arg = attr.ConstructorArguments[index];
        return arg.Value as ITypeSymbol;
    }

    private static string BuildBaseSchemaName(INamedTypeSymbol sym)
    {
        if (!sym.IsGenericType || sym.TypeArguments.Length == 0)
        {
            return sym.Name;
        }

        string argsPart = string.Join("And", sym.TypeArguments.Select(FormatTypeArgSchemaName));
        return $"{sym.Name}Of{argsPart}";
    }

    private static string FormatTypeArgSchemaName(ITypeSymbol typeArg)
    {
        if (typeArg is INamedTypeSymbol nullableNamed &&
            nullableNamed.OriginalDefinition.SpecialType == SpecialType.System_Nullable_T)
        {
            return FormatTypeArgSchemaName(nullableNamed.TypeArguments[0]) + "Nullable";
        }

        if (typeArg is IArrayTypeSymbol arr)
        {
            return FormatTypeArgSchemaName(arr.ElementType) + "Array";
        }

        switch (typeArg.SpecialType)
        {
            case SpecialType.System_Boolean: return "Bool";
            case SpecialType.System_Byte: return "Byte";
            case SpecialType.System_SByte: return "SByte";
            case SpecialType.System_Int16: return "Int16";
            case SpecialType.System_UInt16: return "UInt16";
            case SpecialType.System_Int32: return "Int32";
            case SpecialType.System_UInt32: return "UInt32";
            case SpecialType.System_Int64: return "Int64";
            case SpecialType.System_UInt64: return "UInt64";
            case SpecialType.System_Single: return "Float";
            case SpecialType.System_Double: return "Double";
            case SpecialType.System_Decimal: return "Decimal";
            case SpecialType.System_String: return "String";
            case SpecialType.System_Object: return "Any";
        }

        if (typeArg is INamedTypeSymbol named)
        {
            return BuildBaseSchemaName(named);
        }

        return SanitizeCSharpIdentifier(typeArg.Name);
    }

    private static EquatableArray<string> BuildQualificationSegments(INamedTypeSymbol sym)
    {
        var segments = new List<string>();
        INamedTypeSymbol? containing = sym.ContainingType;
        while (containing is not null)
        {
            segments.Add(ToPascalSegment(containing.Name));
            containing = containing.ContainingType;
        }

        INamespaceSymbol? ns = sym.ContainingNamespace;
        while (ns is not null && !ns.IsGlobalNamespace)
        {
            segments.Add(ToPascalSegment(ns.Name));
            ns = ns.ContainingNamespace;
        }

        return EquatableArray<string>.From(segments);
    }

    private static string ToPascalSegment(string raw)
    {
        if (string.IsNullOrEmpty(raw))
        {
            return string.Empty;
        }

        var sb = new StringBuilder(raw.Length);
        bool upperNext = true;
        foreach (char c in raw)
        {
            if (char.IsLetterOrDigit(c))
            {
                sb.Append(upperNext ? char.ToUpperInvariant(c) : c);
                upperNext = false;
            }
            else
            {
                upperNext = true;
            }
        }

        return sb.ToString();
    }

    private static string SanitizeCSharpIdentifier(string name)
    {
        if (string.IsNullOrEmpty(name))
        {
            return "Type";
        }

        var sb = new StringBuilder(name.Length);
        foreach (char c in name)
        {
            sb.Append(char.IsLetterOrDigit(c) || c == '_' ? c : '_');
        }

        if (char.IsDigit(sb[0]))
        {
            sb.Insert(0, '_');
        }

        return sb.ToString();
    }

    internal static string SanitizePythonIdentifier(string name, bool avoidSelf = false)
    {
        if (string.IsNullOrEmpty(name))
        {
            return name;
        }

        if (PythonKeywords.Contains(name) || (avoidSelf && name == "self"))
        {
            return name + "_";
        }

        return name;
    }

    internal static string ToSnakeCase(string input)
    {
        if (string.IsNullOrEmpty(input))
        {
            return "app";
        }

        var sb = new StringBuilder(input.Length + 8);
        for (int i = 0; i < input.Length; i++)
        {
            char c = input[i];
            if (c == '.' || c == '-' || c == ' ')
            {
                if (sb.Length > 0 && sb[sb.Length - 1] != '_')
                {
                    sb.Append('_');
                }

                continue;
            }

            if (char.IsUpper(c))
            {
                if (i > 0 && sb.Length > 0 && sb[sb.Length - 1] != '_')
                {
                    bool prevLowerOrDigit = char.IsLower(input[i - 1]) || char.IsDigit(input[i - 1]);
                    bool nextLower = (i + 1 < input.Length) && char.IsLower(input[i + 1]);
                    if (prevLowerOrDigit || nextLower)
                    {
                        sb.Append('_');
                    }
                }

                sb.Append(char.ToLowerInvariant(c));
            }
            else
            {
                sb.Append(c);
            }
        }

        return sb.ToString().Trim('_');
    }

    internal static string ToCamelCase(string input)
    {
        if (string.IsNullOrEmpty(input) || char.IsLower(input[0]))
        {
            return input;
        }

        char[] chars = input.ToCharArray();
        for (int i = 0; i < chars.Length; i++)
        {
            if (i == 1 && !char.IsUpper(chars[i]))
            {
                break;
            }

            bool hasNext = i + 1 < chars.Length;
            if (i > 0 && hasNext && !char.IsUpper(chars[i + 1]))
            {
                if (char.IsSeparator(chars[i + 1]))
                {
                    chars[i] = char.ToLowerInvariant(chars[i]);
                }

                break;
            }

            chars[i] = char.ToLowerInvariant(chars[i]);
        }

        return new string(chars);
    }

    private static (string Namespace, string Action) SplitMethod(string method)
    {
        int dot = method.IndexOf('.');
        if (dot <= 0 || dot >= method.Length - 1)
        {
            return ("core", SanitizePythonIdentifier(ToSnakeCase(method)));
        }

        string ns = SanitizePythonIdentifier(ToSnakeCase(method.Substring(0, dot)));
        string act = SanitizePythonIdentifier(ToSnakeCase(method.Substring(dot + 1)));
        return (ns, act);
    }

    internal static string? ExtractSummary(ISymbol symbol)
    {
        XElement? root = TryGetDocXmlRoot(symbol);
        if (root is null)
        {
            return null;
        }

        XElement? sumEl = root.Descendants("summary").FirstOrDefault();
        return sumEl is null ? null : CleanRenderedDocText(sumEl);
    }

    internal static string? ExtractReturns(ISymbol symbol)
    {
        XElement? root = TryGetDocXmlRoot(symbol);
        if (root is null)
        {
            return null;
        }

        XElement? retEl = root.Descendants("returns").FirstOrDefault();
        return retEl is null ? null : CleanRenderedDocText(retEl);
    }

    internal static Dictionary<string, string> ExtractParamSummaries(ISymbol symbol)
    {
        var result = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        XElement? root = TryGetDocXmlRoot(symbol);
        if (root is null)
        {
            return result;
        }

        foreach (XElement paramEl in root.Descendants("param"))
        {
            string? name = paramEl.Attribute("name")?.Value;
            if (name is null)
            {
                continue;
            }

            string trimmedName = name.Trim();
            if (trimmedName.Length == 0)
            {
                continue;
            }

            string? cleaned = CleanRenderedDocText(paramEl);
            if (cleaned is not null)
            {
                result[trimmedName] = cleaned;
            }
        }

        return result;
    }

    private static string FormatArrayAllocation(string elementType, string lengthExpr)
    {
        int angleDepth = 0;
        for (int i = 0; i < elementType.Length; i++)
        {
            char ch = elementType[i];
            if (ch == '<')
            {
                angleDepth++;
            }
            else if (ch == '>')
            {
                angleDepth--;
            }
            else if (ch == '[' && angleDepth == 0)
            {
                string head = elementType.Substring(0, i);
                string tail = elementType.Substring(i).TrimEnd('?');
                return $"new {head}[{lengthExpr}]{tail}";
            }
        }

        return $"new {elementType}[{lengthExpr}]";
    }

    private static XElement? TryGetDocXmlRoot(ISymbol symbol)
    {
        string? xml = symbol.GetDocumentationCommentXml(expandIncludes: false);
        if (!string.IsNullOrWhiteSpace(xml))
        {
            try
            {
                return XDocument.Parse(xml).Root;
            }
            catch (Exception)
            {
            }
        }

        foreach (SyntaxReference syntaxRef in symbol.DeclaringSyntaxReferences)
        {
            SyntaxNode node = syntaxRef.GetSyntax();
            var sb = new StringBuilder();
            foreach (SyntaxTrivia trivia in node.GetLeadingTrivia())
            {
                if (trivia.IsKind(SyntaxKind.SingleLineDocumentationCommentTrivia) ||
                    (trivia.IsKind(SyntaxKind.SingleLineCommentTrivia) &&
                     trivia.ToFullString().TrimStart().StartsWith("///", StringComparison.Ordinal)))
                {
                    string raw = trivia.ToFullString();
                    foreach (string line in raw.Split('\n'))
                    {
                        string trimmed = line.Trim();
                        while (trimmed.StartsWith("///", StringComparison.Ordinal))
                        {
                            trimmed = trimmed.Substring(3).TrimStart();
                        }

                        if (trimmed.Length > 0)
                        {
                            sb.AppendLine(trimmed);
                        }
                    }
                }
                else if (trivia.IsKind(SyntaxKind.MultiLineDocumentationCommentTrivia) ||
                         (trivia.IsKind(SyntaxKind.MultiLineCommentTrivia) &&
                          trivia.ToFullString().TrimStart().StartsWith("/**", StringComparison.Ordinal)))
                {
                    string raw = trivia.ToFullString().Trim();
                    if (raw.StartsWith("/**", StringComparison.Ordinal))
                    {
                        raw = raw.Substring(3);
                    }

                    if (raw.EndsWith("*/", StringComparison.Ordinal))
                    {
                        raw = raw.Substring(0, raw.Length - 2);
                    }

                    foreach (string line in raw.Split('\n'))
                    {
                        string trimmed = line.Trim();
                        if (trimmed.StartsWith("*", StringComparison.Ordinal))
                        {
                            trimmed = trimmed.Substring(1).TrimStart();
                        }

                        if (trimmed.Length > 0)
                        {
                            sb.AppendLine(trimmed);
                        }
                    }
                }
            }

            if (sb.Length == 0)
            {
                continue;
            }

            try
            {
                return XElement.Parse($"<member>\n{sb}\n</member>");
            }
            catch (Exception)
            {
            }
        }

        return null;
    }

    private static string? CleanRenderedDocText(XElement element)
    {
        var sb = new StringBuilder();
        AppendRenderedDocNodes(element, sb);
        string cleaned = NormalizeWhitespace(sb.ToString());
        return cleaned.Length > 0 ? cleaned : null;
    }

    private static void AppendRenderedDocNodes(XElement element, StringBuilder sb)
    {
        foreach (XNode node in element.Nodes())
        {
            if (node is XText text)
            {
                sb.Append(text.Value);
                continue;
            }

            if (node is not XElement child)
            {
                continue;
            }

            string localName = child.Name.LocalName;
            if (string.Equals(localName, "see", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(localName, "seealso", StringComparison.OrdinalIgnoreCase))
            {
                string? langword = child.Attribute("langword")?.Value;
                if (langword is not null && !string.IsNullOrWhiteSpace(langword))
                {
                    sb.Append(langword.Trim());
                    continue;
                }

                string inner = child.Value.Trim();
                if (inner.Length > 0)
                {
                    sb.Append(inner);
                    continue;
                }

                string? cref = child.Attribute("cref")?.Value;
                if (cref is not null && !string.IsNullOrWhiteSpace(cref))
                {
                    sb.Append(FormatCrefIdentifier(cref));
                }

                continue;
            }

            if (string.Equals(localName, "paramref", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(localName, "typeparamref", StringComparison.OrdinalIgnoreCase))
            {
                string? refName = child.Attribute("name")?.Value;
                if (refName is not null && !string.IsNullOrWhiteSpace(refName))
                {
                    sb.Append(refName.Trim());
                }

                continue;
            }

            if (string.Equals(localName, "c", StringComparison.OrdinalIgnoreCase))
            {
                string code = child.Value.Trim();
                if (code.Length > 0)
                {
                    sb.Append('`').Append(code).Append('`');
                }

                continue;
            }

            AppendRenderedDocNodes(child, sb);
        }
    }

    private static string FormatCrefIdentifier(string cref)
    {
        string text = cref.Trim();
        if (text.Length > 2 && text[1] == ':')
        {
            text = text.Substring(2);
        }

        int parenIdx = text.IndexOf('(');
        if (parenIdx >= 0)
        {
            text = text.Substring(0, parenIdx);
        }

        int curlyIdx = text.IndexOf('{');
        if (curlyIdx >= 0)
        {
            text = text.Substring(0, curlyIdx);
        }

        int backtickIdx = text.IndexOf('`');
        if (backtickIdx >= 0)
        {
            text = text.Substring(0, backtickIdx);
        }

        int lastDot = text.LastIndexOf('.');
        if (lastDot >= 0 && lastDot + 1 < text.Length)
        {
            return text.Substring(lastDot + 1);
        }

        return text;
    }

    private static string NormalizeWhitespace(string text)
    {
        var lines = text
            .Split('\n')
            .Select(static l => l.Trim())
            .Where(static l => l.Length > 0);
        return string.Join(" ", lines);
    }

    private static string FormatConstantInteger(object value) =>
        value is ulong ul
            ? ul.ToString(CultureInfo.InvariantCulture)
            : Convert.ToInt64(value, CultureInfo.InvariantCulture).ToString(CultureInfo.InvariantCulture);

    private static string GetEnumReadMethod(SpecialType underlyingType) => underlyingType switch
    {
        SpecialType.System_Byte => "GetByte()",
        SpecialType.System_SByte => "GetSByte()",
        SpecialType.System_Int16 => "GetInt16()",
        SpecialType.System_UInt16 => "GetUInt16()",
        SpecialType.System_Int32 => "GetInt32()",
        SpecialType.System_UInt32 => "GetUInt32()",
        SpecialType.System_Int64 => "GetInt64()",
        SpecialType.System_UInt64 => "GetUInt64()",
        _ => "GetInt32()",
    };

    internal static string JsonEscape(string value)
    {
        var sb = new StringBuilder(value.Length + 8);
        sb.Append('"');
        foreach (char c in value)
        {
            switch (c)
            {
                case '"':
                    sb.Append("\\\"");
                    break;
                case '\\':
                    sb.Append("\\\\");
                    break;
                case '\n':
                    sb.Append("\\n");
                    break;
                case '\r':
                    sb.Append("\\r");
                    break;
                case '\t':
                    sb.Append("\\t");
                    break;
                default:
                    if (c < ' ')
                    {
                        sb.Append("\\u");
                        sb.Append(((int)c).ToString("x4", CultureInfo.InvariantCulture));
                    }
                    else
                    {
                        sb.Append(c);
                    }

                    break;
            }
        }

        sb.Append('"');
        return sb.ToString();
    }

    private sealed record SourceLocationSpec(
        string FilePath,
        int Start,
        int Length,
        int StartLine,
        int StartCharacter,
        int EndLine,
        int EndCharacter)
    {
        public Location ToLocation() =>
            Location.Create(
                FilePath,
                new TextSpan(Start, Length),
                new LinePositionSpan(
                    new LinePosition(StartLine, StartCharacter),
                    new LinePosition(EndLine, EndCharacter)));
    }

    private sealed record DiagnosticInfoSpec(
        string Id,
        string Message,
        SourceLocationSpec? Location);

    private sealed record PackageConfigSpec(
        string PackageName,
        string EnvPrefix,
        string AppFolderName,
        bool HasExplicitPackageAttribute,
        string AssemblyName);

    private sealed record EnumMemberSpec(string Name, string RawValue, string? Summary = null);

    private sealed record EnumSpec(
        string EnumKey,
        string BaseSchemaName,
        string SchemaName,
        EquatableArray<string> QualificationSegments,
        string? Summary,
        EquatableArray<EnumMemberSpec> Members);

    private sealed record TypeDescSpec(
        string Kind,
        string FullGlobalType,
        string NonNullGlobalType,
        string? ReadMethod,
        string? TargetName,
        string? DtoKey,
        string? EnumKey,
        string? EnumReadMethod,
        bool EnumIsUInt64,
        bool IsValueType,
        bool IsArrayType,
        bool IsJsonElement,
        TypeDescSpec? ElementType,
        bool Nullable,
        bool IsArray,
        string? WireCodec = null,
        string? CollectionFactory = null)
    {
        public static readonly TypeDescSpec Any = new(
            Kind: "any",
            FullGlobalType: "object?",
            NonNullGlobalType: "object",
            ReadMethod: null,
            TargetName: null,
            DtoKey: null,
            EnumKey: null,
            EnumReadMethod: null,
            EnumIsUInt64: false,
            IsValueType: false,
            IsArrayType: false,
            IsJsonElement: false,
            ElementType: null,
            Nullable: false,
            IsArray: false);

        public string ToJson()
        {
            var parts = new List<string>
            {
                $"\"kind\":{JsonEscape(Kind)}",
            };
            if (TargetName is not null)
            {
                parts.Add($"\"targetName\":{JsonEscape(TargetName)}");
            }

            if (ElementType is not null)
            {
                parts.Add($"\"elementType\":{ElementType.ToJson()}");
            }

            parts.Add(Nullable ? "\"nullable\":true" : "\"nullable\":false");
            return "{" + string.Join(",", parts) + "}";
        }
    }

    private sealed record FieldSpec(
        string CSharpName,
        string PropertyName,
        string WireName,
        string PythonName,
        string FieldGlobalType,
        TypeDescSpec Type,
        bool HasDefault,
        string? DefaultCSharpExpr,
        string? DefaultPythonLiteral,
        string? DefaultEnumKey,
        string? DefaultEnumMemberName,
        string? DefaultEnumRawValue,
        string? Summary);

    private sealed record DtoCodecSpec(
        string DtoKey,
        string BaseSchemaName,
        string SchemaName,
        EquatableArray<string> QualificationSegments,
        EquatableArray<string> GenericArgTokens,
        string FullGlobalType,
        bool UsesPrimaryCtor,
        bool SkipCodecBody,
        EquatableArray<FieldSpec> CtorOrderedFields,
        EquatableArray<FieldSpec> SchemaOrderedFields,
        string? Summary,
        bool IncludeInSchemaDtos);

    private sealed record EndpointSpec(
        string Method,
        string Namespace,
        string ActionName,
        string Kind,
        string? Summary,
        string? ReturnSummary,
        string RequestFullGlobalType,
        string RequestDtoKey,
        EquatableArray<FieldSpec> Parameters,
        string? ResponseFullGlobalType,
        TypeDescSpec? ReturnTypeDesc,
        string DeclaringNamespace,
        SourceLocationSpec? Location);

    private sealed record EventSpec(
        string Topic,
        string? Summary,
        string PayloadFullGlobalType,
        TypeDescSpec PayloadDesc,
        string DeclaringNamespace,
        SourceLocationSpec? Location);

    private sealed record CollectedFragment(
        EndpointSpec? Endpoint,
        EventSpec? Event,
        EquatableArray<DtoCodecSpec> Dtos,
        EquatableArray<EnumSpec> Enums,
        EquatableArray<DiagnosticInfoSpec> Diagnostics);

    private sealed record GeneratorInput(
        PackageConfigSpec Package,
        EquatableArray<CollectedFragment> CommandFragments,
        EquatableArray<CollectedFragment> QueryFragments,
        EquatableArray<CollectedFragment> EventFragments);

    private sealed class FragmentBuilder
    {
        private readonly HashSet<string> _visitingDtos = new(StringComparer.Ordinal);
        private readonly Dictionary<string, EnumSpec> _enums = new(StringComparer.Ordinal);
        private readonly List<DiagnosticInfoSpec> _diagnostics = new();

        public Dictionary<string, DtoCodecSpec> Dtos { get; } = new(StringComparer.Ordinal);

        public void AddDiagnostic(string id, string message, SourceLocationSpec? location) =>
            _diagnostics.Add(new DiagnosticInfoSpec(id, message, location));

        public CollectedFragment Build(EndpointSpec? endpoint, EventSpec? eventSpec) =>
            new(
                Endpoint: endpoint,
                Event: eventSpec,
                Dtos: EquatableArray<DtoCodecSpec>.From(Dtos.Values.OrderBy(static d => d.DtoKey, StringComparer.Ordinal)),
                Enums: EquatableArray<EnumSpec>.From(_enums.Values.OrderBy(static e => e.EnumKey, StringComparer.Ordinal)),
                Diagnostics: EquatableArray<DiagnosticInfoSpec>.From(_diagnostics));

        public string EnsureDtoCodec(
            INamedTypeSymbol dtoSym,
            bool includeInSchemaDtos,
            bool requireDeserialization = true)
        {
            string key = dtoSym.ToDisplayString(NonNullGlobalTypeFormat);
            if (Dtos.TryGetValue(key, out DtoCodecSpec? existing))
            {
                if (includeInSchemaDtos && !existing.IncludeInSchemaDtos)
                {
                    Dtos[key] = existing with { IncludeInSchemaDtos = true };
                }

                return key;
            }

            string baseSchemaName = dtoSym.IsGenericType && dtoSym.TypeArguments.Length > 0
                ? dtoSym.Name
                : BuildBaseSchemaName(dtoSym);
            EquatableArray<string> genericArgTokens = dtoSym.IsGenericType && dtoSym.TypeArguments.Length > 0
                ? EquatableArray<string>.From(dtoSym.TypeArguments.Select(FormatGenericArgToken))
                : EquatableArray<string>.Empty;
            EquatableArray<string> qualifiers = BuildQualificationSegments(dtoSym);
            string? summary = ExtractSummary(dtoSym);

            if (dtoSym.IsAbstract || dtoSym.TypeKind == TypeKind.Interface)
            {
                AddDiagnostic(
                    "VIVGEN004",
                    $"Vivarium DTO '{dtoSym.ToDisplayString()}' cannot be abstract or an interface.",
                    CaptureLocation(dtoSym));
                Dtos[key] = new DtoCodecSpec(
                    DtoKey: key,
                    BaseSchemaName: baseSchemaName,
                    SchemaName: baseSchemaName,
                    QualificationSegments: qualifiers,
                    GenericArgTokens: genericArgTokens,
                    FullGlobalType: key,
                    UsesPrimaryCtor: true,
                    SkipCodecBody: true,
                    CtorOrderedFields: EquatableArray<FieldSpec>.Empty,
                    SchemaOrderedFields: EquatableArray<FieldSpec>.Empty,
                    Summary: summary,
                    IncludeInSchemaDtos: includeInSchemaDtos);
                return key;
            }

            var placeholder = new DtoCodecSpec(
                DtoKey: key,
                BaseSchemaName: baseSchemaName,
                SchemaName: baseSchemaName,
                QualificationSegments: qualifiers,
                GenericArgTokens: genericArgTokens,
                FullGlobalType: key,
                UsesPrimaryCtor: true,
                SkipCodecBody: false,
                CtorOrderedFields: EquatableArray<FieldSpec>.Empty,
                SchemaOrderedFields: EquatableArray<FieldSpec>.Empty,
                Summary: summary,
                IncludeInSchemaDtos: includeInSchemaDtos);
            Dtos[key] = placeholder;

            if (!_visitingDtos.Add(key))
            {
                return key;
            }

            (bool usesCtor, bool skipCodec, EquatableArray<FieldSpec> ctorFields, EquatableArray<FieldSpec> schemaFields) =
                ExtractFields(dtoSym, requireDeserialization);
            _visitingDtos.Remove(key);

            bool finalInclude = Dtos[key].IncludeInSchemaDtos || includeInSchemaDtos;
            Dtos[key] = new DtoCodecSpec(
                DtoKey: key,
                BaseSchemaName: baseSchemaName,
                SchemaName: baseSchemaName,
                QualificationSegments: qualifiers,
                GenericArgTokens: genericArgTokens,
                FullGlobalType: key,
                UsesPrimaryCtor: usesCtor,
                SkipCodecBody: skipCodec,
                CtorOrderedFields: ctorFields,
                SchemaOrderedFields: schemaFields,
                Summary: summary,
                IncludeInSchemaDtos: finalInclude);
            return key;
        }

        private static string FormatGenericArgToken(ITypeSymbol typeArg)
        {
            if (typeArg is INamedTypeSymbol nullableNamed &&
                nullableNamed.OriginalDefinition.SpecialType == SpecialType.System_Nullable_T)
            {
                return "Nullable:" + FormatGenericArgToken(nullableNamed.TypeArguments[0]);
            }

            if (typeArg is IArrayTypeSymbol arr)
            {
                return "Array:" + FormatGenericArgToken(arr.ElementType);
            }

            switch (typeArg.SpecialType)
            {
                case SpecialType.System_Boolean: return "Bool";
                case SpecialType.System_Byte: return "Byte";
                case SpecialType.System_SByte: return "SByte";
                case SpecialType.System_Int16: return "Int16";
                case SpecialType.System_UInt16: return "UInt16";
                case SpecialType.System_Int32: return "Int32";
                case SpecialType.System_UInt32: return "UInt32";
                case SpecialType.System_Int64: return "Int64";
                case SpecialType.System_UInt64: return "UInt64";
                case SpecialType.System_Single: return "Float";
                case SpecialType.System_Double: return "Double";
                case SpecialType.System_Decimal: return "Decimal";
                case SpecialType.System_String: return "String";
                case SpecialType.System_Object: return "Any";
            }

            if (typeArg.TypeKind == TypeKind.Enum && typeArg is INamedTypeSymbol enSym)
            {
                return $"E:{enSym.ToDisplayString(NonNullGlobalTypeFormat)}|{enSym.Name}";
            }

            if (typeArg is INamedTypeSymbol named)
            {
                string fullName = named.ToDisplayString();
                if (fullName == TensorRefFullName) return "TensorRef";
                if (fullName == JsonElementFullName) return "Any";
                if (TryGetBclWireCodec(fullName, out _, out string bclToken)) return bclToken;

                if (named.IsGenericType)
                {
                    string defName = named.ConstructedFrom.ToDisplayString();
                    string? dictPrefix = GetSupportedDictionaryTokenPrefix(defName);
                    if (dictPrefix is not null)
                    {
                        return $"Dict:{FormatGenericArgToken(named.TypeArguments[0])},{FormatGenericArgToken(named.TypeArguments[1])}";
                    }

                    string? listPrefix = GetSupportedCollectionTokenPrefix(defName);
                    if (listPrefix is not null)
                    {
                        return $"{listPrefix}:{FormatGenericArgToken(named.TypeArguments[0])}";
                    }
                }

                if (named.TypeKind is TypeKind.Class or TypeKind.Struct)
                {
                    return $"D:{named.ToDisplayString(NonNullGlobalTypeFormat)}|{BuildBaseSchemaName(named)}";
                }
            }

            return FormatTypeArgSchemaName(typeArg);
        }

        private static bool TryGetBclWireCodec(string fullName, out string wireCodec, out string schemaToken)
        {
            switch (fullName)
            {
                case "System.Guid":
                    wireCodec = "guid";
                    schemaToken = "Guid";
                    return true;
                case "System.DateTime":
                    wireCodec = "datetime";
                    schemaToken = "DateTime";
                    return true;
                case "System.DateTimeOffset":
                    wireCodec = "datetime_offset";
                    schemaToken = "DateTimeOffset";
                    return true;
                case "System.TimeSpan":
                    wireCodec = "timespan";
                    schemaToken = "TimeSpan";
                    return true;
                case "System.DateOnly":
                    wireCodec = "dateonly";
                    schemaToken = "DateOnly";
                    return true;
                case "System.TimeOnly":
                    wireCodec = "timeonly";
                    schemaToken = "TimeOnly";
                    return true;
                case "System.Uri":
                    wireCodec = "uri";
                    schemaToken = "Uri";
                    return true;
                default:
                    wireCodec = string.Empty;
                    schemaToken = string.Empty;
                    return false;
            }
        }

        private static string? GetSupportedDictionaryFactory(string constructedFromFullName) => constructedFromFullName switch
        {
            "System.Collections.Generic.Dictionary<TKey, TValue>" or
            "System.Collections.Generic.IDictionary<TKey, TValue>" or
            "System.Collections.Generic.IReadOnlyDictionary<TKey, TValue>" => "dict",
            "System.Collections.Generic.SortedDictionary<TKey, TValue>" => "sorteddict",
            "System.Collections.Concurrent.ConcurrentDictionary<TKey, TValue>" => "concurrentdict",
            "System.Collections.ObjectModel.ReadOnlyDictionary<TKey, TValue>" => "readonlydict",
            "System.Collections.Immutable.ImmutableDictionary<TKey, TValue>" or
            "System.Collections.Immutable.IImmutableDictionary<TKey, TValue>" => "immutabledict",
            _ => null,
        };

        private static string? GetSupportedDictionaryTokenPrefix(string constructedFromFullName) =>
            GetSupportedDictionaryFactory(constructedFromFullName) is not null ? "Dict" : null;

        private static string? GetSupportedCollectionFactory(string constructedFromFullName) => constructedFromFullName switch
        {
            "System.Collections.Generic.List<T>" or
            "System.Collections.Generic.IList<T>" or
            "System.Collections.Generic.ICollection<T>" or
            "System.Collections.Generic.IReadOnlyList<T>" or
            "System.Collections.Generic.IReadOnlyCollection<T>" or
            "System.Collections.Generic.IEnumerable<T>" => "list",
            "System.Collections.Generic.HashSet<T>" or
            "System.Collections.Generic.ISet<T>" or
            "System.Collections.Generic.IReadOnlySet<T>" => "hashset",
            "System.Collections.Generic.SortedSet<T>" => "sortedset",
            "System.Collections.Generic.Queue<T>" => "queue",
            "System.Collections.ObjectModel.Collection<T>" => "collection",
            "System.Collections.ObjectModel.ReadOnlyCollection<T>" => "readonlycollection",
            "System.Collections.Immutable.ImmutableArray<T>" => "immutablearray",
            "System.Collections.Immutable.ImmutableList<T>" or
            "System.Collections.Immutable.IImmutableList<T>" => "immutablelist",
            "System.Collections.Immutable.ImmutableHashSet<T>" or
            "System.Collections.Immutable.IImmutableSet<T>" => "immutablehashset",
            _ => null,
        };

        private static string? GetSupportedCollectionTokenPrefix(string constructedFromFullName) => GetSupportedCollectionFactory(constructedFromFullName) switch
        {
            "list" => "List",
            "hashset" => "Set",
            "sortedset" => "SortedSet",
            "queue" => "Queue",
            "collection" => "Collection",
            "readonlycollection" => "ReadOnlyCollection",
            "immutablearray" => "ImmutableArray",
            "immutablelist" => "ImmutableList",
            "immutablehashset" => "ImmutableHashSet",
            _ => null,
        };

        private static bool IsUnsupportedSystemType(INamedTypeSymbol named)
        {
            string ns = named.ContainingNamespace?.ToDisplayString() ?? string.Empty;
            return ns == "System" ||
                   ns.StartsWith("System.", StringComparison.Ordinal) ||
                   ns == "Microsoft" ||
                   ns.StartsWith("Microsoft.", StringComparison.Ordinal);
        }

        private (bool UsesCtor, bool SkipCodec, EquatableArray<FieldSpec> CtorOrdered, EquatableArray<FieldSpec> SchemaOrdered)
            ExtractFields(INamedTypeSymbol typeSym, bool requireDeserialization)
        {
            // Walk BaseType chain from base-most to derived-most so inherited properties are collected.
            var hierarchy = new List<INamedTypeSymbol>();
            INamedTypeSymbol? cur = typeSym;
            while (cur is not null &&
                   cur.SpecialType != SpecialType.System_Object &&
                   cur.SpecialType != SpecialType.System_ValueType)
            {
                hierarchy.Add(cur);
                cur = cur.BaseType;
            }

            hierarchy.Reverse();

            var propLookup = new Dictionary<string, IPropertySymbol>(StringComparer.OrdinalIgnoreCase);
            foreach (INamedTypeSymbol layer in hierarchy)
            {
                foreach (ISymbol mem in layer.GetMembers())
                {
                    if (mem is IPropertySymbol p &&
                        !p.IsStatic &&
                        !p.IsIndexer &&
                        p.DeclaredAccessibility == Accessibility.Public &&
                        p.Name != "EqualityContract")
                    {
                        propLookup[p.Name] = p;
                    }
                }
            }

            IMethodSymbol? primaryCtor = typeSym.InstanceConstructors
                .Where(static c => c.DeclaredAccessibility == Accessibility.Public && c.Parameters.Length > 0)
                .OrderByDescending(static c => c.Parameters.Length)
                .FirstOrDefault(c =>
                    !(typeSym.IsRecord &&
                      c.Parameters.Length == 1 &&
                      SymbolEqualityComparer.Default.Equals(c.Parameters[0].Type, typeSym)));

            bool hasParameterless = typeSym.TypeKind == TypeKind.Struct ||
                                    typeSym.InstanceConstructors.Any(static c =>
                                        c.DeclaredAccessibility == Accessibility.Public && c.Parameters.Length == 0);

            if (primaryCtor is null && !hasParameterless && requireDeserialization)
            {
                AddDiagnostic(
                    "VIVGEN004",
                    $"Vivarium DTO '{typeSym.ToDisplayString()}' must declare a public constructor.",
                    CaptureLocation(typeSym));
                return (true, true, EquatableArray<FieldSpec>.Empty, EquatableArray<FieldSpec>.Empty);
            }

            var ctorOrdered = new List<FieldSpec>();
            if (primaryCtor is not null)
            {
                Dictionary<string, string> paramSummaries = ExtractParamSummaries(typeSym);
                var reqFields = new List<FieldSpec>();
                var defFields = new List<FieldSpec>();
                bool hasMissingProp = false;

                foreach (IParameterSymbol param in primaryCtor.Parameters)
                {
                    SourceLocationSpec? usageLoc = CaptureLocation(param) ?? CaptureLocation(typeSym);
                    bool isNullable = param.NullableAnnotation == NullableAnnotation.Annotated ||
                                      IsNullableValueType(param.Type);
                    TypeDescSpec tdesc = InspectType(param.Type, isNullable, includeDtosInSchema: true, usageLocation: usageLoc);

                    bool hasDefault = param.HasExplicitDefaultValue;
                    string? csDefault = hasDefault ? FormatCSharpDefaultLiteral(param.ExplicitDefaultValue, param.Type, isNullable) : null;
                    (string? pyDefault, string? defEnumKey, string? defEnumMember, string? defEnumRaw) =
                        hasDefault ? FormatPythonDefaultLiteral(param.ExplicitDefaultValue, param.Type, isNullable) : (null, null, null, null);
                    if (hasDefault && (csDefault is null || pyDefault is null))
                    {
                        hasDefault = false;
                    }

                    string propName;
                    IPropertySymbol? matchedProp = null;
                    if (propLookup.TryGetValue(param.Name, out IPropertySymbol? lookupProp) &&
                        lookupProp.GetMethod is { DeclaredAccessibility: Accessibility.Public })
                    {
                        matchedProp = lookupProp;
                        propName = lookupProp.Name;
                    }
                    else
                    {
                        hasMissingProp = true;
                        AddDiagnostic(
                            "VIVGEN004",
                            $"Constructor parameter '{param.Name}' on DTO '{typeSym.ToDisplayString()}' has no matching public readable property.",
                            CaptureLocation(typeSym));
                        propName = param.Name;
                    }

                    string? fieldSummary = paramSummaries.TryGetValue(param.Name, out string? pSum)
                        ? pSum
                        : (matchedProp is not null ? ExtractSummary(matchedProp) : null) ?? ExtractSummary(param);

                    var fm = new FieldSpec(
                        CSharpName: param.Name,
                        PropertyName: propName,
                        WireName: ToCamelCase(param.Name),
                        PythonName: SanitizePythonIdentifier(ToSnakeCase(param.Name), avoidSelf: true),
                        FieldGlobalType: param.Type.ToDisplayString(GlobalTypeFormat),
                        Type: tdesc,
                        HasDefault: hasDefault,
                        DefaultCSharpExpr: csDefault,
                        DefaultPythonLiteral: pyDefault,
                        DefaultEnumKey: defEnumKey,
                        DefaultEnumMemberName: defEnumMember,
                        DefaultEnumRawValue: defEnumRaw,
                        Summary: fieldSummary);

                    ctorOrdered.Add(fm);
                    if (fm.HasDefault)
                    {
                        defFields.Add(fm);
                    }
                    else
                    {
                        reqFields.Add(fm);
                    }
                }

                var schemaOrdered = new List<FieldSpec>(reqFields.Count + defFields.Count);
                schemaOrdered.AddRange(reqFields);
                schemaOrdered.AddRange(defFields);
                return (true, hasMissingProp, EquatableArray<FieldSpec>.From(ctorOrdered), EquatableArray<FieldSpec>.From(schemaOrdered));
            }

            var propReq = new List<FieldSpec>();
            var propDef = new List<FieldSpec>();
            foreach (IPropertySymbol prop in propLookup.Values)
            {
                if (prop.GetMethod is not { DeclaredAccessibility: Accessibility.Public } ||
                    (hasParameterless && prop.SetMethod is not { DeclaredAccessibility: Accessibility.Public }))
                {
                    continue;
                }

                bool isNullable = prop.NullableAnnotation == NullableAnnotation.Annotated ||
                                  IsNullableValueType(prop.Type);
                SourceLocationSpec? usageLoc = CaptureLocation(prop) ?? CaptureLocation(typeSym);
                TypeDescSpec tdesc = InspectType(prop.Type, isNullable, includeDtosInSchema: true, usageLocation: usageLoc);
                var fm = new FieldSpec(
                    CSharpName: prop.Name,
                    PropertyName: prop.Name,
                    WireName: ToCamelCase(prop.Name),
                    PythonName: SanitizePythonIdentifier(ToSnakeCase(prop.Name), avoidSelf: true),
                    FieldGlobalType: prop.Type.ToDisplayString(GlobalTypeFormat),
                    Type: tdesc,
                    HasDefault: isNullable,
                    DefaultCSharpExpr: isNullable ? "default" : null,
                    DefaultPythonLiteral: isNullable ? "None" : null,
                    DefaultEnumKey: null,
                    DefaultEnumMemberName: null,
                    DefaultEnumRawValue: null,
                    Summary: ExtractSummary(prop));
                ctorOrdered.Add(fm);
                if (fm.HasDefault)
                {
                    propDef.Add(fm);
                }
                else
                {
                    propReq.Add(fm);
                }
            }

            var propSchema = new List<FieldSpec>(propReq.Count + propDef.Count);
            propSchema.AddRange(propReq);
            propSchema.AddRange(propDef);
            return (ctorOrdered.Count == 0, false, EquatableArray<FieldSpec>.From(ctorOrdered), EquatableArray<FieldSpec>.From(propSchema));
        }

        public TypeDescSpec InspectType(
            ITypeSymbol rawType,
            bool isNullableAnnotation,
            bool includeDtosInSchema,
            SourceLocationSpec? usageLocation = null)
        {
            bool nullable = isNullableAnnotation;
            ITypeSymbol type = rawType;

            if (type is INamedTypeSymbol namedNullable &&
                namedNullable.OriginalDefinition.SpecialType == SpecialType.System_Nullable_T)
            {
                nullable = true;
                type = namedNullable.TypeArguments[0];
            }

            string fullGlobal = rawType.ToDisplayString(GlobalTypeFormat);
            string nonNullGlobal = StripNullable(rawType).ToDisplayString(NonNullGlobalTypeFormat);
            bool isValueType = rawType.IsValueType;

            string? readMethod = type.SpecialType switch
            {
                SpecialType.System_Boolean => "GetBoolean()",
                SpecialType.System_Byte => "GetByte()",
                SpecialType.System_SByte => "GetSByte()",
                SpecialType.System_Int16 => "GetInt16()",
                SpecialType.System_UInt16 => "GetUInt16()",
                SpecialType.System_Int32 => "GetInt32()",
                SpecialType.System_UInt32 => "GetUInt32()",
                SpecialType.System_Int64 => "GetInt64()",
                SpecialType.System_UInt64 => "GetUInt64()",
                SpecialType.System_Single => "GetSingle()",
                SpecialType.System_Double => "GetDouble()",
                SpecialType.System_Decimal => "GetDecimal()",
                SpecialType.System_String => "GetString()!",
                _ => null,
            };

            switch (type.SpecialType)
            {
                case SpecialType.System_Boolean:
                    return new TypeDescSpec("bool", fullGlobal, nonNullGlobal, readMethod, null, null, null, null, false, isValueType, false, false, null, nullable, false);
                case SpecialType.System_Byte:
                case SpecialType.System_SByte:
                case SpecialType.System_Int16:
                case SpecialType.System_UInt16:
                case SpecialType.System_Int32:
                case SpecialType.System_UInt32:
                case SpecialType.System_Int64:
                case SpecialType.System_UInt64:
                    return new TypeDescSpec("int", fullGlobal, nonNullGlobal, readMethod, null, null, null, null, false, isValueType, false, false, null, nullable, false);
                case SpecialType.System_Single:
                case SpecialType.System_Double:
                case SpecialType.System_Decimal:
                    return new TypeDescSpec("float", fullGlobal, nonNullGlobal, readMethod, null, null, null, null, false, isValueType, false, false, null, nullable, false);
                case SpecialType.System_String:
                    return new TypeDescSpec("str", fullGlobal, nonNullGlobal, readMethod, null, null, null, null, false, isValueType, false, false, null, nullable, false);
                case SpecialType.System_Object:
                    return new TypeDescSpec("any", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, false, null, nullable, false);
            }

            string fullName = type.ToDisplayString();
            if (fullName == TensorRefFullName)
            {
                return new TypeDescSpec("tensor_ref", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, false, null, nullable, false);
            }

            if (fullName == JsonElementFullName)
            {
                return new TypeDescSpec("any", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, true, null, nullable, false);
            }

            if (TryGetBclWireCodec(fullName, out string wireCodec, out _))
            {
                return new TypeDescSpec("str", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, false, null, nullable, false, WireCodec: wireCodec);
            }

            if (type.TypeKind == TypeKind.Enum && type is INamedTypeSymbol enumSym)
            {
                string enumKey = RegisterEnum(enumSym);
                SpecialType underlying = enumSym.EnumUnderlyingType?.SpecialType ?? SpecialType.System_Int32;
                return new TypeDescSpec(
                    Kind: "enum",
                    FullGlobalType: fullGlobal,
                    NonNullGlobalType: nonNullGlobal,
                    ReadMethod: null,
                    TargetName: enumSym.Name,
                    DtoKey: null,
                    EnumKey: enumKey,
                    EnumReadMethod: GetEnumReadMethod(underlying),
                    EnumIsUInt64: underlying == SpecialType.System_UInt64,
                    IsValueType: isValueType,
                    IsArrayType: false,
                    IsJsonElement: false,
                    ElementType: null,
                    Nullable: nullable,
                    IsArray: false);
            }

            if (type is IArrayTypeSymbol arraySym)
            {
                if (arraySym.Rank != 1)
                {
                    AddDiagnostic(
                        "VIVGEN004",
                        $"Multi-dimensional array type '{rawType.ToDisplayString()}' is not supported. Use a 1D array or nested collections.",
                        usageLocation);
                    return UnsupportedType(fullGlobal, nonNullGlobal, isValueType, nullable);
                }

                bool elemNull = arraySym.ElementNullableAnnotation == NullableAnnotation.Annotated ||
                                IsNullableValueType(arraySym.ElementType);
                TypeDescSpec elemDesc = InspectType(arraySym.ElementType, elemNull, includeDtosInSchema, usageLocation);
                return new TypeDescSpec("array", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, true, false, elemDesc, nullable, true, CollectionFactory: "array");
            }

            if (type is INamedTypeSymbol named)
            {
                string constructedFrom = named.IsGenericType ? named.ConstructedFrom.ToDisplayString() : fullName;

                INamedTypeSymbol? dictIface = named.AllInterfaces
                    .Concat(new[] { named })
                    .FirstOrDefault(static i =>
                        i.IsGenericType &&
                        (i.ConstructedFrom.ToDisplayString() == "System.Collections.Generic.IDictionary<TKey, TValue>" ||
                         i.ConstructedFrom.ToDisplayString() == "System.Collections.Generic.IReadOnlyDictionary<TKey, TValue>"));
                bool hasNonGenericDict = named.AllInterfaces
                    .Concat(new[] { named })
                    .Any(static i => i.ToDisplayString() == "System.Collections.IDictionary");
                if (dictIface is not null)
                {
                    if (dictIface.TypeArguments[0].SpecialType != SpecialType.System_String)
                    {
                        AddDiagnostic(
                            "VIVGEN004",
                            $"Dictionary type '{rawType.ToDisplayString()}' must use 'string' keys.",
                            usageLocation);
                        return UnsupportedType(fullGlobal, nonNullGlobal, isValueType, nullable);
                    }

                    string? dictFactory = GetSupportedDictionaryFactory(constructedFrom);
                    if (dictFactory is null)
                    {
                        AddDiagnostic(
                            "VIVGEN004",
                            $"Dictionary type '{rawType.ToDisplayString()}' is not supported. Use Dictionary<string, V>, IDictionary<string, V>, IReadOnlyDictionary<string, V>, SortedDictionary<string, V>, ConcurrentDictionary<string, V>, ReadOnlyDictionary<string, V>, or ImmutableDictionary<string, V>.",
                            usageLocation);
                        return UnsupportedType(fullGlobal, nonNullGlobal, isValueType, nullable);
                    }

                    ITypeSymbol valSym = dictIface.TypeArguments[1];
                    bool valNull = dictIface.TypeArgumentNullableAnnotations[1] == NullableAnnotation.Annotated ||
                                   IsNullableValueType(valSym);
                    TypeDescSpec valDesc = InspectType(valSym, valNull, includeDtosInSchema, usageLocation);
                    return new TypeDescSpec("dict", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, false, valDesc, nullable, false, CollectionFactory: dictFactory);
                }

                if (hasNonGenericDict)
                {
                    AddDiagnostic(
                        "VIVGEN004",
                        $"Non-generic dictionary type '{rawType.ToDisplayString()}' is not supported. Use Dictionary<string, V>.",
                        usageLocation);
                    return UnsupportedType(fullGlobal, nonNullGlobal, isValueType, nullable);
                }

                INamedTypeSymbol? enumIface = named.AllInterfaces
                    .Concat(new[] { named })
                    .FirstOrDefault(static i =>
                        i.IsGenericType &&
                        i.ConstructedFrom.SpecialType == SpecialType.System_Collections_Generic_IEnumerable_T);
                bool hasNonGenericEnum = named.AllInterfaces
                    .Concat(new[] { named })
                    .Any(static i => i.SpecialType == SpecialType.System_Collections_IEnumerable);
                if (enumIface is not null)
                {
                    string? collectionFactory = GetSupportedCollectionFactory(constructedFrom);
                    if (collectionFactory is null)
                    {
                        AddDiagnostic(
                            "VIVGEN004",
                            $"Collection type '{rawType.ToDisplayString()}' is not supported. Use T[], List<T>, IList<T>, ICollection<T>, IReadOnlyList<T>, IReadOnlyCollection<T>, IEnumerable<T>, HashSet<T>, SortedSet<T>, Queue<T>, Collection<T>, ReadOnlyCollection<T>, ImmutableArray<T>, ImmutableList<T>, or ImmutableHashSet<T>.",
                            usageLocation);
                        return UnsupportedType(fullGlobal, nonNullGlobal, isValueType, nullable);
                    }

                    ITypeSymbol elemSym = enumIface.TypeArguments[0];
                    bool elemNull = enumIface.TypeArgumentNullableAnnotations[0] == NullableAnnotation.Annotated ||
                                    IsNullableValueType(elemSym);
                    TypeDescSpec elemDesc = InspectType(elemSym, elemNull, includeDtosInSchema, usageLocation);
                    return new TypeDescSpec("array", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, false, elemDesc, nullable, false, CollectionFactory: collectionFactory);
                }

                if (hasNonGenericEnum)
                {
                    AddDiagnostic(
                        "VIVGEN004",
                        $"Non-generic collection type '{rawType.ToDisplayString()}' is not supported. Use a supported generic collection such as List<T> or T[].",
                        usageLocation);
                    return UnsupportedType(fullGlobal, nonNullGlobal, isValueType, nullable);
                }

                if (named.TypeKind is TypeKind.Class or TypeKind.Struct)
                {
                    if (IsUnsupportedSystemType(named))
                    {
                        AddDiagnostic(
                            "VIVGEN004",
                            $"Built-in type '{rawType.ToDisplayString()}' is not supported in Vivarium contracts.",
                            usageLocation);
                        return UnsupportedType(fullGlobal, nonNullGlobal, isValueType, nullable);
                    }

                    string dtoKey = EnsureDtoCodec(named, includeInSchemaDtos: includeDtosInSchema);
                    return new TypeDescSpec("dto", fullGlobal, nonNullGlobal, null, BuildBaseSchemaName(named), dtoKey, null, null, false, isValueType, false, false, null, nullable, false);
                }
            }

            return new TypeDescSpec("any", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, false, null, nullable, false);
        }

        private static TypeDescSpec UnsupportedType(string fullGlobal, string nonNullGlobal, bool isValueType, bool nullable) =>
            new("unsupported", fullGlobal, nonNullGlobal, null, null, null, null, null, false, isValueType, false, false, null, nullable, false);

        private string RegisterEnum(INamedTypeSymbol enumSym)
        {
            string key = enumSym.ToDisplayString(NonNullGlobalTypeFormat);
            if (_enums.ContainsKey(key))
            {
                return key;
            }

            var members = new List<EnumMemberSpec>();
            foreach (ISymbol mem in enumSym.GetMembers())
            {
                if (mem is IFieldSymbol fld && fld.HasConstantValue && fld.ConstantValue is not null)
                {
                    members.Add(new EnumMemberSpec(fld.Name, FormatConstantInteger(fld.ConstantValue), ExtractSummary(fld)));
                }
            }

            _enums[key] = new EnumSpec(
                EnumKey: key,
                BaseSchemaName: enumSym.Name,
                SchemaName: enumSym.Name,
                QualificationSegments: BuildQualificationSegments(enumSym),
                Summary: ExtractSummary(enumSym),
                Members: EquatableArray<EnumMemberSpec>.From(members));
            return key;
        }

        private static ITypeSymbol StripNullable(ITypeSymbol sym)
        {
            if (sym is INamedTypeSymbol named &&
                named.OriginalDefinition.SpecialType == SpecialType.System_Nullable_T)
            {
                return named.TypeArguments[0];
            }

            return sym.WithNullableAnnotation(NullableAnnotation.NotAnnotated);
        }

        private static bool IsNullableValueType(ITypeSymbol sym) =>
            sym is INamedTypeSymbol named &&
            named.OriginalDefinition.SpecialType == SpecialType.System_Nullable_T;

        private static string? FormatCSharpDefaultLiteral(object? value, ITypeSymbol type, bool isNullable)
        {
            if (value is null)
            {
                return isNullable || !type.IsValueType
                    ? "default"
                    : TryGetBclWireCodec(type.ToDisplayString(), out _, out _) ? "default" : null;
            }

            ITypeSymbol unwrapped = StripNullable(type);
            if (unwrapped.TypeKind == TypeKind.Enum)
            {
                string rawInt = FormatConstantInteger(value);
                return $"({unwrapped.ToDisplayString(NonNullGlobalTypeFormat)})({rawInt})";
            }

            return value switch
            {
                bool b => b ? "true" : "false",
                string s => SymbolDisplay.FormatLiteral(s, quote: true),
                float f => f.ToString("R", CultureInfo.InvariantCulture) + "f",
                double d => d.ToString("R", CultureInfo.InvariantCulture) + "d",
                decimal m => m.ToString(CultureInfo.InvariantCulture) + "m",
                long l => l.ToString(CultureInfo.InvariantCulture) + "L",
                ulong ul => ul.ToString(CultureInfo.InvariantCulture) + "UL",
                uint ui => ui.ToString(CultureInfo.InvariantCulture) + "U",
                sbyte or byte or short or ushort or int =>
                    $"({unwrapped.ToDisplayString(NonNullGlobalTypeFormat)}){Convert.ToString(value, CultureInfo.InvariantCulture)}",
                _ => null,
            };
        }

        private static (string? Literal, string? EnumKey, string? EnumMember, string? EnumRaw)
            FormatPythonDefaultLiteral(object? value, ITypeSymbol type, bool isNullable)
        {
            if (value is null)
            {
                if (isNullable || !type.IsValueType)
                {
                    return ("None", null, null, null);
                }

                string? bclDefault = type.ToDisplayString() switch
                {
                    "System.Guid" => "\"00000000-0000-0000-0000-000000000000\"",
                    "System.TimeSpan" => "\"00:00:00\"",
                    "System.DateOnly" => "\"0001-01-01\"",
                    "System.TimeOnly" => "\"00:00:00\"",
                    "System.DateTime" => "\"0001-01-01T00:00:00\"",
                    "System.DateTimeOffset" => "\"0001-01-01T00:00:00+00:00\"",
                    _ => null,
                };
                return (bclDefault, null, null, null);
            }

            ITypeSymbol unwrapped = StripNullable(type);
            if (unwrapped.TypeKind == TypeKind.Enum && unwrapped is INamedTypeSymbol enumNamed)
            {
                string enumKey = enumNamed.ToDisplayString(NonNullGlobalTypeFormat);
                string rawInt = FormatConstantInteger(value);
                foreach (ISymbol mem in enumNamed.GetMembers())
                {
                    if (mem is IFieldSymbol fld && fld.HasConstantValue && fld.ConstantValue is not null &&
                        FormatConstantInteger(fld.ConstantValue) == rawInt)
                    {
                        return ($"{enumNamed.Name}.{fld.Name}", enumKey, fld.Name, rawInt);
                    }
                }

                return ($"{enumNamed.Name}({rawInt})", enumKey, null, rawInt);
            }

            string? lit = value switch
            {
                bool b => b ? "True" : "False",
                string s => JsonEscape(s),
                float f => f.ToString("R", CultureInfo.InvariantCulture),
                double d => d.ToString("R", CultureInfo.InvariantCulture),
                decimal m => m.ToString(CultureInfo.InvariantCulture),
                sbyte or byte or short or ushort or int or uint or long or ulong =>
                    Convert.ToString(value, CultureInfo.InvariantCulture),
                _ => null,
            };
            return (lit, null, null, null);
        }
    }
}
