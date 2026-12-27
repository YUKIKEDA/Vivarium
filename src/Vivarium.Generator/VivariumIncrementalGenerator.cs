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
        string? method = GetConstructorStringArg(attr, 0);
        ITypeSymbol? responseType = GetConstructorTypeArg(attr, 1);
        if (string.IsNullOrWhiteSpace(method))
        {
            return null;
        }

        if (isQuery && responseType is null)
        {
            return null;
        }

        var builder = new FragmentBuilder();
        (string ns, string action) = SplitMethod(method!);
        string reqKey = builder.EnsureDtoCodec(sym, includeInSchemaDtos: false);
        DtoCodecSpec reqCodec = builder.Dtos[reqKey];
        string? summary = ExtractSummary(sym);

        TypeDescSpec? retDesc = null;
        string? responseGlobal = null;
        if (responseType is not null && responseType.SpecialType != SpecialType.System_Void)
        {
            retDesc = builder.InspectType(
                responseType,
                isNullableAnnotation: responseType.NullableAnnotation == NullableAnnotation.Annotated,
                includeDtosInSchema: true);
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
            RequestFullGlobalType: sym.ToDisplayString(NonNullGlobalTypeFormat),
            RequestDtoKey: reqKey,
            Parameters: reqCodec.SchemaOrderedFields,
            ResponseFullGlobalType: responseGlobal,
            ReturnTypeDesc: retDesc,
            DeclaringNamespace: declaringNs);

        return builder.Build(endpoint, eventSpec: null);
    }

    private static CollectedFragment? ExtractEventFragment(GeneratorAttributeSyntaxContext ctx)
    {
        if (ctx.TargetSymbol is not INamedTypeSymbol sym || ctx.Attributes.Length == 0)
        {
            return null;
        }

        string? topic = GetConstructorStringArg(ctx.Attributes[0], 0);
        if (string.IsNullOrWhiteSpace(topic))
        {
            return null;
        }

        var builder = new FragmentBuilder();
        TypeDescSpec payloadDesc = builder.InspectType(sym, isNullableAnnotation: false, includeDtosInSchema: true);
        string declaringNs = sym.ContainingNamespace is { IsGlobalNamespace: false } nsSym
            ? nsSym.ToDisplayString()
            : string.Empty;

        var eventSpec = new EventSpec(
            Topic: topic!,
            Summary: ExtractSummary(sym),
            PayloadFullGlobalType: sym.ToDisplayString(NonNullGlobalTypeFormat),
            PayloadDesc: payloadDesc,
            DeclaringNamespace: declaringNs);

        return builder.Build(endpoint: null, eventSpec: eventSpec);
    }

    private static void Execute(SourceProductionContext spc, GeneratorInput input)
    {
        var endpoints = new List<EndpointSpec>();
        var events = new List<EventSpec>();
        var dtoMap = new Dictionary<string, DtoCodecSpec>(StringComparer.Ordinal);
        var enumMap = new Dictionary<string, EnumSpec>(StringComparer.Ordinal);

        void MergeFragment(CollectedFragment fragment)
        {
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
                if (!enumMap.ContainsKey(en.Name))
                {
                    enumMap[en.Name] = en;
                }
            }
        }

        foreach (CollectedFragment f in input.CommandFragments) MergeFragment(f);
        foreach (CollectedFragment f in input.QueryFragments) MergeFragment(f);
        foreach (CollectedFragment f in input.EventFragments) MergeFragment(f);

        if (!input.Package.HasExplicitPackageAttribute && endpoints.Count == 0 && events.Count == 0)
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

        List<DtoCodecSpec> orderedCodecs = dtoMap.Values
            .OrderBy(static d => d.DtoKey, StringComparer.Ordinal)
            .ToList();
        var dtoCodecIds = new Dictionary<string, string>(orderedCodecs.Count, StringComparer.Ordinal);
        for (int i = 0; i < orderedCodecs.Count; i++)
        {
            dtoCodecIds[orderedCodecs[i].DtoKey] = $"Dto_{i.ToString(CultureInfo.InvariantCulture)}_{orderedCodecs[i].SchemaName}";
        }

        List<EnumSpec> orderedEnums = enumMap.Values
            .OrderBy(static e => e.Name, StringComparer.Ordinal)
            .ToList();

        string rootNamespace = InferRootNamespace(endpoints, events, input.Package.AssemblyName);
        string schemaJson = BuildSchemaJson(input.Package, orderedEnums, orderedCodecs, endpoints, events);
        string routerSource = BuildRouterSource(
            rootNamespace,
            input.Package,
            schemaJson,
            orderedCodecs,
            dtoCodecIds,
            endpoints,
            events);

        spc.AddSource("VivariumGeneratedRouter.g.cs", routerSource);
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
        sb.AppendLine("using System.Collections.Generic;");
        sb.AppendLine("using System.Globalization;");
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
        sb.AppendLine("    /// <summary>");
        sb.AppendLine("    /// Emits the complete zero-dependency Python SDK package into <paramref name=\"outputDirectory\"/>.");
        sb.AppendLine("    /// </summary>");
        sb.AppendLine("    /// <param name=\"outputDirectory\">Destination parent directory.</param>");
        sb.AppendLine("    /// <returns>The path to the generated Python package folder.</returns>");
        sb.AppendLine("    public string ExportPythonSdk(string outputDirectory) =>");
        sb.AppendLine("        VivariumPythonSdkEmitter.EmitFromSchemaJson(SchemaJson, outputDirectory);");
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
                sb.AppendLine($"                return VivariumWireJson.WriteToUtf8Bytes(w => {EmitWriteValueExpr("w", "res", ep.ReturnTypeDesc, dtoCodecIds)});");
            }
            else if (ep.ResponseFullGlobalType is not null && ep.ReturnTypeDesc is not null)
            {
                sb.AppendLine($"                var res = await bridge.ExecuteCommandAsync<{ep.RequestFullGlobalType}, {ep.ResponseFullGlobalType}>(dto, ct).ConfigureAwait(false);");
                sb.AppendLine($"                return VivariumWireJson.WriteToUtf8Bytes(w => {EmitWriteValueExpr("w", "res", ep.ReturnTypeDesc, dtoCodecIds)});");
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
            sb.AppendLine($"                var typed = ({ev.PayloadFullGlobalType})(object)payload;");
            sb.AppendLine($"                return VivariumWireJson.WriteToUtf8Bytes(w => {EmitWriteValueExpr("w", "typed", ev.PayloadDesc, dtoCodecIds)});");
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

        sb.AppendLine();
        sb.AppendLine($"    private static {codec.FullGlobalType} Read_{codecId}(JsonElement? element)");
        sb.AppendLine("    {");
        if (codec.CtorOrderedFields.Length == 0)
        {
            sb.AppendLine("        if (element.HasValue && element.Value.ValueKind != JsonValueKind.Object && element.Value.ValueKind != JsonValueKind.Null && element.Value.ValueKind != JsonValueKind.Undefined)");
            sb.AppendLine($"            throw new JsonException(\"Expected JSON object for '{codec.SchemaName}'.\");");
            sb.AppendLine($"        return new {codec.FullGlobalType}();");
        }
        else
        {
            sb.AppendLine("        bool hasObj = element.HasValue && element.Value.ValueKind == JsonValueKind.Object;");
            sb.AppendLine("        if (element.HasValue && !hasObj && element.Value.ValueKind != JsonValueKind.Null && element.Value.ValueKind != JsonValueKind.Undefined)");
            sb.AppendLine($"            throw new JsonException(\"Expected JSON object for '{codec.SchemaName}'.\");");
            sb.AppendLine("        JsonElement obj = hasObj ? element!.Value : default;");

            for (int i = 0; i < codec.CtorOrderedFields.Length; i++)
            {
                FieldSpec f = codec.CtorOrderedFields[i];
                string varName = $"f_{i.ToString(CultureInfo.InvariantCulture)}";
                string propVar = $"p_{i.ToString(CultureInfo.InvariantCulture)}";

                sb.AppendLine($"        {f.FieldGlobalType} {varName};");
                sb.AppendLine($"        if (hasObj && obj.TryGetProperty({JsonEscape(f.WireName)}, out JsonElement {propVar}))");
                sb.AppendLine("        {");
                if (f.Type.Nullable)
                {
                    sb.AppendLine($"            {varName} = {propVar}.ValueKind == JsonValueKind.Null ? default({f.FieldGlobalType}) : {EmitReadNonNullExpr(propVar, f.Type, i, dtoCodecIds)};");
                }
                else
                {
                    sb.AppendLine($"            if ({propVar}.ValueKind == JsonValueKind.Null) throw new JsonException(\"Property '{f.WireName}' cannot be null.\");");
                    sb.AppendLine($"            {varName} = {EmitReadNonNullExpr(propVar, f.Type, i, dtoCodecIds)};");
                }

                sb.AppendLine("        }");
                if (f.HasDefault && f.DefaultCSharpExpr is not null)
                {
                    sb.AppendLine("        else");
                    sb.AppendLine("        {");
                    sb.AppendLine($"            {varName} = {f.DefaultCSharpExpr};");
                    sb.AppendLine("        }");
                }
                else if (f.Type.Nullable)
                {
                    sb.AppendLine("        else");
                    sb.AppendLine("        {");
                    sb.AppendLine($"            {varName} = default;");
                    sb.AppendLine("        }");
                }
                else
                {
                    sb.AppendLine("        else");
                    sb.AppendLine("        {");
                    sb.AppendLine($"            throw new JsonException(\"Missing required property '{f.WireName}'.\");");
                    sb.AppendLine("        }");
                }
            }

            if (codec.UsesPrimaryCtor)
            {
                string args = string.Join(", ", Enumerable.Range(0, codec.CtorOrderedFields.Length)
                    .Select(static idx => $"f_{idx.ToString(CultureInfo.InvariantCulture)}"));
                sb.AppendLine($"        return new {codec.FullGlobalType}({args});");
            }
            else
            {
                sb.AppendLine($"        return new {codec.FullGlobalType}");
                sb.AppendLine("        {");
                for (int i = 0; i < codec.CtorOrderedFields.Length; i++)
                {
                    sb.AppendLine($"            {codec.CtorOrderedFields[i].PropertyName} = f_{i.ToString(CultureInfo.InvariantCulture)},");
                }

                sb.AppendLine("        };");
            }
        }

        sb.AppendLine("    }");

        sb.AppendLine();
        sb.AppendLine($"    private static void Write_{codecId}(Utf8JsonWriter writer, {codec.FullGlobalType} value)");
        sb.AppendLine("    {");
        sb.AppendLine("        writer.WriteStartObject();");
        foreach (FieldSpec f in codec.CtorOrderedFields)
        {
            string access = $"value.{f.PropertyName}";
            if (f.Type.Nullable)
            {
                sb.AppendLine($"        if ({access} is not null)");
                sb.AppendLine("        {");
                sb.AppendLine($"            writer.WritePropertyName({JsonEscape(f.WireName)});");
                string unwrappedAccess = f.Type.IsValueType ? $"{access}.Value" : access;
                TypeDescSpec nonNullDesc = f.Type with { Nullable = false };
                sb.AppendLine($"            {EmitWriteValueExpr("writer", unwrappedAccess, nonNullDesc, dtoCodecIds)};");
                sb.AppendLine("        }");
            }
            else
            {
                sb.AppendLine($"        writer.WritePropertyName({JsonEscape(f.WireName)});");
                sb.AppendLine($"        {EmitWriteValueExpr("writer", access, f.Type, dtoCodecIds)};");
            }
        }

        sb.AppendLine("        writer.WriteEndObject();");
        sb.AppendLine("    }");
    }

    private static string EmitReadNonNullExpr(
        string elExpr,
        TypeDescSpec desc,
        int depthSeed,
        Dictionary<string, string> dtoCodecIds)
    {
        if (desc.ReadMethod is not null)
        {
            return $"{elExpr}.{desc.ReadMethod}";
        }

        if (desc.Kind == "tensor_ref")
        {
            return $"VivariumWireJson.ReadTensorRef({elExpr})";
        }

        if (desc.Kind == "enum")
        {
            return $"({desc.NonNullGlobalType}){elExpr}.GetInt32()";
        }

        if (desc.Kind == "dto" && desc.DtoKey is not null && dtoCodecIds.TryGetValue(desc.DtoKey, out string? codecId))
        {
            return $"Read_{codecId}({elExpr})";
        }

        if (desc.Kind == "array" && desc.ElementType is not null)
        {
            TypeDescSpec elem = desc.ElementType;
            string itemVar = $"arrItem_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
            string listVar = $"tmpList_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
            string innerRead = elem.Nullable
                ? $"({itemVar}.ValueKind == JsonValueKind.Null ? default({elem.FullGlobalType}) : {EmitReadNonNullExpr(itemVar, elem, depthSeed + 100, dtoCodecIds)})"
                : EmitReadNonNullExpr(itemVar, elem, depthSeed + 100, dtoCodecIds);
            string toCollection = desc.IsArrayType ? ".ToArray()" : string.Empty;
            return $"((Func<{desc.NonNullGlobalType}>)(() => {{ var {listVar} = new List<{elem.FullGlobalType}>(); foreach (var {itemVar} in {elExpr}.EnumerateArray()) {{ {listVar}.Add({innerRead}); }} return {listVar}{toCollection}; }}))()";
        }

        if (desc.Kind == "dict" && desc.ElementType is not null)
        {
            TypeDescSpec elem = desc.ElementType;
            string propVar = $"kv_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
            string dictVar = $"tmpDict_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
            string valEl = $"{propVar}.Value";
            string innerRead = elem.Nullable
                ? $"({valEl}.ValueKind == JsonValueKind.Null ? default({elem.FullGlobalType}) : {EmitReadNonNullExpr(valEl, elem, depthSeed + 200, dtoCodecIds)})"
                : EmitReadNonNullExpr(valEl, elem, depthSeed + 200, dtoCodecIds);
            return $"((Func<Dictionary<string, {elem.FullGlobalType}>>)(() => {{ var {dictVar} = new Dictionary<string, {elem.FullGlobalType}>(); foreach (var {propVar} in {elExpr}.EnumerateObject()) {{ {dictVar}[{propVar}.Name] = {innerRead}; }} return {dictVar}; }}))()";
        }

        return $"{elExpr}.Clone()";
    }

    private static string EmitWriteValueExpr(
        string writerExpr,
        string valExpr,
        TypeDescSpec desc,
        Dictionary<string, string> dtoCodecIds,
        int depth = 0)
    {
        if (desc.Nullable)
        {
            string unwrapped = desc.IsValueType ? $"{valExpr}.Value" : valExpr;
            TypeDescSpec nonNull = desc with { Nullable = false };
            return $"((Action)(() => {{ if ({valExpr} is null) {{ {writerExpr}.WriteNullValue(); }} else {{ {EmitWriteValueExpr(writerExpr, unwrapped, nonNull, dtoCodecIds, depth)}; }} }}))()";
        }

        switch (desc.Kind)
        {
            case "bool":
                return $"{writerExpr}.WriteBooleanValue({valExpr})";
            case "int":
            case "float":
                return $"{writerExpr}.WriteNumberValue({valExpr})";
            case "str":
                return $"{writerExpr}.WriteStringValue({valExpr})";
            case "enum":
                return $"{writerExpr}.WriteNumberValue(Convert.ToInt64({valExpr}, CultureInfo.InvariantCulture))";
            case "tensor_ref":
                return $"VivariumWireJson.WriteTensorRef({writerExpr}, {valExpr})";
            case "dto":
                return $"Write_{dtoCodecIds[desc.DtoKey!]}({writerExpr}, {valExpr})";
            case "array":
            {
                TypeDescSpec elem = desc.ElementType ?? TypeDescSpec.Any;
                string elemVar = $"_el_{depth.ToString(CultureInfo.InvariantCulture)}";
                return $"((Action)(() => {{ {writerExpr}.WriteStartArray(); foreach (var {elemVar} in {valExpr}) {{ {EmitWriteValueExpr(writerExpr, elemVar, elem, dtoCodecIds, depth + 1)}; }} {writerExpr}.WriteEndArray(); }}))()";
            }
            case "dict":
            {
                TypeDescSpec elem = desc.ElementType ?? TypeDescSpec.Any;
                string kvVar = $"_kv_{depth.ToString(CultureInfo.InvariantCulture)}";
                return $"((Action)(() => {{ {writerExpr}.WriteStartObject(); foreach (var {kvVar} in {valExpr}) {{ {writerExpr}.WritePropertyName({kvVar}.Key); {EmitWriteValueExpr(writerExpr, $"{kvVar}.Value", elem, dtoCodecIds, depth + 1)}; }} {writerExpr}.WriteEndObject(); }}))()";
            }
            default:
                return desc.IsJsonElement
                    ? $"VivariumWireJson.WriteJsonElement({writerExpr}, {valExpr})"
                    : $"VivariumWireJson.WriteAny({writerExpr}, {valExpr})";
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
            sb.Append($"\"name\":{JsonEscape(en.Name)},");
            if (en.Summary is not null)
            {
                sb.Append($"\"summary\":{JsonEscape(en.Summary)},");
            }

            sb.Append("\"members\":[");
            for (int i = 0; i < en.Members.Length; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append($"{{\"name\":{JsonEscape(en.Members[i].Name)},\"value\":{en.Members[i].Value.ToString(CultureInfo.InvariantCulture)}}}");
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
        string? xml = symbol.GetDocumentationCommentXml(expandIncludes: false);
        if (!string.IsNullOrWhiteSpace(xml))
        {
            try
            {
                var doc = XDocument.Parse(xml);
                XElement? sumEl = doc.Descendants("summary").FirstOrDefault();
                if (sumEl is not null)
                {
                    string cleaned = NormalizeWhitespace(sumEl.Value);
                    if (cleaned.Length > 0)
                    {
                        return cleaned;
                    }
                }
            }
            catch (Exception)
            {
            }
        }

        foreach (SyntaxReference syntaxRef in symbol.DeclaringSyntaxReferences)
        {
            SyntaxNode node = syntaxRef.GetSyntax();
            foreach (SyntaxTrivia trivia in node.GetLeadingTrivia())
            {
                if (trivia.IsKind(SyntaxKind.SingleLineDocumentationCommentTrivia) ||
                    trivia.IsKind(SyntaxKind.MultiLineDocumentationCommentTrivia))
                {
                    string raw = trivia.ToFullString();
                    int start = raw.IndexOf("<summary>", StringComparison.OrdinalIgnoreCase);
                    int end = raw.IndexOf("</summary>", StringComparison.OrdinalIgnoreCase);
                    if (start >= 0 && end > start)
                    {
                        string inner = raw.Substring(start + 9, end - (start + 9));
                        var lines = inner
                            .Split('\n')
                            .Select(static l => l.Trim().TrimStart('/').Trim())
                            .Where(static l => l.Length > 0);
                        string joined = string.Join(" ", lines);
                        if (joined.Length > 0)
                        {
                            return joined;
                        }
                    }
                }
            }
        }

        return null;
    }

    private static string NormalizeWhitespace(string text)
    {
        var lines = text
            .Split('\n')
            .Select(static l => l.Trim())
            .Where(static l => l.Length > 0);
        return string.Join(" ", lines);
    }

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

    private sealed record PackageConfigSpec(
        string PackageName,
        string EnvPrefix,
        string AppFolderName,
        bool HasExplicitPackageAttribute,
        string AssemblyName);

    private sealed record EnumMemberSpec(string Name, long Value);

    private sealed record EnumSpec(
        string Name,
        string? Summary,
        EquatableArray<EnumMemberSpec> Members);

    private sealed record TypeDescSpec(
        string Kind,
        string FullGlobalType,
        string NonNullGlobalType,
        string? ReadMethod,
        string? TargetName,
        string? DtoKey,
        bool IsValueType,
        bool IsArrayType,
        bool IsJsonElement,
        TypeDescSpec? ElementType,
        bool Nullable,
        bool IsArray)
    {
        public static readonly TypeDescSpec Any = new(
            Kind: "any",
            FullGlobalType: "object?",
            NonNullGlobalType: "object",
            ReadMethod: null,
            TargetName: null,
            DtoKey: null,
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
        string? Summary);

    private sealed record DtoCodecSpec(
        string DtoKey,
        string SchemaName,
        string FullGlobalType,
        bool UsesPrimaryCtor,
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
        string RequestFullGlobalType,
        string RequestDtoKey,
        EquatableArray<FieldSpec> Parameters,
        string? ResponseFullGlobalType,
        TypeDescSpec? ReturnTypeDesc,
        string DeclaringNamespace);

    private sealed record EventSpec(
        string Topic,
        string? Summary,
        string PayloadFullGlobalType,
        TypeDescSpec PayloadDesc,
        string DeclaringNamespace);

    private sealed record CollectedFragment(
        EndpointSpec? Endpoint,
        EventSpec? Event,
        EquatableArray<DtoCodecSpec> Dtos,
        EquatableArray<EnumSpec> Enums);

    private sealed record GeneratorInput(
        PackageConfigSpec Package,
        EquatableArray<CollectedFragment> CommandFragments,
        EquatableArray<CollectedFragment> QueryFragments,
        EquatableArray<CollectedFragment> EventFragments);

    private sealed class FragmentBuilder
    {
        private readonly HashSet<string> _visitingDtos = new(StringComparer.Ordinal);
        private readonly Dictionary<string, EnumSpec> _enums = new(StringComparer.Ordinal);

        public Dictionary<string, DtoCodecSpec> Dtos { get; } = new(StringComparer.Ordinal);

        public CollectedFragment Build(EndpointSpec? endpoint, EventSpec? eventSpec) =>
            new(
                Endpoint: endpoint,
                Event: eventSpec,
                Dtos: EquatableArray<DtoCodecSpec>.From(Dtos.Values.OrderBy(static d => d.DtoKey, StringComparer.Ordinal)),
                Enums: EquatableArray<EnumSpec>.From(_enums.Values.OrderBy(static e => e.Name, StringComparer.Ordinal)));

        public string EnsureDtoCodec(INamedTypeSymbol dtoSym, bool includeInSchemaDtos)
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

            string? summary = ExtractSummary(dtoSym);
            var placeholder = new DtoCodecSpec(
                DtoKey: key,
                SchemaName: dtoSym.Name,
                FullGlobalType: key,
                UsesPrimaryCtor: true,
                CtorOrderedFields: EquatableArray<FieldSpec>.Empty,
                SchemaOrderedFields: EquatableArray<FieldSpec>.Empty,
                Summary: summary,
                IncludeInSchemaDtos: includeInSchemaDtos);
            Dtos[key] = placeholder;

            if (!_visitingDtos.Add(key))
            {
                return key;
            }

            (bool usesCtor, EquatableArray<FieldSpec> ctorFields, EquatableArray<FieldSpec> schemaFields) = ExtractFields(dtoSym);
            _visitingDtos.Remove(key);

            bool finalInclude = Dtos[key].IncludeInSchemaDtos || includeInSchemaDtos;
            Dtos[key] = new DtoCodecSpec(
                DtoKey: key,
                SchemaName: dtoSym.Name,
                FullGlobalType: key,
                UsesPrimaryCtor: usesCtor,
                CtorOrderedFields: ctorFields,
                SchemaOrderedFields: schemaFields,
                Summary: summary,
                IncludeInSchemaDtos: finalInclude);
            return key;
        }

        private (bool UsesCtor, EquatableArray<FieldSpec> CtorOrdered, EquatableArray<FieldSpec> SchemaOrdered) ExtractFields(INamedTypeSymbol typeSym)
        {
            var propLookup = new Dictionary<string, IPropertySymbol>(StringComparer.OrdinalIgnoreCase);
            foreach (ISymbol mem in typeSym.GetMembers())
            {
                if (mem is IPropertySymbol p && !p.IsStatic && p.DeclaredAccessibility == Accessibility.Public && p.Name != "EqualityContract")
                {
                    propLookup[p.Name] = p;
                }
            }

            IMethodSymbol? primaryCtor = typeSym.InstanceConstructors
                .Where(static c => c.DeclaredAccessibility == Accessibility.Public && c.Parameters.Length > 0)
                .OrderByDescending(static c => c.Parameters.Length)
                .FirstOrDefault(c =>
                    !(typeSym.IsRecord &&
                      c.Parameters.Length == 1 &&
                      SymbolEqualityComparer.Default.Equals(c.Parameters[0].Type, typeSym)));

            var ctorOrdered = new List<FieldSpec>();
            if (primaryCtor is not null)
            {
                var reqFields = new List<FieldSpec>();
                var defFields = new List<FieldSpec>();

                foreach (IParameterSymbol param in primaryCtor.Parameters)
                {
                    bool isNullable = param.NullableAnnotation == NullableAnnotation.Annotated ||
                                      IsNullableValueType(param.Type);
                    TypeDescSpec tdesc = InspectType(param.Type, isNullable, includeDtosInSchema: true);

                    bool hasDefault = param.HasExplicitDefaultValue;
                    string? csDefault = hasDefault ? FormatCSharpDefaultLiteral(param.ExplicitDefaultValue, param.Type, isNullable) : null;
                    string? pyDefault = hasDefault ? FormatPythonDefaultLiteral(param.ExplicitDefaultValue, param.Type, isNullable) : null;
                    if (hasDefault && (csDefault is null || pyDefault is null))
                    {
                        hasDefault = false;
                    }

                    string propName = propLookup.TryGetValue(param.Name, out IPropertySymbol? matchedProp)
                        ? matchedProp.Name
                        : param.Name;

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
                        Summary: null);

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
                return (true, EquatableArray<FieldSpec>.From(ctorOrdered), EquatableArray<FieldSpec>.From(schemaOrdered));
            }

            bool hasParameterless = typeSym.InstanceConstructors.Any(static c =>
                c.DeclaredAccessibility == Accessibility.Public && c.Parameters.Length == 0);

            var propReq = new List<FieldSpec>();
            var propDef = new List<FieldSpec>();
            foreach (IPropertySymbol prop in propLookup.Values)
            {
                if (prop.GetMethod is null || (hasParameterless && prop.SetMethod is null))
                {
                    continue;
                }

                bool isNullable = prop.NullableAnnotation == NullableAnnotation.Annotated ||
                                  IsNullableValueType(prop.Type);
                TypeDescSpec tdesc = InspectType(prop.Type, isNullable, includeDtosInSchema: true);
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
            return (ctorOrdered.Count == 0, EquatableArray<FieldSpec>.From(ctorOrdered), EquatableArray<FieldSpec>.From(propSchema));
        }

        public TypeDescSpec InspectType(ITypeSymbol rawType, bool isNullableAnnotation, bool includeDtosInSchema)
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
                    return new TypeDescSpec("bool", fullGlobal, nonNullGlobal, readMethod, null, null, isValueType, false, false, null, nullable, false);
                case SpecialType.System_Byte:
                case SpecialType.System_SByte:
                case SpecialType.System_Int16:
                case SpecialType.System_UInt16:
                case SpecialType.System_Int32:
                case SpecialType.System_UInt32:
                case SpecialType.System_Int64:
                case SpecialType.System_UInt64:
                    return new TypeDescSpec("int", fullGlobal, nonNullGlobal, readMethod, null, null, isValueType, false, false, null, nullable, false);
                case SpecialType.System_Single:
                case SpecialType.System_Double:
                case SpecialType.System_Decimal:
                    return new TypeDescSpec("float", fullGlobal, nonNullGlobal, readMethod, null, null, isValueType, false, false, null, nullable, false);
                case SpecialType.System_String:
                    return new TypeDescSpec("str", fullGlobal, nonNullGlobal, readMethod, null, null, isValueType, false, false, null, nullable, false);
                case SpecialType.System_Object:
                    return new TypeDescSpec("any", fullGlobal, nonNullGlobal, null, null, null, isValueType, false, false, null, nullable, false);
            }

            string fullName = type.ToDisplayString();
            if (fullName == TensorRefFullName)
            {
                return new TypeDescSpec("tensor_ref", fullGlobal, nonNullGlobal, null, null, null, isValueType, false, false, null, nullable, false);
            }

            if (fullName == JsonElementFullName)
            {
                return new TypeDescSpec("any", fullGlobal, nonNullGlobal, null, null, null, isValueType, false, true, null, nullable, false);
            }

            if (type.TypeKind == TypeKind.Enum && type is INamedTypeSymbol enumSym)
            {
                RegisterEnum(enumSym);
                return new TypeDescSpec("enum", fullGlobal, nonNullGlobal, null, enumSym.Name, null, isValueType, false, false, null, nullable, false);
            }

            if (type is IArrayTypeSymbol arraySym)
            {
                bool elemNull = arraySym.ElementNullableAnnotation == NullableAnnotation.Annotated ||
                                IsNullableValueType(arraySym.ElementType);
                TypeDescSpec elemDesc = InspectType(arraySym.ElementType, elemNull, includeDtosInSchema);
                return new TypeDescSpec("array", fullGlobal, nonNullGlobal, null, null, null, isValueType, true, false, elemDesc, nullable, true);
            }

            if (type is INamedTypeSymbol named)
            {
                INamedTypeSymbol? dictIface = named.AllInterfaces
                    .Concat(new[] { named })
                    .FirstOrDefault(static i =>
                        i.IsGenericType &&
                        (i.ConstructedFrom.ToDisplayString() == "System.Collections.Generic.IDictionary<TKey, TValue>" ||
                         i.ConstructedFrom.ToDisplayString() == "System.Collections.Generic.IReadOnlyDictionary<TKey, TValue>"));
                if (dictIface is not null && dictIface.TypeArguments[0].SpecialType == SpecialType.System_String)
                {
                    ITypeSymbol valSym = dictIface.TypeArguments[1];
                    bool valNull = dictIface.TypeArgumentNullableAnnotations[1] == NullableAnnotation.Annotated ||
                                   IsNullableValueType(valSym);
                    TypeDescSpec valDesc = InspectType(valSym, valNull, includeDtosInSchema);
                    return new TypeDescSpec("dict", fullGlobal, nonNullGlobal, null, null, null, isValueType, false, false, valDesc, nullable, false);
                }

                INamedTypeSymbol? enumIface = named.AllInterfaces
                    .Concat(new[] { named })
                    .FirstOrDefault(static i =>
                        i.IsGenericType &&
                        i.ConstructedFrom.SpecialType == SpecialType.System_Collections_Generic_IEnumerable_T);
                if (enumIface is not null)
                {
                    ITypeSymbol elemSym = enumIface.TypeArguments[0];
                    bool elemNull = enumIface.TypeArgumentNullableAnnotations[0] == NullableAnnotation.Annotated ||
                                    IsNullableValueType(elemSym);
                    TypeDescSpec elemDesc = InspectType(elemSym, elemNull, includeDtosInSchema);
                    return new TypeDescSpec("array", fullGlobal, nonNullGlobal, null, null, null, isValueType, false, false, elemDesc, nullable, false);
                }

                if (named.TypeKind is TypeKind.Class or TypeKind.Struct)
                {
                    string dtoKey = EnsureDtoCodec(named, includeInSchemaDtos: includeDtosInSchema);
                    return new TypeDescSpec("dto", fullGlobal, nonNullGlobal, null, named.Name, dtoKey, isValueType, false, false, null, nullable, false);
                }
            }

            return new TypeDescSpec("any", fullGlobal, nonNullGlobal, null, null, null, isValueType, false, false, null, nullable, false);
        }

        private void RegisterEnum(INamedTypeSymbol enumSym)
        {
            if (_enums.ContainsKey(enumSym.Name))
            {
                return;
            }

            var members = new List<EnumMemberSpec>();
            foreach (ISymbol mem in enumSym.GetMembers())
            {
                if (mem is IFieldSymbol fld && fld.HasConstantValue && fld.ConstantValue is not null)
                {
                    long val = Convert.ToInt64(fld.ConstantValue, CultureInfo.InvariantCulture);
                    members.Add(new EnumMemberSpec(fld.Name, val));
                }
            }

            _enums[enumSym.Name] = new EnumSpec(enumSym.Name, ExtractSummary(enumSym), EquatableArray<EnumMemberSpec>.From(members));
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
                return isNullable || !type.IsValueType ? "default" : null;
            }

            ITypeSymbol unwrapped = StripNullable(type);
            if (unwrapped.TypeKind == TypeKind.Enum)
            {
                long enumInt = Convert.ToInt64(value, CultureInfo.InvariantCulture);
                return $"({unwrapped.ToDisplayString(NonNullGlobalTypeFormat)}){enumInt.ToString(CultureInfo.InvariantCulture)}";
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

        private static string? FormatPythonDefaultLiteral(object? value, ITypeSymbol type, bool isNullable)
        {
            if (value is null)
            {
                return isNullable || !type.IsValueType ? "None" : null;
            }

            ITypeSymbol unwrapped = StripNullable(type);
            if (unwrapped.TypeKind == TypeKind.Enum)
            {
                long enumInt = Convert.ToInt64(value, CultureInfo.InvariantCulture);
                foreach (ISymbol mem in unwrapped.GetMembers())
                {
                    if (mem is IFieldSymbol fld && fld.HasConstantValue && fld.ConstantValue is not null &&
                        Convert.ToInt64(fld.ConstantValue, CultureInfo.InvariantCulture) == enumInt)
                    {
                        return $"{unwrapped.Name}.{fld.Name}";
                    }
                }

                return $"{unwrapped.Name}({enumInt.ToString(CultureInfo.InvariantCulture)})";
            }

            return value switch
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
        }
    }
}
