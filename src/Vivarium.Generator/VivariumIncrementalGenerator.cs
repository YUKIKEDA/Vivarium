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
/// and embedded <c>vivarium.schema.json</c> from Vivarium DTO attributes.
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

    /// <inheritdoc />
    public void Initialize(IncrementalGeneratorInitializationContext context)
    {
        IncrementalValuesProvider<INamedTypeSymbol?> candidateTypes = context.SyntaxProvider
            .CreateSyntaxProvider(
                predicate: static (node, _) =>
                    node is TypeDeclarationSyntax tds && tds.AttributeLists.Count > 0,
                transform: static (ctx, ct) =>
                {
                    var tds = (TypeDeclarationSyntax)ctx.Node;
                    INamedTypeSymbol? sym = ctx.SemanticModel.GetDeclaredSymbol(tds, ct);
                    if (sym is null)
                    {
                        return null;
                    }

                    foreach (AttributeData attr in sym.GetAttributes())
                    {
                        string? attrName = attr.AttributeClass?.ToDisplayString();
                        if (attrName == CommandAttrName ||
                            attrName == QueryAttrName ||
                            attrName == EventAttrName)
                        {
                            return sym;
                        }
                    }

                    return null;
                })
            .Where(static s => s is not null);

        IncrementalValueProvider<(Compilation Compilation, ImmutableArray<INamedTypeSymbol?> Types)> combined =
            context.CompilationProvider.Combine(candidateTypes.Collect());

        context.RegisterSourceOutput(combined, static (spc, pair) =>
        {
            Execute(spc, pair.Compilation, pair.Types);
        });
    }

    private static void Execute(
        SourceProductionContext spc,
        Compilation compilation,
        ImmutableArray<INamedTypeSymbol?> rawCandidates)
    {
        AttributeData? pkgAttr = compilation.Assembly.GetAttributes()
            .FirstOrDefault(static a => a.AttributeClass?.ToDisplayString() == PackageAttrName);

        var distinctSymbols = new List<INamedTypeSymbol>();
        var seenSymbols = new HashSet<INamedTypeSymbol>(SymbolEqualityComparer.Default);
        foreach (INamedTypeSymbol? candidate in rawCandidates)
        {
            if (candidate is not null && seenSymbols.Add(candidate))
            {
                distinctSymbols.Add(candidate);
            }
        }

        if (pkgAttr is null && distinctSymbols.Count == 0)
        {
            return;
        }

        string defaultPkg = SanitizePythonIdentifier(ToSnakeCase(compilation.AssemblyName ?? "vivarium_app"));
        string pkgName = GetConstructorStringArg(pkgAttr, 0) ?? defaultPkg;
        string envPrefix = GetConstructorStringArg(pkgAttr, 1) ?? pkgName.ToUpperInvariant();
        string appFolder = GetConstructorStringArg(pkgAttr, 2) ?? pkgName;

        string rootNamespace = InferRootNamespace(distinctSymbols, compilation.AssemblyName);
        var collector = new SchemaAndCodecCollector();

        foreach (INamedTypeSymbol sym in distinctSymbols.OrderBy(static s => s.ToDisplayString(), StringComparer.Ordinal))
        {
            foreach (AttributeData attr in sym.GetAttributes())
            {
                string? attrName = attr.AttributeClass?.ToDisplayString();
                if (attrName == CommandAttrName)
                {
                    string? method = GetConstructorStringArg(attr, 0);
                    ITypeSymbol? responseType = GetConstructorTypeArg(attr, 1);
                    if (!string.IsNullOrWhiteSpace(method))
                    {
                        collector.AddEndpoint(sym, method!, "command", responseType);
                    }
                }
                else if (attrName == QueryAttrName)
                {
                    string? method = GetConstructorStringArg(attr, 0);
                    ITypeSymbol? responseType = GetConstructorTypeArg(attr, 1);
                    if (!string.IsNullOrWhiteSpace(method) && responseType is not null)
                    {
                        collector.AddEndpoint(sym, method!, "query", responseType);
                    }
                }
                else if (attrName == EventAttrName)
                {
                    string? topic = GetConstructorStringArg(attr, 0);
                    if (!string.IsNullOrWhiteSpace(topic))
                    {
                        collector.AddEvent(sym, topic!);
                    }
                }
            }
        }

        if (collector.Endpoints.Count == 0 && collector.Events.Count == 0 && pkgAttr is null)
        {
            return;
        }

        string schemaJson = collector.BuildSchemaJson(pkgName, envPrefix, appFolder);
        string routerSource = collector.BuildRouterSource(rootNamespace, pkgName, envPrefix, appFolder, schemaJson);

        spc.AddSource("VivariumGeneratedRouter.g.cs", routerSource);
    }

    private static string InferRootNamespace(List<INamedTypeSymbol> symbols, string? assemblyName)
    {
        foreach (INamedTypeSymbol sym in symbols)
        {
            if (sym.ContainingNamespace is { IsGlobalNamespace: false } ns)
            {
                return ns.ToDisplayString();
            }
        }

        if (!string.IsNullOrWhiteSpace(assemblyName))
        {
            var sb = new StringBuilder(assemblyName!.Length);
            foreach (char c in assemblyName)
            {
                sb.Append(char.IsLetterOrDigit(c) || c == '_' || c == '.' ? c : '_');
            }

            return sb.ToString();
        }

        return "VivariumGenerated";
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

    private static readonly HashSet<string> PythonKeywords = new(StringComparer.Ordinal)
    {
        "False", "None", "True", "and", "as", "assert", "async", "await", "break",
        "class", "continue", "def", "del", "elif", "else", "except", "finally", "for",
        "from", "global", "if", "import", "in", "is", "lambda", "nonlocal", "not",
        "or", "pass", "raise", "return", "try", "while", "with", "yield",
    };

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

    private sealed class EndpointModel(
        string method,
        string ns,
        string actionName,
        string kind,
        string? summary,
        INamedTypeSymbol requestSymbol,
        string requestDtoId,
        List<FieldModel> parameters,
        ITypeSymbol? responseSymbol,
        TypeDescModel? returnTypeDesc)
    {
        public string Method { get; } = method;

        public string Namespace { get; } = ns;

        public string ActionName { get; } = actionName;

        public string Kind { get; } = kind;

        public string? Summary { get; } = summary;

        public INamedTypeSymbol RequestSymbol { get; } = requestSymbol;

        public string RequestDtoId { get; } = requestDtoId;

        public List<FieldModel> Parameters { get; } = parameters;

        public ITypeSymbol? ResponseSymbol { get; } = responseSymbol;

        public TypeDescModel? ReturnTypeDesc { get; } = returnTypeDesc;
    }

    private sealed class EventModel(
        string topic,
        string? summary,
        INamedTypeSymbol payloadSymbol,
        TypeDescModel payloadDesc)
    {
        public string Topic { get; } = topic;

        public string? Summary { get; } = summary;

        public INamedTypeSymbol PayloadSymbol { get; } = payloadSymbol;

        public TypeDescModel PayloadDesc { get; } = payloadDesc;
    }

    private sealed class DtoCodecModel(
        string codecId,
        string schemaName,
        INamedTypeSymbol symbol,
        bool usesPrimaryCtor,
        List<FieldModel> ctorOrderedFields,
        List<FieldModel> schemaOrderedFields,
        string? summary,
        bool includeInSchemaDtos)
    {
        public string CodecId { get; } = codecId;

        public string SchemaName { get; } = schemaName;

        public INamedTypeSymbol Symbol { get; } = symbol;

        public bool UsesPrimaryCtor { get; } = usesPrimaryCtor;

        public List<FieldModel> CtorOrderedFields { get; } = ctorOrderedFields;

        public List<FieldModel> SchemaOrderedFields { get; } = schemaOrderedFields;

        public string? Summary { get; set; } = summary;

        public bool IncludeInSchemaDtos { get; set; } = includeInSchemaDtos;
    }

    private sealed class EnumModel(string name, string? summary, List<(string Name, long Value)> members)
    {
        public string Name { get; } = name;

        public string? Summary { get; } = summary;

        public List<(string Name, long Value)> Members { get; } = members;
    }

    private sealed class FieldModel(
        string csharpName,
        string propertyName,
        string wireName,
        string pythonName,
        ITypeSymbol csharpType,
        TypeDescModel type,
        bool hasDefault,
        string? defaultCSharpExpr,
        string? defaultPythonLiteral,
        string? summary)
    {
        public string CSharpName { get; } = csharpName;

        public string PropertyName { get; } = propertyName;

        public string WireName { get; } = wireName;

        public string PythonName { get; } = pythonName;

        public ITypeSymbol CSharpType { get; } = csharpType;

        public TypeDescModel Type { get; } = type;

        public bool HasDefault { get; } = hasDefault;

        public string? DefaultCSharpExpr { get; } = defaultCSharpExpr;

        public string? DefaultPythonLiteral { get; } = defaultPythonLiteral;

        public string? Summary { get; } = summary;
    }

    private sealed class TypeDescModel(
        string kind,
        string? targetName = null,
        string? codecId = null,
        ITypeSymbol? csharpSymbol = null,
        TypeDescModel? elementType = null,
        bool nullable = false,
        bool isArray = false)
    {
        public string Kind { get; } = kind;

        public string? TargetName { get; } = targetName;

        public string? CodecId { get; } = codecId;

        public ITypeSymbol? CSharpSymbol { get; } = csharpSymbol;

        public TypeDescModel? ElementType { get; } = elementType;

        public bool Nullable { get; } = nullable;

        public bool IsArray { get; } = isArray;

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

    private sealed class SchemaAndCodecCollector
    {
        private static readonly SymbolDisplayFormat GlobalTypeFormat =
            SymbolDisplayFormat.FullyQualifiedFormat.WithMiscellaneousOptions(
                SymbolDisplayMiscellaneousOptions.IncludeNullableReferenceTypeModifier);

        private static readonly SymbolDisplayFormat NonNullGlobalTypeFormat =
            SymbolDisplayFormat.FullyQualifiedFormat;

        private readonly Dictionary<string, DtoCodecModel> _dtoCodecs = new(StringComparer.Ordinal);
        private readonly List<DtoCodecModel> _orderedCodecs = new();
        private readonly Dictionary<string, EnumModel> _enums = new(StringComparer.Ordinal);
        private readonly HashSet<string> _visitingDtos = new(StringComparer.Ordinal);

        public List<EndpointModel> Endpoints { get; } = new();

        public List<EventModel> Events { get; } = new();

        public void AddEndpoint(
            INamedTypeSymbol requestSym,
            string method,
            string kind,
            ITypeSymbol? responseSym)
        {
            (string ns, string action) = SplitMethod(method);
            DtoCodecModel reqCodec = EnsureDtoCodec(requestSym, includeInSchemaDtos: false);
            string? summary = ExtractSummary(requestSym);

            TypeDescModel? retDesc = null;
            if (responseSym is not null && responseSym.SpecialType != SpecialType.System_Void)
            {
                retDesc = InspectType(
                    responseSym,
                    isNullableAnnotation: responseSym.NullableAnnotation == NullableAnnotation.Annotated,
                    includeDtosInSchema: true);
            }

            Endpoints.Add(new EndpointModel(
                method: method,
                ns: ns,
                actionName: action,
                kind: kind,
                summary: summary,
                requestSymbol: requestSym,
                requestDtoId: reqCodec.CodecId,
                parameters: reqCodec.SchemaOrderedFields,
                responseSymbol: responseSym,
                returnTypeDesc: retDesc));
        }

        public void AddEvent(INamedTypeSymbol payloadSym, string topic)
        {
            TypeDescModel desc = InspectType(payloadSym, isNullableAnnotation: false, includeDtosInSchema: true);
            string? summary = ExtractSummary(payloadSym);
            Events.Add(new EventModel(topic, summary, payloadSym, desc));
        }

        public string BuildRouterSource(
            string rootNamespace,
            string pkgName,
            string envPrefix,
            string appFolder,
            string schemaJson)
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
            sb.AppendLine($"    public string PackageName => {JsonEscape(pkgName)};");
            sb.AppendLine();
            sb.AppendLine("    /// <inheritdoc />");
            sb.AppendLine($"    public string EnvPrefix => {JsonEscape(envPrefix)};");
            sb.AppendLine();
            sb.AppendLine("    /// <inheritdoc />");
            sb.AppendLine($"    public string AppFolderName => {JsonEscape(appFolder)};");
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

            foreach (EndpointModel ep in Endpoints)
            {
                string reqGlobal = ep.RequestSymbol.ToDisplayString(NonNullGlobalTypeFormat);
                sb.AppendLine($"            case {JsonEscape(ep.Method)}:");
                sb.AppendLine("            {");
                sb.AppendLine($"                var dto = Read_{ep.RequestDtoId}(parameters);");

                if (ep.Kind == "query" && ep.ResponseSymbol is not null && ep.ReturnTypeDesc is not null)
                {
                    string resGlobal = ep.ResponseSymbol.ToDisplayString(GlobalTypeFormat);
                    sb.AppendLine($"                var res = await bridge.ExecuteQueryAsync<{reqGlobal}, {resGlobal}>(dto, ct).ConfigureAwait(false);");
                    sb.AppendLine($"                return VivariumWireJson.WriteToUtf8Bytes(w => {EmitWriteValueExpr("w", "res", ep.ReturnTypeDesc)});");
                }
                else if (ep.ResponseSymbol is not null && ep.ReturnTypeDesc is not null)
                {
                    string resGlobal = ep.ResponseSymbol.ToDisplayString(GlobalTypeFormat);
                    sb.AppendLine($"                var res = await bridge.ExecuteCommandAsync<{reqGlobal}, {resGlobal}>(dto, ct).ConfigureAwait(false);");
                    sb.AppendLine($"                return VivariumWireJson.WriteToUtf8Bytes(w => {EmitWriteValueExpr("w", "res", ep.ReturnTypeDesc)});");
                }
                else
                {
                    sb.AppendLine($"                await bridge.ExecuteCommandAsync<{reqGlobal}>(dto, ct).ConfigureAwait(false);");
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

            foreach (EventModel ev in Events)
            {
                string evGlobal = ev.PayloadSymbol.ToDisplayString(NonNullGlobalTypeFormat);
                sb.AppendLine($"            case {JsonEscape(ev.Topic)}:");
                sb.AppendLine("            {");
                sb.AppendLine($"                var typed = ({evGlobal})(object)payload;");
                sb.AppendLine($"                return VivariumWireJson.WriteToUtf8Bytes(w => {EmitWriteValueExpr("w", "typed", ev.PayloadDesc)});");
                sb.AppendLine("            }");
            }

            sb.AppendLine("            default:");
            sb.AppendLine("                throw new VivariumMethodNotFoundException(topic);");
            sb.AppendLine("        }");
            sb.AppendLine("    }");

            // Emit static Read_DtoX and Write_DtoX helpers for every discovered DTO.
            foreach (DtoCodecModel codec in _orderedCodecs)
            {
                EmitDtoCodecMethods(sb, codec);
            }

            sb.AppendLine("}");
            return sb.ToString();
        }

        private static void EmitDtoCodecMethods(StringBuilder sb, DtoCodecModel codec)
        {
            string dtoGlobal = codec.Symbol.ToDisplayString(NonNullGlobalTypeFormat);

            // Reader
            sb.AppendLine();
            sb.AppendLine($"    private static {dtoGlobal} Read_{codec.CodecId}(JsonElement? element)");
            sb.AppendLine("    {");
            if (codec.CtorOrderedFields.Count == 0)
            {
                sb.AppendLine("        if (element.HasValue && element.Value.ValueKind != JsonValueKind.Object && element.Value.ValueKind != JsonValueKind.Null && element.Value.ValueKind != JsonValueKind.Undefined)");
                sb.AppendLine($"            throw new JsonException(\"Expected JSON object for '{codec.SchemaName}'.\");");
                sb.AppendLine($"        return new {dtoGlobal}();");
            }
            else
            {
                sb.AppendLine("        bool hasObj = element.HasValue && element.Value.ValueKind == JsonValueKind.Object;");
                sb.AppendLine("        if (element.HasValue && !hasObj && element.Value.ValueKind != JsonValueKind.Null && element.Value.ValueKind != JsonValueKind.Undefined)");
                sb.AppendLine($"            throw new JsonException(\"Expected JSON object for '{codec.SchemaName}'.\");");
                sb.AppendLine("        JsonElement obj = hasObj ? element!.Value : default;");

                for (int i = 0; i < codec.CtorOrderedFields.Count; i++)
                {
                    FieldModel f = codec.CtorOrderedFields[i];
                    string fieldTypeGlobal = f.CSharpType.ToDisplayString(GlobalTypeFormat);
                    string varName = $"f_{i.ToString(CultureInfo.InvariantCulture)}";
                    string propVar = $"p_{i.ToString(CultureInfo.InvariantCulture)}";

                    sb.AppendLine($"        {fieldTypeGlobal} {varName};");
                    sb.AppendLine($"        if (hasObj && obj.TryGetProperty({JsonEscape(f.WireName)}, out JsonElement {propVar}))");
                    sb.AppendLine("        {");
                    if (f.Type.Nullable)
                    {
                        sb.AppendLine($"            {varName} = {propVar}.ValueKind == JsonValueKind.Null ? default({fieldTypeGlobal}) : {EmitReadNonNullExpr(propVar, f.CSharpType, f.Type, i)};");
                    }
                    else
                    {
                        sb.AppendLine($"            if ({propVar}.ValueKind == JsonValueKind.Null) throw new JsonException(\"Property '{f.WireName}' cannot be null.\");");
                        sb.AppendLine($"            {varName} = {EmitReadNonNullExpr(propVar, f.CSharpType, f.Type, i)};");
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
                    string args = string.Join(", ", Enumerable.Range(0, codec.CtorOrderedFields.Count)
                        .Select(static idx => $"f_{idx.ToString(CultureInfo.InvariantCulture)}"));
                    sb.AppendLine($"        return new {dtoGlobal}({args});");
                }
                else
                {
                    sb.AppendLine($"        return new {dtoGlobal}");
                    sb.AppendLine("        {");
                    for (int i = 0; i < codec.CtorOrderedFields.Count; i++)
                    {
                        sb.AppendLine($"            {codec.CtorOrderedFields[i].PropertyName} = f_{i.ToString(CultureInfo.InvariantCulture)},");
                    }

                    sb.AppendLine("        };");
                }
            }

            sb.AppendLine("    }");

            // Writer
            sb.AppendLine();
            sb.AppendLine($"    private static void Write_{codec.CodecId}(Utf8JsonWriter writer, {dtoGlobal} value)");
            sb.AppendLine("    {");
            sb.AppendLine("        writer.WriteStartObject();");
            foreach (FieldModel f in codec.CtorOrderedFields)
            {
                string access = $"value.{f.PropertyName}";
                if (f.Type.Nullable)
                {
                    sb.AppendLine($"        if ({access} is not null)");
                    sb.AppendLine("        {");
                    sb.AppendLine($"            writer.WritePropertyName({JsonEscape(f.WireName)});");
                    string unwrappedAccess = IsNullableValueType(f.CSharpType) ? $"{access}.Value" : access;
                    TypeDescModel nonNullDesc = new TypeDescModel(
                        f.Type.Kind,
                        f.Type.TargetName,
                        f.Type.CodecId,
                        StripNullable(f.CSharpType),
                        f.Type.ElementType,
                        nullable: false,
                        isArray: f.Type.IsArray);
                    sb.AppendLine($"            {EmitWriteValueExpr("writer", unwrappedAccess, nonNullDesc)};");
                    sb.AppendLine("        }");
                }
                else
                {
                    sb.AppendLine($"        writer.WritePropertyName({JsonEscape(f.WireName)});");
                    sb.AppendLine($"        {EmitWriteValueExpr("writer", access, f.Type)};");
                }
            }

            sb.AppendLine("        writer.WriteEndObject();");
            sb.AppendLine("    }");
        }

        private static string EmitReadNonNullExpr(
            string elExpr,
            ITypeSymbol rawTargetType,
            TypeDescModel desc,
            int depthSeed)
        {
            ITypeSymbol target = StripNullable(rawTargetType);
            switch (target.SpecialType)
            {
                case SpecialType.System_Boolean:
                    return $"{elExpr}.GetBoolean()";
                case SpecialType.System_Byte:
                    return $"{elExpr}.GetByte()";
                case SpecialType.System_SByte:
                    return $"{elExpr}.GetSByte()";
                case SpecialType.System_Int16:
                    return $"{elExpr}.GetInt16()";
                case SpecialType.System_UInt16:
                    return $"{elExpr}.GetUInt16()";
                case SpecialType.System_Int32:
                    return $"{elExpr}.GetInt32()";
                case SpecialType.System_UInt32:
                    return $"{elExpr}.GetUInt32()";
                case SpecialType.System_Int64:
                    return $"{elExpr}.GetInt64()";
                case SpecialType.System_UInt64:
                    return $"{elExpr}.GetUInt64()";
                case SpecialType.System_Single:
                    return $"{elExpr}.GetSingle()";
                case SpecialType.System_Double:
                    return $"{elExpr}.GetDouble()";
                case SpecialType.System_Decimal:
                    return $"{elExpr}.GetDecimal()";
                case SpecialType.System_String:
                    return $"{elExpr}.GetString()!";
            }

            if (desc.Kind == "tensor_ref")
            {
                return $"VivariumWireJson.ReadTensorRef({elExpr})";
            }

            if (desc.Kind == "enum")
            {
                string enumGlobal = target.ToDisplayString(NonNullGlobalTypeFormat);
                return $"({enumGlobal}){elExpr}.GetInt32()";
            }

            if (desc.Kind == "dto" && desc.CodecId is not null)
            {
                return $"Read_{desc.CodecId}({elExpr})";
            }

            if (desc.Kind == "array" && desc.ElementType is not null && desc.ElementType.CSharpSymbol is not null)
            {
                ITypeSymbol elemSym = desc.ElementType.CSharpSymbol;
                string elemGlobal = elemSym.ToDisplayString(GlobalTypeFormat);
                string itemVar = $"arrItem_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
                string listVar = $"tmpList_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
                string innerRead = desc.ElementType.Nullable
                    ? $"({itemVar}.ValueKind == JsonValueKind.Null ? default({elemGlobal}) : {EmitReadNonNullExpr(itemVar, elemSym, desc.ElementType, depthSeed + 100)})"
                    : EmitReadNonNullExpr(itemVar, elemSym, desc.ElementType, depthSeed + 100);
                string toCollection = target is IArrayTypeSymbol ? ".ToArray()" : string.Empty;
                return $"((Func<{target.ToDisplayString(NonNullGlobalTypeFormat)}>)(() => {{ var {listVar} = new List<{elemGlobal}>(); foreach (var {itemVar} in {elExpr}.EnumerateArray()) {{ {listVar}.Add({innerRead}); }} return {listVar}{toCollection}; }}))()";
            }

            if (desc.Kind == "dict" && desc.ElementType is not null && desc.ElementType.CSharpSymbol is not null)
            {
                ITypeSymbol valSym = desc.ElementType.CSharpSymbol;
                string valGlobal = valSym.ToDisplayString(GlobalTypeFormat);
                string propVar = $"kv_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
                string dictVar = $"tmpDict_{depthSeed.ToString(CultureInfo.InvariantCulture)}";
                string valEl = $"{propVar}.Value";
                string innerRead = desc.ElementType.Nullable
                    ? $"({valEl}.ValueKind == JsonValueKind.Null ? default({valGlobal}) : {EmitReadNonNullExpr(valEl, valSym, desc.ElementType, depthSeed + 200)})"
                    : EmitReadNonNullExpr(valEl, valSym, desc.ElementType, depthSeed + 200);
                return $"((Func<Dictionary<string, {valGlobal}>>)(() => {{ var {dictVar} = new Dictionary<string, {valGlobal}>(); foreach (var {propVar} in {elExpr}.EnumerateObject()) {{ {dictVar}[{propVar}.Name] = {innerRead}; }} return {dictVar}; }}))()";
            }

            return $"{elExpr}.Clone()";
        }

        private static string EmitWriteValueExpr(string writerExpr, string valExpr, TypeDescModel desc, int depth = 0)
        {
            if (desc.Nullable)
            {
                bool isValType = desc.CSharpSymbol is { IsValueType: true };
                string unwrapped = isValType ? $"{valExpr}.Value" : valExpr;
                var nonNull = new TypeDescModel(
                    desc.Kind,
                    desc.TargetName,
                    desc.CodecId,
                    desc.CSharpSymbol is not null ? StripNullable(desc.CSharpSymbol) : null,
                    desc.ElementType,
                    nullable: false,
                    isArray: desc.IsArray);
                return $"((Action)(() => {{ if ({valExpr} is null) {{ {writerExpr}.WriteNullValue(); }} else {{ {EmitWriteValueExpr(writerExpr, unwrapped, nonNull, depth)}; }} }}))()";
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
                    return $"Write_{desc.CodecId}({writerExpr}, {valExpr})";
                case "array":
                {
                    TypeDescModel elem = desc.ElementType ?? new TypeDescModel("any");
                    string elemVar = $"_el_{depth.ToString(CultureInfo.InvariantCulture)}";
                    return $"((Action)(() => {{ {writerExpr}.WriteStartArray(); foreach (var {elemVar} in {valExpr}) {{ {EmitWriteValueExpr(writerExpr, elemVar, elem, depth + 1)}; }} {writerExpr}.WriteEndArray(); }}))()";
                }
                case "dict":
                {
                    TypeDescModel elem = desc.ElementType ?? new TypeDescModel("any");
                    string kvVar = $"_kv_{depth.ToString(CultureInfo.InvariantCulture)}";
                    return $"((Action)(() => {{ {writerExpr}.WriteStartObject(); foreach (var {kvVar} in {valExpr}) {{ {writerExpr}.WritePropertyName({kvVar}.Key); {EmitWriteValueExpr(writerExpr, $"{kvVar}.Value", elem, depth + 1)}; }} {writerExpr}.WriteEndObject(); }}))()";
                }
                default:
                {
                    if (desc.CSharpSymbol is not null && StripNullable(desc.CSharpSymbol).ToDisplayString() == JsonElementFullName)
                    {
                        return $"VivariumWireJson.WriteJsonElement({writerExpr}, {valExpr})";
                    }

                    return $"VivariumWireJson.WriteAny({writerExpr}, {valExpr})";
                }
            }
        }

        public string BuildSchemaJson(string pkgName, string envPrefix, string appFolder)
        {
            var sb = new StringBuilder();
            sb.Append('{');
            sb.Append("\"schemaVersion\":\"1.0\",");
            sb.Append($"\"packageName\":{JsonEscape(pkgName)},");
            sb.Append($"\"envPrefix\":{JsonEscape(envPrefix)},");
            sb.Append($"\"appFolderName\":{JsonEscape(appFolder)},");

            sb.Append("\"enums\":[");
            bool firstEnum = true;
            foreach (EnumModel en in _enums.Values)
            {
                if (!firstEnum) sb.Append(',');
                firstEnum = false;
                sb.Append('{');
                sb.Append($"\"name\":{JsonEscape(en.Name)},");
                if (en.Summary is not null)
                {
                    sb.Append($"\"summary\":{JsonEscape(en.Summary)},");
                }

                sb.Append("\"members\":[");
                for (int i = 0; i < en.Members.Count; i++)
                {
                    if (i > 0) sb.Append(',');
                    sb.Append($"{{\"name\":{JsonEscape(en.Members[i].Name)},\"value\":{en.Members[i].Value.ToString(CultureInfo.InvariantCulture)}}}");
                }

                sb.Append("]}");
            }

            sb.Append("],");

            sb.Append("\"dtos\":[");
            bool firstDto = true;
            foreach (DtoCodecModel dto in _orderedCodecs)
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
            for (int i = 0; i < Endpoints.Count; i++)
            {
                if (i > 0) sb.Append(',');
                EndpointModel ep = Endpoints[i];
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
            for (int i = 0; i < Events.Count; i++)
            {
                if (i > 0) sb.Append(',');
                EventModel ev = Events[i];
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

        private static void AppendFieldsJson(StringBuilder sb, List<FieldModel> fields)
        {
            for (int i = 0; i < fields.Count; i++)
            {
                if (i > 0) sb.Append(',');
                FieldModel f = fields[i];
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

        private DtoCodecModel EnsureDtoCodec(INamedTypeSymbol dtoSym, bool includeInSchemaDtos)
        {
            string key = dtoSym.ToDisplayString(NonNullGlobalTypeFormat);
            if (_dtoCodecs.TryGetValue(key, out DtoCodecModel? existing))
            {
                if (includeInSchemaDtos)
                {
                    existing.IncludeInSchemaDtos = true;
                }

                return existing;
            }

            string codecId = $"Dto_{_dtoCodecs.Count.ToString(CultureInfo.InvariantCulture)}_{dtoSym.Name}";
            var placeholder = new DtoCodecModel(
                codecId: codecId,
                schemaName: dtoSym.Name,
                symbol: dtoSym,
                usesPrimaryCtor: true,
                ctorOrderedFields: new List<FieldModel>(),
                schemaOrderedFields: new List<FieldModel>(),
                summary: ExtractSummary(dtoSym),
                includeInSchemaDtos: includeInSchemaDtos);
            _dtoCodecs[key] = placeholder;

            if (!_visitingDtos.Add(key))
            {
                return placeholder;
            }

            (bool usesCtor, List<FieldModel> ctorFields, List<FieldModel> schemaFields) = ExtractFields(dtoSym);
            _visitingDtos.Remove(key);

            var completed = new DtoCodecModel(
                codecId: codecId,
                schemaName: dtoSym.Name,
                symbol: dtoSym,
                usesPrimaryCtor: usesCtor,
                ctorOrderedFields: ctorFields,
                schemaOrderedFields: schemaFields,
                summary: placeholder.Summary,
                includeInSchemaDtos: placeholder.IncludeInSchemaDtos);
            _dtoCodecs[key] = completed;
            _orderedCodecs.Add(completed);
            return completed;
        }

        private (bool UsesCtor, List<FieldModel> CtorOrdered, List<FieldModel> SchemaOrdered) ExtractFields(INamedTypeSymbol typeSym)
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

            var ctorOrdered = new List<FieldModel>();
            if (primaryCtor is not null)
            {
                var reqFields = new List<FieldModel>();
                var defFields = new List<FieldModel>();

                foreach (IParameterSymbol param in primaryCtor.Parameters)
                {
                    bool isNullable = param.NullableAnnotation == NullableAnnotation.Annotated ||
                                      IsNullableValueType(param.Type);
                    TypeDescModel tdesc = InspectType(param.Type, isNullable, includeDtosInSchema: true);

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

                    var fm = new FieldModel(
                        csharpName: param.Name,
                        propertyName: propName,
                        wireName: ToCamelCase(param.Name),
                        pythonName: SanitizePythonIdentifier(ToSnakeCase(param.Name), avoidSelf: true),
                        csharpType: param.Type,
                        type: tdesc,
                        hasDefault: hasDefault,
                        defaultCSharpExpr: csDefault,
                        defaultPythonLiteral: pyDefault,
                        summary: null);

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

                var schemaOrdered = new List<FieldModel>(reqFields.Count + defFields.Count);
                schemaOrdered.AddRange(reqFields);
                schemaOrdered.AddRange(defFields);
                return (true, ctorOrdered, schemaOrdered);
            }

            bool hasParameterless = typeSym.InstanceConstructors.Any(static c =>
                c.DeclaredAccessibility == Accessibility.Public && c.Parameters.Length == 0);

            var propReq = new List<FieldModel>();
            var propDef = new List<FieldModel>();
            foreach (IPropertySymbol prop in propLookup.Values)
            {
                if (prop.GetMethod is null || (hasParameterless && prop.SetMethod is null))
                {
                    continue;
                }

                bool isNullable = prop.NullableAnnotation == NullableAnnotation.Annotated ||
                                  IsNullableValueType(prop.Type);
                TypeDescModel tdesc = InspectType(prop.Type, isNullable, includeDtosInSchema: true);
                var fm = new FieldModel(
                    csharpName: prop.Name,
                    propertyName: prop.Name,
                    wireName: ToCamelCase(prop.Name),
                    pythonName: SanitizePythonIdentifier(ToSnakeCase(prop.Name), avoidSelf: true),
                    csharpType: prop.Type,
                    type: tdesc,
                    hasDefault: isNullable,
                    defaultCSharpExpr: isNullable ? "default" : null,
                    defaultPythonLiteral: isNullable ? "None" : null,
                    summary: ExtractSummary(prop));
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

            var propSchema = new List<FieldModel>(propReq.Count + propDef.Count);
            propSchema.AddRange(propReq);
            propSchema.AddRange(propDef);
            return (ctorOrdered.Count == 0, ctorOrdered, propSchema);
        }

        private TypeDescModel InspectType(ITypeSymbol rawType, bool isNullableAnnotation, bool includeDtosInSchema)
        {
            bool nullable = isNullableAnnotation;
            ITypeSymbol type = rawType;

            if (type is INamedTypeSymbol namedNullable &&
                namedNullable.OriginalDefinition.SpecialType == SpecialType.System_Nullable_T)
            {
                nullable = true;
                type = namedNullable.TypeArguments[0];
            }

            switch (type.SpecialType)
            {
                case SpecialType.System_Boolean:
                    return new TypeDescModel("bool", csharpSymbol: rawType, nullable: nullable);
                case SpecialType.System_Byte:
                case SpecialType.System_SByte:
                case SpecialType.System_Int16:
                case SpecialType.System_UInt16:
                case SpecialType.System_Int32:
                case SpecialType.System_UInt32:
                case SpecialType.System_Int64:
                case SpecialType.System_UInt64:
                    return new TypeDescModel("int", csharpSymbol: rawType, nullable: nullable);
                case SpecialType.System_Single:
                case SpecialType.System_Double:
                case SpecialType.System_Decimal:
                    return new TypeDescModel("float", csharpSymbol: rawType, nullable: nullable);
                case SpecialType.System_String:
                    return new TypeDescModel("str", csharpSymbol: rawType, nullable: nullable);
                case SpecialType.System_Object:
                    return new TypeDescModel("any", csharpSymbol: rawType, nullable: nullable);
            }

            string fullName = type.ToDisplayString();
            if (fullName == TensorRefFullName)
            {
                return new TypeDescModel("tensor_ref", csharpSymbol: rawType, nullable: nullable);
            }

            if (fullName == JsonElementFullName)
            {
                return new TypeDescModel("any", csharpSymbol: rawType, nullable: nullable);
            }

            if (type.TypeKind == TypeKind.Enum && type is INamedTypeSymbol enumSym)
            {
                RegisterEnum(enumSym);
                return new TypeDescModel("enum", targetName: enumSym.Name, csharpSymbol: rawType, nullable: nullable);
            }

            if (type is IArrayTypeSymbol arraySym)
            {
                bool elemNull = arraySym.ElementNullableAnnotation == NullableAnnotation.Annotated ||
                                IsNullableValueType(arraySym.ElementType);
                TypeDescModel elemDesc = InspectType(arraySym.ElementType, elemNull, includeDtosInSchema);
                return new TypeDescModel("array", csharpSymbol: rawType, elementType: elemDesc, nullable: nullable, isArray: true);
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
                    return new TypeDescModel(
                        "dict",
                        csharpSymbol: rawType,
                        elementType: InspectType(valSym, valNull, includeDtosInSchema),
                        nullable: nullable);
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
                    return new TypeDescModel(
                        "array",
                        csharpSymbol: rawType,
                        elementType: InspectType(elemSym, elemNull, includeDtosInSchema),
                        nullable: nullable,
                        isArray: false);
                }

                if (named.TypeKind is TypeKind.Class or TypeKind.Struct)
                {
                    DtoCodecModel codec = EnsureDtoCodec(named, includeInSchemaDtos: includeDtosInSchema);
                    return new TypeDescModel(
                        "dto",
                        targetName: named.Name,
                        codecId: codec.CodecId,
                        csharpSymbol: rawType,
                        nullable: nullable);
                }
            }

            return new TypeDescModel("any", csharpSymbol: rawType, nullable: nullable);
        }

        private void RegisterEnum(INamedTypeSymbol enumSym)
        {
            if (_enums.ContainsKey(enumSym.Name))
            {
                return;
            }

            var members = new List<(string Name, long Value)>();
            foreach (ISymbol mem in enumSym.GetMembers())
            {
                if (mem is IFieldSymbol fld && fld.HasConstantValue && fld.ConstantValue is not null)
                {
                    long val = Convert.ToInt64(fld.ConstantValue, CultureInfo.InvariantCulture);
                    members.Add((fld.Name, val));
                }
            }

            _enums[enumSym.Name] = new EnumModel(enumSym.Name, ExtractSummary(enumSym), members);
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
    }
}
